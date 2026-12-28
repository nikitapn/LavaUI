import Foundation
#if canImport(Glibc)
import Glibc
#else
import Darwin
#endif
import LavaEditorHostAPI
import NPRPC

/// The host's side of remote workspaces (docs/lavaeditor-remote.md): the one
/// persistent `EditorHost`, and the per-session objects it hands out, each
/// the editor's own `Local…` code behind a servant.
///
/// The caller owns the `Rpc` — its transports, and in production QUIC with
/// client certificates — and says which of them the objects are reachable
/// on. Everything `OpenWorkspace` hands out is activated for the calling
/// session only (`privateSession`) on a transient POA, so it is released
/// when that session disconnects and no other client can call it.
public final class EditorHostServer: @unchecked Sendable {
    /// The `EditorHost` object, for the bootstrap to print.
    public let reference: NPRPCObject
    private let servant: HostServant
    private let processes: HostProcessTable
    private let extensions: HostExtensionTable
    private let activity = HostActivity()

    /// Nothing for the host to do: no window holds a workspace — a session
    /// that went releases its own — and no language server, shell, or
    /// extension model is left, not even one waiting out its grace period.
    public var isIdle: Bool { activity.workspaces == 0 && processes.count == 0 && extensions.count == 0 }

    /// - Parameters:
    ///   - flags: the transports objects are reachable on.
    ///   - version: this build's version, which `Hello` reports.
    ///   - processes: the language servers and shells, which outlive sessions.
    ///   - extensions: the WASM extension models, which also outlive sessions.
    public init(rpc: Rpc, flags: ObjectActivationFlags, version: String,
                processes: HostProcessTable = HostProcessTable(),
                extensions: HostExtensionTable = HostExtensionTable()) throws {
        let persistent = try rpc.createPoa(maxObjects: 1)
        let sessions = try rpc.createPoa(maxObjects: 4096, lifetime: .transient)
        let activator = SessionActivator(poa: sessions, flags: flags)
        self.processes = processes
        self.extensions = extensions
        servant = HostServant(activator: activator, version: version, processes: processes,
                              extensions: extensions, activity: activity)
        let oid = try persistent.activateObject(servant, flags: flags)
        guard let reference = NPRPCObject.fromObjectId(oid) else {
            throw RuntimeError(message: "EditorHost: no reference for the activated object")
        }
        self.reference = reference
    }
}

/// How many workspaces are open: each counts from `OpenWorkspace` until its
/// servant goes, which is when its session does.
final class HostActivity: @unchecked Sendable {
    private let lock = NSLock()
    private var open = 0

    var workspaces: Int { lock.withLock { open } }
    func opened() { lock.withLock { open += 1 } }
    func closed() { lock.withLock { open -= 1 } }
}

/// Activates servants for the session being dispatched.
struct SessionActivator: @unchecked Sendable {
    let poa: Poa
    let flags: ObjectActivationFlags

    /// `servant` as an object of `session`'s. Call it from inside a servant
    /// method, with that servant's `sessionContext`.
    func activate(_ servant: NPRPCServant, for session: UnsafeMutableRawPointer?, path: String) throws -> NPRPCObject {
        guard let session else {
            throw HostError(path: path, message: "No session to activate an object for")
        }
        let oid = try poa.activateObject(servant, flags: flags.union(.privateSession), sessionContext: session)
        guard let object = NPRPCObject.fromObjectId(oid) else {
            throw HostError(path: path, message: "No reference for the activated object")
        }
        return object
    }
}

/// Who a session said it was, in `Hello`.
struct HostClient: Sendable {
    let machine: String
    /// The client certificate's SHA-256, when it came over authenticated QUIC.
    let fingerprint: String?
}

