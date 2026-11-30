#if canImport(LavaEditorRemote)
import Foundation
import LavaClient
import LavaEditorHostAPI
import LavaEditorRemote
import LavaUI

/// `LavaEditor --remote <reference> <folder> [--take-over]`: a window on a
/// folder of a running `lava-editor-host`, connected before the window opens.
/// `<reference>` is what the host printed, or a file holding it. Until the
/// ssh bootstrap exists (docs/lavaeditor-remote.md), the host's `host.pem`
/// goes into `RemoteIdentity`'s `hosts.pem` by hand, and this laptop's
/// `client.pem` — made on first use — into the host's `clients.pem`.
enum RemoteLaunch {
    struct Connected {
        let workspace: RemoteWorkspace
        let seam: WorkspaceSeam
    }

    /// Takes the remote flags out of `arguments`. Nil when there are none;
    /// exits with a message when they cannot be honoured.
    static func connect(_ arguments: inout [String]) -> Connected? {
        guard let flag = arguments.firstIndex(of: "--remote") else { return nil }
        guard arguments.count > flag + 1 else { fail("--remote takes the host's reference") }
        var reference = arguments[flag + 1]
        arguments.removeSubrange(flag...(flag + 1))
        let takeOver = arguments.contains("--take-over")
        arguments.removeAll { $0 == "--take-over" }
        if !reference.hasPrefix("NPRPC"),
           let contents = try? String(contentsOfFile: reference, encoding: .utf8) {
            reference = contents.trimmingCharacters(in: .whitespacesAndNewlines)
        }
        guard let root = arguments.first(where: { !$0.hasPrefix("-") }), root.hasPrefix("/") else {
            fail("--remote needs the folder to open, as an absolute path on the host")
        }

        let machine = ProcessInfo.processInfo.hostName
        let identity = RemoteIdentity()
        do {
            try identity.ensureCertificate(named: machine)
        } catch {
            fail("\(error)")
        }
        guard FileManager.default.fileExists(atPath: identity.hosts.path) else {
            fail("""
                no hosts are trusted yet: put the host's host.pem into \(identity.hosts.path), \
                and \(identity.certificate.path) into the host's clients.pem
                """)
        }
        do {
            // On the runtime as it is: whoever started it first (the
            // selection extensions do, at launch) chose its other settings.
            let rpc = try ClientRpcRuntime.start()
            try rpc.configureQuicClientTls(caFile: identity.hosts.path, certFile: identity.certificate.path,
                                           keyFile: identity.key.path)
            try rpc.configureQuicClientServerName(HostCertificate.serverName)
        } catch {
            fail("cannot start the RPC runtime: \(error)")
        }

        do {
            let workspace = try RemoteWorkspace.connect(reference: reference, root: root, machine: machine,
                                                        takeOver: takeOver)
            let host = workspace.hostName
            return Connected(workspace: workspace, seam: .remote(workspace, host: host))
        } catch let taken as WorkspaceTaken {
            fail("\(root) is open on \(taken.machine); run again with --take-over to open it here")
        } catch let mismatch as ProtocolMismatch {
            fail("the host speaks protocol \(mismatch.host), this editor \(HostProtocolVersion.current)")
        } catch let error as HostError {
            fail("\(error.path): \(error.message)")
        } catch {
            fail("cannot reach the host: \(error)")
        }
    }

    /// Tells the window when another editor takes its folder.
    static func watch(_ connected: Connected, session: EditorSession) {
        let ref = SessionRef(session: session)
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
