import Foundation
import LavaEditorSettings
import LavaEditorSyntax
import LavaText
import LavaUI

/// What a file is written in, chosen from its extension.
///
/// Extension only, deliberately: content sniffing gets a shebang right and a
/// header file wrong, and being wrong about a file the user named `.py` is
/// worse than being plain about one they named nothing. `plain` is a real
/// answer here, not a failure — a text editor's most common document has no
/// syntax at all.
///
/// The editor's own languages are the static members; an extension can
/// declare more in its manifest (`DeclaredLanguage`, like an Emacs major
/// mode), which take the files that would otherwise be plain text. Two
/// languages are the same language when their ids are, so `switch` and `==`
/// against the static members work as they did when this was an enum.
struct Language: Hashable {
    /// The id: `swift`, `c`, `plain`, or a declared language's (`glsl`).
    /// What commands match (`"languages"`) and settings are keyed by.
    let rawValue: String
    /// What the status bar calls it.
    let title: String
    /// Set for a language an extension declared.
    let declared: DeclaredLanguage?

    private init(_ id: String, _ title: String) {
        rawValue = id
        self.title = title
        declared = nil
    }

    init(declared: DeclaredLanguage) {
        rawValue = declared.id
        title = declared.title
        self.declared = declared
    }

    static func == (a: Language, b: Language) -> Bool { a.rawValue == b.rawValue }
    func hash(into hasher: inout Hasher) { hasher.combine(rawValue) }

    static let plain = Language("plain", "Plain Text")
    static let swift = Language("swift", "Swift")
    static let c = Language("c", "C / C++")
    static let python = Language("python", "Python")
    static let javascript = Language("javascript", "JavaScript")
    static let json = Language("json", "JSON")
    static let html = Language("html", "HTML")
    static let css = Language("css", "CSS")
    static let markdown = Language("markdown", "Markdown")
    static let org = Language("org", "Org")
    static let shell = Language("shell", "Shell")
    static let yaml = Language("yaml", "YAML")
    static let toml = Language("toml", "TOML")
    static let ini = Language("ini", "INI")
    static let diff = Language("diff", "Diff")

    /// The editor's own, which a declared language may not take the id of.
    static let builtIn: [Language] = [.plain, .swift, .c, .python, .javascript, .json, .html, .css, .markdown,
                                      .org, .shell, .yaml, .toml, .ini, .diff]

    static func of(_ url: URL?) -> Language {
        // The user's or the folder's word on it comes first.
        if let url, let associated = LanguageAssociations.language(for: url) { return associated }
        let own = builtIn(url)
        // A declared language takes only what the editor would call plain.
        guard own == .plain, let url else { return own }
        return DeclaredLanguages.language(for: url) ?? fallback(url) ?? own
    }

    /// Files the editor colours as something close when no extension
    /// declares their language: a `meson.build` reads well enough as Python.
    private static func fallback(_ url: URL) -> Language? {
        url.lastPathComponent.lowercased() == "meson.build" ? .python : nil
    }

    /// The language a settings file means by `id`: an editor language's id,
    /// a common name for one (`cpp`, `typescript`, `bash`), or a declared
    /// language's. Nil for one nobody knows.
    static func named(_ id: String) -> Language? {
        let id = id.lowercased()
        if let own = builtIn.first(where: { $0.rawValue == id }) { return own }
        switch id {
        case "cpp", "c++", "objective-c", "objc", "objective-cpp": return .c
        case "typescript", "ts", "js", "jsx", "tsx", "typescriptreact", "javascriptreact": return .javascript
        case "py": return .python
        case "sh", "bash", "zsh": return .shell
        case "yml": return .yaml
        case "md": return .markdown
        case "htm", "xhtml": return .html
        case "text", "plaintext", "txt": return .plain
        case "patch", "udiff": return .diff
        default: return DeclaredLanguages.all.first { $0.rawValue == id }
        }
    }

