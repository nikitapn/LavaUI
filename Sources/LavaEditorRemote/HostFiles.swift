import Foundation
#if canImport(Glibc)
import Glibc
#else
import Darwin
#endif
import LavaEditorHostAPI
import LavaExplorerCore
import LavaProjectCore
import NPRPC

/// `RemoteFiles`: `LocalWorkspaceFiles` on the host.
final class FilesServantImpl: RemoteFilesServant, @unchecked Sendable {
    /// How much of a file one message of `Read` carries.
    static let chunk = 256 * 1024

    private let lease: WorkspaceLease
    private let local = LocalWorkspaceFiles()
    private let lock = NSLock()
    private var writes: [UInt64: PendingWrite] = [:]

    init(lease: WorkspaceLease) {
        self.lease = lease
        super.init()
    }

    deinit {
        // The session ended with writes never committed: their files go.
        for write in writes.values { write.discard() }
    }

    // MARK: Reading

    override func read(path: String) throws -> AsyncStream<Bytes> {
        try lease.check(path)
        // The whole file first, so a failure is raised before the first
        // chunk rather than ending the stream early — which would read as a
        // shorter file.
        let data = try Self.readWhole(path)
        return AsyncStream { continuation in
            var offset = 0
            repeat {
                let end = min(offset + Self.chunk, data.count)
                continuation.yield(Bytes(data[offset..<end]))
                offset = end
            } while offset < data.count
            continuation.finish()
        }
    }

    /// The file's bytes, or the system's word for why not.
    static func readWhole(_ path: String) throws -> Data {
        func failure(_ code: Int32 = errno) -> HostError {
            HostError(path: path, message: String(cString: strerror(code)))
        }
        let fd = open(path, O_RDONLY | O_CLOEXEC)
        guard fd >= 0 else { throw failure() }
        defer { close(fd) }
        var info = stat()
        guard fstat(fd, &info) == 0 else { throw failure() }
        guard info.st_mode & S_IFMT != S_IFDIR else { throw failure(EISDIR) }
        var data = Data(capacity: max(Int(info.st_size), 0))
        var buffer = [UInt8](repeating: 0, count: chunk)
        while true {
            let count = Foundation.read(fd, &buffer, buffer.count)
            if count > 0 {
                data.append(buffer, count: count)
            } else if count == 0 {
                return data
            } else if errno != EINTR {
                throw failure()
            }
        }
    }

    // MARK: Writing

    override func beginWrite(path: String, expectedModified: Double?) throws -> UInt64 {
        try lease.check(path)
        let current = local.info(URL(fileURLWithPath: path), followingLinks: true)
        if let expectedModified, let current,
           abs(current.modified.timeIntervalSince1970 - expectedModified) > 0.000_001 {
            throw HostError(path: path, message: "The file changed on disk since it was read.")
        }
        let write = try PendingWrite(path: path, mode: current.map { $0.mode & 0o7777 })
        var token: UInt64 = 0
        lock.withLock {
            repeat { token = UInt64.random(in: 1...UInt64.max) } while writes[token] != nil
            writes[token] = write
        }
        return token
    }

    override func writeData(token: UInt64, data: NPRPCStreamReader<Bytes>) async {
        guard let write = lock.withLock({ writes[token] }) else {
            data.cancel()
            return
        }
        do {
            for try await chunk in data {
                try write.append(chunk)
            }
        } catch {
            write.fail(Self.message(error))
            data.cancel()
        }
        write.finishReading()
    }

    override func commitWrite(token: UInt64) async throws -> FileInfo {
        guard let write = lock.withLock({ writes.removeValue(forKey: token) }) else {
            throw HostError(path: "", message: "No such write")
        }
        // `WriteData` can still be reading the stream's last chunks.
        guard await write.read(within: 60) else {
            write.discard()
            throw HostError(path: write.path, message: "The file's contents never arrived.")
        }
        do {
            try lease.check(write.path)
            try write.commit()
        } catch let error as HostError {
            write.discard()
            throw error
        }
        guard let info = local.info(URL(fileURLWithPath: write.path), followingLinks: true) else {
            throw HostError(path: write.path, message: String(cString: strerror(ENOENT)))
        }
        return FileInfo(info)
    }

    // MARK: Everything else

    override func createFile(path: String) throws {
        try perform(path) { try local.createFile(URL(fileURLWithPath: path)) }
    }

    override func makeFolder(name: String, directory: String) throws -> String {
        try perform(directory) { try local.makeFolder(named: name, in: URL(fileURLWithPath: directory)).path }
    }

    override func rename(path: String, name: String) throws -> String {
        try perform(path) { try local.rename(URL(fileURLWithPath: path), to: name).path }
    }

    override func trash(path: String) throws {
        try perform(path) { try local.trash(URL(fileURLWithPath: path)) }
    }

    override func removeIfEmpty(path: String) -> Bool {
        guard !lease.isRevoked else { return false }
        return local.removeIfEmpty(URL(fileURLWithPath: path))
    }

    override func list(directory: String) throws -> [DirectoryEntry] {
        try perform(directory) {
            try local.list(URL(fileURLWithPath: directory)).map {
                DirectoryEntry(name: $0.name, isDirectory: $0.isDirectory)
            }
        }
    }

