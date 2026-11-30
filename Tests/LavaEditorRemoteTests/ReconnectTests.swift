import Foundation
import LavaEditorHostAPI
@testable import LavaEditorRemote
import LavaGitCore
import LavaProjectCore
import NPRPC
import XCTest

/// A window's folder outliving its connection: the host goes away under it
/// — as when it is replaced, or the machine restarts — and the next calls
/// find a new one through `reach`, on new objects, without the window doing
/// anything. The real binary over QUIC, as for an editor.
final class ReconnectTests: XCTestCase {
    private var binary: URL {
        URL(fileURLWithPath: #filePath)
            .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
            .appendingPathComponent(".build/debug/lava-editor-host")
    }

    func testAHostThatWentAwayIsFoundAgain() throws {
        guard FileManager.default.isExecutableFile(atPath: binary.path) else {
            throw XCTSkip("build lava-editor-host first")
        }
        let fixture = HostTestFixture.shared
        let folder = fixture.scratch.appendingPathComponent("reconnect")
        try? FileManager.default.removeItem(at: folder)
        let runtime = folder.appendingPathComponent("runtime")
        let root = folder.appendingPathComponent("project").resolvingSymlinksInPath()
        try FileManager.default.createDirectory(at: runtime, withIntermediateDirectories: true)
        try FileManager.default.createDirectory(at: root, withIntermediateDirectories: true)
        chmod(runtime.path, 0o700)
        try Data("one\n".utf8).write(to: root.appendingPathComponent("a.txt"))
        try git(root, "init", "-q", "-b", "main")
        try git(root, "add", "a.txt")
        try git(root, "commit", "-q", "-m", "First")

        let binary = binary
        let state = fixture.state
        @Sendable func host(_ arguments: String...) throws -> String {
            let process = Process()
            process.executableURL = binary
            process.arguments = ["--state", state.path, "--hostname", "127.0.0.1"] + arguments
            var environment = ProcessInfo.processInfo.environment
            environment["XDG_RUNTIME_DIR"] = runtime.path
            process.environment = environment
            let output = Pipe()
            process.standardOutput = output
            try process.run()
            let data = output.fileHandleForReading.readDataToEndOfFile()
            process.waitUntilExit()
            return String(decoding: data, as: UTF8.self).trimmingCharacters(in: .whitespacesAndNewlines)
        }
        defer { _ = try? host("--stop") }

        let reached = Counter()
        let first = try host("--detach")
        let workspace = try RemoteWorkspace.connect(reference: first, root: root.path, machine: "laptop") {
            reached.add()
            return try host("--detach")
        }
        let states = Recorded()
        workspace.onConnection { states.add("\($0)") }
        let repository = try XCTUnwrap(workspace.git.repository(containing: root.appendingPathComponent("a.txt")))
        XCTAssertEqual(try repository.status().count, 0)
        let heard = Recorded()
        let watcher = try XCTUnwrap(workspace.files.watcher(quiet: 0.05, patience: 0.5) { heard.add($0.sorted().joined()) })
        watcher.watch([root.path])
        defer { watcher.stop() }

        // The host goes, and every object this window holds with it.
        _ = try host("--stop")

        let started = Date()
        XCTAssertEqual(try workspace.files.list(root).map(\.name).sorted(), [".git", "a.txt"])
        XCTAssertEqual(reached.value, 1, "the old host's reference cannot answer")
        XCTAssertEqual(states.all.first, "lost")
        XCTAssertTrue(states.all.contains("restored"), "\(states.all)")

        // The repository found before is found again on the new session.
        try Data("two\n".utf8).write(to: root.appendingPathComponent("a.txt"))
        XCTAssertEqual(try repository.status().map(\.path), ["a.txt"])

        // And the watch was opened again, with the folders it had.
        let deadline = Date().addingTimeInterval(5)
        try Data("x".utf8).write(to: root.appendingPathComponent("b.txt"))
        while heard.all.isEmpty && Date() < deadline { Thread.sleep(forTimeInterval: 0.05) }
        XCTAssertEqual(heard.all.last, root.path)

        // A host still there that no longer knows this window — what a
        // laptop finds after sleeping past the idle timeout: its session
        // and objects gone, the host itself answering at the same address.
        // Here a host started again on the same port. No ssh for that.
        let current = try XCTUnwrap(NPRPCObject.fromString(try XCTUnwrap(
            try? String(contentsOf: runtime.appendingPathComponent("lava-editor-host/host.ior"), encoding: .utf8)
                .trimmingCharacters(in: .whitespacesAndNewlines))))
        let port = try XCTUnwrap(current.data.urls.split(separator: ":").last?.split(separator: ";").first)
        _ = try host("--stop")
        _ = try host("--detach", "--port", String(port))
        let again = Date()
        XCTAssertEqual(try workspace.files.list(root).map(\.name).sorted(), [".git", "a.txt", "b.txt"])
        XCTAssertEqual(reached.value, 1, "the host at the address it had answers")
        XCTAssertEqual(try repository.status().map(\.path).sorted(), ["a.txt", "b.txt"])
    }

    private func git(_ root: URL, _ arguments: String...) throws {
        let process = Process()
        process.executableURL = URL(fileURLWithPath: "/usr/bin/env")
        process.arguments = ["git", "-c", "user.name=T", "-c", "user.email=t@e", "-c", "commit.gpgsign=false",
                             "-c", "core.hooksPath=/dev/null"] + arguments
        process.currentDirectoryURL = root
        process.environment = ["GIT_CONFIG_GLOBAL": "/dev/null", "GIT_CONFIG_NOSYSTEM": "1",
                               "PATH": ProcessInfo.processInfo.environment["PATH"] ?? "/usr/bin"]
        try process.run()
        process.waitUntilExit()
    }
}

private final class Counter: @unchecked Sendable {
    private let lock = NSLock()
    private var count = 0
    func add() { lock.withLock { count += 1 } }
    var value: Int { lock.withLock { count } }
}

private final class Recorded: @unchecked Sendable {
    private let lock = NSLock()
    private var items: [String] = []
    func add(_ item: String) { lock.withLock { items.append(item) } }
    var all: [String] { lock.withLock { items } }
}
