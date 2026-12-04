import Foundation
import LavaBinaryCoding
import XCTest
@testable import LavaJSONRPC

// MARK: - JSON out and Codable

final class JSONValueCodingTests: XCTestCase {
    func testWritingEscapesAndRoundTrips() {
        let value: JSONValue = .object([
            "text": .string("a \"quote\", a \\ backslash\nand a\ttab \u{1} ü → 🙂"),
            "whole": .number(3), "fraction": .number(0.1), "negative": .number(-2.5e-7),
            "flags": .array([.bool(true), .bool(false), .null]),
        ])
        let text = value.text
        XCTAssertTrue(text.contains(#""whole":3"#), text)
        XCTAssertTrue(text.contains(#"\"quote\""#) && text.contains(#"\\ backslash\n"#) && text.contains(#"\u0001"#), text)
        XCTAssertTrue(text.hasPrefix(#"{"flags":"#), "keys sorted: \(text)")
        XCTAssertEqual(JSONValue.parse(value.serialized()), value)
        XCTAssertEqual(JSONValue.number(.infinity).text, "null")
    }

    private struct Position: Codable, Equatable {
        var line: Int
        var character: Int
    }

    private enum Kind: String, Codable { case plain, markdown }

    private struct Hover: Codable, Equatable {
        var contents: String
        var kind: Kind
        var range: Position?
        var tags: [Int]
        var extra: JSONValue?
    }

    func testCodableRoundTripsThroughJSONValue() throws {
        let hover = Hover(contents: "vec4", kind: .markdown, range: Position(line: 2, character: 7), tags: [1, 2],
                          extra: .object(["any": .array([.string("thing")])]))
        let json = try JSONValueEncoder().encode(hover)
        XCTAssertEqual(json["kind"], .string("markdown"))
        XCTAssertEqual(json["range"]?["character"], .number(7))
        XCTAssertEqual(json["extra"]?["any"], .array([.string("thing")]), "a JSONValue goes through as it is")
        XCTAssertEqual(try JSONValueDecoder().decode(Hover.self, from: json), hover)

        let bare = Hover(contents: "x", kind: .plain, range: nil, tags: [], extra: nil)
        let bareJSON = try JSONValueEncoder().encode(bare)
        XCTAssertNil(bareJSON["range"], "a nil optional is left out")
        XCTAssertEqual(try JSONValueDecoder().decode(Hover.self, from: bareJSON), bare)
    }

    func testDecodingSaysWhatIsWrong() {
        XCTAssertThrowsError(try JSONValueDecoder().decode(Position.self, from: .object(["line": .number(1)]))) {
            guard case DecodingError.keyNotFound(let key, _) = $0 else { return XCTFail("\($0)") }
            XCTAssertEqual(key.stringValue, "character")
        }
        XCTAssertThrowsError(try JSONValueDecoder().decode(Position.self, from: .object([
            "line": .number(1.5), "character": .number(0)])), "a fraction is not an Int")
        XCTAssertThrowsError(try JSONValueDecoder().decode(Position.self, from: .object([
            "line": .string("1"), "character": .number(0)])), "a string is not an Int")
        XCTAssertEqual(try JSONValueDecoder().decode(Int.self, from: .number(3)), 3)
    }
}

// MARK: - Framing

final class MessageFramerTests: XCTestCase {
    func testMessagesComeOutWhateverTheChunking() throws {
        let first = Array(#"{"a":"ü→"}"#.utf8), second = Array(#"{"b":2}"#.utf8)
        let stream = MessageFramer.frame(first)
            + Array("content-length: \(second.count)\r\nContent-Type: application/vscode-jsonrpc\r\n\r\n".utf8) + second
        for chunk in [1, 2, 3, 7, stream.count] {
            var framer = MessageFramer()
            var out: [[UInt8]] = []
            var index = 0
            while index < stream.count {
                out += try framer.append(stream[index..<min(index + chunk, stream.count)])
                index += chunk
            }
            XCTAssertEqual(out, [first, second], "chunks of \(chunk)")
        }
    }

    func testABrokenHeaderThrows() {
        var framer = MessageFramer()
        XCTAssertThrowsError(try framer.append(Array("Content-Type: x\r\n\r\n{}".utf8))) {
            XCTAssertEqual($0 as? MessageFramer.Failure, .badHeader("Content-Type: x"))
        }
        XCTAssertThrowsError(try framer.append(Array("Content-Length: 999999999999\r\n\r\n".utf8))) {
            XCTAssertEqual($0 as? MessageFramer.Failure, .tooLarge(999_999_999_999))
        }
    }
}

// MARK: - Messages

final class RPCMessageTests: XCTestCase {
    private func message(_ text: String) throws -> RPCMessage { try RPCMessage(body: Array(text.utf8)) }

    func testReadingEachKind() throws {
        XCTAssertEqual(try message(#"{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"a":1}}"#),
                       .request(id: .int(1), method: "initialize", params: .object(["a": .number(1)])))
        XCTAssertEqual(try message(#"{"jsonrpc":"2.0","id":"x","method":"shutdown"}"#),
                       .request(id: .string("x"), method: "shutdown", params: nil))
        XCTAssertEqual(try message(#"{"jsonrpc":"2.0","method":"initialized","params":{}}"#),
                       .notification(method: "initialized", params: .object([:])))
        XCTAssertEqual(try message(#"{"jsonrpc":"2.0","id":4,"result":null}"#),
                       .response(id: .int(4), result: .success(.null)))
        XCTAssertEqual(try message(#"{"jsonrpc":"2.0","id":4,"error":{"code":-32601,"message":"no"}}"#),
                       .response(id: .int(4), result: .failure(RPCError(code: -32601, message: "no"))))
    }

    func testWhatIsNotJSONRPCSaysHow() {
        func malformed(_ text: String) -> RPCMessage.Malformed? {
            do { _ = try message(text); return nil } catch { return error as? RPCMessage.Malformed }
        }
        XCTAssertEqual(malformed("{not json")?.error.code, RPCError.parseErrorCode)
        XCTAssertEqual(malformed(#"[{"jsonrpc":"2.0","method":"a"}]"#)?.error.message, "Batches are not supported.")
        XCTAssertEqual(malformed(#"{"jsonrpc":"1.0","id":7,"method":"a"}"#)?.id, .int(7), "the id is kept to answer")
        XCTAssertEqual(malformed(#"{"jsonrpc":"2.0","id":1,"method":"a","params":3}"#)?.error.code,
                       RPCError.invalidRequestCode)
    }

    func testWritingRoundTrips() throws {
        for original: RPCMessage in [
            .request(id: .int(9), method: "textDocument/hover", params: .object(["p": .array([.number(1)])])),
            .notification(method: "exit", params: nil),
            .response(id: .string("q"), result: .success(.string("ok"))),
            .response(id: nil, result: .failure(.parseError("bad"))),
        ] {
            XCTAssertEqual(try RPCMessage(body: original.body), original)
            XCTAssertTrue(original.json["jsonrpc"] == .string("2.0"))
        }
    }
}

// MARK: - Connection

/// What a connection wrote, as messages.
private final class Wire: @unchecked Sendable {
    private let lock = NSLock()
    private var framer = MessageFramer()
    private var messages: [RPCMessage] = []

    func write(_ bytes: [UInt8]) {
        lock.withLock {
            for body in try! framer.append(bytes) { messages.append(try! RPCMessage(body: body)) }
        }
    }

    var sent: [RPCMessage] { lock.withLock { messages } }

    /// Waits for `count` messages.
    func wait(for count: Int, timeout: TimeInterval = 2) async -> [RPCMessage] {
        let deadline = Date().addingTimeInterval(timeout)
        while sent.count < count, Date() < deadline { try? await Task.sleep(nanoseconds: 5_000_000) }
        return sent
    }
}

private actor Document {
    var text = ""
    func set(_ new: String) { text = new }
}

private struct OpenParams: Codable, Sendable { var text: String }
private struct ChangeParams: Codable, Sendable { var text: String }
private struct LengthParams: Codable, Sendable { var extra: Int }
private struct Length: Codable, Equatable { var length: Int }

final class RPCConnectionTests: XCTestCase {
    private func frame(_ text: String) -> [UInt8] { MessageFramer.frame(Array(text.utf8)) }

    private func connection(_ wire: Wire, document: Document) -> RPCConnection {
        var handlers = RPCHandlers()
        handlers.notification("didOpen") { (params: OpenParams) in await document.set(params.text) }
        handlers.notification("didChange") { (params: ChangeParams) in await document.set(params.text) }
        handlers.request("length") { (params: LengthParams) in
            Length(length: await document.text.count + params.extra)
        }
        handlers.request("fail") { (_: JSONValue) -> Int in throw RPCError(code: -32001, message: "nope") }
        handlers.request("crash") { (_: JSONValue) -> Int in throw CocoaError(.fileNoSuchFile) }
        handlers.request("slow") { (_: JSONValue) -> Int in
            try await Task.sleep(nanoseconds: 10_000_000_000)
            return 1
        }
        return RPCConnection(handlers: handlers, send: wire.write)
    }

    /// A request sees every notification that came before it, even when
    /// they arrive in the same read.
    func testRequestsAreAnsweredAfterTheNotificationsBeforeThem() async {
        let wire = Wire(), document = Document()
        let peer = connection(wire, document: document)
        await peer.receive(frame(#"{"jsonrpc":"2.0","method":"didOpen","params":{"text":"abc"}}"#)
            + frame(#"{"jsonrpc":"2.0","method":"didChange","params":{"text":"abcdef"}}"#)
            + frame(#"{"jsonrpc":"2.0","id":1,"method":"length","params":{"extra":10}}"#))
        let sent = await wire.wait(for: 1)
        XCTAssertEqual(sent, [.response(id: .int(1), result: .success(.object(["length": .number(16)])))])
    }

    func testErrorsAreAnsweredWithTheirCodes() async {
        let wire = Wire()
        let peer = connection(wire, document: Document())
        await peer.receive(frame(#"{"jsonrpc":"2.0","id":1,"method":"nothing"}"#)
            + frame(#"{"jsonrpc":"2.0","id":2,"method":"length","params":{"extra":"ten"}}"#)
            + frame(#"{"jsonrpc":"2.0","id":3,"method":"fail"}"#)
            + frame(#"{"jsonrpc":"2.0","id":4,"method":"crash"}"#)
            + frame("{broken")
            + frame(#"{"jsonrpc":"2.0","method":"unknown/notification"}"#))
        let sent = await wire.wait(for: 5)
        func code(_ id: RPCID?) -> Int? {
            for case .response(let answered, .failure(let error)) in sent where answered == id { return error.code }
            return nil
        }
        XCTAssertEqual(code(.int(1)), RPCError.methodNotFoundCode)
        XCTAssertEqual(code(.int(2)), RPCError.invalidParamsCode)
        XCTAssertEqual(code(.int(3)), -32001)
        XCTAssertEqual(code(.int(4)), RPCError.internalErrorCode)
        XCTAssertEqual(code(nil), RPCError.parseErrorCode, "unreadable: answered with a null id")
        XCTAssertEqual(sent.count, 5, "a notification is never answered")
    }

    func testCancelRequestStopsAndAnswersTheRequest() async {
        let wire = Wire()
        let peer = connection(wire, document: Document())
        await peer.receive(frame(#"{"jsonrpc":"2.0","id":"s","method":"slow"}"#))
        let started = await peer.runningCount
        XCTAssertEqual(started, 1)
        await peer.receive(frame(#"{"jsonrpc":"2.0","method":"$/cancelRequest","params":{"id":"s"}}"#))
        let sent = await wire.wait(for: 1)
        XCTAssertEqual(sent, [.response(id: .string("s"), result: .failure(.requestCancelled))])
        let left = await peer.runningCount
        XCTAssertEqual(left, 0)
    }

    /// The other direction: this side asks, the other answers.
    func testRequestsMadeHereGetTheirAnswers() async throws {
        let wire = Wire()
        let peer = RPCConnection(handlers: RPCHandlers(), send: wire.write)
        async let answer: Length = peer.request("workspace/size", LengthParams(extra: 1))
        async let refused: Length = peer.request("workspace/other")
        let asked = await wire.wait(for: 2)
        let ids = asked.compactMap { message -> (String, RPCID)? in
            guard case .request(let id, let method, _) = message else { return nil }
            return (method, id)
        }
        let size = try XCTUnwrap(ids.first { $0.0 == "workspace/size" }?.1)
        let other = try XCTUnwrap(ids.first { $0.0 == "workspace/other" }?.1)
        await peer.receive(RPCMessage.response(id: size, result: .success(.object(["length": .number(42)]))).body
            .withFrame)
        await peer.receive(RPCMessage.response(id: other, result: .failure(.methodNotFound("workspace/other"))).body
            .withFrame)
        let value = try await answer
        XCTAssertEqual(value, Length(length: 42))
        do {
            _ = try await refused
            XCTFail("should have thrown")
        } catch let error as RPCError {
            XCTAssertEqual(error.code, RPCError.methodNotFoundCode)
        }
    }

    func testUnframedTransportsCarryOneMessageEach() async {
        var handlers = RPCHandlers()
        handlers.request("ping") { () async -> String in "pong" }
        let sent = SentBodies()
        let peer = RPCConnection(handlers: handlers, framed: false, send: sent.add)
        await peer.receive(Array(#"{"jsonrpc":"2.0","id":1,"method":"ping"}"#.utf8))
        let bodies = await sent.wait(for: 1)
        XCTAssertEqual(bodies.map { try? RPCMessage(body: $0) }, [.response(id: .int(1), result: .success(.string("pong")))])
    }

    func testClosingFailsWhatIsWaiting() async {
        let wire = Wire()
        let peer = RPCConnection(handlers: RPCHandlers(), send: wire.write)
        let waiting = Task { try await peer.request("never") as Int }
        _ = await wire.wait(for: 1)
        await peer.close()
        do {
            _ = try await waiting.value
            XCTFail("should have thrown")
        } catch {
            XCTAssertTrue(error is RPCError, "\(error)")
        }
    }
}

private final class SentBodies: @unchecked Sendable {
    private let lock = NSLock()
    private var bodies: [[UInt8]] = []
    func add(_ body: [UInt8]) { lock.withLock { bodies.append(body) } }
    func wait(for count: Int) async -> [[UInt8]] {
        let deadline = Date().addingTimeInterval(2)
        while lock.withLock({ bodies.count }) < count, Date() < deadline { try? await Task.sleep(nanoseconds: 5_000_000) }
        return lock.withLock { bodies }
    }
}

private extension Array where Element == UInt8 {
    var withFrame: [UInt8] { MessageFramer.frame(self) }
}