    private static func builtIn(_ url: URL?) -> Language {
        guard let url else { return .plain }
        switch url.pathExtension.lowercased() {
        case "swift": return .swift
        case "c", "h", "cc", "cpp", "cxx", "c++", "hpp", "hh", "hxx", "ipp", "inl", "m", "mm": return .c
        case "py", "pyw": return .python
        case "js", "mjs", "cjs", "ts", "mts", "cts", "jsx", "tsx": return .javascript
        case "json": return .json
        case "html", "htm", "xhtml": return .html
        case "css": return .css
        case "md", "markdown": return .markdown
        case "org": return .org
        case "sh", "bash", "zsh", "fish": return .shell
        case "yaml", "yml": return .yaml
        case "toml": return .toml
        case "ini", "conf", "cfg", "desktop": return .ini
        case "diff", "patch", "rej": return .diff
        default:
            // Files that are known by name rather than by suffix. A Makefile
            // has no extension at all and neither does a dotfile.
            switch url.lastPathComponent.lowercased() {
            case "makefile", "dockerfile": return .shell
            case ".bashrc", ".zshrc", ".profile", ".bash_profile": return .shell
            default: return .plain
            }
        }
    }

    /// What colours a document in this language.
    ///
    /// The languages with comments and strings that span lines — Swift's
    /// nested `/* */` and `"""`, C's `/* */`, Python's `"""`, JavaScript's
    /// template strings — get `CodeLexer`, which carries that state from line
    /// to line. The rest are coloured one line at a time by `rules`, which is
    /// all YAML or an INI file needs.
    var highlighter: SyntaxHighlighter {
        // Built per call: a `CodeLexer` is a few small arrays, and a
        // highlighter is not `Sendable`, so it cannot be a shared static.
        if let declared {
            // The generation in the identity: a reloaded extension's table
            // must not be mistaken for the one cached before it.
            return SyntaxHighlighter(lexer: CodeLexer(declared.code),
                                     identity: "declared:\(declared.id):\(declared.generation)")
        }
        switch self {
        case .swift: return SyntaxHighlighter(lexer: CodeLexer(.swift), identity: "swift")
        case .c: return SyntaxHighlighter(lexer: CodeLexer(.c), identity: "c")
        case .javascript:
            return SyntaxHighlighter(lexer: CodeLexer(.javascript), identity: "javascript")
        case .python: return SyntaxHighlighter(lexer: CodeLexer(.python), identity: "python")
        case .org: return SyntaxHighlighter(lexer: OrgLexer(), identity: "org")
        case .html: return SyntaxHighlighter(lexer: HTMLLexer(), identity: "html")
        case .css: return SyntaxHighlighter(lexer: CSSLexer(), identity: "css")
        case .markdown: return SyntaxHighlighter(lexer: MarkdownLexer(), identity: "markdown")
        case .diff: return SyntaxHighlighter(lexer: DiffLexer(), identity: "diff")
        default: return SyntaxHighlighter(rules: rules)
        }
    }

    func indentationLanguageID(for url: URL?) -> String {
        guard self == .c, declared == nil else { return rawValue }
        let ext = url?.pathExtension ?? ""
        switch ext.lowercased() {
        case "m", "mm": return "objective-c"
        case "c": return ext == "C" ? "cpp" : "c"
        // Shared headers use the C++ grammar, as they do for clangd.
        default: return "cpp"
        }
    }

    /// The grammar `SyntaxDocument` parses this as, or nil for none.
    func syntaxLanguage(for url: URL?) -> SyntaxDocument.Language? {
        switch indentationLanguageID(for: url) {
        case "swift": return SyntaxDocument.hasSwiftParser ? .swift : nil
        case "python": return .python
        case "c": return .c
        case "cpp": return .cpp
        default: return nil
        }
    }

    func indentation(using syntax: SyntaxDocument, url: URL?) -> EditorIndentation {
        guard let language = syntaxLanguage(for: url) else {
            if let declared { return declared.braces ? .braces : .inherit }
            return indentationLanguageID(for: url) == "swift" ? .braces : .inherit
        }
        return .provider { request in
            syntax.indentation(for: request.editing, at: request.caret, language: language, unit: request.unit)
        }
    }

