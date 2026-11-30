import Foundation
import LavaEditorHostAPI
import LavaExplorerCore
import LavaGitCore
import LavaProjectCore
import NPRPC

/// A folder on another machine, open in this editor: the editor's seam —
/// `WorkspaceFiles`, `WorkspaceSearch`, `WorkspaceGit` — over a host's
/// objects (docs/lavaeditor-remote.md). A window given these instead of the
/// `Local…` ones edits the remote folder and knows nothing else about it.
///
/// The seam is synchronous, as every caller of it is, so each call waits for
/// its answer here; the editor already makes the slow ones from workers.
public final class RemoteWorkspace: @unchecked Sendable {
    /// What the host said about itself.
    public let host: HostHello
    /// The folder, as the host resolved it.
    public let root: URL
    /// The address the host was reached at, to name it in the window.
    public let hostName: String
    public let files: RemoteWorkspaceFiles
    public let search: RemoteWorkspaceSearch
    public let git: RemoteWorkspaceGit
    private let workspace: Workspace

    /// Says hello and opens `root` on `editorHost`. `machine` is what another
    /// editor is told holds the folder; `takeOver` takes it from one that
    /// does. Throws the IDL's `WorkspaceTaken`, `ProtocolMismatch` or
    /// `HostError` as they are.
    public static func open(_ editorHost: EditorHost, root: String, machine: String,
                            takeOver: Bool = false) async throws -> RemoteWorkspace {
        let host = try await editorHost.hello(
            client: ClientHello(protocolVersion: HostProtocolVersion.current, machine: machine))
        let workspace = try narrowed(try await editorHost.openWorkspace(root: root, takeOver: takeOver),
                                     to: Workspace.self)
        let resolved = try await workspace.root()
        let files = try narrowed(try await workspace.files(), to: RemoteFiles.self)
        let search = try narrowed(try await workspace.search(), to: RemoteSearch.self)
        let git = try narrowed(try await workspace.git(), to: RemoteGit.self)
        return RemoteWorkspace(host: host, hostName: editorHost.endpoint.hostname,
                               root: URL(fileURLWithPath: resolved), workspace: workspace,
                               files: files, search: search, git: git)
    }

    /// `open`, from a reference the host printed, waiting for the answer —
    /// for a window that cannot be drawn until it knows its folder. The
    /// process's `Rpc` must be running, with this laptop's certificate and
    /// the host's pinned (`RemoteIdentity`).
    public static func connect(reference: String, root: String, machine: String,
                               takeOver: Bool = false) throws -> RemoteWorkspace {
        guard let object = NPRPCObject.fromString(reference) else {
            throw HostUnreachable(message: "Not a host's reference: \(reference.prefix(40))…")
        }
        let editorHost = try narrowed(object, to: EditorHost.self)
        // The first call opens the QUIC connection and its handshake.
        editorHost.timeout = 15_000
        return try waitFor(60) {
            try await open(editorHost, root: root, machine: machine, takeOver: takeOver)
        }
    }

    private init(host: HostHello, hostName: String, root: URL, workspace: Workspace, files: RemoteFiles,
                 search: RemoteSearch, git: RemoteGit) {
        self.host = host
        self.hostName = hostName
        self.root = root
        self.workspace = workspace
        // A proxy waits a second by default. A listing is quick, but a big
        // save, a commit with hooks or a search over a large tree is not.
        files.timeout = 30_000
        search.timeout = 120_000
        git.timeout = 60_000
        self.files = RemoteWorkspaceFiles(files)
        self.search = RemoteWorkspaceSearch(search)
        self.git = RemoteWorkspaceGit(git)
    }

    /// The machine another editor took the folder over from, once it does;
    /// `onTakenOver` runs on a thread of its own, at most once.
    public func watchEvents(onTakenOver: @escaping @Sendable (String) -> Void) {
        guard let events = try? workspace.events() else { return }
        Task.detached {
            do {
                for try await event in events where event.kind == .takenOver {
                    onTakenOver(event.machine)
                    return
                }
            } catch {}
        }
    }
}

// MARK: - Waiting

