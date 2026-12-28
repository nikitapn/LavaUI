import Foundation
import LavaSystem
#if canImport(Glibc)
import Glibc
#else
import Darwin
#endif
import LavaExtensionProtocol

/// A model's file access: inside its workspace root, links resolved, on the
/// machine the model runs on (the remote host for a remote workspace).
///
/// This keeps an extension's file calls where it says they go; it is not a
/// sandbox. A model can start processes (`process_start`), and those can
/// touch anything the user can. What the scope buys is that a path an
/// extension builds from a test name or a compiler message cannot walk out
/// of the folder by mistake — `../`, an absolute path, a link that points
/// elsewhere.
public struct WorkspaceScope: Sendable {
    /// The root with its links resolved.
    public let root: String

    /// The largest file read or written whole.
    public static let maximumFileBytes = 16 << 20
    /// The most names a listing returns.
    public static let maximumListing = 10_000

    public init(root: String) {
        self.root = Self.realpath(root) ?? root
    }

    /// `path` (absolute, or relative to the root) as an absolute path inside
    /// the root, with links resolved; nil when it is outside, or does not
    /// exist. For writing, the file itself may be missing, but the folder
    /// it goes in must exist and be inside.
    public func resolve(_ path: String, forWriting: Bool = false) -> String? {
        guard !path.isEmpty, !path.utf8.contains(0) else { return nil }
        let absolute = path.hasPrefix("/") ? path : root + "/" + path
        if let real = Self.realpath(absolute) {
            return contains(real) ? real : nil
        }
        guard forWriting else { return nil }
        let url = URL(fileURLWithPath: absolute)
        let name = url.lastPathComponent
        guard !name.isEmpty, name != ".", name != "..",
              let parent = Self.realpath(url.deletingLastPathComponent().path), contains(parent) else { return nil }
        return parent == "/" ? "/" + name : parent + "/" + name
    }

    private func contains(_ real: String) -> Bool {
        real == root || real.hasPrefix(root == "/" ? "/" : root + "/")
    }

    /// The file's bytes, or a negative errno: `EPERM` outside the
    /// workspace, `EFBIG` over `maximumFileBytes`.
    public func read(_ path: String) -> Result<[UInt8], Errno> {
        guard let real = resolve(path) else { return .failure(Errno(path: path, scope: self)) }
        let fd = open(real, O_RDONLY | O_CLOEXEC)
        guard fd >= 0 else { return .failure(Errno(errno)) }
        defer { close(fd) }
        var info = stat()
        guard fstat(fd, &info) == 0 else { return .failure(Errno(errno)) }
        guard (info.st_mode & S_IFMT) == S_IFREG else { return .failure(Errno(EISDIR)) }
        guard info.st_size <= Self.maximumFileBytes else { return .failure(Errno(EFBIG)) }
        var bytes: [UInt8] = []
        var chunk = [UInt8](repeating: 0, count: 64 << 10)
        while true {
            let count = chunk.withUnsafeMutableBytes { Foundation.read(fd, $0.baseAddress, $0.count) }
            if count < 0 {
                if errno == EINTR { continue }
                return .failure(Errno(errno))
            }
            if count == 0 { return .success(bytes) }
            guard bytes.count + count <= Self.maximumFileBytes else { return .failure(Errno(EFBIG)) }
            bytes.append(contentsOf: chunk[0..<count])
        }
    }

    /// Size, kind, modification time and identity, links followed.
    public func status(_ path: String) -> Result<FileStatus, Errno> {
        guard let real = resolve(path.isEmpty ? "." : path) else { return .failure(Errno(path: path, scope: self)) }
        var info = stat()
        guard stat(real, &info) == 0 else { return .failure(Errno(errno)) }
        return .success(Self.status(info))
    }

