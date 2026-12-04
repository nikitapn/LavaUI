import Foundation
import XCTest
@testable import LavaLanguageServer

// MARK: - Documents and positions

final class TextDocumentTests: XCTestCase {
    // "🙂" is 4 bytes and 2 UTF-16 units; "ü" 2 bytes, 1 unit; "→" 3 bytes, 1 unit.
    private let text = "a🙂b\r\nü → x\nlast"

    func testUTF16PositionsConvertBothWays() {
        let document = TextDocument(uri: "file:///t", text: text, encoding: .utf16)
        XCTAssertEqual(document.lineCount, 3)
        // "b" on line 0: after "a" (1 unit) and "🙂" (2 units).
        XCTAssertEqual(document.offset(of: LSPPosition(line: 0, character: 3)), 5)
        XCTAssertEqual(document.position(of: 5), LSPPosition(line: 0, character: 3))
        // Inside the surrogate pair: the emoji's start.
        XCTAssertEqual(document.offset(of: LSPPosition(line: 0, character: 2)), 1)
        // Past the end of a line is its end, before "\r\n".
        XCTAssertEqual(document.offset(of: LSPPosition(line: 0, character: 99)), 6)
        // "x" on line 1: "ü", " ", "→", " " are 4 units, 7 bytes.
        XCTAssertEqual(document.offset(of: LSPPosition(line: 1, character: 4)), 8 + 7)
        XCTAssertEqual(document.position(of: 15), LSPPosition(line: 1, character: 4))
        XCTAssertEqual(document.offset(of: LSPPosition(line: 9, character: 0)), Array(text.utf8).count)
        XCTAssertEqual(document.text(in: document.line(1)), "ü → x")
    }

    func testUTF8PositionsAreBytes() {
        let document = TextDocument(uri: "file:///t", text: text, encoding: .utf8)
        XCTAssertEqual(document.offset(of: LSPPosition(line: 0, character: 5)), 5)
        XCTAssertEqual(document.offset(of: LSPPosition(line: 0, character: 3)), 1, "inside 🙂: its start")
        XCTAssertEqual(document.range(8..<10), LSPRange(start: LSPPosition(line: 1, character: 0),
                                                       end: LSPPosition(line: 1, character: 2)))
    }

    func testChangesApplyInEitherEncoding() {
        var utf16 = TextDocument(uri: "file:///t", text: text, encoding: .utf16)
        // Replace "→" (line 1, unit 2..<3) with "=>".
        utf16 = utf16.applying(TextDocumentContentChangeEvent(
            range: LSPRange(start: LSPPosition(line: 1, character: 2), end: LSPPosition(line: 1, character: 3)),
            text: "=>"), version: 2)
        XCTAssertEqual(utf16.text, "a🙂b\r\nü => x\nlast")
        XCTAssertEqual(utf16.version, 2)
        var utf8 = TextDocument(uri: "file:///t", text: text, encoding: .utf8)
        utf8 = utf8.applying(TextDocumentContentChangeEvent(
            range: LSPRange(start: LSPPosition(line: 1, character: 3), end: LSPPosition(line: 1, character: 6)),
            text: "=>"))
        XCTAssertEqual(utf8.text, "a🙂b\r\nü => x\nlast")
        XCTAssertEqual(utf8.applying(TextDocumentContentChangeEvent(text: "new")).text, "new")
    }

    func testFileURIsRoundTrip() {
        let path = "/home/me/a b/ü#1.frag"
        let uri = TextDocument.uri(ofPath: path)
        XCTAssertEqual(uri, "file:///home/me/a%20b/%C3%BC%231.frag")
        XCTAssertEqual(TextDocument.path(of: uri), path)
        XCTAssertNil(TextDocument.path(of: "untitled:1"))
    }
}

// MARK: - Semantic tokens

final class SemanticTokenEncodingTests: XCTestCase {
    func testTokensBecomeRelativeLineDeltas() {
        let document = TextDocument(uri: "file:///t", text: "vec4 c;\n  🙂 mix(a)\n/* two\nlines */", encoding: .utf16)
        let tokens = [
            SemanticToken(bytes: 0..<4, type: 1),                   // vec4
            SemanticToken(bytes: 15..<18, type: 2, modifiers: 1),   // mix, after 🙂 (2 units)
            SemanticToken(bytes: 8..<10, type: 3),                  // the two spaces, before it
            SemanticToken(bytes: 22..<37, type: 0),                 // a comment over two lines
            SemanticToken(bytes: 1..<3, type: 4),                   // overlaps vec4: dropped
        ]
        XCTAssertEqual(LanguageServer.encode(tokens, in: document), [
            0, 0, 4, 1, 0,
            1, 0, 2, 3, 0,
            0, 5, 3, 2, 1,   // "  🙂 " is 5 units
            1, 0, 6, 0, 0,   // "/* two"
            1, 0, 8, 0, 0,   // "lines */"
        ])
    }
}

