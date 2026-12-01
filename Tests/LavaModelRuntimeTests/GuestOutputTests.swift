import Foundation
import LavaModelRuntime
import WAT
import XCTest

/// A guest's stdout, stderr and `lava_model_log` come back as lines for the
/// editor's Extensions log, never on the editor's own stderr.
final class GuestOutputTests: XCTestCase {
    func testLinesAreSplitAndAPartialLineWaitsForItsNewline() throws {
        let output = try GuestOutput()
        write(output.stdout, "one\ntwo\r\nthr")
        write(output.stderr, "oops\n")
        XCTAssertEqual(output.drain(), [
            GuestLogLine(.stdout, "one"), GuestLogLine(.stdout, "two"), GuestLogLine(.stderr, "oops"),
        ])
        write(output.stdout, "ee\n")
        XCTAssertEqual(output.drain(), [GuestLogLine(.stdout, "three")])
        write(output.stdout, "tail")
        XCTAssertEqual(output.drain(), [])
        XCTAssertEqual(output.drain(flush: true), [GuestLogLine(.stdout, "tail")])
    }

    func testALongLineIsCutAndAFloodIsCounted() throws {
        let output = try GuestOutput()
        write(output.stdout, String(repeating: "x", count: GuestOutput.maximumLineBytes + 10) + "\n")
        let long = output.drain()
        XCTAssertEqual(long.map(\.text.count), [GuestOutput.maximumLineBytes, 10])

        write(output.stdout, String(repeating: "y\n", count: GuestOutput.maximumLinesPerDrain + 5))
        let flood = output.drain()
        XCTAssertEqual(flood.count, GuestOutput.maximumLinesPerDrain + 1)
        XCTAssertEqual(flood.last, GuestLogLine(.stderr, "… 5 more lines not shown"))
    }

    func testAWriterThatFillsThePipeIsRefusedNotBlocked() throws {
        let output = try GuestOutput()
        let chunk = [UInt8](repeating: 65, count: 64 << 10)
        var refused = false
        for _ in 0..<64 {
            let written = chunk.withUnsafeBytes { Foundation.write(output.stdout, $0.baseAddress, $0.count) }
            if written < 0 { refused = errno == EAGAIN; break }
        }
        XCTAssertTrue(refused, "a full pipe answers EAGAIN")
    }

    func testAModelsStdoutStderrAndLogReachOnLog() throws {
        // lava_start writes "hello\n" to fd 1, "bad\n" to fd 2, and logs "noted".
        let wat = #"""
        (module
          (import "wasi_snapshot_preview1" "fd_write" (func $write (param i32 i32 i32 i32) (result i32)))
          (import "lava_model_v1" "log" (func $log (param i32 i32)))
          (memory (export "memory") 1)
          (data (i32.const 100) "hello\0a")
          (data (i32.const 120) "bad\0a")
          (data (i32.const 140) "noted")
          (func (export "lava_alloc") (param i32) (result i32) (i32.const 2048))
          (func (export "lava_free") (param i32 i32))
          (func (export "lava_start")
            (i32.store (i32.const 0) (i32.const 100))
            (i32.store (i32.const 4) (i32.const 6))
            (drop (call $write (i32.const 1) (i32.const 0) (i32.const 1) (i32.const 8)))
            (i32.store (i32.const 0) (i32.const 120))
            (i32.store (i32.const 4) (i32.const 4))
            (drop (call $write (i32.const 2) (i32.const 0) (i32.const 1) (i32.const 8)))
            (call $log (i32.const 140) (i32.const 5)))
          (func (export "lava_event") (param i32 i32 i64 i32 i32))
        )
        """#
        let got = expectation(description: "three lines")
        got.expectedFulfillmentCount = 3
        let lock = NSLock()
        nonisolated(unsafe) var lines: [GuestLogLine] = []
        let model = try ModelGuest(wasm: try wat2wasm(wat), workspaceRoot: "/tmp", onLog: { line in
            lock.withLock { lines.append(line) }
            got.fulfill()
        })
        defer { model.stop() }
        model.start()
        wait(for: [got], timeout: 5)
        XCTAssertEqual(Set(lock.withLock { lines }.map { "\($0.source):\($0.text)" }),
                       ["log:noted", "stdout:hello", "stderr:bad"])
    }

    private func write(_ fd: Int32, _ text: String) {
        let bytes = Array(text.utf8)
        _ = bytes.withUnsafeBytes { Foundation.write(fd, $0.baseAddress, $0.count) }
    }
}
