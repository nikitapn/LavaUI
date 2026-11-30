import Foundation
import LavaEditorHostAPI
import NPRPC

/// A workspace's hold on its folder. Another editor taking the folder over
/// revokes it: every object of the workspace refuses from then on, its
/// watches stop, and its `Events` stream says who has the folder now.
final class WorkspaceLease: @unchecked Sendable {
    let root: String
    private let lock = NSLock()
    private var takenBy: String?
    private var hooks: [@Sendable (String) -> Void] = []

    init(root: String) {
        self.root = root
    }

    var isRevoked: Bool { lock.withLock { takenBy != nil } }

    func revoke(takenBy machine: String) {
        let run = lock.withLock { () -> [@Sendable (String) -> Void] in
            guard takenBy == nil else { return [] }
            takenBy = machine
            defer { hooks = [] }
            return hooks
        }
        for hook in run { hook(machine) }
    }

    /// Runs `hook` with the machine that took the folder, once — now, if
    /// that has happened already.
    func whenRevoked(_ hook: @escaping @Sendable (String) -> Void) {
        let machine = lock.withLock { () -> String? in
            if takenBy == nil { hooks.append(hook) }
            return takenBy
        }
        if let machine { hook(machine) }
    }

    /// Throws `HostError` for `path` once the folder is another editor's.
    func check(_ path: String) throws {
        if let machine = lock.withLock({ takenBy }) {
            throw HostError(path: path, message: "The folder is open on \(machine) now.")
        }
    }
}

final class WorkspaceServantImpl: WorkspaceServant, @unchecked Sendable {
    let folder: String
    /// What the editor holding it called its machine.
    let machine: String
    /// Its client certificate's, when it came over authenticated QUIC.
    let fingerprint: String?
    let lease: WorkspaceLease
    /// Set once activated; returned to the same session asking again.
    var reference = NPRPCObject()
    private let activator: SessionActivator
    private let lock = NSLock()
    private var children: [String: NPRPCObject] = [:]

    init(root: String, machine: String, fingerprint: String?, activator: SessionActivator) {
        self.folder = root
        self.machine = machine
        self.fingerprint = fingerprint
        self.lease = WorkspaceLease(root: root)
        self.activator = activator
        super.init()
    }

    override func root() -> String { folder }

    /// The session's one `name` object, made by `make` the first time.
    private func child(_ name: String, _ make: () -> NPRPCServant) throws -> NPRPCObject {
        try lease.check(folder)
        let session = sessionContext
        return try lock.withLock {
            if let existing = children[name] { return existing }
            let object = try activator.activate(make(), for: session, path: folder)
            children[name] = object
            return object
        }
    }

    override func files() throws -> NPRPCObject {
        try child("files") { FilesServantImpl(lease: lease) }
    }

    override func search() throws -> NPRPCObject {
        try child("search") { SearchServantImpl(lease: lease) }
    }

    override func git() throws -> NPRPCObject {
        try child("git") { GitServantImpl(lease: lease, activator: activator) }
    }

    override func processes() throws -> NPRPCObject {
        try child("processes") { ProcessesUnavailable() }
    }

    override func terminals() throws -> NPRPCObject {
        try child("terminals") { TerminalsUnavailable() }
    }

    override func events() -> AsyncStream<WorkspaceEvent> {
        AsyncStream { continuation in
            lease.whenRevoked { machine in
                continuation.yield(WorkspaceEvent(kind: .takenOver, machine: machine))
                continuation.finish()
            }
        }
    }
}

// Phase 3 (docs/lavaeditor-remote.md): language servers and shells on the
// host. Until then the objects exist, so the contract is whole, and say so.

final class ProcessesUnavailable: RemoteProcessesServant, @unchecked Sendable {
    override func languageServer(command: [String], directory: String,
                                 stream: NPRPCBidiStream<ServerOutput, Bytes>) async throws {
        throw HostError(path: directory, message: "This host does not run language servers yet.")
    }
}

final class TerminalsUnavailable: RemoteTerminalsServant, @unchecked Sendable {
    override func shell(cols: UInt32, rows: UInt32, directory: String?,
                        stream: NPRPCBidiStream<TerminalOutput, TerminalInput>) async throws {
        throw HostError(path: directory ?? "", message: "This host does not run terminals yet.")
    }
}
