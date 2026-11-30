import Foundation

/// Finding the git repository a path of the open folder is in.
///
/// The third piece of the seam remote workspaces need, beside
/// `WorkspaceFiles` and `WorkspaceSearch` (docs/lavaeditor-remote.md): for a
/// remote folder the repository is on the host, and libgit2 runs there, next
/// to the objects. What comes back over the wire is the value types this
/// module already has — statuses, logs, blame, a file's contents at a
/// revision — never the repository itself.
public protocol WorkspaceGit: Sendable {
    /// The working tree containing `url` (a file or a folder), or nil when it
    /// is in none, or only in a bare repository. Blocking: it opens the
    /// repository.
    func repository(containing url: URL) -> (any WorkspaceRepository)?
}

/// libgit2 on this machine.
public struct LocalWorkspaceGit: WorkspaceGit {
    public init() {}

    public func repository(containing url: URL) -> (any WorkspaceRepository)? {
        GitRepository.containing(url)
    }
}

/// One working tree and its repository: what the editor reads and does.
/// Every call blocks — run them on a worker, as the editor does.
/// `GitRepository` is the local one.
public protocol WorkspaceRepository: Sendable {
    /// The top of the working tree.
    var root: URL { get }
    /// `url`'s path relative to `root`, as git spells it, or nil outside it.
    func relativePath(of url: URL) -> String?

    // Reading.
    func status(ignored: Bool) throws -> [GitStatusEntry]
    func contents(of url: URL, at revision: GitRepository.Revision) throws -> GitRepository.Contents
    func headOID() throws -> String?
    func hasCommits() throws -> Bool
    /// The folders git writes to when HEAD moves — a commit, a checkout, a
    /// reset — for a watch to say so. Watched through the window's files,
    /// so a remote repository's are watched on its host.
    func headFolders() throws -> Set<String>
    func log(limit: Int) throws -> GitLog
    func changes(in oid: String) throws -> GitCommitChanges
    func blame(_ url: URL, at oid: String, commits: inout [String: GitBlameCommit]) throws -> GitBlame?
    func patch(_ paths: [String], staged: Bool) throws -> String

    // The index and the working tree.
    func stage(_ paths: [String]) throws
    func unstage(_ paths: [String]) throws
    func discard(_ paths: [String]) throws
    func stageContents(_ text: String, of path: String) throws
    func commit(message: String, all: Bool) throws -> String
    func stash(_ paths: [String], message: String?) throws
    func stashCount() throws -> Int
    func popStash() throws

    // Branches and worktrees.
    func branch() throws -> String?
    func branches() throws -> [GitBranch]
    func hasLocalBranch(_ name: String) throws -> Bool
    func checkout(branch name: String) throws
    func worktrees() throws -> [GitWorktree]
    func addWorktree(at directory: URL, branch: String, createBranch: Bool) throws
}

/// The defaults `GitRepository`'s own methods have.
extension WorkspaceRepository {
    public func status() throws -> [GitStatusEntry] { try status(ignored: false) }
    public func contents(of url: URL) throws -> GitRepository.Contents { try contents(of: url, at: .head) }
    public func commit(message: String) throws -> String { try commit(message: message, all: false) }
    public func stash(_ paths: [String]) throws { try stash(paths, message: nil) }
    public func addWorktree(at directory: URL, branch: String) throws {
        try addWorktree(at: directory, branch: branch, createBranch: true)
    }
}

extension GitRepository: WorkspaceRepository {}