/// Runs `body` and waits for it: the seam is synchronous. Bounded, so a
/// host that went quiet is an error rather than a window that hangs.
func waitFor<T>(_ seconds: TimeInterval = 300, _ body: @escaping @Sendable () async throws -> T) throws -> T {
    let done = DispatchSemaphore(value: 0)
    nonisolated(unsafe) var outcome: Result<T, Error>?
    Task.detached {
        do { outcome = .success(try await body()) }
        catch { outcome = .failure(error) }
        done.signal()
    }
    guard done.wait(timeout: .now() + seconds) == .success else {
        throw HostUnreachable(message: "The host did not answer within \(Int(seconds)) seconds.")
    }
    return try outcome!.get()
}

func narrowed<T: NPRPCObject>(_ object: NPRPCObject?, to type: T.Type) throws -> T {
    guard let object, let narrowed = narrow(object, to: type) else {
        throw HostUnreachable(message: "The host answered with \(object.map { narrowFailure($0, to: type) } ?? "nothing").")
    }
    return narrowed
}

/// The host could not be asked, or answered with something this editor
/// does not understand.
public struct HostUnreachable: Error, CustomStringConvertible, LocalizedError {
    public let message: String
    public var description: String { message }
    public var errorDescription: String? { message }
}

/// A failure the host reported, worded by the host — a git error, or a
/// search that could not run.
public struct HostFailure: Error, CustomStringConvertible, LocalizedError {
    public let message: String
    public var description: String { message }
    public var errorDescription: String? { message }
}

// MARK: - Files

/// `WorkspaceFiles` on a host. A failure the host reports for a path is a
/// `FileAccessError`, as the local file code throws.
public final class RemoteWorkspaceFiles: WorkspaceFiles, @unchecked Sendable {
    /// Bytes per message of a write.
    static let chunk = 256 * 1024
    private let remote: RemoteFiles

    init(_ remote: RemoteFiles) {
        self.remote = remote
    }

    private func call<T>(_ body: @escaping @Sendable (RemoteFiles) async throws -> T) throws -> T {
        let remote = remote
        do {
            return try waitFor { try await body(remote) }
        } catch let error as HostError {
            throw FileAccessError(path: error.path, message: error.message)
        }
    }

    public func read(_ url: URL) throws -> Data {
        let path = url.path
        return try call { remote in
            var data = Data()
            for try await chunk in try remote.read(path: path) { data.append(contentsOf: chunk) }
            return data
        }
    }

    public func write(_ data: Data, to url: URL) throws {
        let path = url.path
        _ = try call { remote in
            let token = try await remote.beginWrite(path: path, expectedModified: nil)
            let writer = try remote.writeData(token: token)
            var offset = 0
            while offset < data.count {
                let end = min(offset + Self.chunk, data.count)
                try await writer.write(Bytes(data[offset..<end]))
                offset = end
            }
            writer.close()
            return try await remote.commitWrite(token: token)
        }
    }

    public func createFile(_ url: URL) throws {
        let path = url.path
        try call { try await $0.createFile(path: path) }
    }

    public func makeFolder(named name: String, in directory: URL) throws -> URL {
        let path = directory.path
        return URL(fileURLWithPath: try call { try await $0.makeFolder(name: name, directory: path) })
    }

    public func rename(_ url: URL, to name: String) throws -> URL {
        let path = url.path
        return URL(fileURLWithPath: try call { try await $0.rename(path: path, name: name) })
    }

    public func trash(_ url: URL) throws {
        let path = url.path
        try call { try await $0.trash(path: path) }
    }

    public func removeIfEmpty(_ url: URL) -> Bool {
        let path = url.path
        return (try? call { try await $0.removeIfEmpty(path: path) }) ?? false
    }

    public func list(_ directory: URL) throws -> [WorkspaceEntry] {
        let path = directory.path
        return try call { try await $0.list(directory: path) }.map {
            WorkspaceEntry(name: $0.name, isDirectory: $0.isDirectory)
        }
    }

    /// Nil when nothing is there — and, since the seam has no way to say
    /// otherwise, when the host could not be asked.
    public func info(_ url: URL, followingLinks: Bool) -> WorkspaceFileInfo? {
        let path = url.path
        return (try? call { try await $0.info(path: path, followingLinks: followingLinks) })??.local
    }

