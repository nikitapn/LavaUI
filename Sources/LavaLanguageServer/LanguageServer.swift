// A language server for a model to be: the protocol's lifecycle and document
// sync done here, so an extension supplies only what it knows about its
// language, as closures over a `TextDocument` and a UTF-8 offset.
//
//     var features = LanguageServer.Features()
//     features.hover = { document, offset in
//         guard let word = word(at: offset, in: document) else { return nil }
//         return Hover(contents: .markdown(docs[word.text]), range: document.range(word.bytes))
//     }
//     let server = LanguageServer(name: "glsl", features: features)
//     let connection = await server.connect(send: { bytes in ... })
//     // then hand it what arrives: await connection.receive(bytes)

/// A token for semantic highlighting, as a handler gives it: UTF-8 offsets
/// and indices into the legend. One that spans lines is split per line.
public struct SemanticToken: Equatable, Sendable {
    public var bytes: Swift.Range<Int>
    /// Index into `SemanticTokensLegend.tokenTypes`.
    public var type: Int
    /// Bits, one per `SemanticTokensLegend.tokenModifiers` entry.
    public var modifiers: Int

    public init(bytes: Swift.Range<Int>, type: Int, modifiers: Int = 0) {
        self.bytes = bytes
        self.type = type
        self.modifiers = modifiers
    }
}

