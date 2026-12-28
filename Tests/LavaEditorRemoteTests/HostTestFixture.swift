import Foundation
import LavaEditorHostAPI
import LavaEditorRemote
import NPRPC

extension URL {
    /// Every link resolved. `resolvingSymlinksInPath()` leaves macOS's
    /// `/private` out.
    var realPath: URL {
        guard let resolved = realpath(path, nil) else { return self }
        defer { free(resolved) }
        return URL(fileURLWithPath: String(cString: resolved))
    }
}

/// What every test here shares: a process has one `Rpc`. It serves TCP and
/// shared memory for the in-process host, and its QUIC client presents a
/// certificate made here — the laptop's — and trusts a host certificate
/// made here too, which `LavaEditorHostTests` hands the real binary.
final class HostTestFixture: @unchecked Sendable {
    static let shared = HostTestFixture()

    let scratch: URL
    let rpc: Rpc
    let tcpPort: UInt16
    /// `--state` for the binary: its certificate and key, and `clients.pem`
    /// listing this process's certificate.
    let state: URL
    /// Shared in-process host (NPRPC caps POAs per `Rpc`, and POAs live for
    /// the process, so suites share one `EditorHostServer`).
    let server: EditorHostServer
    let processTable: HostProcessTable
    let extensionTable: HostExtensionTable

    private init() {
        // Links resolved, as the host reports paths: macOS keeps temporary
        // files under /var, a link to /private/var.
        scratch = FileManager.default.temporaryDirectory.realPath
            .appendingPathComponent("lava-editor-host-tests-\(getpid())")
        try? FileManager.default.removeItem(at: scratch)
        state = scratch.appendingPathComponent("state")
        try! FileManager.default.createDirectory(at: state, withIntermediateDirectories: true)
        // Trash and the like land in the scratch folder, never in the user's.
        for name in ["XDG_DATA_HOME", "XDG_CONFIG_HOME", "XDG_CACHE_HOME", "XDG_RUNTIME_DIR"] {
            let folder = scratch.appendingPathComponent(name)
            try! FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
            chmod(folder.path, 0o700)
            setenv(name, folder.path, 1)
        }

        let client = scratch.appendingPathComponent("client")
        Self.certificate(state.appendingPathComponent("host"), name: HostCertificate.serverName)
        Self.certificate(client, name: "laptop")
        try! FileManager.default.copyItem(at: client.appendingPathExtension("pem"),
                                          to: state.appendingPathComponent("clients.pem"))

        tcpPort = UInt16(24000 + getpid() % 2000)
        do {
            rpc = try RpcBuilder()
                .setLogLevel(.error)
                .withHostname("localhost")
                .quicClientTls(caFile: state.appendingPathComponent("host.pem").path,
                               certFile: client.appendingPathExtension("pem").path,
                               keyFile: client.appendingPathExtension("key").path)
                .quicClientServerName(HostCertificate.serverName)
                .withTcp(tcpPort)
                .build()
            try rpc.startThreadPool(4)
            processTable = HostProcessTable(grace: 1.5)
            extensionTable = HostExtensionTable(grace: 2.0)
            server = try EditorHostServer(
                rpc: rpc,
                flags: [.shm, .tcp],
                version: "test",
                processes: processTable,
                extensions: extensionTable
            )
        } catch {
            fatalError("HostTestFixture: \(error)")
        }
        Thread.sleep(forTimeInterval: 0.05)
        atexit { try? FileManager.default.removeItem(at: HostTestFixture.shared.scratch) }
    }

    /// A self-signed certificate at `base.pem`, its key at `base.key`.
    static func certificate(_ base: URL, name: String) {
        let openssl = Process()
        openssl.executableURL = URL(fileURLWithPath: "/usr/bin/env")
        openssl.arguments = ["openssl", "req", "-x509", "-newkey", "ec",
                             "-pkeyopt", "ec_paramgen_curve:prime256v1", "-nodes", "-days", "1",
                             "-subj", "/CN=\(name)/serialNumber=\(UInt64.random(in: 0...UInt64.max))", "-addext", "subjectAltName=DNS:\(name)",
                             "-keyout", base.appendingPathExtension("key").path,
                             "-out", base.appendingPathExtension("pem").path]
        openssl.standardOutput = FileHandle.nullDevice
        openssl.standardError = FileHandle.nullDevice
        try! openssl.run()
        openssl.waitUntilExit()
        precondition(openssl.terminationStatus == 0, "openssl could not make a certificate")
    }
}

extension Process {
    /// `waitUntilExit` for an async test. Foundation's, on macOS, waits in the
    /// calling thread's run loop and now and then misses the end of a process
    /// another thread started, which is what a test resumed after an `await`
    /// has.
    func waitForExit() {
        while isRunning { usleep(5_000) }
    }
}
