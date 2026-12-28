import Foundation
import XCTest
import LavaTermCore
@testable import LavaTerminal

final class WorkspaceTerminalsTests: XCTestCase {
    /// A real shell through the protocol: it starts in the folder asked for,
    /// says what it is told to, and its exit status comes back.
    func testLocalShellRunsInItsFolderAndReportsItsExit() throws {
        let folder = FileManager.default.temporaryDirectory
            .appendingPathComponent("lava-shell-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: folder) }

        let output = Collected()
        let exited = expectation(description: "exit")
        let status = Collected()
        let shell = try XCTUnwrap(LocalWorkspaceTerminals().shell(
            cols: 80, rows: 24, directory: folder.path,
            onData: { output.append($0) },
            onExit: { code in
                status.append(Data([UInt8(truncatingIfNeeded: code)]))
                exited.fulfill()
            }))
        XCTAssertNotNil(shell.shellPid)
        shell.resize(cols: 100, rows: 30)
        shell.write(Data("echo here-$(($(pwd | wc -c))); exit 3\n".utf8))
        wait(for: [exited], timeout: 10)
        let text = String(decoding: output.data, as: UTF8.self)
        // `pwd` with its newline is the folder's path plus one.
        // macOS has the temporary folder behind /private.
        let real = folder.path.withCString { realpath($0, nil) }.map { String(cString: $0) } ?? folder.path
        XCTAssertTrue(text.contains("here-\(real.utf8.count + 1)")
                      || text.contains("here-\(folder.resolvingSymlinksInPath().path.utf8.count + 1)")
                      || text.contains("here-\(folder.path.utf8.count + 1)"), text)
        XCTAssertEqual(status.data, Data([3]))
        shell.stop()
    }

    /// The session's keys and size go to the terminal it was given, and what
    /// that terminal says reaches the screen.
    @MainActor
    func testSessionTalksOnlyToTheTerminalItWasGiven() throws {
        let fake = FakeTerminals()
        let session = TerminalSession(workingDirectory: URL(fileURLWithPath: "/remote/project"), terminals: fake)
        session.start(onExit: {})
        let shell = try XCTUnwrap(fake.started)
        XCTAssertEqual(fake.directory, "/remote/project")
        XCTAssertNil(session.shellPid, "a shell elsewhere has no pid here")

        session.write("ls\r")
        XCTAssertEqual(String(decoding: shell.written, as: UTF8.self), "ls\r")
        session.ensureSize(cols: 120, rows: 40)
        XCTAssertEqual(shell.size?.cols, 120)
        XCTAssertEqual(shell.size?.rows, 40)

        session.stop()
        XCTAssertTrue(shell.stopped)
    }
}

private final class Collected: @unchecked Sendable {
    private let lock = NSLock()
    private var bytes = Data()
    func append(_ data: Data) { lock.withLock { bytes.append(data) } }
    var data: Data { lock.withLock { bytes } }
}

private final class FakeTerminals: WorkspaceTerminals, @unchecked Sendable {
    var started: FakeShell?
    var directory: String?

    func shell(
        cols: Int, rows: Int, directory: String?,
        onData: @escaping @Sendable (Data) -> Void,
        onExit: @escaping @Sendable (Int32) -> Void
    ) -> (any WorkspaceTerminal)? {
        let shell = FakeShell()
        started = shell
        self.directory = directory
        return shell
    }
}

private final class FakeShell: WorkspaceTerminal, @unchecked Sendable {
    var written = Data()
    var size: (cols: Int, rows: Int)?
    var stopped = false
    var shellPid: pid_t? { nil }
    func write(_ data: Data) { written.append(data) }
    func resize(cols: Int, rows: Int) { size = (cols, rows) }
    func stop() { stopped = true }
}
