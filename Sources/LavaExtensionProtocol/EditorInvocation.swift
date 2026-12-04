// What the editor asks of a WASM model that serves commands, and what the
// model answers (ADR 004, "Commands on a model"). Shared by the editor and
// the guest SDK, encoded with LavaBinaryCoding. Stdlib only: it is compiled
// into WASI guests. Offsets are UTF-8 bytes, which a model can slice
// without walking characters.

/// One request. `commandID` is the manifest command it is for.
public enum EditorInvocation: Codable, Equatable, Sendable {
    /// `"kind": "command"`: the tab in front.
    case command(commandID: String, context: CommandContext)
    /// `"kind": "selectionEdit"`: the selection, to be replaced.
    case selectionEdit(commandID: String, selection: SelectionSnapshot)
    /// `"kind": "documentActions"`, after typing pauses: which lines get a
    /// gutter button or a hint, and what is wrong with the document.
    case discoverActions(commandID: String, document: ActionDocument)
    /// One of those actions, clicked.
    case runAction(commandID: String, document: ActionDocument, actionID: String)
    /// `"kind": "sidebarSection"`: the rows under `parentID`, or the
    /// section's top rows for nil. Answered with `sectionItems`.
    case sectionChildren(commandID: String, parentID: String?, context: SectionContext)
    /// A row's action, from its button or its menu. Answered with `message`
    /// or nothing; the editor asks for the section's rows again after.
    case sectionAction(commandID: String, itemID: String, actionID: String, context: SectionContext)
    /// `"kind": "fileDecorations"`: every file and folder to mark. Answered
    /// with `fileDecorations`, which replace what it said before.
    case decorations(commandID: String, context: SectionContext)
    /// `"kind": "hover"`: what to say about the code at `offset` (a UTF-8
    /// byte offset into `document.text`, unsaved edits included) — the
    /// pointer came to rest there. Answered with `hover`, or nothing.
    case hover(commandID: String, document: ActionDocument, offset: Int)
    /// A `languageServers` entry with `"server": "model"`: one step of the
    /// byte stream between the editor's language-server client and the
    /// server this model runs, `commandID` being the entry's name. Each
    /// client the editor starts — one per server and project root, and one
    /// more after each restart — is a `session` of its own. Answered at
    /// once and with nothing, by the guest SDK; what the server says goes
    /// back as `ModelNotice.languageServerOutput`.
    case languageServer(commandID: String, session: Int32, event: LanguageServerEvent)

    public var commandID: String {
        switch self {
        case .command(let id, _), .selectionEdit(let id, _), .discoverActions(let id, _), .runAction(let id, _, _),
             .sectionChildren(let id, _, _), .sectionAction(let id, _, _, _), .decorations(let id, _),
             .hover(let id, _, _), .languageServer(let id, _, _): id
        }
    }
}

/// What happens on one language-server session, from the editor's side.
public enum LanguageServerEvent: Codable, Equatable, Sendable {
    /// A client started: a fresh server, which the next bytes initialize.
    case started
    /// Bytes the client wrote: part of a `Content-Length`-framed stream.
    case input([UInt8])
    /// The client is gone — stopped, restarted, or the window closed.
    case closed
}

/// The tab in front as a command sees it, unsaved edits included.
public struct CommandContext: Codable, Equatable, Sendable {
    /// False for a tab with no text to act on — a preview, a terminal — or a
    /// document over 8 MiB; the fields about it are then empty or zero.
    public var hasDocument: Bool
    public var documentID: UInt64
    public var revision: UInt64
    /// Empty for a buffer never saved. On the model's machine for a remote
    /// workspace.
    public var path: String
    /// The editor's language ID: `swift`, `json`, `plain`.
    public var language: String
    public var projectRoot: String
    public var text: String
    /// Equal when nothing is selected.
    public var selectionStart: Int
    public var selectionEnd: Int
    public var caret: Int

