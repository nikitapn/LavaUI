import Dispatch
import Foundation
#if canImport(Glibc)
import Glibc
#else
import Darwin
#endif
import LavaExtensionProtocol

#if canImport(Glibc)
/// One inotify instance for every model in the process, read by one thread.
///
/// Per model would be simpler and would run out: the kernel allows 128
/// instances per user by default, and an editor with a dozen extensions in
/// a few windows, beside everything else the user runs, gets there. Watches
/// on one folder share its watch descriptor, which the kernel hands out
/// once per inode anyway.
final class InotifyHub: @unchecked Sendable {
    /// Nil where inotify is not available, or the instance limit is reached.
    static let shared: InotifyHub? = InotifyHub()

    /// Everything that changes what a model would see in a folder's listing
    /// or a file's bytes. Not `IN_MODIFY`, which fires per `write(2)`: a file
    /// being written reports once, when it is closed.
    private static let mask: UInt32 = UInt32(IN_CREATE) | UInt32(IN_DELETE)
        | UInt32(IN_MOVED_FROM) | UInt32(IN_MOVED_TO) | UInt32(IN_ATTRIB)
        | UInt32(IN_CLOSE_WRITE) | UInt32(IN_DELETE_SELF) | UInt32(IN_MOVE_SELF)
        | UInt32(IN_ONLYDIR)

    private struct Folder {
        var path: String
        var watches: [ObjectIdentifier: FileWatch]
    }

    private let fd: Int32
    private let lock = NSLock()
    private var folders: [Int32: Folder] = [:]

    private init?() {
        let fd = inotify_init1(Int32(IN_CLOEXEC))
        guard fd >= 0 else { return nil }
        self.fd = fd
        let thread = Thread { [self] in run() }
        thread.name = "lavaeditor.model-watches"
        thread.start()
    }

    /// Watches `path`, a folder, for `watch`; its descriptor, or nil when
    /// the kernel refused (the per-user watch limit, a folder gone).
    func add(_ path: String, for watch: FileWatch) -> Int32? {
        lock.lock()
        defer { lock.unlock() }
        let wd = inotify_add_watch(fd, path, Self.mask)
        guard wd >= 0 else { return nil }
        folders[wd, default: Folder(path: path, watches: [:])].watches[ObjectIdentifier(watch)] = watch
        return wd
    }

    func remove(_ wd: Int32, for watch: FileWatch) {
        lock.lock()
        defer { lock.unlock() }
        guard var folder = folders[wd] else { return }
        folder.watches[ObjectIdentifier(watch)] = nil
        if folder.watches.isEmpty {
            folders[wd] = nil
            inotify_rm_watch(fd, wd)
        } else {
            folders[wd] = folder
        }
    }

    private func run() {
        var buffer = [UInt8](repeating: 0, count: 64 * 1024)
        while true {
            let count = buffer.withUnsafeMutableBytes { read(fd, $0.baseAddress, $0.count) }
            if count < 0, errno == EINTR { continue }
            guard count > 0 else { return }
            // Who to tell is decided under the lock; telling happens after,
            // as a watch may add folders (a recursive one, seeing a new
            // folder), which takes the lock again.
            var deliveries: [(FileWatch, String, String, UInt32)] = []
            var gone: [(FileWatch, Int32)] = []
            var overflowed: [ObjectIdentifier: FileWatch] = [:]
            lock.lock()
            buffer.withUnsafeBytes { raw in
                var offset = 0
                let header = MemoryLayout<inotify_event>.size
                while offset + header <= count {
                    let wd = raw.loadUnaligned(fromByteOffset: offset, as: Int32.self)
                    let mask = raw.loadUnaligned(fromByteOffset: offset + 4, as: UInt32.self)
                    let length = Int(raw.loadUnaligned(fromByteOffset: offset + 12, as: UInt32.self))
                    var name = ""
                    if length > 0 {
                        let start = offset + header
                        var end = start
                        while end < start + length, raw[end] != 0 { end += 1 }
                        name = String(decoding: UnsafeRawBufferPointer(rebasing: raw[start..<end]), as: UTF8.self)
                    }
                    offset += header + length
                    if mask & UInt32(IN_Q_OVERFLOW) != 0 {
                        for folder in folders.values { overflowed.merge(folder.watches) { first, _ in first } }
                        continue
                    }
                    guard let folder = folders[wd] else { continue }
                    if mask & UInt32(IN_IGNORED) != 0 {
                        // The folder is gone and its watch with it.
                        folders[wd] = nil
                        gone += folder.watches.values.map { ($0, wd) }
                        continue
                    }
                    deliveries += folder.watches.values.map { ($0, folder.path, name, mask) }
                }
            }
            lock.unlock()
            for watch in overflowed.values { watch.overflow() }
            for (watch, folder, name, mask) in deliveries { watch.received(folder: folder, name: name, mask: mask) }
            for (watch, wd) in gone { watch.folderGone(wd) }
        }
    }
}
#endif

