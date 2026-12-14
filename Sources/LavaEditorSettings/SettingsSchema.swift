/// What each of the editor's settings is: its type, what it does, and its
/// default — for whatever explains settings to the user (the settings
/// files' language server: completion and hover).
///
/// Paths match the files' structure. `*` stands for a name the user picks:
/// a language id under `editor.languages`, a server under `lsp.servers`.
/// Extensions' settings (`extensions.<id>.<key>`) are declared in their
/// manifests, not here.
public struct SettingsSchemaEntry: Sendable, Equatable {
    public enum Kind: String, Sendable {
        case boolean, number, integer, string, stringArray, object, any

        /// As a sentence says it: "a Boolean", "an array of strings".
        public var noun: String {
            switch self {
            case .boolean: "a Boolean"
            case .number: "a number"
            case .integer: "an integer"
            case .string: "a string"
            case .stringArray: "an array of strings"
            case .object: "an object"
            case .any: "any JSON value"
            }
        }
    }

    public let path: [String]
    public let kind: Kind
    /// One or two sentences.
    public let summary: String
    /// Allowed range or form, when narrower than the kind: "1 to 256".
    public let constraint: String?
    /// Whether a folder's `.lava/settings.json` may set it. Language servers'
    /// commands come only from the user's file: opening a repository must
    /// not run a program it names.
    public let folderMaySet: Bool

    public init(_ path: [String], _ kind: Kind, _ summary: String, constraint: String? = nil,
                folderMaySet: Bool = true) {
        self.path = path
        self.kind = kind
        self.summary = summary
        self.constraint = constraint
        self.folderMaySet = folderMaySet
    }

    /// Whether `path` names this entry, `*` matching any one name.
    public func matches(_ path: [String]) -> Bool {
        path.count == self.path.count && zip(path, self.path).allSatisfy { $1 == "*" || $0 == $1 }
    }
}

public enum SettingsSchema {
    public static let entries: [SettingsSchemaEntry] = [
        .init(["editor"], .object, "How documents look and behave."),
        .init(["editor", "fontFamily"], .string,
              "The font documents are drawn in: an installed family. View → Font… chooses one."),
        .init(["editor", "fontSize"], .number, "The documents' font size, in points, before zoom.",
              constraint: "1 to 256"),
        .init(["editor", "lineHeight"], .number, "Space for each line, as a multiple of the font's own height.",
              constraint: "greater than 0, at most 10"),
        .init(["editor", "cursorBlink"], .boolean, "Whether the caret blinks."),
        .init(["editor", "vimMode"], .boolean,
              "Vim's modal editing: Normal, Insert and Visual modes, motions, operators, registers and marks."),
        .init(["editor", "eldocMode"], .boolean,
              "Show what the language server says about the code under the pointer or the caret, after a pause: "
                  + "the hover card."),
        .init(["editor", "wordWrap"], .boolean, "Break long lines at the window's edge instead of scrolling sideways."),
        .init(["editor", "lineNumbers"], .boolean, "Show line numbers in the gutter."),
        .init(["editor", "highlightChangedLines"], .boolean,
              "Mark lines changed since the last commit in the gutter and on the scrollbar."),
        .init(["editor", "tabSize"], .integer, "Columns a tab takes, and an indentation step.",
              constraint: "1 to 32"),
        .init(["editor", "insertSpaces"], .boolean, "Indent with spaces rather than tab characters."),
        .init(["editor", "detectIndentation"], .boolean,
              "Indent a file the way it is already indented, over tabSize and insertSpaces."),
        .init(["editor", "warmSemanticTokens"], .boolean,
              "While the editor is idle, ask the running language servers for the colours of files not yet "
                  + "opened, so they open coloured. Vendored folders and submodules are left out; View → "
                  + "Language Servers → Cache Colours for Whole Project does every file at once."),
        .init(["editor", "languages"], .object, "Indentation for one language, by its id: \"swift\", \"cpp\", …"),
        .init(["editor", "languages", "*"], .object, "Indentation for this language, over the editor's."),
        .init(["editor", "languages", "*", "tabSize"], .integer, "Columns a tab takes in this language.",
              constraint: "1 to 32"),
        .init(["editor", "languages", "*", "insertSpaces"], .boolean,
              "Indent this language with spaces rather than tabs."),
        .init(["editor", "fileAssociations"], .object,
              "Which language files are, by name: \"*.mustache\": \"html\". A pattern matches the file's name, "
                  + "with * for any run of characters and ? for one; the longest pattern that matches wins."),
        .init(["editor", "fileAssociations", "*"], .string,
              "The language id files matching this pattern are: \"html\", \"cpp\", \"python\", …"),

        .init(["lsp"], .object, "Language servers."),
        .init(["lsp", "servers"], .object, "Language servers by name: the built-in clangd, sourcekit-lsp and pylsp, "
                  + "and any defined here."),
        .init(["lsp", "servers", "*"], .object, "One language server."),
        .init(["lsp", "servers", "*", "command"], .stringArray,
              "The program and its arguments: [\"clangd\", \"--background-index\"].", folderMaySet: false),
        .init(["lsp", "servers", "*", "languages"], .stringArray,
              "Language ids it serves: \"c\", \"cpp\", \"swift\", …", folderMaySet: false),
        .init(["lsp", "servers", "*", "rootMarkers"], .stringArray,
              "Files whose nearest folder is the server's root: \"Package.swift\", \".git\".", folderMaySet: false),
        .init(["lsp", "servers", "*", "enabled"], .boolean, "Whether the server runs."),
        .init(["lsp", "servers", "*", "initializationOptions"], .any,
              "Handed to the server as it starts (`initializationOptions`); what it accepts is its own."),
        .init(["lsp", "servers", "*", "settings"], .any,
              "Answers to the server's `workspace/configuration` requests; what it asks for is its own."),

        .init(["extensions"], .object, "Installed extensions' settings, by extension id."),
    ]