    override func info(path: String, followingLinks: Bool) -> FileInfo? {
        guard !lease.isRevoked else { return nil }
        return local.info(URL(fileURLWithPath: path), followingLinks: followingLinks).map(FileInfo.init)
    }

    override func watch(quietMs: UInt32, patienceMs: UInt32,
                        stream: NPRPCBidiStream<ChangedFolders, WatchedFolders>) async {
        let writer = stream.writer
        guard !lease.isRevoked, let watcher = local.watcher(
            quiet: Double(quietMs) / 1000, patience: Double(patienceMs) / 1000,
            onChange: { changed in try? writer.write(ChangedFolders(paths: changed.sorted())) })
        else {
            writer.close()
            return
        }
        let reader = stream.reader
        lease.whenRevoked { _ in reader.cancel() }
        do {
            for try await folders in reader {
                watcher.watch(Set(folders.paths))
            }
        } catch {}
        watcher.stop()
        writer.close()
    }

    private func perform<T>(_ path: String, _ body: () throws -> T) throws -> T {
        try lease.check(path)
        do {
            return try body()
        } catch let error as HostError {
            throw error
        } catch {
            throw HostError(path: path, message: Self.message(error))
        }
    }

    /// What the editor would show for the same failure locally.
    static func message(_ error: any Error) -> String {
        if let access = error as? FileAccessError { return access.message }
        if let posix = error as? POSIXError { return String(cString: strerror(posix.code.rawValue)) }
        let ns = error as NSError
        if let underlying = ns.userInfo[NSUnderlyingErrorKey] as? NSError, underlying.domain == NSPOSIXErrorDomain {
            return String(cString: strerror(Int32(underlying.code)))
        }
        return error.localizedDescription
    }
}

/// A save on its way: the bytes go into a file beside the original, which
/// replaces it only on commit — a dropped connection leaves the old file.
final class PendingWrite: @unchecked Sendable {
    let path: String
    private let temporary: String
    private let mode: UInt32?
    private let lock = NSLock()
    private var fd: Int32
    private var renamed = false
    private var failure: String?
    private var readingDone = false
    private var waiters: [CheckedContinuation<Void, Never>] = []

    /// `mode`: the original's permission bits, which the new file keeps.
    init(path: String, mode: UInt32?) throws {
        self.path = path
        self.mode = mode
        let url = URL(fileURLWithPath: path)
        var template = Array(url.deletingLastPathComponent()
            .appendingPathComponent(".\(url.lastPathComponent).lava-XXXXXX").path.utf8CString)
        fd = mkostemp(&template, O_CLOEXEC)
        guard fd >= 0 else {
            throw HostError(path: path, message: String(cString: strerror(errno)))
        }
        temporary = String(decoding: template.prefix { $0 != 0 }.map { UInt8(bitPattern: $0) }, as: UTF8.self)
    }

    func append(_ bytes: Bytes) throws {
        try bytes.withUnsafeBytes { buffer in
            var offset = 0
            while offset < buffer.count {
                let written = Foundation.write(fd, buffer.baseAddress! + offset, buffer.count - offset)
                if written < 0 {
                    if errno == EINTR { continue }
                    throw HostError(path: path, message: String(cString: strerror(errno)))
                }
                offset += written
            }
        }
    }

    func fail(_ message: String) {
        lock.withLock { if failure == nil { failure = message } }
    }

    func finishReading() {
        let resume = lock.withLock { () -> [CheckedContinuation<Void, Never>] in
            readingDone = true
            defer { waiters = [] }
            return waiters
        }
        for waiter in resume { waiter.resume() }
    }

    /// Whether `WriteData` read its stream to the end within `seconds`.
    func read(within seconds: Double) async -> Bool {
        await withTaskGroup(of: Bool.self) { group in
            group.addTask {
                await withCheckedContinuation { continuation in
                    let done = self.lock.withLock { () -> Bool in
                        if self.readingDone { return true }
                        self.waiters.append(continuation)
                        return false
                    }
                    if done { continuation.resume() }
                }
                return true
            }
            group.addTask {
                try? await Task.sleep(nanoseconds: UInt64(seconds * 1_000_000_000))
                return false
            }
            let first = await group.next() ?? false
            if !first { finishReading() }   // let the other task go
            group.cancelAll()
            return first
        }
    }

    /// Puts the new file in place of the old.
    func commit() throws {
        if let failure = lock.withLock({ failure }) {
            throw HostError(path: path, message: failure)
        }
        let bits: mode_t
        if let mode {
            bits = mode_t(mode)
        } else {
            let mask = umask(0)
            umask(mask)
            bits = 0o666 & ~mask
        }
        guard fchmod(fd, bits) == 0, close(fd) == 0 else {
            throw HostError(path: path, message: String(cString: strerror(errno)))
        }
        fd = -1
        guard Foundation.rename(temporary, path) == 0 else {
            throw HostError(path: path, message: String(cString: strerror(errno)))
        }
        renamed = true
    }

    /// Removes the new file, unless it replaced the old one already.
    func discard() {
        if fd >= 0 {
            close(fd)
            fd = -1
        }
        if !renamed {
            unlink(temporary)
            renamed = true
        }
    }
}
