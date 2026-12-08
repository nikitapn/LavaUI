// Reads a meson.build (or meson.options) into tokens and an index: what it
// assigns, calls and passes by keyword, where its f-strings substitute,
// and what is malformed. Stdlib only, on UTF-8 bytes, so it runs in the
// model and in `./check.sh` alike. Offsets are byte offsets into the file.

public enum MesonTokenKind: Equatable, Sendable {
    case identifier
    case string
    case number
    case punctuation
    case comment
    case newline
}

public struct MesonToken: Equatable, Sendable {
    public var kind: MesonTokenKind
    public var bytes: Range<Int>
}

/// A string literal; `value` is its contents with escapes undone, nil for
/// an f-string, whose value is not static.
public struct MesonString: Equatable, Sendable {
    public var bytes: Range<Int>
    public var value: String?
}

/// `@name@` inside an f-string.
public struct MesonSubstitution: Equatable, Sendable {
    public var bytes: Range<Int>
    public var name: String
    public var nameBytes: Range<Int>
}

/// `name(…)` or `object.name(…)`.
public struct MesonCall: Equatable, Sendable {
    public var function: String
    public var functionBytes: Range<Int>
    /// The object a method is called on, when it is a plain name.
    public var receiver: String?
    public var isMethod: Bool
    /// The first positional argument, when it is a plain string.
    public var firstArgument: MesonString?
    /// Every plain-string argument, positional or not: `files('a.c', 'b.c')`.
    public var stringArguments: [MesonString]
    /// Whether the arguments are complete — the call closes.
    public var closes: Bool
    /// Where the arguments run, between the brackets.
    public var argumentBytes: Range<Int>
}

/// `name : value` inside a call's brackets.
public struct MesonKeyword: Equatable, Sendable {
    public var name: String
    public var nameBytes: Range<Int>
    /// The function it is passed to.
    public var function: String
}

public struct MesonAssignment: Equatable, Sendable {
    public var name: String
    public var nameBytes: Range<Int>
    /// `=` rather than `+=`.
    public var defines: Bool
    /// The `#` lines just above it.
    public var comment: String
    /// The rest of its line after the operator.
    public var valuePreview: String
}

public struct MesonProblem: Equatable, Sendable {
    public var bytes: Range<Int>
    public var message: String
}

public struct MesonIndex: Sendable {
    public var tokens: [MesonToken] = []
    public var strings: [MesonString] = []
    public var substitutions: [MesonSubstitution] = []
    public var calls: [MesonCall] = []
    public var keywords: [MesonKeyword] = []
    public var assignments: [MesonAssignment] = []
    /// `foreach x : list` and `foreach k, v : dict` loop variables.
    public var loopVariables: [MesonAssignment] = []
    public var problems: [MesonProblem] = []

    /// `subdir('name')` arguments.
    public var subdirs: [MesonString] {
        calls.compactMap { !$0.isMethod && $0.function == "subdir" ? $0.firstArgument : nil }
    }

    /// The last place `name` is given a value before `offset` — Meson runs
    /// top to bottom, so that is the one in effect — else the first.
    public func definition(of name: String, before offset: Int = .max) -> MesonAssignment? {
        let all = (assignments.filter { $0.name == name && $0.defines } + loopVariables.filter { $0.name == name })
            .sorted { $0.nameBytes.lowerBound < $1.nameBytes.lowerBound }
        return all.last { $0.nameBytes.lowerBound < offset } ?? all.first
    }

    public func token(at offset: Int) -> MesonToken? {
        tokens.first { $0.bytes.contains(offset) || ($0.kind == .identifier && $0.bytes.upperBound == offset) }
    }
}

public func scanMeson(_ text: String) -> MesonIndex {
    var scanner = MesonScanner(Array(text.utf8))
    scanner.run()
    return scanner.index
}

func isIdentifierStart(_ b: UInt8) -> Bool {
    (b >= 97 && b <= 122) || (b >= 65 && b <= 90) || b == 95
}

func isIdentifier(_ b: UInt8) -> Bool {
    isIdentifierStart(b) || (b >= 48 && b <= 57)
}

