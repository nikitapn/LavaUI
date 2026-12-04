// Lightweight GLSL lexical & structural analyzer: #include directives,
// top-level definitions (structs, functions, macros, globals/uniforms),
// go-to-definition lookup, and semantic tokens (user types, user functions,
// macros, non-swizzle struct fields). Stdlib only: checked natively by
// `./check.sh` and compiled into the WASI model unchanged.

public struct GLSLInclude: Equatable, Sendable {
    /// The path written inside `"..."` or `<...>`.
    public var path: String
    /// UTF-8 byte range of the quoted path (including quotes) for hit-testing.
    public var pathBytes: Range<Int>
    /// UTF-8 byte range of the `#include` directive line.
    public var lineBytes: Range<Int>

    public init(path: String, pathBytes: Range<Int>, lineBytes: Range<Int>) {
        self.path = path
        self.pathBytes = pathBytes
        self.lineBytes = lineBytes
    }
}

public struct GLSLSymbol: Equatable, Sendable {
    public enum Kind: Equatable, Sendable {
        case type
        case function
        case macro
        case variable
    }

    public var name: String
    public var kind: Kind
    /// UTF-8 byte range of the symbol's name at its declaration/definition.
    public var nameBytes: Range<Int>
    /// True for a function body (`{`) or full struct definition, false for a
    /// forward declaration (`;`).
    public var isDefinition: Bool

    public init(name: String, kind: Kind, nameBytes: Range<Int>, isDefinition: Bool = true) {
        self.name = name
        self.kind = kind
        self.nameBytes = nameBytes
        self.isDefinition = isDefinition
    }
}

public enum GLSLSemanticKind: Int, CaseIterable, Sendable {
    case type = 0
    case function = 1
    case property = 2
    case macro = 3

    /// Legend order matching `LavaEditorApp`'s `semanticStyle`.
    public static let legend: [String] = ["type", "function", "property", "macro"]
}

public struct GLSLSemanticToken: Equatable, Sendable {
    public var bytes: Range<Int>
    public var kind: GLSLSemanticKind

    public init(bytes: Range<Int>, kind: GLSLSemanticKind) {
        self.bytes = bytes
        self.kind = kind
    }
}

public enum GLSLDefinitionQuery: Equatable, Sendable {
    case include(path: String)
    case symbol(name: String)
}

public struct GLSLDocumentIndex: Sendable {
    public let includes: [GLSLInclude]
    public let symbols: [GLSLSymbol]
    public let userTypes: Set<String>
    public let macros: Set<String>
    fileprivate let tokens: [GLSLToken]

    /// Looks up definitions matching `name`, preferring full definitions over
    /// forward declarations.
    public func definitions(named name: String) -> [GLSLSymbol] {
        let matches = symbols.filter { $0.name == name }
        let full = matches.filter(\.isDefinition)
        return full.isEmpty ? matches : full
    }

    /// What a go-to-definition request at UTF-8 byte `offset` is asking about.
    public func query(at offset: Int, in text: String) -> GLSLDefinitionQuery? {
        for inc in includes {
            if inc.lineBytes.contains(offset) || offset == inc.lineBytes.upperBound {
                return .include(path: inc.path)
            }
        }
        guard let (word, _, _) = identifier(at: offset, in: text) else { return nil }
        return .symbol(name: word)
    }

    /// Semantic tokens for this document. Pass `extraTypes` and `extraMacros`
    /// collected from `#include`d files so types/macros from headers colour too.
    public func semanticTokens(extraTypes: Set<String> = [], extraMacros: Set<String> = []) -> [GLSLSemanticToken] {
        let allTypes = userTypes.union(extraTypes)
        let allMacros = macros.union(extraMacros)
        var result: [GLSLSemanticToken] = []
        result.reserveCapacity(tokens.count / 4)

        for i in 0..<tokens.count {
            guard case .ident(let name) = tokens[i].kind else { continue }
            let range = tokens[i].bytes

            // After `.`: member access. Skip 1-4 char GLSL vector swizzles.
            if i > 0, case .punct(0x2E) = tokens[i - 1].kind {
                let isCall = i + 1 < tokens.count && tokens[i + 1].isPunct(0x28) // '('
                if !isCall && !isGLSLSwizzle(name) {
                    result.append(GLSLSemanticToken(bytes: range, kind: .property))
                }
                continue
            }

            if allMacros.contains(name) {
                result.append(GLSLSemanticToken(bytes: range, kind: .macro))
                continue
            }

            if allTypes.contains(name) {
                result.append(GLSLSemanticToken(bytes: range, kind: .type))
                continue
            }

            // Function declaration or call: `ident(` where `ident` is not a
            // keyword or built-in (CodeLexer already colours built-in types
            // and functions distinctly).
            if i + 1 < tokens.count, tokens[i + 1].isPunct(0x28),
               !glslKeywords.contains(name), builtinDoc(for: name) == nil {
                result.append(GLSLSemanticToken(bytes: range, kind: .function))
            }
        }
        return result
    }
}