    public init(hasDocument: Bool, documentID: UInt64, revision: UInt64, path: String, language: String,
                projectRoot: String, text: String, selectionStart: Int, selectionEnd: Int, caret: Int) {
        self.hasDocument = hasDocument
        self.documentID = documentID
        self.revision = revision
        self.path = path
        self.language = language
        self.projectRoot = projectRoot
        self.text = text
        self.selectionStart = selectionStart
        self.selectionEnd = selectionEnd
        self.caret = caret
    }

    /// The selected text, or nil with nothing selected.
    public var selectedText: String? {
        let bytes = Array(text.utf8)
        guard hasDocument, selectionEnd > selectionStart, selectionEnd <= bytes.count else { return nil }
        return String(decoding: bytes[selectionStart..<selectionEnd], as: UTF8.self)
    }

    /// The whole lines the selection touches — or the caret's line —
    /// including the last line's newline: what a line command acts on.
    public var selectedLines: Range<Int> {
        let bytes = Array(text.utf8)
        let low = min(max(selectionStart, 0), bytes.count)
        var high = min(max(selectionEnd, low), bytes.count)
        // A selection ending at the start of a line does not take that line.
        if high > low, bytes[high - 1] == 0x0A { high -= 1 }
        var start = low
        while start > 0, bytes[start - 1] != 0x0A { start -= 1 }
        var end = high
        while end < bytes.count, bytes[end] != 0x0A { end += 1 }
        if end < bytes.count { end += 1 }
        return start..<end
    }
}

/// The selection a `selectionEdit` replaces.
public struct SelectionSnapshot: Codable, Equatable, Sendable {
    public var documentID: UInt64
    public var revision: UInt64
    /// Where `text` starts in the document.
    public var start: Int
    public var text: String

    public init(documentID: UInt64, revision: UInt64, start: Int, text: String) {
        self.documentID = documentID
        self.revision = revision
        self.start = start
        self.text = text
    }

    public var end: Int { start + text.utf8.count }
}

/// The document a `documentActions` provider looks at.
public struct ActionDocument: Codable, Equatable, Sendable {
    public var path: String
    public var text: String

    public init(path: String, text: String) {
        self.path = path
        self.text = text
    }
}

/// Replace `start..<end` (document offsets) with `text`; equal ends insert.
public struct TextEdit: Codable, Equatable, Sendable {
    public var start: Int
    public var end: Int
    public var text: String

    public init(start: Int, end: Int, text: String) {
        self.start = start
        self.end = end
        self.text = text
    }

    /// `text`, which starts at document offset `base`, after `edits`: nil
    /// when they are out of order, overlap, split a character, reach outside
    /// it, or the result is over `limit` bytes — what the editor refuses.
    public static func apply(_ edits: [TextEdit], to text: String, base: Int = 0, limit: Int = 8 << 20) -> String? {
        let bytes = Array(text.utf8)
        var output: [UInt8] = []
        var cursor = 0
        func boundary(_ at: Int) -> Bool { at == bytes.count || bytes[at] & 0xC0 != 0x80 }
        for edit in edits {
            let lower = edit.start - base, upper = edit.end - base
            guard lower >= cursor, lower <= upper, upper <= bytes.count, boundary(lower), boundary(upper)
            else { return nil }
            output.append(contentsOf: bytes[cursor..<lower])
            output.append(contentsOf: edit.text.utf8)
            guard output.count <= limit else { return nil }
            cursor = upper
        }
        output.append(contentsOf: bytes[cursor...])
        guard output.count <= limit else { return nil }
        return String(decoding: output, as: UTF8.self)
    }
}

/// A gutter button and/or a hint above a line, from discovery.
public struct LineAction: Codable, Equatable, Sendable {
    /// Zero-based line of the discovered document.
    public var line: Int
    /// Handed back in `runAction`.
    public var id: String
    public var gutterPlay: Bool
    /// Clickable text above the line; empty for a gutter-only action.
    public var hint: String