/// How many folders a model may have watched at once, across its watches:
/// each is an inotify watch, from a per-user limit every program shares.
final class WatchBudget: @unchecked Sendable {
    let limit: Int
    private let lock = NSLock()
    private var used = 0

    init(limit: Int) { self.limit = limit }

    func take() -> Bool {
        lock.withLock {
            guard used < limit else { return false }
            used += 1
            return true
        }
    }

    func give(_ count: Int = 1) {
        lock.withLock { used = max(0, used - count) }
    }

    var inUse: Int { lock.withLock { used } }
}

/// One `watch_start`: files and folders inside a model's workspace, their
/// changes coalesced into batches.
///
/// A file is watched through its folder and picked out by name. A watch on
/// the file itself would follow its inode, and a build replaces its outputs
/// by renaming a new file over the old one — the watch would stay on the
/// old, deleted file and hear nothing more. Through the folder, the rename
/// is a change to the name. It also lets a model watch a file that does not
/// exist yet, such as a build's output before the first build.
final class FileWatch: @unchecked Sendable {
    /// The most changes one batch carries; past it, the batch is one
    /// `overflow`, which costs the model one look rather than ten thousand.
    static let maximumBatch = 1000

    let firstPath: String
    private let hub: InotifyHub
    private let budget: WatchBudget
    private let recursive: Bool
    private let globs: [String]
    private let latency: Double
    private let deliver: @Sendable ([FileChange]) -> Void

    private let lock = NSLock()
    /// Folders whose every entry is watched: the folder paths given, and,
    /// when recursive, the folders under them.
    private var wholeFolders: Set<String> = []
    /// Files watched by name, by their folder.
    private var files: [String: Set<String>] = [:]
    private var descriptors: [Int32: String] = [:]
    /// Paths that exist, of those watched: a rename over an existing file
    /// says only that the name appeared, with no removal before it, and this
    /// is how that is told apart from a new file.
    private var known: Set<String> = []
    private var pending: [String: FileChange.Kind] = [:]
    private var overflowed = false
    private var scheduled = false
    private var stopped = false

    private static let queue = DispatchQueue(label: "lavaeditor.model-watch-batches", qos: .utility)

    enum Root: Equatable {
        case folder(String)
        case file(folder: String, name: String)
    }