/// Parses `text` into an index of `#include`s, top-level symbols, and tokens.
public func analyzeGLSL(_ text: String) -> GLSLDocumentIndex {
    let bytes = Array(text.utf8)
    var includes: [GLSLInclude] = []
    var symbols: [GLSLSymbol] = []
    var userTypes: Set<String> = []
    var macros: Set<String> = []
    var tokens: [GLSLToken] = []

    var i = 0
    var atLineStart = true
    let count = bytes.count

    while i < count {
        let b = bytes[i]

        // Newline
        if b == 0x0A {
            atLineStart = true
            i += 1
            continue
        }
        // Horizontal whitespace
        if b == 0x20 || b == 0x09 || b == 0x0D {
            i += 1
            continue
        }

        // Line comment
        if b == 0x2F, i + 1 < count, bytes[i + 1] == 0x2F {
            i += 2
            while i < count, bytes[i] != 0x0A { i += 1 }
            continue
        }
        // Block comment
        if b == 0x2F, i + 1 < count, bytes[i + 1] == 0x2A {
            i += 2
            while i + 1 < count, !(bytes[i] == 0x2A && bytes[i + 1] == 0x2F) { i += 1 }
            i = min(count, i + 2)
            continue
        }

        // Preprocessor directive at line start
        if b == 0x23, atLineStart {
            let lineStart = i
            var lineEnd = i + 1
            while lineEnd < count {
                if bytes[lineEnd] == 0x0A {
                    // Line continuation `\` before newline
                    if lineEnd > lineStart, bytes[lineEnd - 1] == 0x5C {
                        lineEnd += 1
                        continue
                    }
                    break
                }
                lineEnd += 1
            }
            parsePreprocessor(
                bytes: bytes, start: lineStart, end: lineEnd,
                includes: &includes, symbols: &symbols, macros: &macros, tokens: &tokens
            )
            i = lineEnd
            atLineStart = false
            continue
        }

        atLineStart = false

        // String literal
        if b == 0x22 {
            let start = i
            i += 1
            while i < count, bytes[i] != 0x22, bytes[i] != 0x0A {
                if bytes[i] == 0x5C, i + 1 < count { i += 2 } else { i += 1 }
            }
            if i < count, bytes[i] == 0x22 { i += 1 }
            tokens.append(GLSLToken(kind: .other, bytes: start..<i))
            continue
        }

        // Identifier
        if isIdentStart(b) {
            let start = i
            i += 1
            while i < count, isIdentBody(bytes[i]) { i += 1 }
            let word = String(decoding: bytes[start..<i], as: UTF8.self)
            tokens.append(GLSLToken(kind: .ident(word), bytes: start..<i))
            continue
        }

        // Number
        if (0x30...0x39).contains(b) {
            let start = i
            i += 1
            while i < count, isIdentBody(bytes[i]) || bytes[i] == 0x2E { i += 1 }
            tokens.append(GLSLToken(kind: .other, bytes: start..<i))
            continue
        }

        // Single-byte punctuation
        tokens.append(GLSLToken(kind: .punct(b), bytes: i..<(i + 1)))
        i += 1
    }

    extractTopLevelSymbols(tokens: tokens, symbols: &symbols, userTypes: &userTypes)
    return GLSLDocumentIndex(
        includes: includes, symbols: symbols, userTypes: userTypes, macros: macros, tokens: tokens
    )
}

/// Resolves an `#include` path relative to `documentPath` (falling back to
/// `workspaceRoot` if needed). Pure string path manipulation (no Foundation).
public func resolveGLSLIncludePath(_ includePath: String, relativeTo documentPath: String) -> String {
    if includePath.hasPrefix("/") { return normalizePath(includePath) }
    let dir: String
    if let slash = documentPath.lastIndex(of: "/") {
        dir = String(documentPath[..<slash])
    } else {
        dir = ""
    }
    let joined = dir.isEmpty ? includePath : dir + "/" + includePath
    return normalizePath(joined)
}