    /// Rules for `SyntaxHighlighter`, ordered by nothing — `priority` decides
    /// what wins where two match the same characters. Applied one line at a
    /// time; the languages that need more than that use `highlighter`.
    var rules: [HighlightRule] {
        switch self {
        case _ where declared != nil:
            return []
        case .plain, .org:
            return []
        case .swift:
            return Self.common(
                keywords: """
                    func|let|var|if|else|guard|return|for|while|repeat|switch|case|default|\
                    break|continue|import|struct|class|enum|protocol|extension|init|deinit|\
                    self|super|nil|true|false|try|catch|throw|throws|rethrows|async|await|\
                    public|private|internal|fileprivate|open|static|final|lazy|weak|unowned|\
                    where|as|is|in|inout|defer|typealias|associatedtype|some|any|mutating
                    """,
                lineComment: "//")
        case .c:
            return Self.common(
                keywords: """
                    auto|break|case|char|const|continue|default|do|double|else|enum|extern|\
                    float|for|goto|if|inline|int|long|register|restrict|return|short|signed|\
                    sizeof|static|struct|switch|typedef|union|unsigned|void|volatile|while|\
                    bool|true|false|nullptr|class|namespace|template|typename|public|private|\
                    protected|virtual|override|new|delete|this|using|constexpr|noexcept|auto
                    """,
                lineComment: "//",
                extra: [
                    // Preprocessor lines, which are neither keyword nor comment
                    // and read as neither without this.
                    HighlightRule(pattern: "^\\s*#\\s*\\w+", styleIndex: HighlightName.type, priority: 5)
                ])
        case .python:
            return Self.common(
                keywords: """
                    def|class|if|elif|else|for|while|break|continue|return|import|from|as|\
                    pass|raise|try|except|finally|with|lambda|global|nonlocal|assert|del|\
                    yield|and|or|not|in|is|None|True|False|async|await|self
                    """,
                lineComment: "#")
        case .javascript:
            return Self.common(
                keywords: """
                    function|const|let|var|if|else|for|while|do|break|continue|return|class|\
                    extends|new|delete|typeof|instanceof|this|super|import|export|from|default|\
                    try|catch|finally|throw|switch|case|null|undefined|true|false|async|await|\
                    yield|of|in|static|get|set
                    """,
                lineComment: "//")
        case .json:
            return [
                HighlightRule(pattern: "\"(\\\\.|[^\"\\\\])*\"\\s*:", styleIndex: HighlightName.type, priority: 3),
                HighlightRule(pattern: "\"(\\\\.|[^\"\\\\])*\"", styleIndex: HighlightName.string, priority: 2),
                HighlightRule(pattern: "\\b(true|false|null)\\b", styleIndex: HighlightName.keyword, priority: 1),
                HighlightRule(pattern: "\\b-?\\d+(\\.\\d+)?([eE][-+]?\\d+)?\\b", styleIndex: HighlightName.number),
            ]
        case .markdown:
            return [
                HighlightRule(pattern: "^#{1,6}\\s.*$", styleIndex: HighlightName.keyword, priority: 3),
                HighlightRule(pattern: "^\\s*([-*+]|\\d+\\.)\\s", styleIndex: HighlightName.type, priority: 2),
                HighlightRule(pattern: "`[^`]*`", styleIndex: HighlightName.string, priority: 2),
                HighlightRule(pattern: "\\*\\*[^*]+\\*\\*", styleIndex: HighlightName.number, priority: 1),
                HighlightRule(pattern: "^>\\s.*$", styleIndex: HighlightName.comment, priority: 1),
            ]
        case .shell:
            return Self.common(
                keywords: """
                    if|then|elif|else|fi|for|while|until|do|done|case|esac|function|return|\
                    exit|export|local|readonly|source|shift|break|continue|in|select|time
                    """,
                lineComment: "#",
                extra: [
                    HighlightRule(pattern: "\\$\\{?\\w+\\}?", styleIndex: HighlightName.type, priority: 2)
                ])
        case .yaml:
            return [
                HighlightRule(pattern: "#.*$", styleIndex: HighlightName.comment, priority: 10),
                HighlightRule(pattern: "^\\s*[-\\w.]+\\s*:", styleIndex: HighlightName.type, priority: 3),
                HighlightRule(pattern: "\"(\\\\.|[^\"\\\\])*\"|'[^']*'", styleIndex: HighlightName.string, priority: 2),
                HighlightRule(pattern: "\\b(true|false|null|yes|no)\\b", styleIndex: HighlightName.keyword, priority: 1),
                HighlightRule(pattern: "\\b-?\\d+(\\.\\d+)?\\b", styleIndex: HighlightName.number),
            ]
        case .toml, .ini:
            return [
                HighlightRule(pattern: "[#;].*$", styleIndex: HighlightName.comment, priority: 10),
                HighlightRule(pattern: "^\\s*\\[.+\\]\\s*$", styleIndex: HighlightName.keyword, priority: 4),
                HighlightRule(pattern: "^\\s*[\\w.\\-\"]+\\s*=", styleIndex: HighlightName.type, priority: 3),
                HighlightRule(pattern: "\"(\\\\.|[^\"\\\\])*\"|'[^']*'", styleIndex: HighlightName.string, priority: 2),
                HighlightRule(pattern: "\\b(true|false)\\b", styleIndex: HighlightName.keyword, priority: 1),
                HighlightRule(pattern: "\\b-?\\d+(\\.\\d+)?\\b", styleIndex: HighlightName.number),
            ]
        default:
            return []
        }
    }

