@_exported import LavaJSONRPC

// The Language Server Protocol's types that a model serving a language needs,
// as `Codable` values on `JSONValue`. Positions are what the client and the
// server agreed on at `initialize` — UTF-8 bytes or UTF-16 units within a
// line; `TextDocument` converts them, so handlers think in byte offsets.

public struct LSPPosition: Codable, Hashable, Sendable {
    /// Zero-based.
    public var line: Int
    /// Zero-based, in the agreed encoding's units.
    public var character: Int

    public init(line: Int, character: Int) {
        self.line = line
        self.character = character
    }
}

public struct LSPRange: Codable, Hashable, Sendable {
    public var start: LSPPosition
    public var end: LSPPosition

    public init(start: LSPPosition, end: LSPPosition) {
        self.start = start
        self.end = end
    }
}

public struct LSPLocation: Codable, Hashable, Sendable {
    public var uri: String
    public var range: LSPRange

    public init(uri: String, range: LSPRange) {
        self.uri = uri
        self.range = range
    }
}

public struct TextDocumentIdentifier: Codable, Hashable, Sendable {
    public var uri: String
}

public struct VersionedTextDocumentIdentifier: Codable, Hashable, Sendable {
    public var uri: String
    public var version: Int?
}

public struct TextDocumentItem: Codable, Hashable, Sendable {
    public var uri: String
    public var languageId: String
    public var version: Int
    public var text: String
}

public struct TextDocumentPositionParams: Codable, Hashable, Sendable {
    public var textDocument: TextDocumentIdentifier
    public var position: LSPPosition
}

public struct DidOpenTextDocumentParams: Codable, Sendable {
    public var textDocument: TextDocumentItem
}

/// One change: the whole text when `range` is nil.
public struct TextDocumentContentChangeEvent: Codable, Sendable {
    public var range: LSPRange?
    public var text: String

    public init(range: LSPRange? = nil, text: String) {
        self.range = range
        self.text = text
    }
}

public struct DidChangeTextDocumentParams: Codable, Sendable {
    public var textDocument: VersionedTextDocumentIdentifier
    public var contentChanges: [TextDocumentContentChangeEvent]
}

public struct DidCloseTextDocumentParams: Codable, Sendable {
    public var textDocument: TextDocumentIdentifier
}

public struct DidSaveTextDocumentParams: Codable, Sendable {
    public var textDocument: TextDocumentIdentifier
    public var text: String?
}

// MARK: - Initialize

/// How positions count characters within a line.
public enum PositionEncoding: String, Codable, Sendable {
    case utf8 = "utf-8"
    case utf16 = "utf-16"
}

public struct InitializeParams: Codable, Sendable {
    public struct ClientCapabilities: Codable, Sendable {
        public struct General: Codable, Sendable {
            public var positionEncodings: [String]?
        }
        public var general: General?
    }

    public struct WorkspaceFolder: Codable, Sendable {
        public var uri: String
        public var name: String
    }

    public var processId: Int?
    public var rootUri: String?
    public var capabilities: ClientCapabilities?
    public var workspaceFolders: [WorkspaceFolder]?
    public var initializationOptions: JSONValue?

    /// UTF-8 when the client offers it — no conversion at all — else
    /// UTF-16, which every client must accept.
    public var preferredEncoding: PositionEncoding {
        capabilities?.general?.positionEncodings?.contains("utf-8") == true ? .utf8 : .utf16
    }
}

public struct ServerCapabilities: Codable, Sendable {
    public struct TextDocumentSync: Codable, Sendable {
        public var openClose = true
        /// 2: incremental.
        public var change = 2
        public var save = true
    }

    public struct CompletionOptions: Codable, Sendable {
        public var triggerCharacters: [String]?
    }

    public struct SemanticTokensOptions: Codable, Sendable {
        public var legend: SemanticTokensLegend
        public var full: Bool
    }

