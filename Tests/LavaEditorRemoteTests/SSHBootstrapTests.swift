import Foundation
import LavaEditorHostAPI
@testable import LavaEditorRemote
import NPRPC
import XCTest

/// The bootstrap against a stand-in `ssh` that runs the command here, with
/// a home of its own — everything else as on a real machine: the host
/// binary copied, the laptop's certificate trusted, the host started
/// detached, its certificate pinned, its reference pointed at `ssh -G`'s
/// address.
final class SSHBootstrapTests: XCTestCase {
    private var binary: URL {
        URL(fileURLWithPath: #filePath)
            .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
            .appendingPathComponent(".build/debug/lava-editor-host")
    }

    func testStartsTrustsAndConnects() throws {
        guard FileManager.default.isExecutableFile(atPath: binary.path) else {
            throw XCTSkip("build lava-editor-host first")
        }
        let fixture = HostTestFixture.shared
        let scratch = fixture.scratch.appendingPathComponent("bootstrap")
        try? FileManager.default.removeItem(at: scratch)
        let remoteHome = scratch.appendingPathComponent("home")
        let remoteRuntime = scratch.appendingPathComponent("runtime")
        for folder in [remoteHome, remoteRuntime] {
            try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
            chmod(folder.path, 0o700)
        }
        let ssh = scratch.appendingPathComponent("ssh")
        try Data("""
            #!/bin/sh
            # A stand-in for ssh: the command runs here, in a home of its own.
            G=0
            while [ $# -gt 0 ]; do
              case "$1" in
                -o) shift 2 ;;
                -T) shift ;;
                -G) G=1; shift ;;
                *) break ;;
              esac
            done
            shift  # the destination
            if [ $G = 1 ]; then echo "hostname 127.0.0.1"; echo "port 22"; exit 0; fi
            echo "$*" >> "\(scratch.path)/commands"
            cd "\(remoteHome.path)" || exit 1
            HOME="\(remoteHome.path)" XDG_RUNTIME_DIR="\(remoteRuntime.path)" XDG_CONFIG_HOME= \\
              exec /bin/sh -c "$*"

            """.utf8).write(to: ssh)
        chmod(ssh.path, 0o755)

        // This laptop: the fixture's client certificate, so the process's
        // QUIC identity is the one the bootstrap hands the host.
        let identity = RemoteIdentity(folder: scratch.appendingPathComponent("laptop"))
        try FileManager.default.createDirectory(at: identity.folder, withIntermediateDirectories: true)
        try FileManager.default.copyItem(at: fixture.scratch.appendingPathComponent("client.pem"),
                                         to: identity.certificate)
        try FileManager.default.copyItem(at: fixture.scratch.appendingPathComponent("client.key"),
                                         to: identity.key)
        let bootstrap = SSHBootstrap(destination: "devbox", identity: identity, hostBinary: binary,
                                     ssh: ssh.path)
        defer { try? bootstrap.stop() }

        var steps: [String] = []
        let started = try bootstrap.start { steps.append($0) }
        XCTAssertEqual(started.address, "127.0.0.1")
        XCTAssertTrue(steps.contains { $0.hasPrefix("Copying") }, "\(steps)")
        let hash = try SSHBootstrap.digest(of: binary)
        let copied = remoteHome.appendingPathComponent(".cache/lava-editor-host/\(hash)/lava-editor-host")
        XCTAssertTrue(FileManager.default.isExecutableFile(atPath: copied.path))
        let state = remoteHome.appendingPathComponent(".config/lava-editor-host")
        let clients = try String(contentsOf: state.appendingPathComponent("clients.pem"), encoding: .utf8)
        let mine = try String(contentsOf: identity.certificate, encoding: .utf8)
            .trimmingCharacters(in: .whitespacesAndNewlines)
        XCTAssertTrue(clients.contains(mine))
        let hostPem = try String(contentsOf: state.appendingPathComponent("host.pem"), encoding: .utf8)
        XCTAssertEqual(try String(contentsOf: identity.hosts, encoding: .utf8), hostPem)
        let object = try XCTUnwrap(NPRPCObject.fromString(started.reference))
        XCTAssertTrue(object.data.urls.hasPrefix("quic://127.0.0.1:"), object.data.urls)

        // Again: nothing copied, the same host found, the certificate listed once.
        steps = []
        let again = try bootstrap.start { steps.append($0) }
        XCTAssertFalse(steps.contains { $0.hasPrefix("Copying") }, "\(steps)")
        XCTAssertEqual(again.reference, started.reference)
        let clientsAgain = try String(contentsOf: state.appendingPathComponent("clients.pem"), encoding: .utf8)
        XCTAssertEqual(clientsAgain, clients)

        // And the editor's side reaches it through what was pinned.
        try fixture.rpc.configureQuicClientTls(caFile: identity.hosts.path, certFile: identity.certificate.path,
                                               keyFile: identity.key.path)
        defer {
            try? fixture.rpc.configureQuicClientTls(
                caFile: fixture.state.appendingPathComponent("host.pem").path,
                certFile: identity.certificate.path, keyFile: identity.key.path)
        }
        let root = scratch.appendingPathComponent("project")
        try FileManager.default.createDirectory(at: root, withIntermediateDirectories: true)
        try Data("bootstrapped\n".utf8).write(to: root.appendingPathComponent("hello.txt"))
        let workspace = try RemoteWorkspace.connect(reference: started.reference, root: root.path,
                                                    machine: "laptop")
        XCTAssertEqual(try workspace.files.list(root).map(\.name), ["hello.txt"])

        // A second laptop, added while the host runs: the host reads
        // clients.pem again before the bootstrap says where to connect. A
        // new address, so the connection is a new one with the new identity.
        let other = RemoteIdentity(folder: scratch.appendingPathComponent("other-laptop"))
        // The same name as the first: two laptops called alike must both get in.
        try other.ensureCertificate(named: ProcessInfo.processInfo.hostName)
        let second = try SSHBootstrap(destination: "devbox", identity: other, hostBinary: binary,
                                      ssh: ssh.path).start()
        XCTAssertEqual(second.reference, started.reference)
        try fixture.rpc.configureQuicClientTls(caFile: other.hosts.path, certFile: other.certificate.path,
                                               keyFile: other.key.path)
        let viaLocalhost = try SSHBootstrap.pointing(second.reference, at: "localhost")
        let otherWorkspace = try RemoteWorkspace.connect(reference: viaLocalhost, root: root.path,
                                                         machine: "other", takeOver: true)
        XCTAssertEqual(try otherWorkspace.files.list(root).map(\.name), ["hello.txt"])

        // A replace stops that host and starts another.
        let replaced = try bootstrap.start(replace: true)
        XCTAssertNotEqual(replaced.reference, started.reference)

        // Nothing went through the login shell but plain words and `sh -s`.
        let commands = try String(contentsOf: scratch.appendingPathComponent("commands"), encoding: .utf8)
        for command in commands.split(separator: "\n") {
            XCTAssertTrue(command == "sh -s" || command.hasPrefix("mkdir -p .cache/")
                          || command.hasPrefix("cat > .cache/"), String(command))
        }
    }
}