private func normalizePath(_ path: String) -> String {
    let absolute = path.hasPrefix("/")
    var parts: [Substring] = []
    for part in path.split(separator: "/") {
        if part == "." || part.isEmpty { continue }
        if part == ".." {
            if !parts.isEmpty && parts.last != ".." {
                parts.removeLast()
            } else if !absolute {
                parts.append("..")
            }
        } else {
            parts.append(part)
        }
    }
    return (absolute ? "/" : "") + parts.joined(separator: "/")
}

// MARK: - Lexer internals

fileprivate struct GLSLToken: Sendable {
    enum Kind: Sendable {
        case ident(String)
        case punct(UInt8)
        case other
    }
    var kind: Kind
    var bytes: Range<Int>

    func isPunct(_ byte: UInt8) -> Bool {
        if case .punct(let b) = kind { return b == byte }
        return false
    }
}

private func isIdentStart(_ b: UInt8) -> Bool {
    (0x41...0x5A).contains(b) || (0x61...0x7A).contains(b) || b == 0x5F
}

private func isIdentBody(_ b: UInt8) -> Bool {
    isIdentStart(b) || (0x30...0x39).contains(b)
}

private func isGLSLSwizzle(_ name: String) -> Bool {
    let count = name.utf8.count
    guard count >= 1 && count <= 4 else { return false }
    let bytes = Array(name.utf8)
    let xyzw: Set<UInt8> = [0x78, 0x79, 0x7A, 0x77] // x y z w
    let rgba: Set<UInt8> = [0x72, 0x67, 0x62, 0x61] // r g b a
    let stpq: Set<UInt8> = [0x73, 0x74, 0x70, 0x71] // s t p q
    return bytes.allSatisfy(xyzw.contains)
        || bytes.allSatisfy(rgba.contains)
        || bytes.allSatisfy(stpq.contains)
}

private func parsePreprocessor(
    bytes: [UInt8], start: Int, end: Int,
    includes: inout [GLSLInclude], symbols: inout [GLSLSymbol],
    macros: inout Set<String>, tokens: inout [GLSLToken]
) {
    var p = start + 1 // past '#'
    while p < end, bytes[p] == 0x20 || bytes[p] == 0x09 { p += 1 }
    let kwStart = p
    while p < end, isIdentBody(bytes[p]) { p += 1 }
    let directive = String(decoding: bytes[kwStart..<p], as: UTF8.self)
    while p < end, bytes[p] == 0x20 || bytes[p] == 0x09 { p += 1 }

    if directive == "include", p < end {
        let open = bytes[p]
        let close: UInt8 = open == 0x22 ? 0x22 : (open == 0x3C ? 0x3E : 0)
        if close != 0 {
            let qStart = p
            p += 1
            let pathStart = p
            while p < end, bytes[p] != close { p += 1 }
            if p < end {
                let path = String(decoding: bytes[pathStart..<p], as: UTF8.self)
                if !path.isEmpty {
                    includes.append(GLSLInclude(path: path, pathBytes: qStart..<(p + 1), lineBytes: start..<end))
                }
            }
        }
    } else if directive == "define", p < end, isIdentStart(bytes[p]) {
        let nameStart = p
        while p < end, isIdentBody(bytes[p]) { p += 1 }
        let name = String(decoding: bytes[nameStart..<p], as: UTF8.self)
        macros.insert(name)
        symbols.append(GLSLSymbol(name: name, kind: .macro, nameBytes: nameStart..<p, isDefinition: true))
        tokens.append(GLSLToken(kind: .ident(name), bytes: nameStart..<p))
    }
}

