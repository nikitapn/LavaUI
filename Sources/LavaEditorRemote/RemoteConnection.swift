import Foundation
import LavaEditorHostAPI
import NPRPC

/// What a window hears about its connection to the host.
public enum RemoteConnectionState: Sendable {
    /// The connection went; reconnecting has begun.
    case lost
    /// A new session has the folder again.
    case restored
    /// Reconnecting failed; the next call that needs the host tries again.
    case failed(String)
}

/// A window's hold on its folder on a host, across dropped connections.
///
/// Every object the host hands out belongs to the session that asked for it
/// and goes with it, so after a dropped connection — a laptop that slept,
/// Wi-Fi that changed, a host replaced by a newer build — nothing the window
/// held answers any more ("Object not found", or "secured object" from a
/// session that is not its own). Each call goes through here: one that fails
/// that way reconnects and runs once more on the new session's objects.
///
/// Reconnecting tries the host it had first, through its persistent
/// `EditorHost`; when that does not answer — the host is gone, or another
/// one runs there now on another port — `reach` gets a new reference: the ssh
/// bootstrap again. One reconnect at a time; calls that failed meanwhile wait
/// for it and retry on its session.
final class RemoteConnection: @unchecked Sendable {
    /// One session's objects.
    struct Session: Sendable {
        let generation: Int
        let hello: HostHello
        let root: String
        let workspace: Workspace
        let files: RemoteFiles
        let search: RemoteSearch
        let git: RemoteGit
        let processes: RemoteProcesses
        let extensions: RemoteExtensions
    }

    let root: String
    let machine: String
    private let reach: (@Sendable () throws -> String)?
    private let lock = NSLock()
    private let reconnecting = NSLock()
    private var session: Session
    private var editorHost: EditorHost
    private var listeners: [Int: @Sendable (Session) -> Void] = [:]
    private var nextListener = 0
    private var stateHandler: (@Sendable (RemoteConnectionState) -> Void)?

    private init(root: String, machine: String, editorHost: EditorHost, session: Session,
                 reach: (@Sendable () throws -> String)?) {
        self.root = root
        self.machine = machine
        self.editorHost = editorHost
        self.session = session
        self.reach = reach
    }

    /// Says hello and opens `root`. Throws the IDL's `WorkspaceTaken`,
    /// `ProtocolMismatch` or `HostError` as they are.
    static func open(_ editorHost: EditorHost, root: String, machine: String, takeOver: Bool,
                     reach: (@Sendable () throws -> String)?) async throws -> RemoteConnection {
        let session = try await establish(editorHost, root: root, machine: machine, takeOver: takeOver,
                                          generation: 0)
        return RemoteConnection(root: root, machine: machine, editorHost: editorHost, session: session,
                                reach: reach)
    }

    static func establish(_ editorHost: EditorHost, root: String, machine: String, takeOver: Bool,
                          generation: Int) async throws -> Session {
        let hello = try await editorHost.hello(
            client: ClientHello(protocolVersion: HostProtocolVersion.current, machine: machine))
        // `~` is the host's home, which only the host knows.
        var root = root
        if root == "~" || root.hasPrefix("~/") { root = hello.home + root.dropFirst() }
        let workspace = try narrowed(try await editorHost.openWorkspace(root: root, takeOver: takeOver),
                                     to: Workspace.self)
        let resolved = try await workspace.root()
        let files = try narrowed(try await workspace.files(), to: RemoteFiles.self)
        let search = try narrowed(try await workspace.search(), to: RemoteSearch.self)
        let git = try narrowed(try await workspace.git(), to: RemoteGit.self)
        let processes = try narrowed(try await workspace.processes(), to: RemoteProcesses.self)
        let extensions = try narrowed(try await workspace.extensions(), to: RemoteExtensions.self)
        // A proxy waits a second by default. A listing is quick, but a big
        // save, a commit with hooks or a search over a large tree is not.
        files.timeout = 30_000
        search.timeout = 120_000
        git.timeout = 60_000
        // Starting a server or a shell is a fork; a login shell's
        // environment, read the first time, takes a moment more.
        processes.timeout = 15_000
        // Uploading and instantiating a model.wasm module can take a few seconds.
        extensions.timeout = 60_000
        return Session(generation: generation, hello: hello, root: resolved, workspace: workspace,
                       files: files, search: search, git: git, processes: processes, extensions: extensions)
    }

    static func editorHost(_ reference: String) throws -> EditorHost {
        guard let object = NPRPCObject.fromString(reference) else {
            throw HostUnreachable(message: "Not a host's reference: \(reference.prefix(40))…")
        }
        let editorHost = try narrowed(object, to: EditorHost.self)
        // The first call opens the QUIC connection and its handshake.
        editorHost.timeout = 15_000
        return editorHost
    }

    var current: Session { lock.withLock { session } }

    /// What the host has not got of the programs the editor runs there.
    func missingTools() throws -> [String] {
        let editorHost = lock.withLock { self.editorHost }
        return try waitFor(30) { try await editorHost.missingTools() }
    }
    var hostName: String { lock.withLock { editorHost.endpoint.hostname } }

