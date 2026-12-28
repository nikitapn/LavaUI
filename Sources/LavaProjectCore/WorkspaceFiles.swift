import Foundation
import LavaSystem
#if canImport(Glibc)
import Glibc
#else
import Darwin
#endif
import LavaExplorerCore

/// Everything the editor does to the files of the folder it has open: read
/// a document, save it, list a folder, ask what a path is, make, rename and
/// trash.
///
/// The seam remote workspaces need (docs/lavaeditor-remote.md): a window
/// editing a folder on another machine gets an implementation that asks the
/// host there, and nothing above this changes. `LocalWorkspaceFiles` is
/// today's code, and the host's own implementation of the same calls.
///
/// Only a URL's `path` is read. Paths are absolute on the machine the files
/// are on, which for a remote folder is not this one. What stays on the
/// laptop whatever the folder is — settings, caches, session files,
/// extensions — does not come through here.
///
/// Synchronous on purpose, for now: every caller is today, and a round trip
/// on a network that is worth editing over costs what a cold read off a disk
/// does. Watching, which waits, is the one call that reports back later.
public protocol WorkspaceFiles: Sendable {
    /// The file's bytes.
    func read(_ url: URL) throws -> Data
    /// Replaces the file with `data`, all or nothing: a write that fails
    /// leaves the previous contents, never a truncated file.
    func write(_ data: Data, to url: URL) throws
    /// An empty file at `url`, refused if anything is there already.
    func createFile(_ url: URL) throws
    /// A folder named `name` in `directory`; refused if the name is taken or
    /// not a name. Returns where it was made.
    func makeFolder(named name: String, in directory: URL) throws -> URL
    /// Renames `url` within its folder, refused if `name` is taken. Returns
    /// the new location.
    func rename(_ url: URL, to name: String) throws -> URL
    /// Moves `url` to the Trash, from where it can be restored.
    func trash(_ url: URL) throws
    /// Deletes `url` only if it is an empty file or an empty folder. True if
    /// it did.
    func removeIfEmpty(_ url: URL) -> Bool
    /// A folder's entries, in no particular order. Links are followed for
    /// `isDirectory`; one that leads nowhere is listed as a file.
    func list(_ directory: URL) throws -> [WorkspaceEntry]
    /// What is at `url`, or nil when nothing is. `followingLinks: false`
    /// describes a link itself, so one that leads nowhere still exists.
    func info(_ url: URL, followingLinks: Bool) -> WorkspaceFileInfo?
    /// Something that reports which of a set of folders changed, or nil when
    /// nothing can watch here — the folders then refresh only when asked.
    ///
    /// State in, state out, never events: the caller says which folders it
    /// wants watched, and hears a set of folders that changed after a burst
    /// has gone `quiet`, at most `patience` after it began. That is what
    /// keeps a remote watch cheap — a build writing a thousand files is one
    /// message, not a thousand. `onChange` runs on a thread of the watcher's.
    func watcher(
        quiet: TimeInterval, patience: TimeInterval,
        onChange: @escaping @Sendable (Set<String>) -> Void
    ) -> (any WorkspaceWatcher)?
}

/// A watch made by `WorkspaceFiles.watcher`.
public protocol WorkspaceWatcher: AnyObject, Sendable {
    /// Watches exactly `paths` (folders, absolute) from now on: new ones are
    /// added, ones no longer wanted dropped. Cheap when nothing changed.
    func watch(_ paths: Set<String>)
    /// No more reports. The watcher cannot be started again.
    func stop()
}

/// inotify, on this machine.
extension FolderWatcher: WorkspaceWatcher {}

extension WorkspaceFiles {
    /// Whether anything is at `url`. Not following links, a link that leads
    /// nowhere exists — it holds its name; following them, it does not.
    public func exists(_ url: URL, followingLinks: Bool) -> Bool {
        info(url, followingLinks: followingLinks) != nil
    }

    /// Whether `url` is a folder, or a link to one.
    public func isDirectory(_ url: URL) -> Bool {
        info(url, followingLinks: true)?.kind == .directory
    }