public actor LanguageServer {
    public typealias PositionHandler<T> = @Sendable (TextDocument, Int) async throws -> T

    /// What the server can answer. A feature left nil is not advertised, so
    /// the client never asks.
    public struct Features: Sendable {
        /// What to show for the code at an offset; nil for nothing.
        public var hover: PositionHandler<Hover?>?
        /// Where the symbol at an offset is defined.
        public var definition: PositionHandler<[LSPLocation]>?
        /// Completions at an offset.
        public var completion: PositionHandler<[CompletionItem]>?
        /// Characters that ask for completion as they are typed: `.`.
        public var completionTriggers: [String] = []
        /// Semantic highlighting: the legend the token indices refer to, and
        /// the document's tokens.
        public var semanticTokens: (legend: SemanticTokensLegend,
                                    tokens: @Sendable (TextDocument) async throws -> [SemanticToken])?
        /// The document's problems, worked out again after each change and
        /// published; a run still going when the next change comes is
        /// cancelled. `TextDocument.range(_:)` makes ranges.
        public var diagnostics: (@Sendable (TextDocument) async -> [LSPDiagnostic])?

        public init() {}
    }

    public let name: String
    public let version: String?
    private let features: Features
    private var documents: [String: TextDocument] = [:]
    private var encoding: PositionEncoding = .utf16
    private var root: String?
    private var diagnosing: [String: Task<Void, Never>] = [:]
    private var connection: RPCConnection?
    private var onExit: (@Sendable () -> Void)?

    public init(name: String, version: String? = nil, features: Features) {
        self.name = name
        self.version = version
        self.features = features
    }

    /// The folder the client opened, from `initialize`; nil before it, or
    /// for a client that named none.
    public var rootPath: String? { root }

    /// The open document at `uri`, as the client has it.
    public func document(_ uri: String) -> TextDocument? { documents[uri] }

    /// Called once the client says `exit`.
    public func onExit(_ handler: @escaping @Sendable () -> Void) { onExit = handler }

    /// The connection to read the client's bytes into. `framed` as for
    /// `RPCConnection`: off for a transport that keeps message boundaries.
    public func connect(framed: Bool = true, report: @escaping @Sendable (String) -> Void = { _ in },
                        send: @escaping RPCConnection.Send) -> RPCConnection {
        let connection = RPCConnection(handlers: handlers(), framed: framed, report: report, send: send)
        self.connection = connection
        return connection
    }

    // MARK: The protocol

    private func handlers() -> RPCHandlers {
        var handlers = RPCHandlers()
        handlers.request("initialize") { (params: InitializeParams) in await self.initialize(params) }
        handlers.notification("initialized") {}
        handlers.request("shutdown") { () -> JSONValue in .null }
        handlers.notification("exit") { await self.exit() }

        handlers.notification("textDocument/didOpen") { (params: DidOpenTextDocumentParams) in
            await self.open(params.textDocument)
        }
        handlers.notification("textDocument/didChange") { (params: DidChangeTextDocumentParams) in
            await self.change(params)
        }
        handlers.notification("textDocument/didClose") { (params: DidCloseTextDocumentParams) in
            await self.close(params.textDocument.uri)
        }
        handlers.notification("textDocument/didSave") { (_: DidSaveTextDocumentParams) in }

        if let hover = features.hover {
            handlers.request("textDocument/hover") { (params: TextDocumentPositionParams) -> Hover? in
                guard let (document, offset) = await self.at(params) else { return nil }
                return try await hover(document, offset)
            }
        }
        if let definition = features.definition {
            handlers.request("textDocument/definition") { (params: TextDocumentPositionParams) -> [LSPLocation] in
                guard let (document, offset) = await self.at(params) else { return [] }
                return try await definition(document, offset)
            }
        }
        if let completion = features.completion {
            handlers.request("textDocument/completion") { (params: TextDocumentPositionParams) -> CompletionList in
                guard let (document, offset) = await self.at(params) else {
                    return CompletionList(isIncomplete: false, items: [])
                }
                return CompletionList(isIncomplete: false, items: try await completion(document, offset))
            }
        }
        if let semantic = features.semanticTokens {
            handlers.request("textDocument/semanticTokens/full") { (params: SemanticTokensParams) -> SemanticTokens? in
                guard let document = await self.document(params.textDocument.uri) else { return nil }
                return SemanticTokens(resultId: nil,
                                      data: Self.encode(try await semantic.tokens(document), in: document))
            }
        }
        return handlers
    }

    private func initialize(_ params: InitializeParams) -> InitializeResult {
        encoding = params.preferredEncoding
        root = params.workspaceFolders?.first.flatMap { TextDocument.path(of: $0.uri) }
            ?? params.rootUri.flatMap(TextDocument.path(of:))
        var capabilities = ServerCapabilities(positionEncoding: encoding)
        capabilities.hoverProvider = features.hover == nil ? nil : true
        capabilities.definitionProvider = features.definition == nil ? nil : true
        if features.completion != nil {
            capabilities.completionProvider = .init(
                triggerCharacters: features.completionTriggers.isEmpty ? nil : features.completionTriggers)
        }
        if let semantic = features.semanticTokens {
            capabilities.semanticTokensProvider = .init(legend: semantic.legend, full: true)
        }
        return InitializeResult(capabilities: capabilities, serverInfo: .init(name: name, version: version))
    }

    private func exit() async {
        for task in diagnosing.values { task.cancel() }
        diagnosing.removeAll()
        await connection?.close()
        onExit?()
    }

    private func at(_ params: TextDocumentPositionParams) -> (TextDocument, Int)? {
        guard let document = documents[params.textDocument.uri] else { return nil }
        return (document, document.offset(of: params.position))
    }

    // MARK: Documents

    private func open(_ item: TextDocumentItem) {
        documents[item.uri] = TextDocument(uri: item.uri, languageId: item.languageId, version: item.version,
                                           text: item.text, encoding: encoding)
        diagnose(item.uri)
    }

    private func change(_ params: DidChangeTextDocumentParams) {
        guard var document = documents[params.textDocument.uri] else { return }
        // In order: each range is in the document as the changes before it
        // left it.
        for change in params.contentChanges {
            document = document.applying(change, version: params.textDocument.version)
        }
        documents[params.textDocument.uri] = document
        diagnose(params.textDocument.uri)
    }

    private func close(_ uri: String) async {
        documents[uri] = nil
        diagnosing.removeValue(forKey: uri)?.cancel()
        // Problems of a closed document go with it.
        if features.diagnostics != nil {
            try? await connection?.notify("textDocument/publishDiagnostics",
                                          PublishDiagnosticsParams(uri: uri, version: nil, diagnostics: []))
        }
    }

    private func diagnose(_ uri: String) {
        guard let diagnostics = features.diagnostics, let document = documents[uri] else { return }
        diagnosing[uri]?.cancel()
        diagnosing[uri] = Task {
            let found = await diagnostics(document)
            guard !Task.isCancelled else { return }
            await self.publish(found, for: document)
        }
    }

    private func publish(_ diagnostics: [LSPDiagnostic], for document: TextDocument) async {
        // Not for a version the client has moved past.
        guard documents[document.uri]?.version == document.version else { return }
        diagnosing[document.uri] = nil
        try? await connection?.notify("textDocument/publishDiagnostics",
                                      PublishDiagnosticsParams(uri: document.uri, version: document.version,
                                                               diagnostics: diagnostics))
    }

    // MARK: Semantic tokens

    /// Tokens as the protocol wants them: in order, one line each, as five
    /// numbers relative to the token before — line delta, start delta (from
    /// the previous token's start on the same line, else from the line's),
    /// length, type, modifiers — in the agreed encoding's units. Tokens
    /// that overlap one before them are dropped; the client does not take
    /// overlapping ones.
    static func encode(_ tokens: [SemanticToken], in document: TextDocument) -> [Int] {
        var pieces: [(line: Int, start: Int, length: Int, type: Int, modifiers: Int)] = []
        for token in tokens.sorted(by: { $0.bytes.lowerBound < $1.bytes.lowerBound }) where !token.bytes.isEmpty {
            let first = document.position(of: token.bytes.lowerBound).line
            let last = document.position(of: token.bytes.upperBound).line
            for line in first...last {
                let span = document.line(line)
                let bytes = max(span.lowerBound, token.bytes.lowerBound)..<min(span.upperBound, token.bytes.upperBound)
                guard !bytes.isEmpty else { continue }
                let start = document.position(of: bytes.lowerBound)
                let end = document.position(of: bytes.upperBound)
                pieces.append((line, start.character, end.character - start.character, token.type, token.modifiers))
            }
        }
        var data: [Int] = []
        data.reserveCapacity(pieces.count * 5)
        var previousLine = 0, previousStart = 0, previousEnd = 0
        var first = true
        for piece in pieces {
            if !first, piece.line == previousLine, piece.start < previousEnd { continue }
            let lineDelta = first ? piece.line : piece.line - previousLine
            let startDelta = lineDelta == 0 && !first ? piece.start - previousStart : piece.start
            data += [lineDelta, startDelta, piece.length, piece.type, piece.modifiers]
            previousLine = piece.line
            previousStart = piece.start
            previousEnd = piece.start + piece.length
            first = false
        }
        return data
    }
}