private func extractTopLevelSymbols(
    tokens: [GLSLToken], symbols: inout [GLSLSymbol], userTypes: inout Set<String>
) {
    var braceDepth = 0
    var parenDepth = 0
    var i = 0
    let n = tokens.count

    while i < n {
        let tok = tokens[i]

        if tok.isPunct(0x7B) { // '{'
            braceDepth += 1
            i += 1
            continue
        }
        if tok.isPunct(0x7D) { // '}'
            braceDepth = max(0, braceDepth - 1)
            i += 1
            continue
        }
        if tok.isPunct(0x28) { // '('
            parenDepth += 1
            i += 1
            continue
        }
        if tok.isPunct(0x29) { // ')'
            parenDepth = max(0, parenDepth - 1)
            i += 1
            continue
        }

        guard braceDepth == 0, parenDepth == 0 else {
            i += 1
            continue
        }

        // `struct Name { ... }`
        if case .ident("struct") = tok.kind, i + 1 < n, case .ident(let name) = tokens[i + 1].kind {
            let nameRange = tokens[i + 1].bytes
            var j = i + 2
            let isDef = j < n && tokens[j].isPunct(0x7B)
            userTypes.insert(name)
            symbols.append(GLSLSymbol(name: name, kind: .type, nameBytes: nameRange, isDefinition: isDef))
            if isDef {
                // Skip struct body to matching '}' and capture optional trailing instance variable.
                j = skipBalanced(tokens, from: j, open: 0x7B, close: 0x7D)
                if j < n, case .ident(let varName) = tokens[j].kind {
                    symbols.append(GLSLSymbol(name: varName, kind: .variable, nameBytes: tokens[j].bytes))
                }
                i = j
                continue
            }
            i += 2
            continue
        }

        // Interface block: `(uniform|buffer|in|out) BlockName { ... } instanceName?;`
        if case .ident(let qual) = tok.kind, ["uniform", "buffer", "in", "out"].contains(qual),
           i + 2 < n, case .ident(let blockName) = tokens[i + 1].kind, tokens[i + 2].isPunct(0x7B) {
            userTypes.insert(blockName)
            symbols.append(GLSLSymbol(name: blockName, kind: .type, nameBytes: tokens[i + 1].bytes))
            let after = skipBalanced(tokens, from: i + 2, open: 0x7B, close: 0x7D)
            if after < n, case .ident(let inst) = tokens[after].kind {
                symbols.append(GLSLSymbol(name: inst, kind: .variable, nameBytes: tokens[after].bytes))
            }
            i = after
            continue
        }

        // Function declaration/definition: `<ident> ( ... ) {` or `;`
        if case .ident(let name) = tok.kind, !glslKeywords.contains(name),
           i > 0, case .ident = tokens[i - 1].kind,
           i + 1 < n, tokens[i + 1].isPunct(0x28) {
            let afterParen = skipBalanced(tokens, from: i + 1, open: 0x28, close: 0x29)
            if afterParen < n, tokens[afterParen].isPunct(0x7B) || tokens[afterParen].isPunct(0x3B) {
                let isDef = tokens[afterParen].isPunct(0x7B)
                symbols.append(GLSLSymbol(name: name, kind: .function, nameBytes: tok.bytes, isDefinition: isDef))
                i = afterParen
                continue
            }
        }

        // Top-level variable / uniform / const: `<type> <name> (= | ; | [ | ,)`
        if case .ident(let name) = tok.kind, !glslKeywords.contains(name),
           i > 0, case .ident(let prev) = tokens[i - 1].kind, !["return", "else", "struct"].contains(prev),
           i + 1 < n,
           tokens[i + 1].isPunct(0x3B) || tokens[i + 1].isPunct(0x3D) || tokens[i + 1].isPunct(0x5B) {
            symbols.append(GLSLSymbol(name: name, kind: .variable, nameBytes: tok.bytes))
        }

        i += 1
    }
}

private func skipBalanced(_ tokens: [GLSLToken], from index: Int, open: UInt8, close: UInt8) -> Int {
    var depth = 0
    var i = index
    while i < tokens.count {
        if tokens[i].isPunct(open) {
            depth += 1
        } else if tokens[i].isPunct(close) {
            depth -= 1
            if depth == 0 { return i + 1 }
        }
        i += 1
    }
    return i
}

private let glslKeywords: Set<String> = [
    "attribute", "const", "uniform", "varying", "buffer", "shared", "coherent", "volatile",
    "restrict", "readonly", "writeonly", "atomic_uint", "layout", "centroid", "flat", "smooth",
    "noperspective", "patch", "sample", "break", "continue", "do", "for", "while", "switch",
    "case", "default", "if", "else", "subroutine", "in", "out", "inout", "true", "false",
    "invariant", "precise", "discard", "return", "lowp", "mediump", "highp", "precision",
    "struct", "void",
]
