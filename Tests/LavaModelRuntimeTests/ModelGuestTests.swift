import Foundation
import LavaModelRuntime
import WAT
import XCTest

final class ModelGuestTests: XCTestCase {
    func testChannelEchoWorkspaceRootAndProcess() throws {
        // Minimal WAT model:
        // - on lava_start: reads workspace_root into 0..256 and sends it on channel_send
        // - on lava_event(kind=6, message): echoes the bytes back on channel_send
        // - on lava_event(kind=7, reset): starts `echo hi-from-host`
        // - on lava_event(kind=1, stdout): forwards stdout bytes on channel_send
        let wat = #"""
        (module
          (import "lava_model_v1" "workspace_root" (func $root (param i32 i32) (result i32)))
          (import "lava_model_v1" "channel_send" (func $send (param i32 i32) (result i32)))
          (import "lava_model_v1" "process_start" (func $proc (param i32 i32) (result i32)))
          (memory (export "memory") 1)
          (data (i32.const 1024) "echo\00hi-from-host")

          (func (export "lava_alloc") (param $len i32) (result i32)
            (i32.const 2048))
          (func (export "lava_free") (param i32 i32))

          (func (export "lava_start")
            (local $n i32)
            (local.set $n (call $root (i32.const 0) (i32.const 512)))
            (drop (call $send (i32.const 0) (local.get $n))))

          (func (export "lava_event") (param $kind i32) (param $handle i32) (param $val i64) (param $ptr i32) (param $len i32)
            (if (i32.eq (local.get $kind) (i32.const 6))
              (then (drop (call $send (local.get $ptr) (local.get $len)))))
            (if (i32.eq (local.get $kind) (i32.const 7))
              (then (drop (call $proc (i32.const 1024) (i32.const 17)))))
            (if (i32.eq (local.get $kind) (i32.const 1))
              (then (drop (call $send (local.get $ptr) (local.get $len))))))
        )
        """#
        let wasm = try wat2wasm(wat)
        let received = expectation(description: "received root, echo, and process output")
        received.expectedFulfillmentCount = 3
        let lock = NSLock()
        nonisolated(unsafe) var messages: [String] = []

        let model = try ModelGuest(wasm: wasm, workspaceRoot: "/tmp", onMessage: { bytes in
            lock.withLock { messages.append(String(decoding: bytes, as: UTF8.self)) }
            received.fulfill()
        })
        defer { model.stop() }
        model.start()
        model.sendReset()
        XCTAssertEqual(model.sendMessage(Array("ping!".utf8)), 0)

        wait(for: [received], timeout: 5)
        let captured = lock.withLock { messages }
        XCTAssertTrue(captured.contains("/tmp"), "expected workspace root in \(captured)")
        XCTAssertTrue(captured.contains("ping!"), "expected echo in \(captured)")
        XCTAssertTrue(captured.contains("hi-from-host\n"), "expected process stdout in \(captured)")
    }

    func testRunawayModelHitsDeadline() throws {
        let wat = #"""
        (module
          (memory (export "memory") 1)
          (func (export "lava_alloc") (param i32) (result i32) (i32.const 0))
          (func (export "lava_free") (param i32 i32))
          (func (export "lava_start") (loop $forever (br $forever)))
          (func (export "lava_event") (param i32 i32 i64 i32 i32))
        )
        """#
        let wasm = try wat2wasm(wat)
        let stopped = expectation(description: "model stopped by deadline")
        let lock = NSLock()
        nonisolated(unsafe) var reason: ModelGuest.Failure?

        let model = try ModelGuest(
            wasm: wasm,
            workspaceRoot: "/tmp",
            limits: ModelGuest.Limits(callSeconds: 0.2, startSeconds: 0.2),
            onStopped: { failure in
                lock.withLock { reason = failure }
                stopped.fulfill()
            }
        )
        defer { model.stop() }
        model.start()

        wait(for: [stopped], timeout: 5)
        XCTAssertEqual(lock.withLock { reason }, .timedOut(seconds: 0.2))
        XCTAssertEqual(model.sendMessage([1, 2, 3]), -1, "stopped model refuses further sends")
    }
}
