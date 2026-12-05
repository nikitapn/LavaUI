import Foundation
import LavaModelRuntime
import WAT
import XCTest

/// A model's request to configure a language server reaches the editor as an
/// action, overlay bytes as sent; whether it may is the editor's to decide.
final class ConfigureServerTests: XCTestCase {
    func testAModelAsksToConfigureALanguageServer() throws {
        // start: configure "clangd" with an overlay, remove it (no overlay),
        // then ask with a name that is not a server's; sends the three results.
        let overlay = #"{"arguments":["--compile-commands-dir=out"]}"#
        let escaped = overlay.replacingOccurrences(of: "\"", with: "\\22")
        let wat = """
        (module
          (import "lava_model_v1" "configure_server" (func $configure (param i32 i32 i32 i32) (result i32)))
          (import "lava_model_v1" "channel_send" (func $send (param i32 i32) (result i32)))
          (memory (export "memory") 1)
          (data (i32.const 100) "clangd")
          (data (i32.const 120) "../etc")
          (data (i32.const 200) "\(escaped)")
          (func (export "lava_alloc") (param i32) (result i32) (i32.const 4096))
          (func (export "lava_free") (param i32 i32))
          (func (export "lava_start")
            (i32.store (i32.const 0)
              (call $configure (i32.const 100) (i32.const 6) (i32.const 200) (i32.const \(overlay.utf8.count))))
            (i32.store (i32.const 4) (call $configure (i32.const 100) (i32.const 6) (i32.const 0) (i32.const 0)))
            (i32.store (i32.const 8) (call $configure (i32.const 120) (i32.const 6) (i32.const 0) (i32.const 0)))
            (drop (call $send (i32.const 0) (i32.const 12))))
          (func (export "lava_event") (param i32 i32 i64 i32 i32))
        )
        """
        let got = expectation(description: "results")
        let lock = NSLock()
        nonisolated(unsafe) var actions: [ModelEditorAction] = []
        nonisolated(unsafe) var results: [Int32] = []
        let model = try ModelGuest(wasm: try wat2wasm(wat), workspaceRoot: NSTemporaryDirectory(), onMessage: { bytes in
            results = (0..<3).map { index in
                bytes.withUnsafeBytes { $0.loadUnaligned(fromByteOffset: index * 4, as: Int32.self) }
            }
            got.fulfill()
        }, onEditorAction: { action in lock.withLock { actions.append(action) } })
        defer { model.stop() }
        model.start()
        wait(for: [got], timeout: 5)
        XCTAssertEqual(results, [0, 0, -1], "a name that is not a server's is refused at once")
        XCTAssertEqual(lock.withLock { actions }, [
            .configureServer(server: "clangd", overlay: Array(overlay.utf8)),
            .configureServer(server: "clangd", overlay: []),
        ])
    }

    func testAModelAsksToWriteASetting() throws {
        // start: set "config" to "debug" in the folder's file, remove
        // "jobs" from the user's, then ask for a file that is neither; sends
        // the three results.
        let wat = #"""
        (module
          (import "lava_model_v1" "settings_set" (func $set (param i32 i32 i32 i32 i32) (result i32)))
          (import "lava_model_v1" "channel_send" (func $send (param i32 i32) (result i32)))
          (memory (export "memory") 1)
          (data (i32.const 100) "config")
          (data (i32.const 120) "jobs")
          (data (i32.const 140) "\22debug\22")
          (func (export "lava_alloc") (param i32) (result i32) (i32.const 4096))
          (func (export "lava_free") (param i32 i32))
          (func (export "lava_start")
            (i32.store (i32.const 0) (call $set (i32.const 100) (i32.const 6) (i32.const 140) (i32.const 7) (i32.const 0)))
            (i32.store (i32.const 4) (call $set (i32.const 120) (i32.const 4) (i32.const 0) (i32.const 0) (i32.const 1)))
            (i32.store (i32.const 8) (call $set (i32.const 120) (i32.const 4) (i32.const 0) (i32.const 0) (i32.const 2)))
            (drop (call $send (i32.const 0) (i32.const 12))))
          (func (export "lava_event") (param i32 i32 i64 i32 i32))
        )
        """#
        let got = expectation(description: "results")
        let lock = NSLock()
        nonisolated(unsafe) var actions: [ModelEditorAction] = []
        nonisolated(unsafe) var results: [Int32] = []
        let model = try ModelGuest(wasm: try wat2wasm(wat), workspaceRoot: NSTemporaryDirectory(), onMessage: { bytes in
            results = (0..<3).map { index in
                bytes.withUnsafeBytes { $0.loadUnaligned(fromByteOffset: index * 4, as: Int32.self) }
            }
            got.fulfill()
        }, onEditorAction: { action in lock.withLock { actions.append(action) } })
        defer { model.stop() }
        model.start()
        wait(for: [got], timeout: 5)
        XCTAssertEqual(results, [0, 0, -1], "a file that is not one is refused at once")
        XCTAssertEqual(lock.withLock { actions }, [
            .setSetting(key: "config", value: Array(#""debug""#.utf8), user: false),
            .setSetting(key: "jobs", value: [], user: true),
        ])
    }

    func testAModelsQuestionReachesTheEditorWhole() throws {
        // start: ask with 5 bytes, then with none; sends the two results.
        let wat = #"""
        (module
          (import "lava_model_v1" "prompt" (func $prompt (param i32 i32) (result i32)))
          (import "lava_model_v1" "channel_send" (func $send (param i32 i32) (result i32)))
          (memory (export "memory") 1)
          (data (i32.const 100) "\01\02\03\04\05")
          (func (export "lava_alloc") (param i32) (result i32) (i32.const 4096))
          (func (export "lava_free") (param i32 i32))
          (func (export "lava_start")
            (i32.store (i32.const 0) (call $prompt (i32.const 100) (i32.const 5)))
            (i32.store (i32.const 4) (call $prompt (i32.const 100) (i32.const 0)))
            (drop (call $send (i32.const 0) (i32.const 8))))
          (func (export "lava_event") (param i32 i32 i64 i32 i32))
        )
        """#
        let got = expectation(description: "results")
        let lock = NSLock()
        nonisolated(unsafe) var actions: [ModelEditorAction] = []
        nonisolated(unsafe) var results: [Int32] = []
        let model = try ModelGuest(wasm: try wat2wasm(wat), workspaceRoot: NSTemporaryDirectory(), onMessage: { bytes in
            results = (0..<2).map { index in
                bytes.withUnsafeBytes { $0.loadUnaligned(fromByteOffset: index * 4, as: Int32.self) }
            }
            got.fulfill()
        }, onEditorAction: { action in lock.withLock { actions.append(action) } })
        defer { model.stop() }
        model.start()
        wait(for: [got], timeout: 5)
        XCTAssertEqual(results, [0, -1], "an empty question is refused at once")
        XCTAssertEqual(lock.withLock { actions }, [.prompt([1, 2, 3, 4, 5])])
    }
}