    /// The shape nearly every curly-brace language shares. Only the keyword
    /// list and the comment marker actually differ, so only those are asked
    /// for — six near-identical rule arrays would drift apart the first time
    /// one of them was improved.
    private static func common(
        keywords: String, lineComment: String, extra: [HighlightRule] = []
    ) -> [HighlightRule] {
        let marker = NSRegularExpression.escapedPattern(for: lineComment)
        return [
            // Highest, because a keyword inside a comment is a comment. The
            // reverse ordering is the classic way to get `// return early`
            // half-coloured.
            HighlightRule(pattern: "\(marker).*$", styleIndex: HighlightName.comment, priority: 10),
            HighlightRule(
                pattern: "\"(\\\\.|[^\"\\\\])*\"|'(\\\\.|[^'\\\\])*'",
                styleIndex: HighlightName.string, priority: 8
            ),
            HighlightRule(pattern: "\\b(\(keywords))\\b", styleIndex: HighlightName.keyword, priority: 4),
            // Capitalised words as a stand-in for types: no rule list can know
            // what a type is, and in every language here the convention holds
            // often enough to be worth more than nothing.
            HighlightRule(pattern: "\\b[A-Z][A-Za-z0-9_]*\\b", styleIndex: HighlightName.type, priority: 2),
            HighlightRule(
                pattern: "\\b-?\\d+(\\.\\d+)?([eE][-+]?\\d+)?\\b", styleIndex: HighlightName.number, priority: 1
            ),
        ] + extra
    }

