import Foundation
import LavaBinaryCoding
import LavaExtensionProtocol
import LavaModelRuntime
import WAT
import XCTest

/// The editor asks a model on a command's behalf (`invoke`) and the model
/// answers once (`invocation_reply`); edits are checked before the editor
/// applies them.
final class ModelInvocationTests: XCTestCase {
    func testEditsApplyInOrderAndRefuseWhatTheEditorWould() {
        let text = "héllo world"  // é is two bytes
        XCTAssertEqual(TextEdit.apply([TextEdit(start: 0, end: 1, text: "H"),
                                       TextEdit(start: 7, end: 12, text: "there")], to: text), "Héllo there")
        XCTAssertEqual(TextEdit.apply([TextEdit(start: 12, end: 12, text: "!")], to: text), "héllo world!")
        XCTAssertNil(TextEdit.apply([TextEdit(start: 2, end: 3, text: "e")], to: text), "splits a character")
        XCTAssertNil(TextEdit.apply([TextEdit(start: 5, end: 6, text: ""), TextEdit(start: 0, end: 1, text: "")],
                                    to: text), "out of order")
        XCTAssertNil(TextEdit.apply([TextEdit(start: 0, end: 13, text: "")], to: text), "past the end")
        // Inside a selection that starts at document offset 100.
        XCTAssertEqual(TextEdit.apply([TextEdit(start: 100, end: 105, text: "HELLO")], to: "hello", base: 100), "HELLO")
        XCTAssertNil(TextEdit.apply([TextEdit(start: 99, end: 100, text: "")], to: "hello", base: 100))
        XCTAssertNil(TextEdit.apply([TextEdit(start: 0, end: 0, text: "abcd")], to: "", limit: 3))
    }

    func testSelectedLinesTakeWholeLinesAndTheCaretsLine() {
        func context(_ text: String, _ start: Int, _ end: Int) -> CommandContext {
            CommandContext(hasDocument: true, documentID: 1, revision: 1, path: "", language: "plain",
                           projectRoot: "", text: text, selectionStart: start, selectionEnd: end, caret: end)
        }
        let text = "b\na\nc\n"
        XCTAssertEqual(context(text, 0, 3).selectedLines, 0..<4)
        XCTAssertEqual(context(text, 2, 2).selectedLines, 2..<4, "the caret's line")
        XCTAssertEqual(context(text, 0, 4).selectedLines, 0..<4, "ending at a line's start does not take it")
        XCTAssertEqual(context(text, 0, 3).selectedText, "b\na")
    }

    func testInvocationsRoundTripThroughBinaryCoding() throws {
        let invocation = EditorInvocation.runAction(commandID: "lens", document: ActionDocument(path: "/a", text: "x"),
                                                    actionID: "3")
        XCTAssertEqual(try BinaryDecoder().decode(EditorInvocation.self, from: BinaryEncoder().encode(invocation)),
                       invocation)
        let result = InvocationResult(edits: [TextEdit(start: 0, end: 1, text: "y")],
                                      diagnostics: [FileDiagnostics(path: "/a", diagnostics: [
                                          Diagnostic(startLine: 0, startColumn: 0, endLine: 0, endColumn: 1,
                                                     severity: .warning, message: "m")])],
                                      lineActions: [LineAction(line: 0, id: "a", hint: "h")], message: "done")
        XCTAssertEqual(try BinaryDecoder().decode(InvocationResult.self, from: BinaryEncoder().encode(result)), result)
    }

    /// Answers each invocation with the bytes it was sent, twice (the second
    /// is refused), and sends both statuses; ids of 1000 and up it never
    /// answers.
    private let echo = #"""
    (module
      (import "lava_model_v1" "invocation_reply" (func $reply (param i32 i32 i32) (result i32)))
      (import "lava_model_v1" "channel_send" (func $send (param i32 i32) (result i32)))
      (memory (export "memory") 1)
      (func (export "lava_alloc") (param i32) (result i32) (i32.const 4096))
      (func (export "lava_free") (param i32 i32))
      (func (export "lava_start"))
      (func (export "lava_event") (param $kind i32) (param $id i32) (param i64) (param $ptr i32) (param $len i32)
        (if (i32.and (i32.eq (local.get $kind) (i32.const 11)) (i32.lt_s (local.get $id) (i32.const 1000)))
          (then
            ;; status of the reply, then of a second reply to the same id
            (i32.store (i32.const 0) (call $reply (local.get $id) (local.get $ptr) (local.get $len)))
            (i32.store (i32.const 4) (call $reply (local.get $id) (local.get $ptr) (local.get $len)))
            (drop (call $send (i32.const 0) (i32.const 8))))))
    )
    """#

    func testAModelAnswersEachInvocationOnce() throws {
        let replied = expectation(description: "reply")
        let sent = expectation(description: "statuses")
        let lock = NSLock()
        nonisolated(unsafe) var replies: [(Int32, [UInt8])] = []
        nonisolated(unsafe) var statuses: [Int32] = []
        let model = try ModelGuest(wasm: try wat2wasm(echo), workspaceRoot: "/tmp", onMessage: { bytes in
            lock.withLock { statuses = bytes.withUnsafeBytes { [$0.load(as: Int32.self), $0.load(fromByteOffset: 4, as: Int32.self)] } }
            sent.fulfill()
        }, onReply: { id, bytes in
            lock.withLock { replies.append((id, bytes)) }
            replied.fulfill()
        })
        defer { model.stop() }
        model.start()
        XCTAssertEqual(model.invoke(7, [1, 2, 3]), 0)
        XCTAssertEqual(model.invoke(7, [4]), -1, "an id is used once at a time")
        wait(for: [replied, sent], timeout: 5)
        XCTAssertEqual(lock.withLock { replies.map(\.0) }, [7])
        XCTAssertEqual(lock.withLock { replies.first?.1 }, [1, 2, 3])
        XCTAssertEqual(lock.withLock { statuses }, [0, -1], "a second answer is refused")
    }

    func testUnansweredInvocationsAreBoundedAndAbandonFreesThem() throws {
        let model = try ModelGuest(wasm: try wat2wasm(echo), workspaceRoot: "/tmp")
        defer { model.stop() }
        model.start()
        let unanswered = Int32(1000)..<Int32(1000 + ModelGuest.maximumInvocations)
        for id in unanswered { XCTAssertEqual(model.invoke(id, []), 0) }
        XCTAssertEqual(model.invoke(2000, []), 1, "all slots wait on the model")
        model.abandon(1000)
        XCTAssertEqual(model.invoke(2000, []), 0, "an abandoned one frees its slot")
        XCTAssertEqual(model.invoke(1000, []), 1)
    }
}