final class HostServant: EditorHostServant, @unchecked Sendable {
    private let activator: SessionActivator
    private let version: String
    private let processes: HostProcessTable
    private let extensions: HostExtensionTable
    private let activity: HostActivity
    private let lock = NSLock()
    /// Keyed by the session context's address. An address can be reused by
    /// a later session, which says `Hello` again before anything else.
    private var clients: [UInt: HostClient] = [:]
    /// The workspace holding each folder, by its resolved path.
    private var held: [String: Holder] = [:]

    private struct Holder {
        weak var workspace: WorkspaceServantImpl?
        let session: UInt
    }

    init(activator: SessionActivator, version: String, processes: HostProcessTable,
         extensions: HostExtensionTable, activity: HostActivity) {
        self.activator = activator
        self.version = version
        self.processes = processes
        self.extensions = extensions
        self.activity = activity
        super.init()
    }

    private var sessionKey: UInt? { sessionContext.map { UInt(bitPattern: $0) } }

    override func hello(client: ClientHello) throws -> HostHello {
        guard client.protocolVersion == HostProtocolVersion.current else {
            throw ProtocolMismatch(host: HostProtocolVersion.current)
        }
        if let key = sessionKey {
            let known = HostClient(machine: client.machine, fingerprint: quicClientFingerprint)
            lock.withLock { clients[key] = known }
        }
        let account = getpwuid(getuid())
        let user = account.flatMap { $0.pointee.pw_name.map { String(cString: $0) } } ?? ""
        let home = ProcessInfo.processInfo.environment["HOME"]
            ?? account.flatMap { $0.pointee.pw_dir.map { String(cString: $0) } } ?? "/"
        return HostHello(protocolVersion: HostProtocolVersion.current, version: version, user: user,
                         home: home, system: Self.system)
    }

    override func openWorkspace(root: String, takeOver: Bool) throws -> NPRPCObject {
        guard let key = sessionKey else {
            throw HostError(path: root, message: "No session")
        }
        guard let resolved = realpath(root, nil) else {
            throw HostError(path: root, message: String(cString: strerror(errno)))
        }
        let path = String(cString: resolved)
        free(resolved)
        var info = stat()
        guard stat(path, &info) == 0, info.st_mode & S_IFMT == S_IFDIR else {
            throw HostError(path: root, message: String(cString: strerror(ENOTDIR)))
        }

        let session = sessionContext
        let fingerprint = quicClientFingerprint
        return try lock.withLock { () throws -> NPRPCObject in
            let machine = clients[key]?.machine ?? "another editor"
            if let holder = held[path], let current = holder.workspace, !current.lease.isRevoked {
                if holder.session == key { return current.reference }
                // The same laptop's certificate is the same laptop: an editor
                // started again after one that exited, whose connection this
                // host has not yet noticed is gone. Not a second editor to
                // refuse.
                let sameLaptop = fingerprint != nil && current.fingerprint == fingerprint
                guard takeOver || sameLaptop else { throw WorkspaceTaken(machine: current.machine) }
                current.lease.revoke(takenBy: machine)
            }
            let workspace = WorkspaceServantImpl(root: path, machine: machine, fingerprint: fingerprint,
                                                 activator: activator, processes: processes,
                                                 extensions: extensions, activity: activity)
            // Another laptop's servers, shells and extension models are no use
            // to this one; the same laptop's are kept for it to attach again.
            processes.stopAll(root: path, except: workspace.owner)
            extensions.stopAll(root: path, except: workspace.owner)
            workspace.reference = try activator.activate(workspace, for: session, path: path)
            held[path] = Holder(workspace: workspace, session: key)
            return workspace.reference
        }
    }

    override func missingTools() -> [String] {
        HostTools.missing()
    }

    /// `uname -sm`.
    private static let system: String = {
        var name = utsname()
        guard uname(&name) == 0 else { return "" }
        func field<T>(_ value: T) -> String {
            withUnsafeBytes(of: value) { bytes in
                String(decoding: bytes.prefix { $0 != 0 }, as: UTF8.self)
            }
        }
        return "\(field(name.sysname)) \(field(name.machine))"
    }()
}