    /// Watches `roots`, or fails with the errno to give the model: `ENOSYS`
    /// without inotify, `ENOSPC` past the folder budget or the kernel's
    /// limit. Nothing is left watched on failure.
    static func start(_ roots: [Root], recursive: Bool, globs: [String], latency: Double,
                      budget: WatchBudget, hub: InotifyHub? = InotifyHub.shared,
                      deliver: @escaping @Sendable ([FileChange]) -> Void) -> Result<FileWatch, WorkspaceScope.Errno> {
        guard let hub else { return .failure(WorkspaceScope.Errno(ENOSYS)) }
        guard let first = roots.first else { return .failure(WorkspaceScope.Errno(EINVAL)) }
        let firstPath = switch first {
        case .folder(let path): path
        case .file(let folder, let name): folder == "/" ? "/" + name : folder + "/" + name
        }
        let watch = FileWatch(firstPath: firstPath, hub: hub, budget: budget, recursive: recursive, globs: globs,
                              latency: latency, deliver: deliver)
        for root in roots {
            let added: Bool
            switch root {
            case .folder(let path):
                added = watch.lock.withLock {
                    recursive ? watch.addTree(path, reportingContents: false) : watch.addFolder(path, whole: true)
                }
            case .file(let folder, let name):
                added = watch.lock.withLock {
                    watch.files[folder, default: []].insert(name)
                    let path = folder == "/" ? "/" + name : folder + "/" + name
                    if access(path, F_OK) == 0 { watch.known.insert(path) }
                    return watch.addFolder(folder, whole: false)
                }
            }
            guard added else {
                watch.stop()
                return .failure(WorkspaceScope.Errno(ENOSPC))
            }
        }
        return .success(watch)
    }

    private init(firstPath: String, hub: InotifyHub, budget: WatchBudget, recursive: Bool, globs: [String],
                 latency: Double, deliver: @escaping @Sendable ([FileChange]) -> Void) {
        self.firstPath = firstPath
        self.hub = hub
        self.budget = budget
        self.recursive = recursive
        self.globs = globs
        self.latency = latency
        self.deliver = deliver
    }

    /// Stops watching and gives back its folders. Changes not yet delivered
    /// are dropped.
    func stop() {
        let owned: [Int32] = lock.withLock {
            stopped = true
            pending.removeAll()
            let owned = Array(descriptors.keys)
            descriptors.removeAll()
            return owned
        }
        for wd in owned { hub.remove(wd, for: self) }
        budget.give(owned.count)
    }

    /// How many folders it watches. For tests.
    var folderCount: Int { lock.withLock { descriptors.count } }

    // MARK: Folders (under `lock`)

    /// False when out of budget or refused by the kernel.
    private func addFolder(_ path: String, whole: Bool) -> Bool {
        if whole, wholeFolders.insert(path).inserted, let directory = opendir(path) {
            defer { closedir(directory) }
            while let entry = readdir(directory) {
                let name = withUnsafePointer(to: entry.pointee.d_name) {
                    $0.withMemoryRebound(to: CChar.self, capacity: 256) { String(cString: $0) }
                }
                if name != ".", name != ".." { known.insert(path == "/" ? "/" + name : path + "/" + name) }
            }
        }
        if descriptors.values.contains(path) { return true }
        guard budget.take() else { return false }
        guard let wd = hub.add(path, for: self) else {
            budget.give()
            return false
        }
        if descriptors[wd] != nil {
            budget.give()   // another name for a folder already watched
            return true
        }
        descriptors[wd] = path
        return true
    }

    /// `path` and every folder under it, links not followed, so the walk
    /// stays inside the folder it started in. With `reportingContents`, the
    /// files already there are reported as created: a folder made with files
    /// in it (`mkdir -p`, an unpacked archive) gets its contents written
    /// before its watch exists.
    private func addTree(_ path: String, reportingContents: Bool) -> Bool {
        var queue = [path]
        while let folder = queue.popLast() {
            guard addFolder(folder, whole: true) else { return false }
            guard let directory = opendir(folder) else { continue }
            defer { closedir(directory) }
            while let entry = readdir(directory) {
                let name = withUnsafePointer(to: entry.pointee.d_name) {
                    $0.withMemoryRebound(to: CChar.self, capacity: 256) { String(cString: $0) }
                }
                if name == "." || name == ".." { continue }
                let child = folder == "/" ? "/" + name : folder + "/" + name
                var isFolder = entry.pointee.d_type == UInt8(DT_DIR)
                if entry.pointee.d_type == UInt8(DT_UNKNOWN) {
                    var info = stat()
                    isFolder = lstat(child, &info) == 0 && (info.st_mode & S_IFMT) == S_IFDIR
                }
                if isFolder {
                    queue.append(child)
                } else if reportingContents, matches(name) {
                    note(child, .created)
                }
            }
        }
        return true
    }

