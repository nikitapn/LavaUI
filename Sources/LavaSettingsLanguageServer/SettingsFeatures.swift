import Foundation
import LavaEditorSettings

/// What the settings files' server knows beyond the file itself: the other
/// settings file, as last read, and what is installed. The editor hands a
/// fresh one over whenever settings or extensions are read again.
public struct SettingsServerContext: Sendable {
    /// An extension's settings, as its manifest declares them.
    public struct ExtensionSettings: Sendable {
        public struct Setting: Sendable {
            public var key: String
            /// "string", "number", "boolean", "array" or "object".
            public var type: String
            public var title: String?
            public var description: String?
            public var defaultValue: JSONValue?
            /// "user" or "folder": the only file that may set it. Nil for both.
            public var scope: String?

            public init(key: String, type: String, title: String? = nil, description: String? = nil,
                        defaultValue: JSONValue? = nil, scope: String? = nil) {
                self.key = key
                self.type = type
                self.title = title
                self.description = description
                self.defaultValue = defaultValue
                self.scope = scope
            }
        }

        public var id: String
        public var name: String
        public var settings: [Setting]

        public init(id: String, name: String, settings: [Setting]) {
            self.id = id
            self.name = name
            self.settings = settings
        }
    }

    public var userFile: URL
    /// The open folder's `.lava/settings.json`, if a folder is open.
    public var folderFile: URL?
    public var userDocument: SettingsDocument?
    public var folderDocument: SettingsDocument?
    public var extensions: [ExtensionSettings]
    /// Language ids, for `editor.languages` and a server's `languages`.
    public var languageIDs: [String]
    public var fontFamilies: [String]

    public init(userFile: URL, folderFile: URL? = nil, userDocument: SettingsDocument? = nil,
                folderDocument: SettingsDocument? = nil, extensions: [ExtensionSettings] = [],
                languageIDs: [String] = [], fontFamilies: [String] = []) {
        self.userFile = userFile
        self.folderFile = folderFile
        self.userDocument = userDocument
        self.folderDocument = folderDocument
        self.extensions = extensions
        self.languageIDs = languageIDs
        self.fontFamilies = fontFamilies
    }

    /// Which of the two files `path` is, or nil for neither.
    public func kind(of path: String) -> SettingsFileKind? {
        if path == userFile.standardizedFileURL.path { return .user }
        if path == folderFile?.standardizedFileURL.path || path.hasSuffix("/.lava/settings.json") { return .folder }
        return nil
    }
}

public enum SettingsFileKind: Sendable { case user, folder }

/// A completion as the features make it: byte ranges, not protocol positions.
struct SettingsCompletion: Equatable {
    enum Kind { case property, value, keyword }
    var label: String
    var kind: Kind
    var detail: String?
    var documentation: String?
    /// Snippet text (`$0` for the caret) replacing `replace`.
    var snippet: String
    var replace: Range<Int>
}

struct SettingsProblem: Equatable {
    var bytes: Range<Int>
    var isError: Bool
    var message: String
}

/// The settings files' language features, as pure functions of the text.
struct SettingsFeatures {
    let context: SettingsServerContext
    let kind: SettingsFileKind
    let file: URL

    // MARK: Completion

    func completions(in text: String, at offset: Int) -> [SettingsCompletion] {
        let cursor = SettingsCursor.at(offset, in: text)
        switch cursor.place {
        case .none: return []
        case .key(_, let token, let hasColon, _):
            return keys(at: cursor.path, excluding: cursor.siblings).map { candidate in
                let name = Self.escaped(Self.jsonString(candidate.name))
                let snippet = hasColon ? name : name + ": " + candidate.valueSnippet
                return SettingsCompletion(label: candidate.name, kind: .property, detail: candidate.detail,
                                          documentation: candidate.documentation, snippet: snippet, replace: token)
            }
        case .value(_, let token, let inString, let contents, _):
            return values(at: cursor.path, inArray: cursor.inArray).compactMap { value in
                if inString {
                    guard case .string(let string) = value.json, let contents else { return nil }
                    let inner = Self.jsonString(string).dropFirst().dropLast()
                    return SettingsCompletion(label: string, kind: .value, detail: value.detail, documentation: nil,
                                              snippet: Self.escaped(String(inner)), replace: contents)
                }
                return SettingsCompletion(label: value.json.compactText, kind: value.isKeyword ? .keyword : .value,
                                          detail: value.detail, documentation: nil,
                                          snippet: Self.escaped(value.json.compactText), replace: token)
            }
        }
    }

