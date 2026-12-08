// Reads a GN file into tokens and an index: what it imports, declares,
// assigns and calls, where its strings expand variables, and what is
// malformed. Stdlib only, on UTF-8 bytes, so it runs in the model and in
// `./check.sh` alike. Offsets are byte offsets into the file.

public enum GNTokenKind: Equatable, Sendable {
    case identifier
    case string
    case number
    case punctuation
    case comment
}

public struct GNToken: Equatable, Sendable {
    public var kind: GNTokenKind
    public var bytes: Range<Int>
}

/// A `$name` or `${…}` inside a string.
public struct GNExpansion: Equatable, Sendable {
    /// The whole expansion, `$` included.
    public var bytes: Range<Int>
    /// The variable it reads (`a` of `${a.b}`), and where.
    public var name: String
    public var nameBytes: Range<Int>
}

/// A string literal's contents with escapes undone; empty if it expands
/// anything, since then nothing static can be said about it.
public struct GNString: Equatable, Sendable {
    public var bytes: Range<Int>
    public var value: String?
}

/// `name(args) {` — a call with a block: a target, `template`, `config`,
/// `declare_args`, `foreach`, `toolchain`, …
public struct GNCall: Equatable, Sendable {
    public var function: String
    public var functionBytes: Range<Int>
    /// The first argument, when it is a plain string.
    public var firstArgument: GNString?
    public var hasBlock: Bool
    /// Inside which `declare_args() { }`, if any.
    public var inDeclareArgs: Bool
}

public struct GNAssignment: Equatable, Sendable {
    public var name: String
    public var nameBytes: Range<Int>
    /// `=` rather than `+=`/`-=`.
    public var defines: Bool
    public var inDeclareArgs: Bool
    /// Nesting depth of `{`: 0 is the file's own scope.
    public var depth: Int
    /// The `#` lines just above it, without the markers — how GN arguments
    /// are documented (`gn args --list` prints them).
    public var comment: String
    /// The rest of its line after the operator.
    public var valuePreview: String
}

public struct GNProblem: Equatable, Sendable {
    public var bytes: Range<Int>
    public var message: String
}

public struct GNIndex: Sendable {
    public var tokens: [GNToken] = []
    public var strings: [GNString] = []
    public var expansions: [GNExpansion] = []
    public var calls: [GNCall] = []
    public var assignments: [GNAssignment] = []
    public var problems: [GNProblem] = []

    /// `import("…")` arguments.
    public var imports: [GNString] {
        calls.compactMap { $0.function == "import" ? $0.firstArgument : nil }
    }

    /// `template("name")` declarations.
    public var templates: [GNCall] {
        calls.filter { $0.function == "template" && $0.firstArgument?.value != nil }
    }

    /// Calls that declare something named by their first argument: targets,
    /// configs, templates' instances, toolchains, pools.
    public var declarations: [GNCall] {
        calls.filter { $0.hasBlock && $0.firstArgument?.value != nil
            && !["template", "foreach", "declare_args", "if", "forward_variables_from"].contains($0.function) }
    }

    /// Where `name` is first given a value at the file's own scope (or in
    /// its `declare_args`), else anywhere.
    public func definition(of name: String) -> GNAssignment? {
        let defining = assignments.filter { $0.name == name && $0.defines }
        return defining.first { $0.depth == 0 || $0.inDeclareArgs } ?? defining.first
    }

    public func declaration(named target: String) -> GNCall? {
        declarations.first { $0.firstArgument?.value == target }
    }

    public func token(at offset: Int) -> GNToken? {
        tokens.first { $0.bytes.contains(offset) || ($0.kind == .identifier && $0.bytes.upperBound == offset) }
    }
}

public func scanGN(_ text: String) -> GNIndex {
    var scanner = GNScanner(Array(text.utf8))
    scanner.run()
    return scanner.index
}

private func isIdentifierStart(_ b: UInt8) -> Bool {
    (b >= 97 && b <= 122) || (b >= 65 && b <= 90) || b == 95
}

private func isIdentifier(_ b: UInt8) -> Bool {
    isIdentifierStart(b) || (b >= 48 && b <= 57)
}

private struct GNScanner {
    let b: [UInt8]
    var i = 0
    var index = GNIndex()
    /// Open brackets: the byte and where it was.
    var open: [(UInt8, Int)] = []

    init(_ bytes: [UInt8]) { b = bytes }

