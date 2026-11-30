import Foundation
import LavaEditorHostAPI
import LavaGitCore
import NPRPC

/// `RemoteGit`: finds the working tree a path is in, and hands out one
/// repository object per tree for the session.
final class GitServantImpl: RemoteGitServant, @unchecked Sendable {
    private let lease: WorkspaceLease
    private let activator: SessionActivator
    private let local = LocalWorkspaceGit()
    private let lock = NSLock()
    /// By working-tree root: asked about every file the editor opens, and
    /// a proxy does not give its reference back, so each tree is activated
    /// once per session.
    private var repositories: [String: NPRPCObject] = [:]

    init(lease: WorkspaceLease, activator: SessionActivator) {
        self.lease = lease
        self.activator = activator
        super.init()
    }

    override func repository(path: String) -> NPRPCObject? {
        guard !lease.isRevoked,
              let repository = local.repository(containing: URL(fileURLWithPath: path)) else { return nil }
        let root = repository.root.path
        let session = sessionContext
        return lock.withLock {
            if let existing = repositories[root] { return existing }
            let servant = RepositoryServantImpl(repository: repository, lease: lease)
            guard let object = try? activator.activate(servant, for: session, path: root) else { return nil }
            repositories[root] = object
            return object
        }
    }
}

/// `RemoteRepository`: one working tree's `GitRepository`, on the host.
final class RepositoryServantImpl: RemoteRepositoryServant, @unchecked Sendable {
    private let repository: any WorkspaceRepository
    private let lease: WorkspaceLease
    private let lock = NSLock()
    /// The commits blame has read, kept across calls as the editor's own
    /// blame worker keeps them.
    private var blameCommits: [String: GitBlameCommit] = [:]

    init(repository: any WorkspaceRepository, lease: WorkspaceLease) {
        self.repository = repository
        self.lease = lease
        super.init()
    }

    private func url(_ path: String) -> URL { URL(fileURLWithPath: path) }

    /// `body`, with any failure as the IDL's `GitFailed`.
    private func git<T>(_ body: () throws -> T) throws -> T {
        if lease.isRevoked { throw GitFailed(message: "The folder is open in another editor now.") }
        do {
            return try body()
        } catch let error as GitFailed {
            throw error
        } catch {
            throw GitFailed(message: String(describing: error))
        }
    }

    override func root() -> String { repository.root.path }

    override func status(ignored: Bool) throws -> [StatusEntry] {
        try git { try repository.status(ignored: ignored).map(StatusEntry.init) }
    }

    override func contentsAt(path: String, revision: Revision) throws -> Contents {
        try git { Contents(try repository.contents(of: url(path), at: revision.local)) }
    }

    override func headOID() throws -> String? {
        try git { try repository.headOID() }
    }

    override func hasCommits() throws -> Bool {
        try git { try repository.hasCommits() }
    }

    override func headFolders() throws -> [String] {
        try git { try repository.headFolders().sorted() }
    }

    override func readLog(limit: UInt32) throws -> Log {
        try git { Log(try repository.log(limit: Int(limit))) }
    }

    override func changes(oid: String) throws -> CommitChanges {
        try git { CommitChanges(try repository.changes(in: oid)) }
    }

    override func readBlame(path: String, oid: String) throws -> Blame? {
        try git {
            // Serialised: the commit cache is shared, and the editor asks for
            // one blame at a time anyway.
            try lock.withLock {
                try repository.blame(url(path), at: oid, commits: &blameCommits).map(Blame.init)
            }
        }
    }

    override func patch(paths: [String], staged: Bool) throws -> String {
        try git { try repository.patch(paths, staged: staged) }
    }

    override func stage(paths: [String]) throws {
        try git { try repository.stage(paths) }
    }

    override func unstage(paths: [String]) throws {
        try git { try repository.unstage(paths) }
    }

    override func discard(paths: [String]) throws {
        try git { try repository.discard(paths) }
    }

    override func stageContents(text: String, path: String) throws {
        try git { try repository.stageContents(text, of: path) }
    }

    override func makeCommit(message: String, all: Bool) throws -> String {
        try git { try repository.commit(message: message, all: all) }
    }

    override func stash(paths: [String], message: String?) throws {
        try git { try repository.stash(paths, message: message) }
    }

    override func stashCount() throws -> UInt32 {
        try git { UInt32(clamping: try repository.stashCount()) }
    }

    override func popStash() throws {
        try git { try repository.popStash() }
    }

    override func currentBranch() throws -> String? {
        try git { try repository.branch() }
    }

    override func branches() throws -> [Branch] {
        try git { try repository.branches().map(Branch.init) }
    }

    override func hasLocalBranch(name: String) throws -> Bool {
        try git { try repository.hasLocalBranch(name) }
    }

    override func checkout(branch: String) throws {
        if lease.isRevoked { throw GitFailed(message: "The folder is open in another editor now.") }
        do {
            try repository.checkout(branch: branch)
        } catch let refusal as GitCheckoutError {
            throw CheckoutRefused(refusal)
        } catch {
            throw GitFailed(message: String(describing: error))
        }
    }

    override func worktrees() throws -> [Worktree] {
        try git { try repository.worktrees().map(Worktree.init) }
    }

    override func addWorktree(directory: String, branch: String, createBranch: Bool) throws {
        try git { try repository.addWorktree(at: url(directory), branch: branch, createBranch: createBranch) }
    }
}