    private struct KeyCandidate {
        var name: String
        var detail: String?
        var documentation: String?
        var valueSnippet: String
    }

    /// The keys an object at `path` may have, best first.
    private func keys(at path: [String], excluding present: Set<String>) -> [KeyCandidate] {
        var out: [KeyCandidate] = []
        if path.isEmpty {
            for key in ["editor", "lsp", "extensions"] {
                out.append(schemaKey(path + [key]))
            }
        } else if path.first == "extensions" {
            if path.count == 1 {
                for ext in context.extensions where !ext.settings.isEmpty {
                    out.append(KeyCandidate(name: ext.id, detail: ext.name,
                                            documentation: "Settings of the \(ext.name) extension.",
                                            valueSnippet: "{$0}"))
                }
            } else if path.count == 2, let ext = context.extensions.first(where: { $0.id == path[1] }) {
                for setting in ext.settings where allowed(scope: setting.scope) {
                    out.append(KeyCandidate(
                        name: setting.key, detail: setting.title ?? setting.type,
                        documentation: setting.description,
                        valueSnippet: Self.valueSnippet(type: setting.type, default: setting.defaultValue)))
                }
            }
        } else if SettingsSchema.entry(at: path + ["*"]) != nil {
            // A name the user picks: language ids, or servers.
            for name in names(under: path) {
                var candidate = schemaKey(path + [name])
                candidate.name = name
                out.append(candidate)
            }
        } else {
            for entry in SettingsSchema.children(of: path) where kind == .user || entry.folderMaySet {
                out.append(schemaKey(path + [entry.path.last!]))
            }
            // Under a server's name, the schema says `*`.
            if path.count == 3, path[0] == "lsp", path[1] == "servers" {
                for entry in SettingsSchema.children(of: ["lsp", "servers", "*"])
                where kind == .user || entry.folderMaySet {
                    out.append(schemaKey(path + [entry.path.last!]))
                }
            }
        }
        return out.filter { !present.contains($0.name) }
    }

    private func schemaKey(_ path: [String]) -> KeyCandidate {
        let entry = SettingsSchema.entry(at: path)
        let defaultValue = SettingsSchema.defaultValue(at: path)
        var detail = entry?.kind.noun
        if let constraint = entry?.constraint { detail = (detail ?? "") + ", " + constraint }
        let snippet: String
        switch entry?.kind {
        case .object, nil: snippet = "{$0}"
        case .stringArray:
            if let defaultValue, case .array(let values) = defaultValue, !values.isEmpty {
                snippet = Self.escaped(defaultValue.compactText) + "$0"
            } else {
                snippet = "[$0]"
            }
        case .string: snippet = Self.valueSnippet(type: "string", default: defaultValue)
        default: snippet = defaultValue.map { Self.escaped($0.compactText) + "$0" } ?? "$0"
        }
        return KeyCandidate(name: path.last ?? "", detail: detail, documentation: entry?.summary,
                            valueSnippet: snippet)
    }

    /// Names a `*` stands for under `path`.
    private func names(under path: [String]) -> [String] {
        switch path {
        case ["editor", "languages"]: return context.languageIDs.sorted()
        case ["lsp", "servers"]:
            var names = Set(EditorSettings.builtInServers)
            if case .object(let servers)? = Self.node(context.userDocument?.value, at: ["lsp", "servers"]) {
                names.formUnion(servers.keys)
            }
            if kind == .user, case .object(let servers)? = Self.node(context.folderDocument?.value, at: ["lsp", "servers"]) {
                names.formUnion(servers.keys)
            }
            return names.sorted()
        default: return []
        }
    }

    private func allowed(scope: String?) -> Bool {
        switch scope {
        case "user": kind == .user
        case "folder": kind == .folder
        default: true
        }
    }

    private struct ValueCandidate {
        var json: JSONValue
        var detail: String?
        var isKeyword = false
    }