    mutating func run() {
        while i < b.count {
            let c = b[i]
            switch c {
            case 32, 9, 10, 13:
                i += 1
            case UInt8(ascii: "#"):
                let start = i
                while i < b.count, b[i] != 10 { i += 1 }
                index.tokens.append(GNToken(kind: .comment, bytes: start..<i))
            case UInt8(ascii: "\""):
                scanString()
            case _ where isIdentifierStart(c):
                let start = i
                while i < b.count, isIdentifier(b[i]) { i += 1 }
                index.tokens.append(GNToken(kind: .identifier, bytes: start..<i))
            case _ where c >= 48 && c <= 57:
                let start = i
                while i < b.count, b[i] >= 48 && b[i] <= 57 { i += 1 }
                index.tokens.append(GNToken(kind: .number, bytes: start..<i))
            case UInt8(ascii: "("), UInt8(ascii: "["), UInt8(ascii: "{"):
                open.append((c, i))
                punctuation(1)
            case UInt8(ascii: ")"), UInt8(ascii: "]"), UInt8(ascii: "}"):
                let opener: UInt8 = c == UInt8(ascii: ")") ? UInt8(ascii: "(") : c == UInt8(ascii: "]") ? UInt8(ascii: "[") : UInt8(ascii: "{")
                if let last = open.last, last.0 == opener {
                    open.removeLast()
                } else if let last = open.last {
                    index.problems.append(GNProblem(
                        bytes: i..<(i + 1),
                        message: "'\(Character(Unicode.Scalar(c)))' closes the '\(Character(Unicode.Scalar(last.0)))' opened on line \(line(of: last.1))."))
                    open.removeLast()
                } else {
                    index.problems.append(GNProblem(bytes: i..<(i + 1), message: "Nothing is open for '\(Character(Unicode.Scalar(c)))' to close."))
                }
                punctuation(1)
            default:
                // Two-byte operators: == != <= >= && || += -=
                if i + 1 < b.count, b[i + 1] == UInt8(ascii: "=") || (b[i] == b[i + 1] && (c == UInt8(ascii: "&") || c == UInt8(ascii: "|"))) {
                    punctuation(2)
                } else {
                    punctuation(1)
                }
            }
        }
        for (byte, at) in open {
            index.problems.append(GNProblem(bytes: at..<(at + 1), message: "'\(Character(Unicode.Scalar(byte)))' is never closed."))
        }
        collect()
    }

    mutating func punctuation(_ length: Int) {
        index.tokens.append(GNToken(kind: .punctuation, bytes: i..<min(i + length, b.count)))
        i += length
    }

    func line(of offset: Int) -> Int {
        var n = 1
        for k in 0..<min(offset, b.count) where b[k] == 10 { n += 1 }
        return n
    }

    /// A string runs to its closing quote on the same line; GN strings hold
    /// no newline. Expansions are `$name`, `${name}`, `${name.member}`,
    /// `${name[i]}`; `$0xFF` is a byte.
    mutating func scanString() {
        let start = i
        i += 1
        var value: [UInt8] = []
        var expands = false
        while i < b.count, b[i] != UInt8(ascii: "\""), b[i] != 10 {
            let c = b[i]
            if c == UInt8(ascii: "\\"), i + 1 < b.count, [UInt8(ascii: "\""), UInt8(ascii: "$"), UInt8(ascii: "\\")].contains(b[i + 1]) {
                value.append(b[i + 1])
                i += 2
            } else if c == UInt8(ascii: "$") {
                expands = true
                scanExpansion()
            } else {
                value.append(c)
                i += 1
            }
        }
        if i < b.count, b[i] == UInt8(ascii: "\"") {
            i += 1
        } else {
            index.problems.append(GNProblem(bytes: start..<i, message: "This string is not closed on its line."))
        }
        let string = GNString(bytes: start..<i, value: expands ? nil : String(decoding: value, as: UTF8.self))
        index.strings.append(string)
        index.tokens.append(GNToken(kind: .string, bytes: start..<i))
    }