    /// Hears every reconnect, on the thread that made it.
    func onState(_ handler: @escaping @Sendable (RemoteConnectionState) -> Void) {
        lock.withLock { stateHandler = handler }
    }

    /// `body` runs with each new session's objects — a watch opening its
    /// stream again. Returns a token for `stopListening`.
    func whenReconnected(_ body: @escaping @Sendable (Session) -> Void) -> Int {
        lock.withLock {
            nextListener += 1
            listeners[nextListener] = body
            return nextListener
        }
    }

    func stopListening(_ token: Int) {
        lock.withLock { _ = listeners.removeValue(forKey: token) }
    }

    /// `body` on the current session, waited for; once more on a new
    /// session if the connection was lost under it.
    func call<T>(_ body: @escaping @Sendable (Session) async throws -> T) throws -> T {
        let first = current
        do {
            return try wait(on: first, body)
        } catch where Self.isLost(error) {
            try reconnect(after: first.generation)
            let second = current
            return try wait(on: second, body)
        }
    }

    /// Lost on its own session: the reconnect happened elsewhere while this
    /// call was waiting.
    private struct Superseded: Error {}

    /// `body` on `session`, waited for — or given up as lost as soon as a
    /// newer session exists. A call already sent to a host that went away
    /// waits out its timeout (a connect to a port nobody answers on is not
    /// refused, only unanswered), and the window would wait with it, though
    /// a watch noticed and reconnected long before. Giving it up is safe:
    /// the session it was sent on is gone, and its objects with it, so it
    /// can have done nothing on the host.
    private func wait<T>(on session: Session, _ body: @escaping @Sendable (Session) async throws -> T) throws -> T {
        let done = DispatchSemaphore(value: 0)
        nonisolated(unsafe) var outcome: Result<T, Error>?
        Task.detached {
            do { outcome = .success(try await body(session)) }
            catch { outcome = .failure(error) }
            done.signal()
        }
        let deadline = Date().addingTimeInterval(300)
        while done.wait(timeout: .now() + .milliseconds(100)) == .timedOut {
            if current.generation != session.generation { throw Superseded() }
            if Date() > deadline {
                throw HostUnreachable(message: "The host did not answer within 300 seconds.")
            }
        }
        return try outcome!.get()
    }

    /// Whether `error` says the session is gone, rather than that the call
    /// failed: the connection itself, or objects a dead session held. Not a
    /// timeout — a slow search is not run twice.
    static func isLost(_ error: any Error) -> Bool {
        if error is Superseded { return true }
        if let rpc = error as? RpcError {
            return rpc.kind == .connectionFailure || rpc.kind == .noEndpoint
        }
        return error is ExceptionObjectNotExist || error is ExceptionBadAccess
    }

    /// A new session, unless one newer than `generation` exists already —
    /// another call reconnected first.
    func reconnect(after generation: Int) throws {
        reconnecting.lock()
        defer { reconnecting.unlock() }
        guard current.generation == generation else { return }
        let handler = lock.withLock { stateHandler }
        handler?(.lost)

        let next = generation + 1
        let root = root, machine = machine
        var replacement: (EditorHost, Session)?
        var failure: (any Error)?
        // The host it had: a dropped connection, the host still running. Not
        // for long — a host that is gone answers nothing rather than
        // refusing, and `reach` finds a running one as surely.
        let same = lock.withLock { editorHost }
        let usual = same.timeout
        same.timeout = 5_000
        defer { same.timeout = usual }
        do {
            let session = try waitFor(60) {
                try await Self.establish(same, root: root, machine: machine, takeOver: false, generation: next)
            }
            replacement = (same, session)
        } catch let taken as WorkspaceTaken {
            handler?(.failed("The folder is open on \(taken.machine) now."))
            throw taken
        } catch {
            failure = error
        }
        // The host is gone, or another runs there now: ask for it again.
        if replacement == nil, let reach {
            do {
                let editorHost = try Self.editorHost(try reach())
                let session = try waitFor(60) {
                    try await Self.establish(editorHost, root: root, machine: machine, takeOver: false,
                                             generation: next)
                }
                replacement = (editorHost, session)
            } catch {
                failure = error
            }
        }
        guard let (editorHost, session) = replacement else {
            let message = failure.map { String(describing: $0) } ?? "no host"
            handler?(.failed(message))
            throw failure ?? HostUnreachable(message: message)
        }
        let listeners = lock.withLock { () -> [@Sendable (Session) -> Void] in
            self.editorHost = editorHost
            self.session = session
            return Array(self.listeners.values)
        }
        handler?(.restored)
        for listener in listeners { listener(session) }
    }

    /// Reconnects from a background thread — a watch whose stream ended
    /// under it is how an idle window notices first.
    func reconnectSoon(after generation: Int) {
        Thread.detachNewThread { [self] in
            // Retried until it works or a newer session exists; a laptop
            // waking up may take a while to have a network.
            var delay = 1.0
            while current.generation == generation {
                do {
                    try reconnect(after: generation)
                    return
                } catch is WorkspaceTaken {
                    return   // another editor has the folder; not ours to retry
                } catch {}
                Thread.sleep(forTimeInterval: delay)
                delay = min(delay * 2, 30)
            }
        }
    }
}