    // MARK: Events (from the hub's thread)

    func received(folder: String, name: String, mask: UInt32) {
        lock.lock()
        defer { lock.unlock() }
        guard !stopped else { return }
        if mask & (UInt32(IN_DELETE_SELF) | UInt32(IN_MOVE_SELF)) != 0 {
            if wholeFolders.contains(folder) { note(folder, .deleted) }
            return
        }
        guard !name.isEmpty else { return }
        let whole = wholeFolders.contains(folder)
        let byName = files[folder]?.contains(name) ?? false
        guard whole || byName else { return }
        let path = folder == "/" ? "/" + name : folder + "/" + name
        var kind: FileChange.Kind = if mask & (UInt32(IN_CREATE) | UInt32(IN_MOVED_TO)) != 0 {
            .created
        } else if mask & (UInt32(IN_DELETE) | UInt32(IN_MOVED_FROM)) != 0 {
            .deleted
        } else {
            .modified
        }
        switch kind {
        case .created: if !known.insert(path).inserted { kind = .modified }
        case .deleted:
            let existed = known.remove(path) != nil
            #if os(macOS)
            // FSEvents may merge a file being made and removed into one
            // event: one never heard of was not there before either.
            if !existed { return }
            #else
            _ = existed
            #endif
        default: break
        }
        let isFolder = mask & UInt32(IN_ISDIR) != 0
        if recursive, whole, isFolder, kind == .created, !addTree(path, reportingContents: true) {
            overflowed = true
            schedule()
        }
        if byName || matches(name) { note(path, kind) }
    }

    func folderGone(_ wd: Int32) {
        lock.lock()
        defer { lock.unlock() }
        guard let folder = descriptors.removeValue(forKey: wd) else { return }
        wholeFolders.remove(folder)
        budget.give()
    }

    func overflow() {
        lock.withLock {
            guard !stopped else { return }
            overflowed = true
            schedule()
        }
    }

    // MARK: Batches (under `lock`)

    private func matches(_ name: String) -> Bool {
        globs.isEmpty || globs.contains { fnmatch($0, name, 0) == 0 }
    }

    /// Adds a change to the batch, folded into what the batch already says
    /// about the path: a file made and removed again inside one batch — a
    /// temporary file — is not reported at all.
    private func note(_ path: String, _ kind: FileChange.Kind) {
        switch (pending[path], kind) {
        case (nil, _): pending[path] = kind
        case (.created?, .modified): break
        case (.created?, .deleted): pending[path] = nil
        case (.deleted?, .created): pending[path] = .modified
        default: pending[path] = kind
        }
        schedule()
    }

    /// The batch goes `latency` after its first change, not after the last:
    /// a folder a build writes into continuously still reports, once per
    /// `latency`, rather than when the build is over.
    private func schedule() {
        guard !scheduled else { return }
        scheduled = true
        Self.queue.asyncAfter(deadline: .now() + latency) { [weak self] in self?.flush() }
    }

    private func flush() {
        let (changes, lost): ([String: FileChange.Kind], Bool) = lock.withLock {
            scheduled = false
            defer {
                pending.removeAll()
                overflowed = false
            }
            return (stopped ? [:] : pending, stopped ? false : overflowed)
        }
        var batch = changes.sorted { $0.key < $1.key }.map { FileChange(path: $0.key, kind: $0.value) }
        if lost || batch.count > Self.maximumBatch {
            batch = [FileChange(path: firstPath, kind: .overflow)]
        }
        if !batch.isEmpty { deliver(batch) }
    }
}