// MARK: - A client and the server, talking

/// Bytes one way, in order: what one connection sends, the other receives,
/// one message after another.
private final class Pipe: @unchecked Sendable {
    let stream: AsyncStream<[UInt8]>
    private let continuation: AsyncStream<[UInt8]>.Continuation

    init() { (stream, continuation) = AsyncStream.makeStream() }
    func send(_ bytes: [UInt8]) { continuation.yield(bytes) }

    func pump(into connection: RPCConnection) -> Task<Void, Never> {
        Task { for await bytes in stream { await connection.receive(bytes) } }
    }
}

private actor Published {
    var diagnostics: [PublishDiagnosticsParams] = []
    func add(_ params: PublishDiagnosticsParams) { diagnostics.append(params) }
}

private final class Flag: @unchecked Sendable {
    private let lock = NSLock()
    private var value = false
    func set() { lock.withLock { value = true } }
    var isSet: Bool { lock.withLock { value } }
}

private struct OpenParams: Encodable { var textDocument: TextDocumentItem }
private struct ChangeParams: Encodable {
    var textDocument: VersionedTextDocumentIdentifier
    var contentChanges: [TextDocumentContentChangeEvent]
}

final class LanguageServerTests: XCTestCase {
    private let uri = "file:///work/blur.frag"
    private let source = "// 🙂\nvec4 c = texture(t, uv);\n"

    private func features() -> LanguageServer.Features {
        var features = LanguageServer.Features()
        features.hover = { document, offset in
            // The word at the offset, by bytes.
            let bytes = Array(document.text.utf8)
            var start = offset, end = offset
            func isWord(_ b: UInt8) -> Bool { b == 0x5F || (b | 0x20 >= 0x61 && b | 0x20 <= 0x7A) || (b >= 0x30 && b <= 0x39) }
            while start > 0, isWord(bytes[start - 1]) { start -= 1 }
            while end < bytes.count, isWord(bytes[end]) { end += 1 }
            guard start < end else { return nil }
            let word = document.text(in: start..<end)
            return Hover(contents: .markdown("**\(word)**"), range: document.range(start..<end))
        }
        features.definition = { document, _ in
            [LSPLocation(uri: document.uri, range: document.range(0..<2))]
        }
        features.completion = { _, _ in [CompletionItem(label: "texture", kind: 3)] }
        features.completionTriggers = ["."]
        features.semanticTokens = (SemanticTokensLegend(tokenTypes: ["type", "function"]), { document in
            [SemanticToken(bytes: 8..<12, type: 0)]
        })
        features.diagnostics = { document in
            document.text.contains("texture")
                ? [LSPDiagnostic(range: document.range(17..<24), severity: .warning, message: "found texture")]
                : []
        }
        return features
    }