    private func values(at path: [String], inArray: Bool) -> [ValueCandidate] {
        if inArray {
            if path.count == 4, path[0] == "lsp", path[1] == "servers", path[3] == "languages" {
                return context.languageIDs.sorted().map { ValueCandidate(json: .string($0), detail: "language") }
            }
            return []
        }
        let type: String?
        if path.first == "extensions", path.count == 3,
           let setting = context.extensions.first(where: { $0.id == path[1] })?.settings.first(where: { $0.key == path[2] }) {
            type = setting.type
        } else {
            type = SettingsSchema.entry(at: path)?.kind.rawValue
        }
        if type == "boolean" {
            return [ValueCandidate(json: .bool(true), isKeyword: true), ValueCandidate(json: .bool(false), isKeyword: true)]
        }
        if path.count == 3, path[0] == "editor", path[1] == "fileAssociations" {
            return context.languageIDs.sorted().map { ValueCandidate(json: .string($0), detail: "language") }
        }
        if path == ["editor", "fontFamily"] {
            return context.fontFamilies.map { ValueCandidate(json: .string($0), detail: "font") }
        }
        return []
    }

    // MARK: Hover

    /// What the key or value at `offset` is: Markdown, and the bytes it is about.
    func hover(in text: String, at offset: Int) -> (markdown: String, bytes: Range<Int>)? {
        let cursor = SettingsCursor.at(offset, in: text)
        let path: [String]
        let bytes: Range<Int>
        switch cursor.place {
        case .key(_, let token, _, let full) where !full.isEmpty:
            path = cursor.path + [full]
            bytes = token
        case .value(_, let token, _, _, _) where !cursor.inArray:
            path = cursor.path
            bytes = token
        default:
            return nil
        }
        guard let description = describe(path, buffer: text) else { return nil }
        return (description, bytes)
    }

    private func describe(_ path: [String], buffer: String) -> String? {
        let name = path.joined(separator: ".")
        var lines: [String] = []
        if path.first == "extensions", path.count == 3,
           let ext = context.extensions.first(where: { $0.id == path[1] }),
           let setting = ext.settings.first(where: { $0.key == path[2] }) {
            lines.append("**\(name)** · \(setting.type)" + (setting.title.map { " — \($0)" } ?? ""))
            if let description = setting.description { lines.append(description) }
            lines.append("From the \(ext.name) extension"
                         + (setting.scope.map { ", set only in the \($0 == "user" ? "user" : "folder") file" } ?? "") + ".")
            if let value = setting.defaultValue { lines.append("Default: `\(value.compactText)`") }
        } else if let entry = SettingsSchema.entry(at: path) {
            lines.append("**\(name)** · \(entry.kind.noun)" + (entry.constraint.map { ", \($0)" } ?? ""))
            lines.append(entry.summary)
            if !entry.folderMaySet {
                lines.append("Only from your own settings file: a folder's is not trusted to name a program.")
            }
            if let value = SettingsSchema.defaultValue(at: path), entry.kind != .object {
                lines.append("Default: `\(value.compactText)`")
            }
        } else {
            return nil
        }
        if let effect = inEffect(path, buffer: buffer) { lines.append(effect) }
        return lines.joined(separator: "\n\n")
    }

    /// The value the editor would use with this buffer saved, and where it
    /// comes from.
    private func inEffect(_ path: [String], buffer: String) -> String? {
        let mine = try? SettingsDocument.parse(Data(buffer.utf8), at: file)
        let user = kind == .user ? mine : context.userDocument
        let folder = kind == .folder ? mine : context.folderDocument
        let settings = EditorSettings(user: user, folder: folder)
        guard let value = Self.node(settings.value, at: path)?.tidied, let origin = settings.origin(at: path)
        else { return nil }
        if case .object = value { return nil }
        func name(_ layer: SettingsLayer) -> String {
            switch layer {
            case .defaults: "the default"
            case .user: kind == .user ? "this file" : "your editor.json"
            case .folder: kind == .folder ? "this file" : "the folder's .lava/settings.json"
            }
        }
        // Set, but not to anything the editor takes: it falls back, and
        // the card should say why the value written is not the one used.
        if let configured = settings.configuredOrigin(at: path), configured.layer != origin.layer,
           configured.layer != .defaults {
            return "In effect: `\(value.compactText)`, \(name(origin.layer)): the value in "
                + "\(name(configured.layer)) is not one it takes."
        }
        return "In effect: `\(value.compactText)`, from \(name(origin.layer))."
    }

