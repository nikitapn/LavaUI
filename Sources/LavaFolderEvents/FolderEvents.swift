#if os(macOS)
import CoreServices
import Foundation

/// Changes to the entries of a set of folders, through FSEvents: what
/// `FolderWatcher` and the models' `FileWatch` have instead of inotify on
/// macOS. Each folder is watched for its own entries, not its subfolders'.
///
/// An FSEvents stream covers whole trees, so one stream, on the topmost of
/// the folders, serves all of them, and events for folders nobody asked
/// about are dropped here. The stream is made again when the topmost folders
/// change, from the last event seen, so nothing is missed in between.
public final class FolderEvents: @unchecked Sendable {
    public static let shared = FolderEvents()

    public enum Event: Equatable, Sendable {
        /// FSEvents merges what happened to a path, so this is judged by
        /// whether it is there now: `appeared` may also be a file written to
        /// soon after it was made.
        case appeared(name: String, isFolder: Bool)
        case modified(name: String, isFolder: Bool)
        case removed(name: String, isFolder: Bool)
        /// The folder itself was deleted or moved. It is no longer watched.
        case gone
        /// Events were lost; anything may have changed.
        case overflow
    }

    public typealias Handler = @Sendable (Event) -> Void
    public typealias Token = Int32

    private struct Watch {
        var folder: String
        /// Events up to this one happened before the watch.
        var since: FSEventStreamEventId
        var handler: Handler
    }

    private let lock = NSLock()
    private var watches: [Token: Watch] = [:]
    /// By real path: FSEvents reports `/private/tmp` for `/tmp`.
    private var tokens: [String: Set<Token>] = [:]
    private var nextToken: Token = 0
    private var rebuildQueued = false

    // On `queue` only.
    private let queue = DispatchQueue(label: "lava.folder-events", qos: .utility)
    private var stream: FSEventStreamRef?
    private var roots: [String] = []
    private var lastSeen: FSEventStreamEventId = 0

    private init() {}

    /// Watches `folder`, whose events go to `handler` on this object's own
    /// queue. Nil when it is not a folder. Events from this moment on are
    /// reported, although the stream starts a little later.
    public func add(_ folder: String, handler: @escaping Handler) -> Token? {
        var info = stat()
        guard stat(folder, &info) == 0, info.st_mode & S_IFMT == S_IFDIR,
              let resolved = realpath(folder, nil) else { return nil }
        defer { free(resolved) }
        let real = String(cString: resolved)
        let since = FSEventsGetCurrentEventId()
        return lock.withLock {
            nextToken += 1
            watches[nextToken] = Watch(folder: real, since: since, handler: handler)
            tokens[real, default: []].insert(nextToken)
            queueRebuild()
            return nextToken
        }
    }

    /// An event being delivered right now may still reach the handler.
    public func remove(_ token: Token) {
        lock.withLock { forget(token) }
    }

    /// Under `lock`.
    private func forget(_ token: Token) {
        guard let watch = watches.removeValue(forKey: token) else { return }
        tokens[watch.folder]?.remove(token)
        if tokens[watch.folder]?.isEmpty ?? false { tokens[watch.folder] = nil }
        queueRebuild()
    }

    // MARK: The stream

    /// Under `lock`. Not done at once: callers hold locks of their own that
    /// a handler running on `queue` may be waiting for.
    private func queueRebuild() {
        guard !rebuildQueued else { return }
        rebuildQueued = true
        queue.async { [self] in rebuild() }
    }

