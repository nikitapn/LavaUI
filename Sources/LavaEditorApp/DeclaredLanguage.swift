import Foundation
import LavaText

/// A language an extension declares in its manifest — Emacs's major mode:
/// the files it takes, what the status bar calls it, how it is coloured and
/// indented. A file in it is no longer plain text; commands match it by id
/// (`"languages": ["glsl"]`), and `editor.languages.<id>` settings apply.
///
/// Colouring is `CodeLexer` over the manifest's table — keywords, comments,
/// strings, types and built-ins — the same lexer the editor's own C,
/// JavaScript and Python fall back to, so block comments and strings that
/// span lines are coloured on every line they cover.
struct DeclaredLanguage: Sendable {
    let id: String
    let title: String
    /// Lowercased, without the dot.
    let fileExtensions: [String]
    /// Whole file names, lowercased: `CMakeLists.txt`.
    let fileNames: [String]
    let code: CodeLanguage
    /// Indent after `{`, outdent at `}`.
    let braces: Bool
    /// The extension that declared it.
    let extensionID: String
    /// Bumped each time the catalog is read, so a reloaded table is not
    /// mistaken for the old one by the highlighting caches.
    let generation: Int
}

/// The `languages` entry of a manifest.
struct LanguageManifest: Decodable {
    struct StringForm: Decodable {
        let open: String
        let close: String
        let multiline: Bool?
        let escapes: Bool?
    }

    let id: String
    let title: String
    let fileExtensions: [String]?
    let fileNames: [String]?
    let lineComment: String?
    /// `["/*", "*/"]`.
    let blockComment: [String]?
    let nestedComments: Bool?
    /// Defaults to `"…"` and `'…'` with backslash escapes.
    let strings: [StringForm]?
    /// A `#` first on a line colours the directive.
    let preprocessor: Bool?
    let keywords: [String]?
    let types: [String]?
    let builtinFunctions: [String]?
    let builtinVariables: [String]?
    /// Words starting with a capital read as types. Default false: a
    /// language that wants it says so.
    let capitalizedAreTypes: Bool?
    /// `"braces"`, or `"inherit"` (keep the line's indentation; the default).
    let indentation: String?
    /// Characters that continue a word, as one string: `"/.-"` reads
    /// `include/a.hpp` as one word, so the `include` in it is not coloured.
    let wordCharacters: String?

    func validate(extensionID: String, generation: Int) throws -> DeclaredLanguage {
        func fail(_ message: String) -> Error { SelectionExtension.Failure(message: "language \(id): \(message)") }
        guard !id.isEmpty, id.utf8.allSatisfy({ (97...122).contains($0) || (48...57).contains($0) || [45, 46, 95].contains($0) })
        else { throw fail("an id is lowercase letters, digits, '-', '.' and '_'.") }
        guard !Language.builtIn.contains(where: { $0.rawValue == id }) else {
            throw fail("the editor has a language of that id already.")
        }
        guard !title.trimmingCharacters(in: .whitespaces).isEmpty else { throw fail("it needs a title.") }
        let suffixes = (fileExtensions ?? []).map { $0.lowercased().trimmingCharacters(in: CharacterSet(charactersIn: ".")) }
        let names = (fileNames ?? []).map { $0.lowercased() }
        guard !(suffixes + names).isEmpty, !suffixes.contains(""), !names.contains(""),
              !(suffixes + names).contains(where: { $0.contains("/") })
        else { throw fail("it takes at least one file extension or file name.") }
        if let blockComment, blockComment.count != 2 || blockComment.contains("") {
            throw fail("blockComment is two strings, the opener and the closer.")
        }
        if let lineComment, lineComment.isEmpty { throw fail("lineComment is empty.") }
        let forms = (strings ?? [StringForm(open: "\"", close: "\"", multiline: nil, escapes: nil),
                                 StringForm(open: "'", close: "'", multiline: nil, escapes: nil)])
        guard forms.allSatisfy({ !$0.open.isEmpty && !$0.close.isEmpty }) else { throw fail("a string has empty delimiters.") }
        switch indentation {
        case nil, "braces", "inherit": break
        default: throw fail("indentation is \"braces\" or \"inherit\".")
        }
        let joining = Set(wordCharacters ?? "")
        guard joining.allSatisfy({ !$0.isWhitespace && !"\"'()[]{}#;,".contains($0) }) else {
            throw fail("wordCharacters may not hold spaces, quotes, brackets, '#', ';' or ','.")
        }
        let words = [keywords, types, builtinFunctions, builtinVariables].map { $0 ?? [] }
        guard words.joined().count <= 5000, words.joined().allSatisfy({ !$0.isEmpty && $0.count <= 64 }) else {
            throw fail("keywords, types and built-ins are at most 5,000 words of up to 64 characters.")
        }
        let code = CodeLanguage(
            keywords: Set(words[0]), lineComments: lineComment.map { [$0] } ?? [],
            blockComment: blockComment.map { ($0[0], $0[1]) }, nestedComments: nestedComments ?? false,
            // Longer openers first, as `CodeLanguage.strings` needs.
            strings: forms.sorted { $0.open.count > $1.open.count }.map {
                CodeLanguage.StringForm($0.open, $0.close, multiline: $0.multiline ?? false, escapes: $0.escapes ?? true)
            },
            preprocessor: preprocessor ?? false, capitalizedAreTypes: capitalizedAreTypes ?? false,
            types: Set(words[1]), builtinFunctions: Set(words[2]), builtinVariables: Set(words[3]),
            wordCharacters: joining
        )
        return DeclaredLanguage(id: id, title: title, fileExtensions: suffixes, fileNames: names, code: code,
                                braces: indentation == "braces", extensionID: extensionID, generation: generation)
    }
}

/// The languages installed extensions declare, for `Language.of`, which is
/// asked from everywhere — diffs, the source-control panel, previews — with
/// no session at hand. Replaced whole when the catalog is read.
enum DeclaredLanguages {
    private static let lock = NSLock()
    nonisolated(unsafe) private static var byExtension: [String: Language] = [:]
    nonisolated(unsafe) private static var byName: [String: Language] = [:]
    nonisolated(unsafe) private static var generation = 0

    static func nextGeneration() -> Int {
        lock.withLock {
            generation += 1
            return generation
        }
    }

    static func install(_ languages: [DeclaredLanguage]) {
        var suffixes: [String: Language] = [:], names: [String: Language] = [:]
        // The first declared wins a suffix two claim; the catalog is read in
        // folder order, and says which one lost.
        for declared in languages {
            let language = Language(declared: declared)
            for suffix in declared.fileExtensions where suffixes[suffix] == nil { suffixes[suffix] = language }
            for name in declared.fileNames where names[name] == nil { names[name] = language }
        }
        lock.withLock {
            byExtension = suffixes
            byName = names
        }
    }

    static func language(for url: URL) -> Language? {
        let name = url.lastPathComponent.lowercased()
        let suffix = url.pathExtension.lowercased()
        return lock.withLock { byName[name] ?? (suffix.isEmpty ? nil : byExtension[suffix]) }
    }

    /// Every declared language, by id.
    static var all: [Language] {
        lock.withLock {
            var seen = Set<String>()
            return (Array(byName.values) + Array(byExtension.values))
                .filter { seen.insert($0.rawValue).inserted }
                .sorted { $0.rawValue < $1.rawValue }
        }
    }
}