    // MARK: Problems

    /// What the editor would say about the file with this text: a parse
    /// error, or what its settings check finds in this file.
    func problems(in text: String) -> [SettingsProblem] {
        let bytes = Array(text.utf8)
        let document: SettingsDocument
        do {
            document = try SettingsDocument.parse(Data(bytes), at: file)
        } catch let diagnostic as SettingsDiagnostic {
            return [problem(diagnostic, bytes: bytes)]
        } catch {
            return [SettingsProblem(bytes: 0..<0, isError: true, message: error.localizedDescription)]
        }
        let settings = kind == .user
            ? EditorSettings(user: document, folder: context.folderDocument)
            : EditorSettings(user: context.userDocument, folder: document)
        return settings.diagnostics
            .filter { $0.location.file.standardizedFileURL.path == file.standardizedFileURL.path }
            .map { problem($0, bytes: bytes) }
    }

    private func problem(_ diagnostic: SettingsDiagnostic, bytes: [UInt8]) -> SettingsProblem {
        let start = Self.offset(line: diagnostic.location.line, column: diagnostic.location.column, in: bytes)
        return SettingsProblem(bytes: start..<Self.tokenEnd(from: start, in: bytes),
                               isError: diagnostic.severity == .error, message: diagnostic.message)
    }

    // MARK: Helpers

    /// The byte offset of a 1-based line and column, the column counting
    /// Unicode scalars as the settings parser does.
    static func offset(line: Int, column: Int, in bytes: [UInt8]) -> Int {
        var i = 0, currentLine = 1
        while currentLine < line, i < bytes.count {
            if bytes[i] == 0x0A { currentLine += 1 }
            i += 1
        }
        var scalars = 1
        while scalars < column, i < bytes.count, bytes[i] != 0x0A {
            i += 1
            while i < bytes.count, bytes[i] & 0xC0 == 0x80 { i += 1 }
            scalars += 1
        }
        return i
    }

    /// The end of the token starting at `start`: a whole string, or up to
    /// the next delimiter.
    static func tokenEnd(from start: Int, in bytes: [UInt8]) -> Int {
        guard start < bytes.count else { return start }
        var i = start
        if bytes[i] == 0x22 {
            i += 1
            while i < bytes.count, bytes[i] != 0x22, bytes[i] != 0x0A {
                if bytes[i] == 0x5C { i += 1 }
                i += 1
            }
            return min(bytes.count, i + 1)
        }
        if bytes[i] == 0x7B || bytes[i] == 0x5B { return i + 1 }
        while i < bytes.count, ![0x2C, 0x7D, 0x5D, 0x0A, 0x20, 0x09].contains(bytes[i]) { i += 1 }
        return max(i, start + 1)
    }

    static func node(_ value: JSONValue?, at path: [String]) -> JSONValue? {
        var node = value
        for key in path {
            guard case .object(let fields)? = node else { return nil }
            node = fields[key]
        }
        return node
    }

    static func jsonString(_ string: String) -> String { JSONValue.string(string).compactText }

    /// Literal text for a snippet: `$`, `}` and `\` taken as themselves.
    static func escaped(_ text: String) -> String {
        var out = ""
        for character in text {
            if character == "$" || character == "}" || character == "\\" { out.append("\\") }
            out.append(character)
        }
        return out
    }

    static func valueSnippet(type: String, default value: JSONValue?) -> String {
        switch type {
        case "string":
            if case .string(let string)? = value {
                return "\"" + escaped(String(jsonString(string).dropFirst().dropLast())) + "$0\""
            }
            return "\"$0\""
        case "array": return value.map { escaped($0.compactText) + "$0" } ?? "[$0]"
        case "object": return value.map { escaped($0.compactText) + "$0" } ?? "{$0}"
        default: return value.map { escaped($0.compactText) + "$0" } ?? "$0"
        }
    }
}