    /// Colours by `HighlightName`. Only names whose colour differs from
    /// their parent's are listed: `function.method` is `function`'s colour,
    /// `constant.builtin` is `constant`'s, and a name with nothing coloured
    /// above it — `variable`, `operator`, `punctuation` — is plain text, so
    /// that the names that do say something are not buried under the ones
    /// that do not. The names past `property` are what tree-sitter's
    /// highlight queries capture; the lexer and the language servers never
    /// produce them.
    static func codeStyle(theme: Theme) -> CodeStyle {
        if theme.inset.luminance > 0.5 {
            let keyword = Color(rgb24: 0x72_43_89)
            let number = Color(rgb24: 0x8e_47_20)
            let type = Color(rgb24: 0x23_5c_73)
            let string = Color(rgb24: 0x4b_61_31)
            let comment = Color(rgb24: 0x6b_62_54)
            let function = Color(rgb24: 0x7a_5a_12)
            let todoColor = Color(rgb24: 0xb0_35_2a)
            let doneColor = Color(rgb24: 0x3b_6e_3b)
            let pillTint = Color(rgb24: 0x20_1e_1d).opacity(0.07)
            return CodeStyle(
                text: theme.textPrimary,
                searchMatch: Color(rgb24: 0xf1_e0_ab),
                currentSearchMatch: Color(rgb24: 0xf3_c9_a5),
                colors: [
                    "keyword": keyword,
                    "string": string,
                    "comment": comment,
                    "number": number,
                    "type": type,
                    "function": function,
                    "variable.parameter": Color(rgb24: 0x9a_4a_2e),
                    "property": Color(rgb24: 0x2d_6a_5a),
                    "constant": number,
                    "escape": number,
                    "variable.builtin": keyword,
                    "constructor": type,
                    "namespace": type,
                    "attribute": type,
                    // HTML and CSS: element names, their attributes, and
                    // the angle brackets kept quiet.
                    "tag": keyword,
                    "tag.attribute": Color(rgb24: 0x2d_6a_5a),
                    "tag.delimiter": comment,
                    // A template's `{{ }}` (Mustache, Handlebars, Jinja).
                    "punctuation.special": function,
                    // Patches: what a hunk adds and removes, and its ranges.
                    "diff.plus": doneColor,
                    "diff.minus": todoColor,
                    "diff.hunk": type,
                ],
                spanStyles: [
                    "org.heading.stars": SpanStyle(color: comment.opacity(0.65), bold: true),
                    "org.heading.1": SpanStyle(color: keyword, bold: true),
                    "org.heading.2": SpanStyle(color: type, bold: true),
                    "org.heading.3": SpanStyle(color: number, bold: true),
                    "org.heading.4": SpanStyle(color: string, bold: true),
                    "org.todo": SpanStyle(color: todoColor, bold: true, background: todoColor.opacity(0.14)),
                    "org.done": SpanStyle(color: doneColor, bold: true, background: doneColor.opacity(0.14)),
                    "org.priority": SpanStyle(color: number, bold: true),
                    "org.tag": SpanStyle(color: type, background: type.opacity(0.10)),
                    "org.meta": SpanStyle(color: comment),
                    "org.drawer": SpanStyle(color: comment),
                    "org.property": SpanStyle(color: type),
                    "org.table.pipe": SpanStyle(color: comment.opacity(0.75)),
                    "org.table.rule": SpanStyle(color: comment.opacity(0.6)),
                    "org.rule": SpanStyle(color: comment.opacity(0.6)),
                    "org.list.bullet": SpanStyle(color: theme.accent, bold: true),
                    "org.checkbox.unchecked": SpanStyle(color: comment, bold: true, background: pillTint),
                    "org.checkbox.checked": SpanStyle(color: doneColor, bold: true, background: doneColor.opacity(0.14)),
                    "org.bold": SpanStyle(color: theme.textPrimary, bold: true),
                    "org.italic": SpanStyle(color: theme.textPrimary, italic: true),
                    "org.underline": SpanStyle(color: theme.textPrimary, underline: true),
                    "org.strike": SpanStyle(color: comment, strikethrough: true),
                    "org.code": SpanStyle(color: number, background: pillTint),
                    "org.code.block": SpanStyle(color: string),
                    "org.link.meta": SpanStyle(color: comment.opacity(0.65)),
                    "org.link": SpanStyle(color: type, underline: true),
                    "org.timestamp.active": SpanStyle(color: function, background: function.opacity(0.12)),
                    "org.timestamp.inactive": SpanStyle(color: comment, background: pillTint),
                    "org.quote": SpanStyle(color: comment, italic: true),
                    "diff.header": SpanStyle(color: keyword, bold: true),
                ]
            )
        }
        let keyword = Color(r: 0.78, g: 0.52, b: 0.90)
        let number = Color(r: 0.90, g: 0.68, b: 0.40)
        let type = Color(r: 0.40, g: 0.72, b: 0.92)
        let string = Color(r: 0.60, g: 0.80, b: 0.45)
        let comment = Color(r: 0.45, g: 0.50, b: 0.58)
        let function = Color(r: 0.88, g: 0.80, b: 0.52)
        let todoColor = Color(r: 0.95, g: 0.45, b: 0.42)
        let doneColor = Color(r: 0.52, g: 0.82, b: 0.52)
        let pillTint = Color(r: 1, g: 1, b: 1).opacity(0.08)
        return CodeStyle(
            text: theme.textPrimary,
            colors: [
                "keyword": keyword,
                "string": string,
                "comment": comment,
                "number": number,
                "type": type,
                "function": function,
                "variable.parameter": Color(r: 0.92, g: 0.62, b: 0.55),
                "property": Color(r: 0.55, g: 0.82, b: 0.80),
                "constant": number,
                "escape": number,
                "variable.builtin": keyword,
                "constructor": type,
                "namespace": type,
                "attribute": type,
                "tag": keyword,
                "tag.attribute": Color(r: 0.55, g: 0.82, b: 0.80),
                "tag.delimiter": comment,
                "punctuation.special": function,
                "diff.plus": doneColor,
                "diff.minus": todoColor,
                "diff.hunk": type,
            ],
            spanStyles: [
                "org.heading.stars": SpanStyle(color: comment, bold: true),
                "org.heading.1": SpanStyle(color: keyword, bold: true),
                "org.heading.2": SpanStyle(color: type, bold: true),
                "org.heading.3": SpanStyle(color: number, bold: true),
                "org.heading.4": SpanStyle(color: string, bold: true),
                "org.todo": SpanStyle(color: todoColor, bold: true, background: todoColor.opacity(0.18)),
                "org.done": SpanStyle(color: doneColor, bold: true, background: doneColor.opacity(0.18)),
                "org.priority": SpanStyle(color: number, bold: true),
                "org.tag": SpanStyle(color: type, background: type.opacity(0.14)),
                "org.meta": SpanStyle(color: comment),
                "org.drawer": SpanStyle(color: comment),
                "org.property": SpanStyle(color: type),
                "org.table.pipe": SpanStyle(color: comment),
                "org.table.rule": SpanStyle(color: comment.opacity(0.7)),
                "org.rule": SpanStyle(color: comment.opacity(0.7)),
                "org.list.bullet": SpanStyle(color: theme.accent, bold: true),
                "org.checkbox.unchecked": SpanStyle(color: comment, bold: true, background: pillTint),
                "org.checkbox.checked": SpanStyle(color: doneColor, bold: true, background: doneColor.opacity(0.18)),
                "org.bold": SpanStyle(color: theme.textPrimary, bold: true),
                "org.italic": SpanStyle(color: theme.textPrimary, italic: true),
                "org.underline": SpanStyle(color: theme.textPrimary, underline: true),
                "org.strike": SpanStyle(color: comment, strikethrough: true),
                "org.code": SpanStyle(color: number, background: pillTint),
                "org.code.block": SpanStyle(color: string),
                "org.link.meta": SpanStyle(color: comment),
                "org.link": SpanStyle(color: type, underline: true),
                "org.timestamp.active": SpanStyle(color: function, background: function.opacity(0.16)),
                "org.timestamp.inactive": SpanStyle(color: comment, background: pillTint),
                "org.quote": SpanStyle(color: comment, italic: true),
                "diff.header": SpanStyle(color: keyword, bold: true),
            ]
        )
    }
}


/// The window's `editor.fileAssociations`, as the settings last loaded had
/// them — the user's, with the open folder's or workspace's over them.
///
/// Global like `DeclaredLanguages`, because `Language.of` is asked from
/// everywhere a URL is at hand, with no session to hand.
enum LanguageAssociations {
    private static let lock = NSLock()
    nonisolated(unsafe) private static var current = FileAssociations.none

    /// Takes effect for everything asked after; returns whether it changed.
    @discardableResult
    static func install(_ associations: FileAssociations) -> Bool {
        lock.withLock {
            guard current != associations else { return false }
            current = associations
            return true
        }
    }

    /// The language id an association gives the file, exactly as written —
    /// what a language server is told it is (`cpp` stays `cpp`).
    static func languageID(for url: URL) -> String? {
        let associations = lock.withLock { current }
        guard !associations.isEmpty else { return nil }
        return associations.language(forFileName: url.lastPathComponent)?.lowercased()
    }

    static func language(for url: URL) -> Language? {
        languageID(for: url).flatMap(Language.named)
    }
}
