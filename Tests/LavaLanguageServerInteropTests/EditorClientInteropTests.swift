import Foundation
import LavaLSPCore
import LavaLanguageServer
import XCTest

// The editor's own language-server client (LavaLSPCore) against the guest
// SDK's server (LavaLanguageServer), in one process: the client starts its
// "process" through a WorkspaceProcesses that hands the bytes straight to
// the server. What a model serving a language will look like to the editor,
// without the model.

/// A "process" that is a LanguageServer in this process.
private final class InProcessServer: WorkspaceProcess, @unchecked Sendable {
    private let continuation: AsyncStream<[UInt8]>.Continuation
    private let pump: Task<Void, Never>

    init(server: LavaLanguageServer.LanguageServer, output: @escaping @Sendable (Data) -> Void) async {
        let (stream, continuation) = AsyncStream.makeStream(of: [UInt8].self)
        self.continuation = continuation
        let connection = await server.connect(send: { output(Data($0)) })
        pump = Task { for await bytes in stream { await connection.receive(bytes) } }
    }

    func write(_ data: Data) throws { continuation.yield(Array(data)) }
    func closeInput() { continuation.finish() }
    func kill() {
        continuation.finish()
        pump.cancel()
    }
}

private struct InProcessServers: WorkspaceProcesses {
    let server: LavaLanguageServer.LanguageServer

    func languageServer(
        command: [String], directory: URL,
        output: @escaping @Sendable (Data) -> Void, diagnostics: @escaping @Sendable (Data) -> Void,
        failed: @escaping @Sendable (String) -> Void, exited: @escaping @Sendable (ServerExit) -> Void
    ) throws -> any WorkspaceProcess {
        // `languageServer` is synchronous; the server's connection is not.
        let box = Box()
        let ready = DispatchSemaphore(value: 0)
        Task {
            box.process = await InProcessServer(server: server, output: output)
            ready.signal()
        }
        ready.wait()
        return box.process!
    }

    private final class Box: @unchecked Sendable { var process: InProcessServer? }
}

private final class Events: @unchecked Sendable {
    private let lock = NSLock()
    private var all: [LSPEvent] = []
    func add(_ event: LSPEvent) { lock.withLock { all.append(event) } }
    var list: [LSPEvent] { lock.withLock { all } }

    var capabilities: LavaLSPCore.ServerCapabilities? {
        for case .ready(let capabilities) in list { return capabilities }
        return nil
    }
    var diagnostics: [PublishedDiagnostics] {
        list.compactMap { if case .diagnostics(let published) = $0 { published } else { nil } }
    }
}

final class EditorClientInteropTests: XCTestCase {
    private let uri = "file:///work/blur.frag"
    // Line 1: "vec4 c = texture(t, uv);" — "texture" at bytes 9..<16 of the line.
    private let source = "// ü→ two-byte and three-byte characters\nvec4 c = texture(t, uv);\n"

    private func server() -> LavaLanguageServer.LanguageServer {
        var features = LavaLanguageServer.LanguageServer.Features()
        features.hover = { document, offset in
            let line = document.line(1)
            let word = (line.lowerBound + 9)..<(line.lowerBound + 16)
            guard word.contains(offset), document.text(in: word) == "texture" else { return nil }
            return Hover(contents: .markdown("```glsl\ngvec4 texture(gsampler2D s, vec2 P)\n```\nSamples a texture."),
                         range: document.range(word))
        }
        features.definition = { document, _ in
            [LavaLanguageServer.LSPLocation(uri: document.uri, range: document.range(document.line(1)))]
        }
        features.semanticTokens = (SemanticTokensLegend(tokenTypes: ["type", "function"]), { document in
            let line = document.line(1)
            return [LavaLanguageServer.SemanticToken(bytes: line.lowerBound..<(line.lowerBound + 4), type: 0),
                    LavaLanguageServer.SemanticToken(bytes: (line.lowerBound + 9)..<(line.lowerBound + 16), type: 1)]
        })
        features.diagnostics = { document in
            let line = document.line(1)
            return [LavaLanguageServer.LSPDiagnostic(range: document.range((line.lowerBound + 17)..<(line.lowerBound + 18)),
                                                      severity: .error, source: "glsl", message: "'t' : undeclared")]
        }
        return LavaLanguageServer.LanguageServer(name: "glsl-test", features: features)
    }

