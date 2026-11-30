import Foundation
import LavaEditorHostAPI
import LavaLSPCore

/// This laptop's side of the trust a host and an editor share
/// (docs/lavaeditor-remote.md → Connecting): its own certificate, which a
/// host lists in `clients.pem`, and the certificates of the hosts it has
/// pinned. Kept in `$XDG_CONFIG_HOME/lavaeditor/remote/`.
public struct RemoteIdentity: Sendable {
    public let folder: URL

    public init(folder: URL = RemoteIdentity.defaultFolder) {
        self.folder = folder
    }

    public static var defaultFolder: URL {
        let environment = ProcessInfo.processInfo.environment
        let config = environment["XDG_CONFIG_HOME"].flatMap { $0.isEmpty ? nil : $0 }
            ?? (environment["HOME"] ?? NSHomeDirectory()) + "/.config"
        return URL(fileURLWithPath: config).appendingPathComponent("lavaeditor/remote")
    }

    /// This laptop's certificate, which goes into a host's `clients.pem`.
    public var certificate: URL { folder.appendingPathComponent("client.pem") }
    public var key: URL { folder.appendingPathComponent("client.key") }
    /// Every host certificate this laptop trusts, each one exactly.
    public var hosts: URL { folder.appendingPathComponent("hosts.pem") }

    /// Makes this laptop's certificate the first time — self-signed, since a
    /// host trusts it by being given it, not by who signed it.
    public func ensureCertificate(named name: String) throws {
        let manager = FileManager.default
        try manager.createDirectory(at: folder, withIntermediateDirectories: true,
                                    attributes: [.posixPermissions: 0o700])
        guard !manager.fileExists(atPath: certificate.path) || !manager.fileExists(atPath: key.path) else { return }
        let openssl = Process()
        openssl.executableURL = URL(fileURLWithPath: "/usr/bin/env")
        openssl.arguments = ["openssl", "req", "-x509", "-newkey", "ec",
                             "-pkeyopt", "ec_paramgen_curve:prime256v1", "-nodes", "-days", "3650",
                             "-subj", "/CN=\(name)", "-keyout", key.path, "-out", certificate.path]
        openssl.standardOutput = FileHandle.nullDevice
        openssl.standardError = FileHandle.nullDevice
        try openssl.run()
        openssl.waitUntilExit()
        guard openssl.terminationStatus == 0 else {
            throw HostUnreachable(message: "openssl could not make this laptop's certificate")
        }
        chmod(key.path, 0o600)
    }
}

/// Language servers for a remote folder run on its host (phase 3). Until
/// then a remote window starts none — never one on this machine, which
/// would read a folder that is not here.
public struct RemoteWorkspaceProcesses: WorkspaceProcesses {
    public let host: String

    public init(host: String) {
        self.host = host
    }

    public func languageServer(
        command: [String], directory: URL,
        output: @escaping @Sendable (Data) -> Void,
        diagnostics: @escaping @Sendable (Data) -> Void,
        failed: @escaping @Sendable (String) -> Void,
        exited: @escaping @Sendable (ServerExit) -> Void
    ) throws -> any WorkspaceProcess {
        throw HostFailure(message: "Language servers do not run on \(host) yet.")
    }
}
