import Foundation
import LavaEditorHostAPI
@testable import LavaEditorRemote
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
                       runtime: URL? = nil, _ extra: String...) throws -> (Process, String) {
        let process = Process()
        process.executableURL = binary
        process.arguments = ["--state", state.path, "--hostname", "127.0.0.1"] + extra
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

    /// Nobody connected, nothing running: the host goes by itself, and takes
    /// its reference with it. One a window holds stays.
    func testAnIdleHostExits() async throws {
        guard FileManager.default.isExecutableFile(atPath: binary.path) else {
            throw XCTSkip("build lava-editor-host first")
        }
        let fixture = HostTestFixture.shared
        func runtime(_ name: String) throws -> URL {
            let folder = fixture.scratch.appendingPathComponent(name)
            try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
            chmod(folder.path, 0o700)
            return folder
        }

        let alone = try runtime("idle-alone")
        let (idle, _) = try start(runtime: alone, "--idle-exit", "1")
        let deadline = Date().addingTimeInterval(10)
        while idle.isRunning && Date() < deadline { try await Task.sleep(nanoseconds: 100_000_000) }
        XCTAssertFalse(idle.isRunning, "an idle host stays")
        if idle.isRunning { idle.terminate() }
        idle.waitUntilExit()
        XCTAssertEqual(idle.terminationStatus, 0)
        XCTAssertFalse(FileManager.default.fileExists(
            atPath: alone.appendingPathComponent("lava-editor-host/host.ior").path))

        let (busy, reference) = try start(runtime: try runtime("idle-busy"), "--idle-exit", "1")
        defer {
            busy.terminate()
            busy.waitUntilExit()
        }
        let root = fixture.scratch.appendingPathComponent("idle-busy-project")
        try FileManager.default.createDirectory(at: root, withIntermediateDirectories: true)
        let workspace = try await Task.detached {
            try RemoteWorkspace.connect(reference: reference, root: root.path, machine: "laptop")
        }.value
        try await Task.sleep(nanoseconds: 3_000_000_000)
        XCTAssertTrue(busy.isRunning, "a host with a window open exited")
        withExtendedLifetime(workspace) {}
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

        // The same laptop on a new connection — an editor started again
        // while the host still counts the old one's — gets the folder
        // without asking to take it over. (`localhost`: a new address is a
        // new connection, and a new session.)
        let again2 = try await Task.detached {
            try RemoteWorkspace.connect(reference: try SSHBootstrap.pointing(reference, at: "localhost"),
                                        root: root.path, machine: "laptop")
        }.value
        let listedAgain = try await Task.detached { try again2.files.list(root).map(\.name) }.value
        XCTAssertEqual(listedAgain, ["note.txt"])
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

    func testAnotherBuildTakesThePlaceOfTheRunningHost() throws {
        guard FileManager.default.isExecutableFile(atPath: binary.path) else {
            throw XCTSkip("build lava-editor-host first")
        }
        let fixture = HostTestFixture.shared
        let folder = fixture.scratch.appendingPathComponent("builds")
        let runtime = folder.appendingPathComponent("runtime")
        try FileManager.default.createDirectory(at: runtime, withIntermediateDirectories: true)
        chmod(runtime.path, 0o700)
        // Two builds, as two hash folders hold them.
        let old = folder.appendingPathComponent("old-host"), new = folder.appendingPathComponent("new-host")
        try? FileManager.default.removeItem(at: old)
        try? FileManager.default.removeItem(at: new)
        try FileManager.default.copyItem(at: binary, to: old)
        try FileManager.default.copyItem(at: binary, to: new)

        func detach(_ build: URL) throws -> String {
            let process = Process()
            process.executableURL = build
            process.arguments = ["--state", fixture.state.path, "--hostname", "127.0.0.1", "--detach"]
            var environment = ProcessInfo.processInfo.environment
            environment["XDG_RUNTIME_DIR"] = runtime.path
            process.environment = environment
            let output = Pipe()
            process.standardOutput = output
            try process.run()
            let line = output.fileHandleForReading.readDataToEndOfFile()
            process.waitUntilExit()
            return String(decoding: line, as: UTF8.self).trimmingCharacters(in: .whitespacesAndNewlines)
        }
        func runningBinary() throws -> String {
            let pid = try String(contentsOf: runtime.appendingPathComponent("lava-editor-host/host.lock"),
                                 encoding: .utf8).trimmingCharacters(in: .whitespacesAndNewlines)
            return try FileManager.default.destinationOfSymbolicLink(atPath: "/proc/\(pid)/exe")
        }
        defer {
            let stop = Process()
            stop.executableURL = new
            stop.arguments = ["--state", fixture.state.path, "--stop"]
            var environment = ProcessInfo.processInfo.environment
            environment["XDG_RUNTIME_DIR"] = runtime.path
            stop.environment = environment
            try? stop.run()
            stop.waitUntilExit()
        }

        let first = try detach(old)
        XCTAssertEqual(try runningBinary(), old.path)
        XCTAssertEqual(try detach(old), first, "the same build finds the running host")
        let second = try detach(new)
        XCTAssertNotEqual(second, first)
        XCTAssertEqual(try runningBinary(), new.path)
    }
}