    public init(line: Int, id: String, gutterPlay: Bool = true, hint: String = "") {
        self.line = line
        self.id = id
        self.gutterPlay = gutterPlay
        self.hint = hint
    }
}

/// A problem, for the Problems panel and the editor's squiggles. Lines and
/// columns are zero-based; columns are UTF-8 bytes within their line.
public struct Diagnostic: Codable, Equatable, Sendable {
    public enum Severity: UInt8, Codable, Sendable {
        case error = 1, warning, information, hint
    }

    public var startLine: Int
    public var startColumn: Int
    public var endLine: Int
    public var endColumn: Int
    public var severity: Severity
    public var message: String

    public init(startLine: Int, startColumn: Int, endLine: Int, endColumn: Int,
                severity: Severity = .error, message: String) {
        self.startLine = startLine
        self.startColumn = startColumn
        self.endLine = endLine
        self.endColumn = endColumn
        self.severity = severity
        self.message = message
    }
}

/// A file's problems: replaces what this command said about it before; an
/// empty list clears them.
public struct FileDiagnostics: Codable, Equatable, Sendable {
    /// Absolute, or relative to the project root.
    public var path: String
    public var diagnostics: [Diagnostic]

    public init(path: String, diagnostics: [Diagnostic]) {
        self.path = path
        self.diagnostics = diagnostics
    }
}

/// The answer. What applies depends on the request:
/// - `command`: `edits` (to the whole document, one undo step, dropped if it
///   changed meanwhile), `diagnostics`, `message`.
/// - `selectionEdit`: `edits`, inside the selection.
/// - `discoverActions`: `lineActions`, and `diagnostics` for the document
///   (any path; nil leaves what it said before).
/// - `runAction`: `message`.
/// - `sectionChildren`: `sectionItems` (empty for none), or `error`, which
///   the section shows in place of its rows.
/// - `sectionAction`: `message`.
/// - `decorations`: `fileDecorations`.
/// - `hover`: `hover`, nil for nothing to say.
/// Files to open go through `ModelEditor.openFile` while it runs.
public struct InvocationResult: Codable, Equatable, Sendable {
    public var edits: [TextEdit]?
    public var diagnostics: [FileDiagnostics]?
    public var lineActions: [LineAction]?
    public var message: String?
    /// Set when the command failed; shown instead of everything else.
    public var error: String?
    public var sectionItems: [SectionItem]?
    public var fileDecorations: [FileDecoration]?
    public var hover: HoverAnswer?

    public init(edits: [TextEdit]? = nil, diagnostics: [FileDiagnostics]? = nil, lineActions: [LineAction]? = nil,
                message: String? = nil, error: String? = nil, sectionItems: [SectionItem]? = nil,
                fileDecorations: [FileDecoration]? = nil, hover: HoverAnswer? = nil) {
        self.hover = hover
        self.edits = edits
        self.diagnostics = diagnostics
        self.lineActions = lineActions
        self.sectionItems = sectionItems
        self.fileDecorations = fileDecorations
        self.message = message
        self.error = error
    }
}

/// What a `hover` extension says about the code under the pointer: shown in
/// the same card as a language server's hover, after it when both answer.
public struct HoverAnswer: Codable, Equatable, Sendable {
    /// Code (a signature, drawn in the code face) or prose (wrapped).
    public struct Section: Codable, Equatable, Sendable {
        public var text: String
        public var isCode: Bool

        public init(_ text: String, isCode: Bool = false) {
            self.text = text
            self.isCode = isCode
        }
    }

    public var sections: [Section]
    /// The UTF-8 byte range the answer is about — the word — which keeps the
    /// card up while the pointer stays inside it. Empty: the character at
    /// the asked offset.
    public var start: Int
    public var end: Int

    public init(sections: [Section], start: Int = 0, end: Int = 0) {
        self.sections = sections
        self.start = start
        self.end = end
    }
}