    public func watcher(
        quiet: TimeInterval, patience: TimeInterval,
        onChange: @escaping @Sendable (Set<String>) -> Void
    ) -> (any WorkspaceWatcher)? {
        let quietMs = UInt32(max(0, quiet * 1000))
        let patienceMs = UInt32(max(0, patience * 1000))
        guard let stream = try? remote.watch(quietMs: quietMs, patienceMs: patienceMs) else { return nil }
        return RemoteWatcher(stream: stream, onChange: onChange)
    }
}

/// inotify on the host: the folders go out, the changed ones come back.
final class RemoteWatcher: WorkspaceWatcher, @unchecked Sendable {
    private let stream: NPRPCBidiStream<WatchedFolders, ChangedFolders>
    private let lock = NSLock()
    private var watched: Set<String> = []
    private var stopped = false

    init(stream: NPRPCBidiStream<WatchedFolders, ChangedFolders>,
         onChange: @escaping @Sendable (Set<String>) -> Void) {
        self.stream = stream
        let reader = stream.reader
        Task.detached {
            do {
                for try await changed in reader { onChange(Set(changed.paths)) }
            } catch {}
        }
    }

    func watch(_ paths: Set<String>) {
        let send = lock.withLock { () -> Bool in
            guard !stopped, paths != watched else { return false }
            watched = paths
            return true
        }
        guard send else { return }
        try? stream.writer.write(WatchedFolders(paths: paths.sorted()))
    }

    func stop() {
        let first = lock.withLock { () -> Bool in
            defer { stopped = true }
            return !stopped
        }
        guard first else { return }
        stream.writer.close()
        stream.reader.cancel()
    }

    deinit { stop() }
}

// MARK: - Search

/// `WorkspaceSearch` on a host: ripgrep runs there, next to the files.
public final class RemoteWorkspaceSearch: WorkspaceSearch, @unchecked Sendable {
    private let remote: RemoteSearch

    init(_ remote: RemoteSearch) {
        self.remote = remote
    }

    public func files(root: URL) -> [String]? {
        let remote = remote
        let path = root.path
        return try? waitFor {
            var paths: [String] = []
            for try await batch in try remote.files(root: path) { paths += batch }
            return paths
        }
    }

    /// The host runs the search to its end, so `cancellation` is only
    /// looked at once the answer is here: a cancelled search still costs the
    /// host its walk, and its answer is thrown away.
    public func search(
        root: URL, options: ProjectSearchOptions, cancellation: ProjectSearchCancellation,
        limit: Int, paths: [String]?
    ) throws -> ProjectSearchResult {
        let remote = remote
        let path = root.path
        let wire = SearchOptions(options)
        let limit = UInt32(clamping: limit)
        let result: ProjectSearchResult
        do {
            result = try waitFor {
                var files: [ProjectSearchFile] = []
                var capped = false
                for try await batch in try remote.search(root: path, options: wire, limit: limit, paths: paths) {
                    files += batch.files.map(\.local)
                    capped = capped || batch.capped
                }
                return ProjectSearchResult(files: files, count: files.reduce(0) { $0 + $1.count },
                                           capped: capped)
            }
        } catch let failure as SearchFailed {
            throw ProjectSearchError.failed(failure.message)
        }
        if cancellation.isCancelled { throw CancellationError() }
        return result
    }
}

// MARK: - Git

/// `WorkspaceGit` on a host: libgit2 runs there, next to the objects.
public final class RemoteWorkspaceGit: WorkspaceGit, @unchecked Sendable {
    private let remote: RemoteGit

    init(_ remote: RemoteGit) {
        self.remote = remote
    }

    public func repository(containing url: URL) -> (any WorkspaceRepository)? {
        let remote = remote
        let path = url.path
        return try? waitFor { () -> RemoteWorkspaceRepository? in
            guard let object = try await remote.repository(path: path) else { return nil }
            let repository = try narrowed(object, to: RemoteRepository.self)
            repository.timeout = remote.timeout
            let root = try await repository.root()
            return RemoteWorkspaceRepository(repository, root: URL(fileURLWithPath: root))
        }
    }
}

/// One working tree on a host.
public final class RemoteWorkspaceRepository: WorkspaceRepository, @unchecked Sendable {
    public let root: URL
    private let remote: RemoteRepository