    /// At most `length` bytes from `offset`, fewer at the end of the file;
    /// none past it. With `expecting`, `FileStatus.staleErrno` when the file
    /// no longer has that status, so a reader going through a file in pieces
    /// never stitches two versions together. `length` is capped like a whole
    /// read, at `maximumFileBytes`; the file itself may be any size.
    public func read(_ path: String, offset: UInt64, length: Int,
                     expecting: FileStatus? = nil) -> Result<[UInt8], Errno> {
        guard length >= 0, length <= Self.maximumFileBytes, offset <= UInt64(Int64.max) else {
            return .failure(Errno(EINVAL))
        }
        guard let real = resolve(path) else { return .failure(Errno(path: path, scope: self)) }
        let fd = open(real, O_RDONLY | O_CLOEXEC)
        guard fd >= 0 else { return .failure(Errno(errno)) }
        defer { close(fd) }
        var info = stat()
        guard fstat(fd, &info) == 0 else { return .failure(Errno(errno)) }
        guard (info.st_mode & S_IFMT) == S_IFREG else { return .failure(Errno(EISDIR)) }
        // Checked on the descriptor being read, not the path: a rename over
        // the file after this point leaves this descriptor on the old one,
        // which is the version the status describes.
        if let expecting, Self.status(info) != expecting { return .failure(Errno(FileStatus.staleErrno)) }
        let size = UInt64(info.st_size)
        guard offset < size, length > 0 else { return .success([]) }
        var bytes = [UInt8](repeating: 0, count: Int(min(UInt64(length), size - offset)))
        var done = 0
        while done < bytes.count {
            let count = bytes.withUnsafeMutableBytes {
                pread(fd, $0.baseAddress! + done, $0.count - done, off_t(offset) + off_t(done))
            }
            if count < 0 {
                if errno == EINTR { continue }
                return .failure(Errno(errno))
            }
            if count == 0 { break }   // shrunk since fstat
            done += count
        }
        return .success(done == bytes.count ? bytes : Array(bytes[0..<done]))
    }

    /// The folder's entries with their status, sorted by name, names without
    /// a trailing "/". An entry the model may not look at — a link that
    /// leaves the workspace, or a broken one — is listed as `other` with
    /// nothing else, as a whole listing already shows that it exists.
    public func listWithStatus(_ path: String) -> Result<[FileListEntry], Errno> {
        guard let real = resolve(path.isEmpty ? "." : path) else { return .failure(Errno(path: path, scope: self)) }
        guard let directory = opendir(real) else { return .failure(Errno(errno)) }
        defer { closedir(directory) }
        var entries: [FileListEntry] = []
        let hidden = FileStatus(kind: .other, size: 0, modified: 0, identity: 0)
        while let entry = readdir(directory) {
            let name = withUnsafePointer(to: entry.pointee.d_name) {
                $0.withMemoryRebound(to: CChar.self, capacity: 256) { String(cString: $0) }
            }
            if name == "." || name == ".." { continue }
            var status = hidden
            if let target = resolve(real + "/" + name) {
                var info = stat()
                if stat(target, &info) == 0 { status = Self.status(info) }
            }
            entries.append(FileListEntry(name: name, status: status))
            if entries.count >= Self.maximumListing { break }
        }
        return .success(entries.sorted { $0.name < $1.name })
    }

    static func status(_ info: stat) -> FileStatus {
        let kind: FileStatus.Kind = switch info.st_mode & S_IFMT {
        case S_IFREG: .file
        case S_IFDIR: .directory
        default: .other
        }
        let modified = UInt64(max(0, info.modification.tv_sec)) &* 1_000_000_000 &+ UInt64(max(0, info.modification.tv_nsec))
        return FileStatus(kind: kind, size: UInt64(max(0, info.st_size)), modified: modified,
                          identity: UInt64(info.st_ino))
    }