    private func rebuild() {
        let (folders, earliest): ([String], FSEventStreamEventId?) = lock.withLock {
            rebuildQueued = false
            return (tokens.keys.sorted(), watches.values.map(\.since).min())
        }
        // Sorted by components, a folder comes right after those above it.
        var topmost: [String] = []
        for folder in folders.sorted(by: { $0.split(separator: "/").lexicographicallyPrecedes($1.split(separator: "/")) }) {
            if let last = topmost.last, last == "/" || folder.hasPrefix(last + "/") { continue }
            topmost.append(folder)
        }
        guard topmost != roots else { return }
        if let stream {
            FSEventStreamStop(stream)
            FSEventStreamInvalidate(stream)
            FSEventStreamRelease(stream)
        }
        stream = nil
        roots = topmost
        guard !topmost.isEmpty, let earliest else {
            lastSeen = 0
            return
        }
        var context = FSEventStreamContext(
            version: 0, info: Unmanaged.passUnretained(self).toOpaque(), retain: nil, release: nil,
            copyDescription: nil
        )
        let callback: FSEventStreamCallback = { _, info, count, paths, flags, ids in
            guard let info else { return }
            let paths = unsafeBitCast(paths, to: NSArray.self) as? [String] ?? []
            Unmanaged<FolderEvents>.fromOpaque(info).takeUnretainedValue()
                .received((0..<min(count, paths.count)).map { (paths[$0], Int(flags[$0]), ids[$0]) })
        }
        let options = kFSEventStreamCreateFlagFileEvents | kFSEventStreamCreateFlagNoDefer
            | kFSEventStreamCreateFlagWatchRoot | kFSEventStreamCreateFlagUseCFTypes
        guard let made = FSEventStreamCreate(
            nil, callback, &context, topmost as CFArray, lastSeen > 0 ? lastSeen : earliest, 0.02,
            FSEventStreamCreateFlags(options)
        ) else { return }
        FSEventStreamSetDispatchQueue(made, queue)
        guard FSEventStreamStart(made) else {
            FSEventStreamInvalidate(made)
            FSEventStreamRelease(made)
            return
        }
        stream = made
    }

    private func received(_ events: [(path: String, flags: Int, id: FSEventStreamEventId)]) {
        for (path, flags, id) in events {
            if flags & kFSEventStreamEventFlagHistoryDone != 0 { continue }
            // A root event has no id of its own.
            if id > 0 { lastSeen = max(lastSeen, id) }
            if flags & (kFSEventStreamEventFlagMustScanSubDirs | kFSEventStreamEventFlagUserDropped
                | kFSEventStreamEventFlagKernelDropped) != 0 {
                for watch in lock.withLock({ Array(watches.values) })
                where path == "/" || watch.folder == path || watch.folder.hasPrefix(path + "/")
                    || path.hasPrefix(watch.folder + "/") {
                    watch.handler(.overflow)
                }
                continue
            }
            var info = stat()
            let exists = lstat(path, &info) == 0

            if !exists {
                // This folder, and with it any watched ones that were inside:
                // a moved tree is one event, for its top.
                let lost: [Watch] = lock.withLock {
                    let gone = watches.filter { $0.value.folder == path || $0.value.folder.hasPrefix(path + "/") }
                    for token in gone.keys { forget(token) }
                    return Array(gone.values)
                }
                for watch in lost { watch.handler(.gone) }
            }
            if flags & kFSEventStreamEventFlagRootChanged != 0 { continue }

            let parent = (path as NSString).deletingLastPathComponent
            let name = (path as NSString).lastPathComponent
            let isFolder = exists ? info.st_mode & S_IFMT == S_IFDIR
                : flags & kFSEventStreamEventFlagItemIsDir != 0
            let event: Event = if !exists {
                .removed(name: name, isFolder: isFolder)
            } else if flags & (kFSEventStreamEventFlagItemCreated | kFSEventStreamEventFlagItemRenamed) != 0 {
                .appeared(name: name, isFolder: isFolder)
            } else {
                .modified(name: name, isFolder: isFolder)
            }
            let interested = lock.withLock {
                (tokens[parent] ?? []).compactMap { watches[$0] }.filter { id == 0 || id > $0.since }
            }
            for watch in interested { watch.handler(event) }
        }
    }
}
#endif
