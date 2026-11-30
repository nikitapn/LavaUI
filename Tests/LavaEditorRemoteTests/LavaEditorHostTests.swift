import Foundation
import LavaEditorHostAPI
import NPRPC
import XCTest

/// The `lava-editor-host` binary, as the bootstrap runs it: QUIC, a
/// self-signed host certificate the client pins, and the client's own
/// certificate in `clients.pem`. Skipped when the binary is not built.
final class LavaEditorHostTests: XCTestCase {
    private var binary: URL {
        URL(fileURLWithPath: #filePath)
            .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
            .appendingPathComponent(".build/debug/lava-editor-host")
    }

    /// Starts the host and returns it with the line it printed.
    private func start(state: URL = HostTestFixture.shared.state,
                       runtime: URL? = nil) throws -> (Process, String) {
        let process = Process()
        process.executableURL = binary
        process.arguments = ["--state", state.path, "--hostname", "127.0.0.1"]
        if let runtime {
            var environment = ProcessInfo.processInfo.environment
            environment["XDG_RUNTIME_DIR"] = runtime.path
            process.environment = environment
        }
        let output = Pipe()
        process.standardOutput = output
        try process.run()
        var line = Data()
        let handle = output.fileHandleForReading
        while !line.contains(UInt8(ascii: "\n")) {
            let chunk = handle.availableData
            if chunk.isEmpty { break }
            line.append(chunk)
        }
        return (process, String(decoding: line, as: UTF8.self).trimmingCharacters(in: .whitespacesAndNewlines))
    }

    func testServesOverQuicToAKnownClient() async throws {
        guard FileManager.default.isExecutableFile(atPath: binary.path) else {
            throw XCTSkip("build lava-editor-host first")
        }
        _ = HostTestFixture.shared
        let (host, reference) = try start()
        defer {
            host.terminate()
            host.waitUntilExit()
        }
        XCTAssertTrue(reference.hasPrefix("NPRPC"), reference)

        // A second start finds the first and says where it is.
        let (second, again) = try start()
        second.waitUntilExit()
        XCTAssertEqual(second.terminationStatus, 0)
        XCTAssertEqual(again, reference)

        let object = try XCTUnwrap(NPRPCObject.fromString(reference))
        XCTAssertEqual(object.endpoint.type, .Quic)
        let editorHost = try XCTUnwrap(narrow(object, to: EditorHost.self))
        let hello = try await editorHost.hello(
            client: ClientHello(protocolVersion: HostProtocolVersion.current, machine: "laptop"))
        XCTAssertEqual(hello.protocolVersion, HostProtocolVersion.current)

        let root = HostTestFixture.shared.scratch.appendingPathComponent("over-quic")
        try FileManager.default.createDirectory(at: root, withIntermediateDirectories: true)
        try Data("hello from the host\n".utf8).write(to: root.appendingPathComponent("note.txt"))
        let workspaceObject = try await editorHost.openWorkspace(root: root.path, takeOver: false)
        let workspace = try XCTUnwrap(narrow(workspaceObject, to: Workspace.self))
        let filesObject = try await workspace.files()
        let files = try XCTUnwrap(narrow(filesObject, to: RemoteFiles.self))
        let names = try await files.list(directory: root.path).map(\.name)
        XCTAssertEqual(names, ["note.txt"])
        var data = Data()
        for try await chunk in try files.read(path: root.appendingPathComponent("note.txt").path) {
            data.append(contentsOf: chunk)
        }
        XCTAssertEqual(String(decoding: data, as: UTF8.self), "hello from the host\n")
    }

    func testRefusesAClientItDoesNotList() async throws {
        guard FileManager.default.isExecutableFile(atPath: binary.path) else {
            throw XCTSkip("build lava-editor-host first")
        }
        let fixture = HostTestFixture.shared
        // The same host certificate, and a clients.pem naming someone else.
        let state = fixture.scratch.appendingPathComponent("stranger-state")
        let runtime = fixture.scratch.appendingPathComponent("stranger-runtime")
        try? FileManager.default.removeItem(at: state)
        try FileManager.default.createDirectory(at: runtime, withIntermediateDirectories: true)
        chmod(runtime.path, 0o700)
        try FileManager.default.copyItem(at: fixture.state, to: state)
        try FileManager.default.removeItem(at: state.appendingPathComponent("clients.pem"))
        HostTestFixture.certificate(fixture.scratch.appendingPathComponent("stranger"), name: "stranger")
        try FileManager.default.copyItem(at: fixture.scratch.appendingPathComponent("stranger.pem"),
                                         to: state.appendingPathComponent("clients.pem"))

        let (host, reference) = try start(state: state, runtime: runtime)
        defer {
            host.terminate()
            host.waitUntilExit()
        }
        let object = try XCTUnwrap(NPRPCObject.fromString(reference))
        let editorHost = try XCTUnwrap(narrow(object, to: EditorHost.self))
        do {
            _ = try await editorHost.hello(
                client: ClientHello(protocolVersion: HostProtocolVersion.current, machine: "laptop"))
            XCTFail("a host answered a client it does not list")
        } catch let error as RpcError {
            XCTAssertEqual(error.kind, .connectionFailure, "\(error)")
        }
    }
}
