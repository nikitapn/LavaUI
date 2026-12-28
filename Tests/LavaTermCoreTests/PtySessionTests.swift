import Foundation
import XCTest

@testable import LavaTermCore

final class PtySessionTests: XCTestCase {
    private final class Output: @unchecked Sendable {
        private let lock = NSLock()
        private var data = Data()
        func append(_ more: Data) { lock.withLock { data.append(more) } }
        var text: String { lock.withLock { String(decoding: data, as: UTF8.self) } }
    }

    private func wait(for text: String, in output: Output, file: StaticString = #filePath, line: UInt = #line) {
        let deadline = Date().addingTimeInterval(5)
        while !output.text.contains(text), Date() < deadline { usleep(10_000) }
        XCTAssertTrue(output.text.contains(text), "no \(text) in \(output.text.debugDescription)", file: file, line: line)
    }

    /// What only a controlling terminal gives: Ctrl+C reaching the program
    /// in front, and the size following the window.
    func testAShellHasAControllingTerminal() throws {
        let output = Output()
        let exited = expectation(description: "exited")
        nonisolated(unsafe) var status: Int32 = -1
        let session = PtySession(onData: { output.append($0) }, onExit: {
            status = $0
            exited.fulfill()
        })
        // Results are computed, so that they are not in the echoed input.
        XCTAssertTrue(session.start(cols: 90, rows: 30, directory: "/usr",
                                    command: ["/bin/bash", "--norc", "--noprofile", "-i"]))
        session.write("echo \"in-$PWD size-$(stty size) term-$TERM\"\n")
        wait(for: "in-/usr size-30 90 term-xterm-256color", in: output)

        session.resize(cols: 101, rows: 41)
        session.write("echo \"now-$(stty size)\"\n")
        wait(for: "now-41 101", in: output)

        session.write("echo go-$((1 + 1)); sleep 30\n")
        wait(for: "go-2", in: output)
        usleep(200_000)
        session.write("\u{03}")
        // On a line of its own: bash 5 drops the rest of an interrupted one,
        // macOS's 3.2 goes on with it.
        session.write("echo \"status-$?\"\n")
        wait(for: "status-130", in: output)

        session.write("exit 3\n")
        wait(for: [exited], timeout: 5)
        XCTAssertEqual(status, 3)
    }
}