    mutating func scanExpansion() {
        let dollar = i
        i += 1
        guard i < b.count else { return }
        if b[i] == UInt8(ascii: "0"), i + 1 < b.count, b[i + 1] == UInt8(ascii: "x") {
            i = min(i + 4, b.count)
            return
        }
        if b[i] == UInt8(ascii: "{") {
            i += 1
            let nameStart = i
            while i < b.count, isIdentifier(b[i]) { i += 1 }
            let nameEnd = i
            while i < b.count, b[i] != UInt8(ascii: "}"), b[i] != UInt8(ascii: "\""), b[i] != 10 { i += 1 }
            if i < b.count, b[i] == UInt8(ascii: "}") {
                i += 1
            } else {
                index.problems.append(GNProblem(bytes: dollar..<i, message: "'${' is never closed."))
            }
            if nameEnd > nameStart {
                index.expansions.append(GNExpansion(bytes: dollar..<i, name: text(nameStart..<nameEnd), nameBytes: nameStart..<nameEnd))
            }
            return
        }
        let nameStart = i
        while i < b.count, isIdentifier(b[i]) { i += 1 }
        if i > nameStart {
            index.expansions.append(GNExpansion(bytes: dollar..<i, name: text(nameStart..<i), nameBytes: nameStart..<i))
        }
    }

    func text(_ range: Range<Int>) -> String { String(decoding: b[range], as: UTF8.self) }

    /// Calls and assignments, from the tokens.
    mutating func collect() {
        let tokens = index.tokens.filter { $0.kind != .comment }
        func punct(_ k: Int) -> String? {
            k < tokens.count && tokens[k].kind == .punctuation ? text(tokens[k].bytes) : nil
        }
        var depth = 0
        var declareStack: [Int] = []
        var pendingDeclare = false
        var k = 0
        while k < tokens.count {
            let token = tokens[k]
            if token.kind == .punctuation {
                switch text(token.bytes) {
                case "{":
                    depth += 1
                    if pendingDeclare { declareStack.append(depth); pendingDeclare = false }
                case "}":
                    if declareStack.last == depth { declareStack.removeLast() }
                    depth -= 1
                default: break
                }
                k += 1
                continue
            }
            guard token.kind == .identifier else { k += 1; continue }
            let name = text(token.bytes)
            let inDeclare = !declareStack.isEmpty
            if punct(k + 1) == "(" , name != "if" {
                // Find the matching `)`, then whether a `{` follows.
                var level = 0, m = k + 1
                while m < tokens.count {
                    if let p = punct(m) {
                        if p == "(" || p == "[" || p == "{" { level += 1 }
                        if p == ")" || p == "]" || p == "}" { level -= 1; if level == 0 { break } }
                    }
                    m += 1
                }
                var first: GNString?
                if k + 2 < tokens.count, tokens[k + 2].kind == .string, punct(k + 3) == ")" || punct(k + 3) == "," {
                    first = index.strings.first { $0.bytes == tokens[k + 2].bytes }
                }
                let block = punct(m + 1) == "{"
                if name == "declare_args", block { pendingDeclare = true }
                index.calls.append(GNCall(function: name, functionBytes: token.bytes, firstArgument: first,
                                          hasBlock: block, inDeclareArgs: inDeclare))
            } else if let op = punct(k + 1), op == "=" || op == "+=" || op == "-=",
                      k == 0 || punct(k - 1) != "." {
                let opEnd = tokens[k + 1].bytes.upperBound
                var end = opEnd
                while end < b.count, b[end] != 10 { end += 1 }
                index.assignments.append(GNAssignment(
                    name: name, nameBytes: token.bytes, defines: op == "=", inDeclareArgs: inDeclare,
                    depth: depth, comment: comment(above: token.bytes.lowerBound),
                    valuePreview: text(opEnd..<end).trimmingSpaces()))
            }
            k += 1
        }
    }

    func comment(above offset: Int) -> String { gnComment(above: offset, in: b) }
}

/// The run of `#` lines directly above the line holding `offset`, without
/// their markers.
func gnComment(above offset: Int, in b: [UInt8]) -> String {
    var lineStart = offset
    while lineStart > 0, b[lineStart - 1] != 10 { lineStart -= 1 }
    var lines: [String] = []
    var end = lineStart - 1
    while end > 0 {
        var start = end
        while start > 0, b[start - 1] != 10 { start -= 1 }
        let line = String(decoding: b[start..<end], as: UTF8.self).trimmingSpaces()
        guard line.hasPrefix("#") else { break }
        lines.append(String(line.dropFirst()).trimmingSpaces())
        end = start - 1
    }
    return lines.reversed().joined(separator: "\n")
}

extension String {
    func trimmingSpaces() -> String {
        var s = Substring(self)
        while let f = s.first, f == " " || f == "\t" || f == "\r" { s.removeFirst() }
        while let l = s.last, l == " " || l == "\t" || l == "\r" { s.removeLast() }
        return String(s)
    }
}