    /// The entry for a path in a settings file, if it is one of the editor's.
    public static func entry(at path: [String]) -> SettingsSchemaEntry? {
        entries.first { $0.matches(path) }
    }

    /// The entries one level below `path`: what may be written in the
    /// object there. Names a `*` stands for are the caller's to supply.
    public static func children(of path: [String]) -> [SettingsSchemaEntry] {
        entries.filter { $0.path.count == path.count + 1 && $0.matches(path + [$0.path.last!]) && $0.path.last != "*" }
    }

    /// The built-in value at `path`, as the file would write it.
    public static func defaultValue(at path: [String]) -> JSONValue? {
        var node = EditorSettings.defaultsValue
        for key in path {
            guard case .object(let fields) = node, let child = fields[key] else { return nil }
            node = child
        }
        return node.tidied
    }
}

extension JSONValue {
    /// As JSON text, on one line.
    public var compactText: String {
        switch self {
        case .object(let fields):
            "{" + fields.sorted { $0.key < $1.key }
                .map { JSONValue.string($0.key).compactText + ": " + $0.value.compactText }
                .joined(separator: ", ") + "}"
        case .array(let values): "[" + values.map(\.compactText).joined(separator: ", ") + "]"
        case .string(let value): (try? JSONValue.string(value).formatted()) ?? "\"\(value)\""
        case .number(let token): token
        case .bool(let value): value ? "true" : "false"
        case .null: "null"
        }
    }

    /// The fields of an object, nil for anything else.
    public var fields: [String: JSONValue]? { object }

    /// Whole numbers without the `.0` a `Float` prints them with: 14, not 14.0.
    public var tidied: JSONValue {
        switch self {
        case .number(let token) where token.hasSuffix(".0"): .number(String(token.dropLast(2)))
        case .object(let fields): .object(fields.mapValues(\.tidied))
        case .array(let values): .array(values.map(\.tidied))
        default: self
        }
    }
}