    /// Replaces the file whole: written beside it and renamed over it, so a
    /// reader never sees half of it. An existing file keeps its permissions.
    public func write(_ path: String, _ bytes: [UInt8]) -> Result<Void, Errno> {
        guard bytes.count <= Self.maximumFileBytes else { return .failure(Errno(EFBIG)) }
        guard let real = resolve(path, forWriting: true) else { return .failure(Errno(path: path, scope: self)) }
        var mode: mode_t = 0o644
        var info = stat()
        if stat(real, &info) == 0 {
            guard (info.st_mode & S_IFMT) == S_IFREG else { return .failure(Errno(EISDIR)) }
            mode = info.st_mode & 0o7777
        }
        let url = URL(fileURLWithPath: real)
        let temporary = url.deletingLastPathComponent().path + "/." + url.lastPathComponent
            + ".lava-\(UInt32.random(in: 0...UInt32.max))"
        let fd = open(temporary, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode)
        guard fd >= 0 else { return .failure(Errno(errno)) }
        var written = 0
        while written < bytes.count {
            let count = bytes.withUnsafeBytes { Foundation.write(fd, $0.baseAddress! + written, $0.count - written) }
            if count < 0 {
                if errno == EINTR { continue }
                let failure = Errno(errno)
                close(fd)
                unlink(temporary)
                return .failure(failure)
            }
            written += count
        }
        _ = fchmod(fd, mode)
        guard close(fd) == 0, rename(temporary, real) == 0 else {
            let failure = Errno(errno)
            unlink(temporary)
            return .failure(failure)
        }
        return .success(())
    }

    /// The folder's entries, sorted, a folder's name ending in "/". Hidden
    /// entries are included; `.` and `..` are not.
    public func list(_ path: String) -> Result<[String], Errno> {
        guard let real = resolve(path.isEmpty ? "." : path) else { return .failure(Errno(path: path, scope: self)) }
        guard let directory = opendir(real) else { return .failure(Errno(errno)) }
        defer { closedir(directory) }
        var names: [String] = []
        while let entry = readdir(directory) {
            let name = withUnsafePointer(to: entry.pointee.d_name) {
                $0.withMemoryRebound(to: CChar.self, capacity: 256) { String(cString: $0) }
            }
            if name == "." || name == ".." { continue }
            var isFolder = entry.pointee.d_type == UInt8(DT_DIR)
            if entry.pointee.d_type == UInt8(DT_UNKNOWN) || entry.pointee.d_type == UInt8(DT_LNK) {
                var info = stat()
                isFolder = stat(real + "/" + name, &info) == 0 && (info.st_mode & S_IFMT) == S_IFDIR
            }
            names.append(isFolder ? name + "/" : name)
            if names.count >= Self.maximumListing { break }
        }
        return .success(names.sorted())
    }

    public struct Errno: Error, Equatable, Sendable {
        public let code: Int32
        public init(_ code: Int32) { self.code = code }

        /// `EPERM` for a path that exists but is outside; `ENOENT` for one
        /// that is not there.
        init(path: String, scope: WorkspaceScope) {
            let absolute = path.hasPrefix("/") ? path : scope.root + "/" + path
            code = WorkspaceScope.realpath(absolute) == nil ? ENOENT : EPERM
        }
    }

    static func realpath(_ path: String) -> String? {
        guard let resolved = Foundation.realpath(path, nil) else { return nil }
        defer { free(resolved) }
        return String(cString: resolved)
    }
}

/// Something a model asks the editor to do (`open_file`, `show_notice`).
/// It goes to whichever editor shows the model's view: in-process for a
/// local workspace, over the connection for a remote one.
public enum ModelEditorAction: Sendable, Equatable {
    /// An absolute path on the model's machine, inside its workspace;
    /// `line` and `column` one-based, 0 for wherever the tab was.
    case openFile(path: String, line: Int, column: Int)
    /// A line for the editor's notice bar.
    case notice(String)
    /// Settings for a language server in this workspace: `overlay` is JSON —
    /// `arguments`, `initializationOptions`, `settings` — merged over the
    /// server's configuration, or empty to take this extension's away.
    case configureServer(server: String, overlay: [UInt8])
    /// Writes the extension's setting `key` to the folder's settings file
    /// (`user` false) or the user's, as `value` (JSON), or removes it when
    /// `value` is empty. The editor checks it against the manifest.
    case setSetting(key: String, value: [UInt8], user: Bool)
    /// A question for the user: a `PromptRequest` (LavaExtensionProtocol),
    /// which the editor answers with an `EditorInvocation.promptAnswer`.
    case prompt([UInt8])
}