    private func wait(_ what: String, _ condition: () -> Bool) {
        let deadline = Date().addingTimeInterval(5)
        while !condition(), Date() < deadline { Thread.sleep(forTimeInterval: 0.01) }
        XCTAssertTrue(condition(), what)
    }

    private func answer<T>(_ ask: (@escaping LSPClient.Reply<T>) -> Void) throws -> T {
        let done = DispatchSemaphore(value: 0)
        let box = ResultBox<T>()
        ask { result in
            box.result = result
            done.signal()
        }
        XCTAssertEqual(done.wait(timeout: .now() + 5), .success)
        return try XCTUnwrap(box.result).get()
    }

    private final class ResultBox<T>: @unchecked Sendable { var result: Result<T, LSPClientError>? }

    func testTheEditorsClientUsesAGuestServer() throws {
        let events = Events()
        let client = LSPClient(
            config: LanguageServerConfig(name: "glsl", command: ["in-process"], languages: ["glsl"]),
            root: URL(fileURLWithPath: "/work"), processes: InProcessServers(server: server()),
            onEvent: events.add
        )
        client.start()
        defer { client.stop() }
        wait("the server answered initialize") { events.capabilities != nil }
        let capabilities = try XCTUnwrap(events.capabilities)
        XCTAssertEqual(capabilities.positionEncoding, .utf8, "the editor offers UTF-8, so the server takes it")
        XCTAssertTrue(capabilities.supportsSemanticTokensFull)

        client.didOpen(uri: uri, languageID: "glsl", text: source)
        // The client's positions are UTF-8 here: "texture" is at byte 9 of line 1.
        let hover = try answer { client.hover(uri: uri, at: LavaLSPCore.LSPPosition(line: 1, character: 11), completion: $0) }
        let lines = HoverPresentation.lines(try XCTUnwrap(hover)).map(\.text)
        XCTAssertEqual(lines.first, "gvec4 texture(gsampler2D s, vec2 P)")
        XCTAssertTrue(lines.contains("Samples a texture."), "\(lines)")
        XCTAssertEqual(hover?.range?.start, LavaLSPCore.LSPPosition(line: 1, character: 9))

        let definition = try answer { client.definition(uri: uri, at: LavaLSPCore.LSPPosition(line: 1, character: 11), completion: $0) }
        XCTAssertEqual(definition.first?.uri, uri)
        XCTAssertEqual(definition.first?.range.end, LavaLSPCore.LSPPosition(line: 1, character: 24))

        let tokens = try XCTUnwrap(try answer { client.semanticTokens(uri: uri, completion: $0) })
        XCTAssertEqual(tokens.tokens.map { "\($0.line):\($0.start)+\($0.length) \($0.type)" },
                       ["1:0+4 type", "1:9+7 function"])

        wait("diagnostics were published") { !events.diagnostics.isEmpty }
        let published = try XCTUnwrap(events.diagnostics.last)
        XCTAssertEqual(published.uri, uri)
        XCTAssertEqual(published.diagnostics.first?.message, "'t' : undeclared")
        XCTAssertEqual(published.diagnostics.first?.range.start, LavaLSPCore.LSPPosition(line: 1, character: 17))

        // An edit through the client — incremental, since the server asked
        // for it — reaches the server: the hover moves with the text.
        client.didChange(uri: uri, text: source.replacingOccurrences(of: "vec4 c", with: "vec4 color"))
        let moved = try answer { client.hover(uri: uri, at: LavaLSPCore.LSPPosition(line: 1, character: 11), completion: $0) }
        XCTAssertNil(moved, "bytes 9..<16 of line 1 are now \"or = te\": the edit reached the server")
    }
}