    func testAClientSessionFromInitializeToExit() async throws {
        let server = LanguageServer(name: "test", version: "1", features: features())
        let exited = Flag()
        await server.onExit { exited.set() }
        let toServer = Pipe(), toClient = Pipe()
        let published = Published()
        var clientHandlers = RPCHandlers()
        clientHandlers.notification("textDocument/publishDiagnostics") { (params: PublishDiagnosticsParams) in
            await published.add(params)
        }
        let client = RPCConnection(handlers: clientHandlers, send: toServer.send)
        let serverSide = await server.connect(send: toClient.send)
        let pumps = [toServer.pump(into: serverSide), toClient.pump(into: client)]
        defer { pumps.forEach { $0.cancel() } }

        // A client that speaks UTF-16 only.
        let initialize: JSONValue = try await client.request("initialize", JSONValue.object([
            "rootUri": .string("file:///work"),
            "capabilities": .object(["general": .object(["positionEncodings": .array([.string("utf-16")])])]),
        ]))
        let capabilities = try XCTUnwrap(initialize["capabilities"])
        XCTAssertEqual(capabilities["positionEncoding"], .string("utf-16"))
        XCTAssertEqual(capabilities["hoverProvider"], .bool(true))
        XCTAssertEqual(capabilities["textDocumentSync"]?["change"], .number(2))
        XCTAssertEqual(capabilities["completionProvider"]?["triggerCharacters"], .array([.string(".")]))
        XCTAssertEqual(capabilities["semanticTokensProvider"]?["legend"]?["tokenTypes"],
                       .array([.string("type"), .string("function")]))
        XCTAssertEqual(initialize["serverInfo"]?["name"], .string("test"))
        let rootPath = await server.rootPath
        XCTAssertEqual(rootPath, "/work")
        await client.notify("initialized")

        try await client.notify("textDocument/didOpen", OpenParams(textDocument: TextDocumentItem(
            uri: uri, languageId: "glsl", version: 1, text: source)))

        // "texture" on line 1 starts at UTF-16 unit 9.
        let hover: Hover? = try await client.request("textDocument/hover", TextDocumentPositionParams(
            textDocument: TextDocumentIdentifier(uri: uri), position: LSPPosition(line: 1, character: 11)))
        XCTAssertEqual(hover?.contents, .markdown("**texture**"))
        XCTAssertEqual(hover?.range, LSPRange(start: LSPPosition(line: 1, character: 9),
                                              end: LSPPosition(line: 1, character: 16)))

        let definition: [LSPLocation] = try await client.request("textDocument/definition", TextDocumentPositionParams(
            textDocument: TextDocumentIdentifier(uri: uri), position: LSPPosition(line: 1, character: 0)))
        XCTAssertEqual(definition.first?.uri, uri)
        let completion: CompletionList = try await client.request("textDocument/completion", TextDocumentPositionParams(
            textDocument: TextDocumentIdentifier(uri: uri), position: LSPPosition(line: 1, character: 0)))
        XCTAssertEqual(completion.items.map(\.label), ["texture"])
        let tokens: SemanticTokens = try await client.request("textDocument/semanticTokens/full",
            SemanticTokensParams(textDocument: TextDocumentIdentifier(uri: uri)))
        XCTAssertEqual(tokens.data, [1, 0, 4, 0, 0], "vec4, on line 1")

        // The open published one warning; the edit removes "texture" and,
        // in order before the hover after it, takes it away.
        try await waitFor { await published.diagnostics.last?.diagnostics.count == 1 }
        let first = await published.diagnostics.last
        XCTAssertEqual(first?.diagnostics.first?.range.start, LSPPosition(line: 1, character: 9))
        XCTAssertEqual(first?.version, 1)
        try await client.notify("textDocument/didChange", ChangeParams(
            textDocument: VersionedTextDocumentIdentifier(uri: uri, version: 2),
            contentChanges: [TextDocumentContentChangeEvent(
                range: LSPRange(start: LSPPosition(line: 1, character: 9), end: LSPPosition(line: 1, character: 16)),
                text: "sample")]))
        let after: Hover? = try await client.request("textDocument/hover", TextDocumentPositionParams(
            textDocument: TextDocumentIdentifier(uri: uri), position: LSPPosition(line: 1, character: 11)))
        XCTAssertEqual(after?.contents, .markdown("**sample**"), "the change landed before the request")
        try await waitFor { await published.diagnostics.last?.version == 2 }
        let second = await published.diagnostics.last
        XCTAssertEqual(second?.diagnostics, [])

        // A document that is not open has nothing to say.
        let nothing: Hover? = try await client.request("textDocument/hover", TextDocumentPositionParams(
            textDocument: TextDocumentIdentifier(uri: "file:///other"), position: LSPPosition(line: 0, character: 0)))
        XCTAssertNil(nothing)

        let _: JSONValue = try await client.request("shutdown")
        await client.notify("exit")
        try await waitFor { exited.isSet }
    }

    /// A feature left out is not advertised, and not answered.
    func testOnlyWhatIsSuppliedIsAdvertised() async throws {
        var features = LanguageServer.Features()
        features.hover = { _, _ in nil }
        let server = LanguageServer(name: "small", features: features)
        let toServer = Pipe(), toClient = Pipe()
        let client = RPCConnection(handlers: RPCHandlers(), send: toServer.send)
        let serverSide = await server.connect(send: toClient.send)
        let pumps = [toServer.pump(into: serverSide), toClient.pump(into: client)]
        defer { pumps.forEach { $0.cancel() } }
        let initialize: JSONValue = try await client.request("initialize", JSONValue.object([
            "capabilities": .object(["general": .object(["positionEncodings": .array([.string("utf-8"), .string("utf-16")])])]),
        ]))
        XCTAssertEqual(initialize["capabilities"]?["positionEncoding"], .string("utf-8"), "UTF-8 when offered")
        XCTAssertNil(initialize["capabilities"]?["definitionProvider"])
        XCTAssertNil(initialize["capabilities"]?["semanticTokensProvider"])
        do {
            let _: [LSPLocation] = try await client.request("textDocument/definition", TextDocumentPositionParams(
                textDocument: TextDocumentIdentifier(uri: uri), position: LSPPosition(line: 0, character: 0)))
            XCTFail("should have been refused")
        } catch let error as RPCError {
            XCTAssertEqual(error.code, RPCError.methodNotFoundCode)
        }
    }

    private func waitFor(_ condition: @Sendable () async -> Bool) async throws {
        let deadline = Date().addingTimeInterval(2)
        while !(await condition()) {
            guard Date() < deadline else { return XCTFail("timed out") }
            try await Task.sleep(nanoseconds: 5_000_000)
        }
    }
}