/// The run of `#` lines directly above the line holding `offset`, without
/// their markers.
func mesonComment(above offset: Int, in b: [UInt8]) -> String {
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

private let blockOpeners: [String: String] = ["if": "endif", "foreach": "endforeach"]
private let blockClosers: Set<String> = ["endif", "endforeach"]

private struct MesonScanner {
    let b: [UInt8]
    var i = 0
    var index = MesonIndex()
    var open: [(UInt8, Int)] = []

    init(_ bytes: [UInt8]) { b = bytes }

    func text(_ range: Range<Int>) -> String { String(decoding: b[range], as: UTF8.self) }

    func line(of offset: Int) -> Int {
        var n = 1
        for k in 0..<min(offset, b.count) where b[k] == 10 { n += 1 }
        return n
    }

    mutating func run() {
        while i < b.count {
            let c = b[i]
            switch c {
            case 32, 9, 13:
                i += 1
            case 10:
                // Inside brackets a newline is only space.
                if open.isEmpty { index.tokens.append(MesonToken(kind: .newline, bytes: i..<(i + 1))) }
                i += 1
            case UInt8(ascii: "\\") where i + 1 < b.count && b[i + 1] == 10:
                i += 2
            case UInt8(ascii: "#"):
                let start = i
                while i < b.count, b[i] != 10 { i += 1 }
                index.tokens.append(MesonToken(kind: .comment, bytes: start..<i))
            case UInt8(ascii: "'"):
                scanString(start: i, formatted: false)
            case UInt8(ascii: "f") where i + 1 < b.count && b[i + 1] == UInt8(ascii: "'"):
                scanString(start: i, formatted: true)
            case _ where isIdentifierStart(c):
                let start = i
                while i < b.count, isIdentifier(b[i]) { i += 1 }
                index.tokens.append(MesonToken(kind: .identifier, bytes: start..<i))
            case _ where c >= 48 && c <= 57:
                let start = i
                while i < b.count, isIdentifier(b[i]) { i += 1 }
                index.tokens.append(MesonToken(kind: .number, bytes: start..<i))
            case UInt8(ascii: "("), UInt8(ascii: "["), UInt8(ascii: "{"):
                open.append((c, i))
                punctuation(1)
            case UInt8(ascii: ")"), UInt8(ascii: "]"), UInt8(ascii: "}"):
                let opener: UInt8 = c == UInt8(ascii: ")") ? UInt8(ascii: "(")
                    : c == UInt8(ascii: "]") ? UInt8(ascii: "[") : UInt8(ascii: "{")
                if let last = open.last, last.0 == opener {
                    open.removeLast()
                } else if let last = open.last {
                    index.problems.append(MesonProblem(
                        bytes: i..<(i + 1),
                        message: "'\(Character(Unicode.Scalar(c)))' closes the '\(Character(Unicode.Scalar(last.0)))' opened on line \(line(of: last.1))."))
                    open.removeLast()
                } else {
                    index.problems.append(MesonProblem(bytes: i..<(i + 1), message: "Nothing is open for '\(Character(Unicode.Scalar(c)))' to close."))
                }
                punctuation(1)
            default:
                if i + 1 < b.count, b[i + 1] == UInt8(ascii: "="), [UInt8(ascii: "="), UInt8(ascii: "!"), UInt8(ascii: "<"), UInt8(ascii: ">"), UInt8(ascii: "+")].contains(c) {
                    punctuation(2)
                } else {
                    punctuation(1)
                }
            }
        }
        for (byte, at) in open {
            index.problems.append(MesonProblem(bytes: at..<(at + 1), message: "'\(Character(Unicode.Scalar(byte)))' is never closed."))
        }
        collect()
    }

    mutating func punctuation(_ length: Int) {
        index.tokens.append(MesonToken(kind: .punctuation, bytes: i..<min(i + length, b.count)))
        i += length
    }

    /// `'…'` on one line, `'''…'''` over many; `f` in front substitutes
    /// `@name@`.
    mutating func scanString(start: Int, formatted: Bool) {
        i = start + (formatted ? 1 : 0)
        let triple = i + 2 < b.count && b[i + 1] == UInt8(ascii: "'") && b[i + 2] == UInt8(ascii: "'")
        i += triple ? 3 : 1
        var value: [UInt8] = []
        var closed = false
        while i < b.count {
            let c = b[i]
            if triple {
                if c == UInt8(ascii: "'"), i + 2 < b.count, b[i + 1] == UInt8(ascii: "'"), b[i + 2] == UInt8(ascii: "'") {
                    i += 3
                    closed = true
                    break
                }
            } else {
                if c == 10 { break }
                if c == UInt8(ascii: "'") { i += 1; closed = true; break }
                if c == UInt8(ascii: "\\"), i + 1 < b.count {
                    let next = b[i + 1]
                    switch next {
                    case UInt8(ascii: "n"): value.append(10)
                    case UInt8(ascii: "t"): value.append(9)
                    default: value.append(next)
                    }
                    i += 2
                    continue
                }
            }
            if formatted, c == UInt8(ascii: "@"), i + 1 < b.count, isIdentifierStart(b[i + 1]) {
                var end = i + 1
                while end < b.count, isIdentifier(b[end]) { end += 1 }
                if end < b.count, end > i + 1, b[end] == UInt8(ascii: "@") {
                    index.substitutions.append(MesonSubstitution(bytes: i..<(end + 1), name: text((i + 1)..<end),
                                                                 nameBytes: (i + 1)..<end))
                    i = end + 1
                    continue
                }
            }
            value.append(c)
            i += 1
        }
        if !closed {
            index.problems.append(MesonProblem(bytes: start..<i, message: triple
                ? "This ''' string is never closed." : "This string is not closed on its line."))
        }
        let string = MesonString(bytes: start..<i, value: formatted ? nil : String(decoding: value, as: UTF8.self))
        index.strings.append(string)
        index.tokens.append(MesonToken(kind: .string, bytes: start..<i))
    }

    /// Calls, keyword arguments, assignments and blocks, from the tokens.
    mutating func collect() {
        let tokens = index.tokens.filter { $0.kind != .comment }
        func punct(_ k: Int) -> String? {
            k >= 0 && k < tokens.count && tokens[k].kind == .punctuation ? text(tokens[k].bytes) : nil
        }
        func word(_ k: Int) -> String? {
            k >= 0 && k < tokens.count && tokens[k].kind == .identifier ? text(tokens[k].bytes) : nil
        }
        func startsStatement(_ k: Int) -> Bool { k == 0 || tokens[k - 1].kind == .newline }

        var blocks: [(String, Range<Int>)] = []
        // The function each open `(` belongs to.
        var callStack: [String?] = []
        var k = 0
        while k < tokens.count {
            let token = tokens[k]
            if token.kind == .punctuation {
                let p = text(token.bytes)
                if p == "(" || p == "[" || p == "{" {
                    callStack.append(p == "(" ? word(k - 1) : nil)
                } else if p == ")" || p == "]" || p == "}" {
                    if !callStack.isEmpty { callStack.removeLast() }
                }
                k += 1
                continue
            }
            guard token.kind == .identifier else { k += 1; continue }
            let name = text(token.bytes)

            if startsStatement(k), let closer = blockOpeners[name] {
                blocks.append((closer, token.bytes))
                if name == "foreach" {
                    // foreach a : list / foreach k, v : dict
                    var m = k + 1
                    while let variable = word(m) {
                        index.loopVariables.append(MesonAssignment(
                            name: variable, nameBytes: tokens[m].bytes, defines: true, comment: "",
                            valuePreview: "(loop variable)"))
                        guard punct(m + 1) == "," else { break }
                        m += 2
                    }
                }
            } else if startsStatement(k), blockClosers.contains(name) {
                if let last = blocks.last, last.0 == name {
                    blocks.removeLast()
                } else if let last = blocks.last {
                    index.problems.append(MesonProblem(
                        bytes: token.bytes, message: "'\(name)' closes the block opened on line \(line(of: last.1.lowerBound)), which ends with '\(last.0)'."))
                    blocks.removeLast()
                } else {
                    index.problems.append(MesonProblem(bytes: token.bytes, message: "'\(name)' has no block to close."))
                }
            } else if startsStatement(k), name == "elif" || name == "else" {
                if blocks.last?.0 != "endif" {
                    index.problems.append(MesonProblem(bytes: token.bytes, message: "'\(name)' is outside an 'if'."))
                }
            }

            if punct(k + 1) == "(" {
                // The arguments, to the matching `)`.
                var level = 0, m = k + 1
                while m < tokens.count {
                    if let p = punct(m) {
                        if p == "(" || p == "[" || p == "{" { level += 1 }
                        if p == ")" || p == "]" || p == "}" { level -= 1; if level == 0 { break } }
                    }
                    m += 1
                }
                let isMethod = punct(k - 1) == "."
                var first: MesonString?
                if k + 2 < tokens.count, tokens[k + 2].kind == .string, punct(k + 3) == ")" || punct(k + 3) == "," {
                    first = index.strings.first { $0.bytes == tokens[k + 2].bytes }
                }
                var strings: [MesonString] = []
                var depth = 0
                for n in (k + 2)..<min(m, tokens.count) {
                    if let p = punct(n) {
                        if p == "(" || p == "{" { depth += 1 }
                        if p == ")" || p == "}" { depth -= 1 }
                    }
                    if depth == 0, tokens[n].kind == .string, punct(n - 1) != ":",
                       let string = index.strings.first(where: { $0.bytes == tokens[n].bytes }) {
                        strings.append(string)
                    }
                }
                let argStart = tokens[k + 1].bytes.upperBound
                let argEnd = m < tokens.count ? tokens[m].bytes.lowerBound : b.count
                index.calls.append(MesonCall(
                    function: name, functionBytes: token.bytes, receiver: isMethod ? word(k - 2) : nil,
                    isMethod: isMethod, firstArgument: first, stringArguments: strings,
                    closes: m < tokens.count, argumentBytes: argStart..<max(argStart, argEnd)))
            } else if punct(k + 1) == ":", let function = callStack.last ?? nil {
                index.keywords.append(MesonKeyword(name: name, nameBytes: token.bytes, function: function))
            } else if startsStatement(k), let op = punct(k + 1), op == "=" || op == "+=" {
                let opEnd = tokens[k + 1].bytes.upperBound
                var end = opEnd
                while end < b.count, b[end] != 10 { end += 1 }
                index.assignments.append(MesonAssignment(
                    name: name, nameBytes: token.bytes, defines: op == "=",
                    comment: mesonComment(above: token.bytes.lowerBound, in: b),
                    valuePreview: text(opEnd..<end).trimmingSpaces()))
            }
            k += 1
        }
        for (closer, at) in blocks {
            index.problems.append(MesonProblem(bytes: at, message: "This block is never closed with '\(closer)'."))
        }
    }
}

extension String {
    func trimmingSpaces() -> String {
        var s = Substring(self)
        while let f = s.first, f == " " || f == "\t" || f == "\r" { s.removeFirst() }
        while let l = s.last, l == " " || l == "\t" || l == "\r" { s.removeLast() }
        return String(s)
    }
}