    public var positionEncoding: PositionEncoding
    public var textDocumentSync = TextDocumentSync()
    public var hoverProvider: Bool?
    public var definitionProvider: Bool?
    public var completionProvider: CompletionOptions?
    public var semanticTokensProvider: SemanticTokensOptions?
}

public struct InitializeResult: Codable, Sendable {
    public struct ServerInfo: Codable, Sendable {
        public var name: String
        public var version: String?
    }

    public var capabilities: ServerCapabilities
    public var serverInfo: ServerInfo
}

// MARK: - Features

public struct MarkupContent: Codable, Hashable, Sendable {
    /// `markdown` or `plaintext`.
    public var kind: String
    public var value: String

    public static func markdown(_ value: String) -> MarkupContent { MarkupContent(kind: "markdown", value: value) }
    public static func plaintext(_ value: String) -> MarkupContent { MarkupContent(kind: "plaintext", value: value) }

    public init(kind: String, value: String) {
        self.kind = kind
        self.value = value
    }
}

public struct Hover: Codable, Hashable, Sendable {
    public var contents: MarkupContent
    /// What the hover is about, which keeps the card up while the pointer
    /// stays in it. `TextDocument.range(_:)` makes one from byte offsets.
    public var range: LSPRange?

    public init(contents: MarkupContent, range: LSPRange? = nil) {
        self.contents = contents
        self.range = range
    }
}

public struct CompletionItem: Codable, Hashable, Sendable {
    /// LSP's `CompletionItemKind`: 2 method, 3 function, 6 variable, 7 class,
    /// 14 keyword, 21 constant, 22 struct …
    public var label: String
    public var kind: Int?
    public var detail: String?
    public var documentation: MarkupContent?
    /// What is inserted, when not the label.
    public var insertText: String?
    /// What to replace and with what, when it is not the word before the
    /// caret: a quoted key, say, quotes included. Its range covers the
    /// position asked about.
    public var textEdit: TextEdit?
    /// 2 when the text is a snippet (`$1`, `$0` for where the caret goes).
    public var insertTextFormat: Int?
    /// What the client sorts by, when not the label: `"0001"` keeps an order.
    public var sortText: String?

    public init(label: String, kind: Int? = nil, detail: String? = nil, documentation: MarkupContent? = nil,
                insertText: String? = nil, textEdit: TextEdit? = nil, isSnippet: Bool = false) {
        self.label = label
        self.kind = kind
        self.detail = detail
        self.documentation = documentation
        self.insertText = insertText
        self.textEdit = textEdit
        self.insertTextFormat = isSnippet ? 2 : nil
    }
}

public struct TextEdit: Codable, Hashable, Sendable {
    public var range: LSPRange
    public var newText: String

    public init(range: LSPRange, newText: String) {
        self.range = range
        self.newText = newText
    }
}

public struct CompletionList: Codable, Sendable {
    public var isIncomplete: Bool
    public var items: [CompletionItem]
}

public struct LSPDiagnostic: Codable, Hashable, Sendable {
    public enum Severity: Int, Codable, Sendable { case error = 1, warning, information, hint }

    public var range: LSPRange
    public var severity: Severity?
    public var source: String?
    public var message: String

    public init(range: LSPRange, severity: Severity? = .error, source: String? = nil, message: String) {
        self.range = range
        self.severity = severity
        self.source = source
        self.message = message
    }
}

public struct PublishDiagnosticsParams: Codable, Sendable {
    public var uri: String
    public var version: Int?
    public var diagnostics: [LSPDiagnostic]
}

public struct SemanticTokensLegend: Codable, Hashable, Sendable {
    public var tokenTypes: [String]
    public var tokenModifiers: [String]

    public init(tokenTypes: [String], tokenModifiers: [String] = []) {
        self.tokenTypes = tokenTypes
        self.tokenModifiers = tokenModifiers
    }
}

public struct SemanticTokensParams: Codable, Sendable {
    public var textDocument: TextDocumentIdentifier
}

public struct SemanticTokens: Codable, Sendable {
    public var resultId: String?
    /// Five numbers a token, each relative to the one before.
    public var data: [Int]
}
