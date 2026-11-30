#if canImport(LavaEditorRemote)
import Foundation
import LavaClient
import LavaEditorHostAPI
import LavaEditorRemote
import LavaUI

/// `LavaEditor --remote <where> <folder> [--take-over]`: a window on a
/// folder of another machine, connected before the window opens.
///
/// `<where>` is an ssh destination — `[user@]host` or an alias of the user's
/// ssh config — and `SSHBootstrap` gets a host running there and trusted
/// both ways. It can also be a running host's reference, or a file holding
/// one; the trust is then the user's to have set up
/// (docs/lavaeditor-remote.md → The editor's side).
enum RemoteLaunch {
    struct Connected {
        let workspace: RemoteWorkspace
        let seam: WorkspaceSeam
    }

    /// Takes the remote flags out of `arguments`. Nil when there are none;
    /// exits with a message when they cannot be honoured.
    static func connect(_ arguments: inout [String]) -> Connected? {
        guard let flag = arguments.firstIndex(of: "--remote") else { return nil }
        guard arguments.count > flag + 1 else { fail("--remote takes an ssh destination or a host's reference") }
        let target = arguments[flag + 1]
        arguments.removeSubrange(flag...(flag + 1))
        let takeOver = arguments.contains("--take-over")
        arguments.removeAll { $0 == "--take-over" }
        guard let root = arguments.first(where: { !$0.hasPrefix("-") }),
              root.hasPrefix("/") || root == "~" || root.hasPrefix("~/") else {
            fail("--remote needs the folder to open, as an absolute path on the host or one under ~")
        }


        let machine = ProcessInfo.processInfo.hostName
        let identity = RemoteIdentity()
        let bootstrap: SSHBootstrap?
        var reference: String
        if target.hasPrefix("NPRPC") {
            bootstrap = nil
            reference = target
        } else if target.hasPrefix("/") || target.hasPrefix("."),
                  let contents = try? String(contentsOfFile: target, encoding: .utf8) {
            bootstrap = nil
            reference = contents.trimmingCharacters(in: .whitespacesAndNewlines)
        } else {
            let ssh = SSHBootstrap(destination: target, identity: identity)
            bootstrap = ssh
            reference = start(ssh, replace: false)
        }
        guard FileManager.default.fileExists(atPath: identity.hosts.path) else {
            fail("no hosts are trusted yet: open one by its ssh destination first")
        }
        configureTls(identity)

        // When the host stops answering at that reference — it was replaced,
        // or the machine restarted — the bootstrap finds or starts it again.
        var reach: (@Sendable () throws -> String)?
        if let bootstrap {
            reach = { @Sendable () throws -> String in
                let started = try bootstrap.start()
                try trust(identity)
                return started.reference
            }
        }
        var replaced = false
        while true {
            do {
                let workspace = try RemoteWorkspace.connect(reference: reference, root: root, machine: machine,
                                                            takeOver: takeOver, reach: reach)
                let host = bootstrap?.destination ?? workspace.hostName
                // A `~` path is the host's, resolved there: what the window
                // opens is what it resolved to.
                if let index = arguments.firstIndex(of: root) { arguments[index] = workspace.root.path }
                if let bootstrap {
                    RemoteFolders.record(RemoteFolder(destination: bootstrap.destination,
                                                      path: workspace.root.path))
                }
                // What a window that started this one waits for
                // (`RemoteOpening`).
                FileHandle.standardError.write(Data("\(RemoteOpening.connectedLine)\(host)\n".utf8))
                return Connected(workspace: workspace, seam: .remote(workspace, host: host))
            } catch let mismatch as ProtocolMismatch {
                // A host from another build is running there: this build's
                // takes its place, once.
                guard let bootstrap, !replaced else {
                    fail("the host speaks protocol \(mismatch.host), this editor \(HostProtocolVersion.current)")
                }
                replaced = true
                reference = start(bootstrap, replace: true)
                configureTls(identity)
            } catch let taken as WorkspaceTaken {
                fail("\(root) is open on \(taken.machine); run again with --take-over to open it here")
            } catch let error as HostError {
                fail("\(error.path): \(error.message)")
            } catch {
                fail("cannot reach the host: \(error)")
            }
        }
    }

    private static func start(_ bootstrap: SSHBootstrap, replace: Bool) -> String {
        do {
            return try bootstrap.start(replace: replace) { step in
                FileHandle.standardError.write(Data("LavaEditor: \(step)\n".utf8))
            }.reference
        } catch {
            fail("\(error)")
        }
    }

    /// On the runtime as it is: whoever started it first (the selection
    /// extensions do, at launch) chose its other settings. Again after a
    /// bootstrap pinned a new host certificate.
    private static func configureTls(_ identity: RemoteIdentity) {
        do {
            try trust(identity)
        } catch {
            fail("cannot configure the RPC runtime: \(error)")
        }
    }

    private static func trust(_ identity: RemoteIdentity) throws {
        let rpc = try ClientRpcRuntime.start()
        try rpc.configureQuicClientTls(caFile: identity.hosts.path, certFile: identity.certificate.path,
                                       keyFile: identity.key.path)
        try rpc.configureQuicClientServerName(HostCertificate.serverName)
    }

    /// Tells the window when another editor takes its folder, and when the
    /// connection goes and comes back.
    static func watch(_ connected: Connected, session: EditorSession) {
        let ref = SessionRef(session: session)
        let host = connected.workspace.hostName
        let name = connected.seam.host ?? host
        connected.workspace.onConnection { state in
            MainQueue.async {
                switch state {
                case .lost:
                    ref.session.remoteStatus = .reconnecting
                    ref.session.notice = "Lost the connection to \(name) — reconnecting…"
                case .restored:
                    ref.session.remoteStatus = .connected
                    ref.session.notice = "Reconnected to \(name)."
                case .failed(let reason):
                    ref.session.remoteStatus = .failed(reason)
                    ref.session.notice = "Could not reconnect to \(name): \(reason)"
                }
            }
        }
        // Said once, up front, rather than as each feature fails.
        let workspace = connected.workspace
        Thread.detachNewThread {
            guard let missing = workspace.missingTools(), !missing.isEmpty else { return }
            let names = missing.joined(separator: ", ")
            MainQueue.async {
                ref.session.notice = "\(name) has no \(names). \(HostTools.summary)"
            }
        }
        connected.workspace.watchEvents { machine in
            MainQueue.async {
                ref.session.notice = "This folder was opened on \(machine). Edits here can no longer be saved."
            }
        }
    }

    private static func fail(_ message: String) -> Never {
        FileHandle.standardError.write(Data("LavaEditor: \(message)\n".utf8))
        exit(1)
    }
}
#endif