    init(_ remote: RemoteRepository, root: URL) {
        self.remote = remote
        self.root = root
    }

    /// Paths are the host's, already as it resolved them: nothing here can
    /// follow a link on that machine, so the prefix is compared as given.
    public func relativePath(of url: URL) -> String? {
        let file = url.standardizedFileURL.path
        let top = root.standardizedFileURL.path
        let prefix = top.hasSuffix("/") ? top : top + "/"
        guard file.hasPrefix(prefix) else { return nil }
        return String(file.dropFirst(prefix.count))
    }

    private func call<T>(_ body: @escaping @Sendable (RemoteRepository) async throws -> T) throws -> T {
        let remote = remote
        do {
            return try waitFor { try await body(remote) }
        } catch let failure as GitFailed {
            throw HostFailure(message: failure.message)
        } catch let refusal as CheckoutRefused {
            throw refusal.local
        }
    }

    public func status(ignored: Bool) throws -> [GitStatusEntry] {
        try call { try await $0.status(ignored: ignored) }.map(\.local)
    }

    public func contents(of url: URL, at revision: GitRepository.Revision) throws -> GitRepository.Contents {
        let path = url.path
        let wire = Revision(revision)
        return try call { try await $0.contentsAt(path: path, revision: wire) }.local
    }

    public func headOID() throws -> String? {
        try call { try await $0.headOID() }
    }

    public func hasCommits() throws -> Bool {
        try call { try await $0.hasCommits() }
    }

    public func headFolders() throws -> Set<String> {
        Set(try call { try await $0.headFolders() })
    }

    public func log(limit: Int) throws -> GitLog {
        let limit = UInt32(clamping: limit)
        return try call { try await $0.readLog(limit: limit) }.local
    }

    public func changes(in oid: String) throws -> GitCommitChanges {
        try call { try await $0.changes(oid: oid) }.local
    }

    /// The host keeps the commits it has read; `commits` learns them too,
    /// as a local blame would leave them.
    public func blame(_ url: URL, at oid: String, commits: inout [String: GitBlameCommit]) throws -> GitBlame? {
        let path = url.path
        guard let wire = try call({ try await $0.readBlame(path: path, oid: oid) }) else { return nil }
        guard let blame = wire.local else { throw HostFailure(message: "The host's blame did not add up.") }
        for hunk in blame.hunks { commits[hunk.commit.oid] = hunk.commit }
        return blame
    }

    public func patch(_ paths: [String], staged: Bool) throws -> String {
        try call { try await $0.patch(paths: paths, staged: staged) }
    }

    public func stage(_ paths: [String]) throws {
        try call { try await $0.stage(paths: paths) }
    }

    public func unstage(_ paths: [String]) throws {
        try call { try await $0.unstage(paths: paths) }
    }

    public func discard(_ paths: [String]) throws {
        try call { try await $0.discard(paths: paths) }
    }

    public func stageContents(_ text: String, of path: String) throws {
        try call { try await $0.stageContents(text: text, path: path) }
    }

    public func commit(message: String, all: Bool) throws -> String {
        try call { try await $0.makeCommit(message: message, all: all) }
    }

    public func stash(_ paths: [String], message: String?) throws {
        try call { try await $0.stash(paths: paths, message: message) }
    }

    public func stashCount() throws -> Int {
        Int(try call { try await $0.stashCount() })
    }

    public func popStash() throws {
        try call { try await $0.popStash() }
    }

    public func branch() throws -> String? {
        try call { try await $0.currentBranch() }
    }

    public func branches() throws -> [GitBranch] {
        try call { try await $0.branches() }.map(\.local)
    }

    public func hasLocalBranch(_ name: String) throws -> Bool {
        try call { try await $0.hasLocalBranch(name: name) }
    }

    public func checkout(branch name: String) throws {
        try call { try await $0.checkout(branch: name) }
    }

    public func worktrees() throws -> [GitWorktree] {
        try call { try await $0.worktrees() }.map(\.local)
    }

    public func addWorktree(at directory: URL, branch: String, createBranch: Bool) throws {
        let path = directory.path
        try call { try await $0.addWorktree(directory: path, branch: branch, createBranch: createBranch) }
    }
}