    /// Whether `url` is a file, or a link to one.
    public func isFile(_ url: URL) -> Bool {
        info(url, followingLinks: true)?.kind == .file
    }
}

/// One entry of a listed folder.
public struct WorkspaceEntry: Equatable, Sendable {
    public let name: String
    /// A folder, or a link to one.
    public let isDirectory: Bool

    public init(name: String, isDirectory: Bool) {
        self.name = name
        self.isDirectory = isDirectory
    }
}

/// What `stat` says about a path, as much of it as the editor reads.
public struct WorkspaceFileInfo: Equatable, Sendable {
    public enum Kind: Equatable, Sendable {
        case file, directory, symlink, other
    }

    public let kind: Kind
    /// The whole `st_mode`, type bits included.
    public let mode: UInt32
    public let size: Int64
    public let modified: Date

    public init(kind: Kind, mode: UInt32, size: Int64, modified: Date) {
        self.kind = kind
        self.mode = mode
        self.size = size
        self.modified = modified
    }
}

/// The files on this machine.
public struct LocalWorkspaceFiles: WorkspaceFiles {
    public init() {}

    public func read(_ url: URL) throws -> Data {
        try Data(contentsOf: url)
    }

    public func write(_ data: Data, to url: URL) throws {
        try data.write(to: url, options: .atomic)
    }

    public func createFile(_ url: URL) throws {
        // Exclusive, so a file that appeared since anyone checked is not
        // emptied out.
        let fd = Foundation.open(url.path, O_WRONLY | O_CREAT | O_EXCL, 0o644)
        guard fd >= 0 else {
            throw FileAccessError(path: url.path, message: String(cString: strerror(errno)))
        }
        Foundation.close(fd)
    }

    public func makeFolder(named name: String, in directory: URL) throws -> URL {
        URL(fileURLWithPath: try NewFolder.make(named: name, in: directory.path))
    }

    public func rename(_ url: URL, to name: String) throws -> URL {
        URL(fileURLWithPath: try Rename.rename(url.path, to: name))
    }

    public func trash(_ url: URL) throws {
        try TrashCan().trash(url.path)
    }

    public func removeIfEmpty(_ url: URL) -> Bool {
        switch info(url, followingLinks: false) {
        case let info? where info.kind == .directory:
            return rmdir(url.path) == 0
        case let info? where info.kind == .file && info.size == 0:
            return unlink(url.path) == 0
        default:
            return false
        }
    }

    public func list(_ directory: URL) throws -> [WorkspaceEntry] {
        try FileManager.default.contentsOfDirectory(atPath: directory.path).map { name in
            var isDirectory: ObjCBool = false
            let full = directory.appendingPathComponent(name).path
            let exists = FileManager.default.fileExists(atPath: full, isDirectory: &isDirectory)
            return WorkspaceEntry(name: name, isDirectory: exists && isDirectory.boolValue)
        }
    }

    public func info(_ url: URL, followingLinks: Bool) -> WorkspaceFileInfo? {
        var raw = Foundation.stat()
        let path: String = url.path
        guard fstatat(AT_FDCWD, path, &raw, followingLinks ? 0 : AT_SYMLINK_NOFOLLOW) == 0 else { return nil }
        let kind: WorkspaceFileInfo.Kind
        switch raw.st_mode & S_IFMT {
        case S_IFREG: kind = .file
        case S_IFDIR: kind = .directory
        case S_IFLNK: kind = .symlink
        default: kind = .other
        }
        let modified = Date(timeIntervalSince1970:
            Double(raw.modification.tv_sec) + Double(raw.modification.tv_nsec) / 1_000_000_000)
        return WorkspaceFileInfo(kind: kind, mode: UInt32(raw.st_mode), size: Int64(raw.st_size),
                                 modified: modified)
    }

    public func watcher(
        quiet: TimeInterval, patience: TimeInterval,
        onChange: @escaping @Sendable (Set<String>) -> Void
    ) -> (any WorkspaceWatcher)? {
        FolderWatcher(quiet: quiet, patience: patience, onChange: onChange)
    }
}
