/// Vim's regular expressions, as `/`, `?` and `:s` read them (Vim roadmap,
/// milestone 6). Written here rather than translated to Swift's `Regex`:
/// the syntax is Vim's own (`\(`, `\{-}`, `\<`, `\zs`, four magic levels),
/// and `Regex` took 0.2–1 s for one pass over a 4.9 MB buffer in a release
/// build — too slow to re-run on every keystroke of a live preview.
///
/// A pattern compiles to a small program run by a backtracking machine over
/// the buffer's UTF-8 bytes, with a step budget so a pathological pattern
/// reports itself instead of hanging the editor. Only `\n`, `\_x` and a
/// collection holding `\n` cross a line break — one break of any kind (LF,
/// CRLF, CR) each, as `\n` is end-of-line in Vim; `.` and the classes never
/// do. A match's line is the line it starts on, which is what `:s` and `:g`
/// count by.
///
/// Supported: literal characters; `.` `*` `\+` `\=` `\?` `\{n,m}` and its
/// lazy `\{-n,m}`; `^` `$` `\<` `\>` `\zs` `\ze`; `[...]` with ranges,
/// negation and `[:alpha:]`-style classes; `\s \d \w \a \l \u \x \o \h \k \i`
/// and their capitals; `\n`, and `\_` before a class, `.` or `[`;
/// `\(\)`, `\%(\)`, `\|`; `\c` `\C`; `\v` `\m` `\M` `\V`.
public struct VimRegex {
    public struct Error: Swift.Error, Equatable {
        public let message: String
        public init(_ message: String) { self.message = message }
    }

    /// A match in a buffer: character offsets, and the text of each group
    /// (index 0 is the whole match).
    public struct Match: Equatable {
        public var range: Range<Int>
        public var groups: [String?]
    }

    public let ignoreCase: Bool
    /// The pattern as plain text when it has nothing special in it, for the
    /// byte scan `TextSearch` already does.
    let literal: String?
    private let program: [Inst]
    private let sets: [CharSet]
    private let slotCount: Int
    private let groupCount: Int
    /// Which bytes a match can start with, when that is not all of them.
    private let firstBytes: [Bool]?
    private let anchoredAtLineStart: Bool

    /// Steps one attempt at one position may take: catastrophic backtracking
    /// is a property of an attempt, not of the buffer's size.
    static let attemptBudget = 1_000_000
    /// Steps a whole search may take, on top of a few per byte.
    static let searchBudget = 50_000_000

    public init(_ pattern: String, ignoreCase: Bool = false) throws {
        var parser = Parser(Array(pattern.unicodeScalars))
        let node = try parser.parse()
        self.ignoreCase = parser.ignoreCase ?? ignoreCase
        groupCount = parser.groupCount
        var compiler = Compiler(ignoreCase: self.ignoreCase, groups: parser.groupCount)
        compiler.emit(.save(0))
        try compiler.compile(node)
        compiler.emit(.match)
        program = compiler.program
        sets = compiler.sets
        slotCount = compiler.slots
        let folds = self.ignoreCase
        literal = node.literalText.flatMap { text in
            folds && !text.unicodeScalars.allSatisfy(\.isASCII) ? nil : text
        }
        firstBytes = Self.firstBytes(program, sets: compiler.sets, ignoreCase: self.ignoreCase)
        if case .bol? = program.dropFirst().first { anchoredAtLineStart = true } else { anchoredAtLineStart = false }
    }

    /// Every match in `text`, leftmost and non-overlapping, line by line as
    /// `:s` with `g` takes them: an empty match is not allowed where the
    /// previous one ended, and after one the search moves on a character —
    /// to the next line once that reaches the line's end (Neovim's `-a-b-c`
    /// for `:s/x*/-/g` on `abc`). Throws when the step budget runs out.
    public func matches(in text: String) throws -> [Match] {
        if let literal {
            let ranges = TextSearch.locate(literal, in: text, caseSensitive: !ignoreCase)
            guard !ranges.isEmpty else { return [] }
            return ranges.map { Match(range: $0, groups: []) }
        }
        let utf8 = text.utf8
        let found: [(Range<Int>, [String?])]
        if let result = try utf8.withContiguousStorageIfAvailable({ try search($0) }) {
            found = result
        } else {
            found = try Array(utf8).withUnsafeBufferPointer { try search($0) }
        }
        guard !found.isEmpty else { return [] }
        return Self.characterRanges(found, in: text, groupCount: groupCount)
    }

    // MARK: Search

    /// The bytes the first character of any match can begin with, following
    /// the program through jumps, splits and zero-width checks. Nil when a
    /// match can be empty or start with anything.
    private static func firstBytes(_ program: [Inst], sets: [CharSet], ignoreCase: Bool) -> [Bool]? {
        var table = [Bool](repeating: false, count: 256)
        var seen = Set<Int>()
        var work = [1]
        func add(_ c: Unicode.Scalar) {
            for variant in ignoreCase ? [c, VimRegex.lower(c), VimRegex.upper(c)] : [c] {
                table[Int(String(variant).utf8.first!)] = true
            }
        }
        while let pc = work.popLast() {
            guard seen.insert(pc).inserted else { continue }
            switch program[pc] {
            case .char(let c): add(c)
            case .newline: table[10] = true; table[13] = true
            case .set(let id):
                if sets[id].newline { table[10] = true; table[13] = true }
                for b in 0..<128 where b != 10 && b != 13 {
                    if sets[id].contains(Unicode.Scalar(UInt8(b)), ignoreCase: ignoreCase) { table[b] = true }
                }
                // Any multi-byte character may be in a set; allow every lead byte.
                for b in 0xC0..<256 { table[b] = true }
            case .any, .match: return nil
            case .bol, .eol, .wordStart, .wordEnd, .save, .progress: work.append(pc + 1)
            case .split(let a, let b): work.append(a); work.append(b)
            case .jmp(let a): work.append(a)
            }
        }
        return table
    }

    private func search(_ bytes: UnsafeBufferPointer<UInt8>) throws -> [(Range<Int>, [String?])] {
        let n = bytes.count
        var machine = Machine(program: program, sets: sets, bytes: bytes, slotCount: slotCount,
                              ignoreCase: ignoreCase,
                              searchBudget: max(Self.searchBudget, bytes.count * 64))
        var result: [(Range<Int>, [String?])] = []
        func text(_ r: Range<Int>) -> String {
            String(decoding: UnsafeBufferPointer(rebasing: bytes[r]), as: UTF8.self)
        }
        var pos = 0
        var lastEnd = -1
        func isBreak(_ i: Int) -> Bool { i < n && (bytes[i] == 10 || bytes[i] == 13) }
        func afterBreak(_ i: Int) -> Int { bytes[i] == 13 && i + 1 < n && bytes[i + 1] == 10 ? i + 2 : i + 1 }
        func nextScalar(_ i: Int) -> Int {
            var j = i + 1
            while j < n, bytes[j] & 0xC0 == 0x80 { j += 1 }
            return j
        }
        while pos <= n {
            if anchoredAtLineStart, pos > 0, !(bytes[pos - 1] == 10 || bytes[pos - 1] == 13) {
                while pos < n, !isBreak(pos) { pos += 1 }
                if pos >= n { break }
                pos = afterBreak(pos)
                lastEnd = -1
                continue
            }
            if let first = firstBytes {
                // Nothing can match before a byte a match can start with, and
                // the pattern cannot match empty, so skip there — noting line
                // breaks passed, which reset `lastEnd`.
                while pos < n, !first[Int(bytes[pos])] {
                    if isBreak(pos) { lastEnd = -1 }
                    pos += 1
                }
                if pos >= n { break }
            }
            if let (range, groups) = try machine.run(at: pos, groupCount: groupCount) {
                let allowed = !(range.isEmpty && range.lowerBound == lastEnd)
                if allowed {
                    result.append((range, groupCount > 0 ? [text(range)] + groups.map { $0.map(text) } : []))
                    lastEnd = range.upperBound
                    if !range.isEmpty {
                        pos = max(range.upperBound, pos + 1)
                        continue
                    }
                }
                // Empty, or not allowed here: one character on, and the line
                // is done if that is its end.
                if pos >= n { break }
                if isBreak(pos) { pos = afterBreak(pos); lastEnd = -1; continue }
                pos = nextScalar(pos)
                if pos >= n { break }
                if isBreak(pos) { pos = afterBreak(pos); lastEnd = -1 }
                continue
            }
            if pos >= n { break }
            if isBreak(pos) { pos = afterBreak(pos); lastEnd = -1 } else { pos = nextScalar(pos) }
        }
        return result
    }

    /// Byte ranges to character offsets, with each group's text. A match
    /// whose ends fall inside a character (a combining mark after `.`) is
    /// dropped: the editor cannot select it.
    private static func characterRanges(_ found: [(Range<Int>, [String?])], in text: String,
                                        groupCount: Int) -> [Match] {
        if text.utf8.count == text.count {
            return found.map { Match(range: $0.0, groups: $0.1) }
        }
        var result: [Match] = []
        result.reserveCapacity(found.count)
        var byte = 0, character = 0
        var i = text.startIndex
        var k = 0
        var pendingStart: Int?
        // Walk characters once; each match needs its start and its end.
        while k < found.count {
            let (range, groups) = found[k]
            let target = pendingStart == nil ? range.lowerBound : range.upperBound
            while byte < target, i < text.endIndex {
                byte += text[i].utf8.count
                character += 1
                text.formIndex(after: &i)
            }
            if byte != target {
                // Inside a character: drop this match.
                pendingStart = nil
                k += 1
                continue
            }
            if let start = pendingStart {
                result.append(Match(range: start..<character, groups: groups))
                pendingStart = nil
                k += 1
            } else {
                pendingStart = character
            }
        }
        return result
    }
}

// MARK: - Syntax tree

private indirect enum Node {
    case char(Unicode.Scalar)
    case any
    case set(CharSet)
    /// `\n`: one line break, CRLF included.
    case newline
    case bol, eol, wordStart, wordEnd, matchStart, matchEnd
    case group(Int?, Node)
    case concat([Node])
    case alternation([Node])
    case repeated(Node, min: Int, max: Int?, greedy: Bool)

    var canBeEmpty: Bool {
        switch self {
        case .char, .any, .set, .newline: return false
        case .bol, .eol, .wordStart, .wordEnd, .matchStart, .matchEnd: return true
        case .group(_, let n): return n.canBeEmpty
        case .concat(let ns): return ns.allSatisfy(\.canBeEmpty)
        case .alternation(let ns): return ns.contains(where: \.canBeEmpty)
        case .repeated(let n, let min, _, _): return min == 0 || n.canBeEmpty
        }
    }

    /// The text this node matches when it is nothing but characters.
    var literalText: String? {
        switch self {
        case .char(let c): return String(Character(c))
        case .concat(let ns):
            var out = ""
            for n in ns {
                guard case .char(let c) = n else { return nil }
                out.unicodeScalars.append(c)
            }
            return out.isEmpty ? nil : out
        default: return nil
        }
    }
}

struct CharSet {
    enum Named { case digit, word, space, alpha, lower, upper, hex, octal, head, keyword }
    var ranges: [ClosedRange<UInt32>] = []
    var named: [(Named, Bool)] = []  // class, negated
    var negated = false
    /// `\_x`, `\_[...]`, `[\n]`: a line break matches too, negated or not.
    var newline = false

    func contains(_ c: Unicode.Scalar, ignoreCase: Bool) -> Bool {
        func test(_ c: Unicode.Scalar) -> Bool {
            if ranges.contains(where: { $0.contains(c.value) }) { return true }
            for (named, negated) in named where Self.matches(named, c) != negated { return true }
            return false
        }
        var hit = test(c)
        if !hit, ignoreCase {
            hit = test(VimRegex.lower(c)) || test(VimRegex.upper(c))
        }
        return hit != negated
    }

    static func matches(_ named: Named, _ c: Unicode.Scalar) -> Bool {
        let v = c.value
        switch named {
        case .digit: return v >= 48 && v <= 57
        case .word: return (v >= 48 && v <= 57) || (v >= 65 && v <= 90) || (v >= 97 && v <= 122) || v == 95
        case .space: return v == 32 || v == 9
        case .alpha: return (v >= 65 && v <= 90) || (v >= 97 && v <= 122)
        case .lower: return v >= 97 && v <= 122
        case .upper: return v >= 65 && v <= 90
        case .hex: return (v >= 48 && v <= 57) || (v >= 65 && v <= 70) || (v >= 97 && v <= 102)
        case .octal: return v >= 48 && v <= 55
        case .head: return (v >= 65 && v <= 90) || (v >= 97 && v <= 122) || v == 95
        case .keyword: return VimRegex.isWord(c)
        }
    }
}

extension VimRegex {
    /// The editor's word characters (`TextEditingState.isWordCharacter`), per
    /// scalar: what `\<`, `\>`, `\k` and `*` agree on.
    static func isWord(_ c: Unicode.Scalar) -> Bool {
        let v = c.value
        if v < 128 {
            return (v >= 48 && v <= 57) || (v >= 65 && v <= 90) || (v >= 97 && v <= 122) || v == 95
        }
        return c.properties.isAlphabetic || c.properties.numericType != nil
    }

    static func lower(_ c: Unicode.Scalar) -> Unicode.Scalar {
        if c.value >= 65 && c.value <= 90 { return Unicode.Scalar(c.value + 32)! }
        if c.isASCII { return c }
        return c.properties.lowercaseMapping.unicodeScalars.first ?? c
    }

    static func upper(_ c: Unicode.Scalar) -> Unicode.Scalar {
        if c.value >= 97 && c.value <= 122 { return Unicode.Scalar(c.value - 32)! }
        if c.isASCII { return c }
        return c.properties.uppercaseMapping.unicodeScalars.first ?? c
    }
}

// MARK: - Parser

private struct Parser {
    enum Token: Equatable {
        case char(Unicode.Scalar)
        case op(String)  // ( ) %( | * + = ? { < > . [ ^ $ zs ze
        case named(CharSet.Named, Bool)
        /// `\_s` and the like: the class or a line break.
        case namedOrBreak(CharSet.Named, Bool)
        case newline
        /// `\_.`: any character or a line break.
        case anyOrBreak
        case end
    }

    let scalars: [Unicode.Scalar]
    var i = 0
    /// 1 `\V`, 2 `\M`, 3 `\m` (default), 4 `\v`.
    var magic = 3
    var ignoreCase: Bool?
    var groupCount = 0
    var peeked: Token?

    init(_ scalars: [Unicode.Scalar]) { self.scalars = scalars }

    mutating func parse() throws -> Node {
        let node = try alternation()
        guard try peek() == .end else {
            if try peek() == .op(")") { throw VimRegex.Error("Unmatched \\)") }
            throw VimRegex.Error("Trailing characters")
        }
        return node
    }

    mutating func peek() throws -> Token {
        if let peeked { return peeked }
        let t = try lex()
        peeked = t
        return t
    }

    mutating func next() throws -> Token {
        if let p = peeked { peeked = nil; return p }
        return try lex()
    }

    /// One token, applying `\c`, `\C` and the magic switches as they pass.
    mutating func lex() throws -> Token {
        while i < scalars.count {
            let c = scalars[i]
            i += 1
            if c == "\\" {
                guard i < scalars.count else { throw VimRegex.Error("Trailing \\") }
                let e = scalars[i]
                i += 1
                switch e {
                case "c": ignoreCase = true; continue
                case "C": ignoreCase = false; continue
                case "v": magic = 4; continue
                case "m": magic = 3; continue
                case "M": magic = 2; continue
                case "V": magic = 1; continue
                case "t": return .char("\t")
                case "e": return .char("\u{1B}")
                case "r": return .char("\r")
                case "n": return .newline
                case "_":
                    guard i < scalars.count else { throw VimRegex.Error("Trailing \\_") }
                    let x = scalars[i]
                    i += 1
                    switch x {
                    case ".": return .anyOrBreak
                    case "[": return .op("_[")
                    default:
                        if let (named, negated) = Self.namedClass(x) { return .namedOrBreak(named, negated) }
                        throw VimRegex.Error("\\_" + String(Character(x)) + " is not supported")
                    }
                case "z":
                    guard i < scalars.count else { throw VimRegex.Error("Trailing \\z") }
                    let z = scalars[i]
                    i += 1
                    if z == "s" { return .op("zs") }
                    if z == "e" { return .op("ze") }
                    throw VimRegex.Error("\\z" + String(Character(z)) + " is not supported")
                case "1"..."9": throw VimRegex.Error("Back-references in a pattern are not supported")
                case "@": throw VimRegex.Error("\\@ (look-around) is not supported")
                case "&": throw VimRegex.Error("\\& is not supported")
                default:
                    if let (named, negated) = Self.namedClass(e) { return .named(named, negated) }
                    if let op = special(e, escaped: true) { return op }
                    return .char(e)
                }
            }
            if let op = special(c, escaped: false) { return op }
            return .char(c)
        }
        return .end
    }

    /// The class `\\x` names: `s` space, `D` not a digit, and so on.
    static func namedClass(_ e: Unicode.Scalar) -> (CharSet.Named, Bool)? {
        let table: [Unicode.Scalar: CharSet.Named] = [
            "s": .space, "d": .digit, "w": .word, "a": .alpha, "l": .lower, "u": .upper,
            "x": .hex, "o": .octal, "h": .head, "k": .keyword, "i": .keyword,
        ]
        if let named = table[e] { return (named, false) }
        if e.properties.isUppercase, let named = table[VimRegex.lower(e)] { return (named, true) }
        return nil
    }

    /// Whether `c`, escaped or not, is an operator at the current magic level.
    mutating func special(_ c: Unicode.Scalar, escaped: Bool) -> Token? {
        let veryMagic: Set<Unicode.Scalar> = ["(", ")", "|", "+", "=", "?", "{", "<", ">", "%", "@"]
        let magicChars: Set<Unicode.Scalar> = [".", "*", "[", "~"]
        let isOp: Bool
        if c == "^" || c == "$" {
            // Positional: the parser decides whether it is an anchor.
            isOp = !escaped
        } else if veryMagic.contains(c) {
            isOp = magic == 4 ? !escaped : escaped
        } else if magicChars.contains(c) {
            isOp = magic >= 3 ? !escaped : escaped
        } else {
            isOp = false
        }
        guard isOp else { return nil }
        if c == "%", i < scalars.count, scalars[i] == "(" { i += 1; return .op("%(") }
        return .op(String(Character(c)))
    }

    mutating func alternation() throws -> Node {
        var branches = [try concat()]
        while try peek() == .op("|") {
            _ = try next()
            branches.append(try concat())
        }
        return branches.count == 1 ? branches[0] : .alternation(branches)
    }

    mutating func concat() throws -> Node {
        var items: [Node] = []
        while true {
            let t = try peek()
            if t == .end || t == .op("|") || t == .op(")") { break }
            _ = try next()
            var atom: Node
            switch t {
            case .char(let c): atom = .char(c)
            case .named(let named, let negated):
                var set = CharSet()
                set.named = [(named, negated)]
                atom = .set(set)
            case .newline: atom = .newline
            case .anyOrBreak:
                var set = CharSet()
                set.negated = true  // nothing excluded: any character
                set.newline = true
                atom = .set(set)
            case .namedOrBreak(let named, let negated):
                var set = CharSet()
                set.named = [(named, negated)]
                set.newline = true
                atom = .set(set)
            case .op("^"):
                // Vim: an anchor at the start of a branch, or after `\n`.
                atom = items.isEmpty || { if case .newline = items.last! { return true } else { return false } }()
                    ? .bol : .char("^")
            case .op("$"):
                let after = try peek()
                atom = after == .end || after == .op("|") || after == .op(")") || after == .newline ? .eol : .char("$")
            case .op("."): atom = .any
            case .op("["): atom = try bracket()
            case .op("_["):
                guard case .set(var set) = try bracket() else { throw VimRegex.Error("Unmatched \\_[") }
                set.newline = true
                atom = .set(set)
            case .op("~"): throw VimRegex.Error("~ (the last replacement) is not supported in a pattern")
            case .op("@"): throw VimRegex.Error("\\@ (look-around) is not supported")
            case .op("%"): throw VimRegex.Error("This \\% item is not supported")
            case .op("<"): atom = .wordStart
            case .op(">"): atom = .wordEnd
            case .op("zs"): atom = .matchStart
            case .op("ze"): atom = .matchEnd
            case .op("("):
                groupCount += 1
                let index = groupCount
                guard index <= 9 else { throw VimRegex.Error("More than 9 groups") }
                let inner = try alternation()
                guard try next() == .op(")") else { throw VimRegex.Error("Unmatched \\(") }
                atom = .group(index, inner)
            case .op("%("):
                let inner = try alternation()
                guard try next() == .op(")") else { throw VimRegex.Error("Unmatched \\%(") }
                atom = .group(nil, inner)
            case .op("*"), .op("+"), .op("="), .op("?"), .op("{"):
                // A multi with nothing before it is a plain character, as in Vim.
                if t == .op("*"), items.isEmpty || { if case .bol = items.last! { return true } else { return false } }() {
                    atom = .char("*")
                    break
                }
                throw VimRegex.Error("Nothing to repeat before " + (t == .op("{") ? "\\{" : "a multi"))
            default:
                throw VimRegex.Error("Unexpected token")
            }
            atom = try multi(atom)
            items.append(atom)
        }
        return items.count == 1 ? items[0] : .concat(items)
    }

    mutating func multi(_ atom: Node) throws -> Node {
        var node = atom
        while true {
            switch try peek() {
            case .op("*"): _ = try next(); node = .repeated(node, min: 0, max: nil, greedy: true)
            case .op("+"): _ = try next(); node = .repeated(node, min: 1, max: nil, greedy: true)
            case .op("="), .op("?"): _ = try next(); node = .repeated(node, min: 0, max: 1, greedy: true)
            case .op("{"):
                _ = try next()
                node = try braces(node)
            default: return node
            }
        }
    }

    /// `\{n,m}` and friends, after the `{`: `\{}`, `\{n}`, `\{n,}`, `\{,m}`,
    /// and with a leading `-` the lazy forms.
    mutating func braces(_ atom: Node) throws -> Node {
        var body = ""
        while i < scalars.count {
            let c = scalars[i]
            i += 1
            if c == "\\", i < scalars.count, scalars[i] == "}" { i += 1; return try counted(atom, body) }
            if c == "}" { return try counted(atom, body) }
            body.unicodeScalars.append(c)
        }
        throw VimRegex.Error("Unmatched \\{")
    }

    func counted(_ atom: Node, _ text: String) throws -> Node {
        var body = Substring(text)
        let lazy = body.first == "-"
        if lazy { body = body.dropFirst() }
        func number(_ s: Substring) throws -> Int? {
            if s.isEmpty { return nil }
            guard let n = Int(s), n >= 0, n <= 1000 else { throw VimRegex.Error("Invalid count \\{" + text + "}") }
            return n
        }
        let parts = body.split(separator: ",", omittingEmptySubsequences: false)
        guard parts.count <= 2 else { throw VimRegex.Error("Invalid count \\{" + text + "}") }
        var low = try number(parts[0]) ?? 0
        var high: Int? = parts.count == 2 ? try number(parts[1]) : (try number(parts[0]))
        if parts.count == 1, parts[0].isEmpty { high = nil }
        if let h = high, h < low { (low, high) = (h, low) }
        return .repeated(atom, min: low, max: high, greedy: !lazy)
    }

    /// `[...]` after the `[`. Without a closing `]` Vim takes the `[`
    /// literally, and so does this.
    mutating func bracket() throws -> Node {
        let start = i
        var set = CharSet()
        if i < scalars.count, scalars[i] == "^" { set.negated = true; i += 1 }
        var first = true
        var previous: UInt32?
        while i < scalars.count {
            var c = scalars[i]
            if c == "]", !first {
                i += 1
                return .set(set)
            }
            first = false
            i += 1
            if c == "[", i < scalars.count, scalars[i] == ":" {
                if let close = (i..<scalars.count).first(where: { scalars[$0] == "]" && scalars[$0 - 1] == ":" }) {
                    let name = String(String.UnicodeScalarView(scalars[(i + 1)..<(close - 1)]))
                    let named: [CharSet.Named]? = [
                        "alpha": [.alpha], "digit": [.digit], "alnum": [.alpha, .digit], "space": [.space],
                        "blank": [.space], "lower": [.lower], "upper": [.upper], "xdigit": [.hex],
                    ][name]
                    guard let named else { throw VimRegex.Error("[:" + name + ":] is not supported") }
                    set.named += named.map { ($0, false) }
                    i = close + 1
                    previous = nil
                    continue
                }
            }
            if c == "\\", i < scalars.count {
                let e = scalars[i]
                i += 1
                switch e {
                case "t": c = "\t"
                case "e": c = "\u{1B}"
                case "r": c = "\r"
                case "n":
                    set.newline = true
                    previous = nil
                    continue
                case "\\", "]", "^", "-": c = e
                default:
                    // Vim keeps the backslash of an escape it does not know.
                    set.ranges.append(92...92)
                    c = e
                }
            } else if c == "-", let low = previous, i < scalars.count, scalars[i] != "]" {
                var high = scalars[i]
                i += 1
                if high == "\\", i < scalars.count { high = scalars[i]; i += 1 }
                guard high.value >= low else { throw VimRegex.Error("Reverse range in [ ]") }
                set.ranges.removeLast()
                set.ranges.append(low...high.value)
                previous = nil
                continue
            }
            set.ranges.append(c.value...c.value)
            previous = c.value
        }
        // No closing bracket: a literal `[`.
        i = start
        return .char("[")
    }
}

// MARK: - Program

private enum Inst {
    case char(Unicode.Scalar)
    case any
    case set(Int)
    case newline
    case bol, eol, wordStart, wordEnd
    case save(Int)
    case split(Int, Int)
    case jmp(Int)
    case progress(Int)
    case match
}

private struct Compiler {
    let ignoreCase: Bool
    var program: [Inst] = []
    var sets: [CharSet] = []
    /// 0 match start, 1 `\ze` (or -1), then two per group, then loop marks.
    var slots: Int

    init(ignoreCase: Bool, groups: Int) {
        self.ignoreCase = ignoreCase
        slots = 2 + groups * 2
    }

    mutating func emit(_ inst: Inst) { program.append(inst) }

    mutating func compile(_ node: Node) throws {
        guard program.count < 20_000 else { throw VimRegex.Error("Pattern too large") }
        switch node {
        case .char(let c): emit(.char(ignoreCase ? VimRegex.lower(c) : c))
        case .any: emit(.any)
        case .newline: emit(.newline)
        case .set(let set):
            sets.append(set)
            emit(.set(sets.count - 1))
        case .bol: emit(.bol)
        case .eol: emit(.eol)
        case .wordStart: emit(.wordStart)
        case .wordEnd: emit(.wordEnd)
        case .matchStart: emit(.save(0))
        case .matchEnd: emit(.save(1))
        case .group(let index, let inner):
            if let index { emit(.save(index * 2)) }
            try compile(inner)
            if let index { emit(.save(index * 2 + 1)) }
        case .concat(let nodes):
            for n in nodes { try compile(n) }
        case .alternation(let branches):
            var jumps: [Int] = []
            for (k, branch) in branches.enumerated() {
                if k < branches.count - 1 {
                    let split = program.count
                    emit(.split(split + 1, -1))
                    try compile(branch)
                    jumps.append(program.count)
                    emit(.jmp(-1))
                    program[split] = .split(split + 1, program.count)
                } else {
                    try compile(branch)
                }
            }
            for j in jumps { program[j] = .jmp(program.count) }
        case .repeated(let inner, let min, let max, let greedy):
            for _ in 0..<min { try compile(inner) }
            if let max {
                // Each optional copy may be skipped; skipping one skips the rest.
                var skips: [Int] = []
                for _ in min..<max {
                    skips.append(program.count)
                    emit(.split(-1, -1))
                    try compile(inner)
                }
                for s in skips {
                    program[s] = greedy ? .split(s + 1, program.count) : .split(program.count, s + 1)
                }
            } else {
                let loop = program.count
                emit(.split(-1, -1))
                if inner.canBeEmpty {
                    // An iteration that consumed nothing must not loop again.
                    let mark = slots
                    slots += 1
                    emit(.progress(mark))
                }
                try compile(inner)
                emit(.jmp(loop))
                program[loop] = greedy ? .split(loop + 1, program.count) : .split(program.count, loop + 1)
            }
        }
    }
}

private struct Machine {
    let program: [Inst]
    let sets: [CharSet]
    let bytes: UnsafeBufferPointer<UInt8>
    let ignoreCase: Bool
    var slots: [Int]
    var stack: [(Int, Int)] = []
    var steps = 0
    let searchBudget: Int

    init(program: [Inst], sets: [CharSet], bytes: UnsafeBufferPointer<UInt8>, slotCount: Int, ignoreCase: Bool,
         searchBudget: Int) {
        self.searchBudget = searchBudget
        self.program = program
        self.sets = sets
        self.bytes = bytes
        self.ignoreCase = ignoreCase
        slots = Array(repeating: -1, count: slotCount)
    }

    /// The scalar at `i` and its length; nil at the end or a line break.
    func scalar(at i: Int) -> (Unicode.Scalar, Int)? {
        let n = bytes.count
        guard i < n else { return nil }
        let b0 = bytes[i]
        if b0 < 0x80 {
            if b0 == 10 || b0 == 13 { return nil }
            return (Unicode.Scalar(b0), 1)
        }
        var length = 2
        var value = UInt32(b0 & 0x1F)
        if b0 >= 0xF0 { length = 4; value = UInt32(b0 & 0x07) } else if b0 >= 0xE0 { length = 3; value = UInt32(b0 & 0x0F) }
        guard i + length <= n else { return nil }
        for k in 1..<length { value = value << 6 | UInt32(bytes[i + k] & 0x3F) }
        return (Unicode.Scalar(value) ?? "\u{FFFD}", length)
    }

    /// Past the line break at `i` (CRLF as one), or nil when there is none.
    func lineBreak(at i: Int) -> Int? {
        guard i < bytes.count else { return nil }
        if bytes[i] == 10 { return i + 1 }
        if bytes[i] == 13 { return i + 1 < bytes.count && bytes[i + 1] == 10 ? i + 2 : i + 1 }
        return nil
    }

    func scalar(before i: Int) -> Unicode.Scalar? {
        guard i > 0 else { return nil }
        var j = i - 1
        while j > 0, bytes[j] & 0xC0 == 0x80 { j -= 1 }
        return scalar(at: j)?.0
    }

    func isWord(at i: Int) -> Bool { scalar(at: i).map { VimRegex.isWord($0.0) } ?? false }
    func isWord(before i: Int) -> Bool { scalar(before: i).map(VimRegex.isWord) ?? false }

    mutating func run(at start: Int, groupCount: Int) throws -> (Range<Int>, [Range<Int>?])? {
        for k in slots.indices { slots[k] = -1 }
        stack.removeAll(keepingCapacity: true)
        stack.append((0, start))
        let limit = min(searchBudget, steps + VimRegex.attemptBudget)
        while let (pc0, sp0) = stack.popLast() {
            if pc0 < 0 {
                slots[-1 - pc0] = sp0
                continue
            }
            var pc = pc0, sp = sp0
            thread: while true {
                steps += 1
                if steps > limit { throw VimRegex.Error("Pattern too complex for this buffer") }
                switch program[pc] {
                case .char(let c):
                    guard let (s, len) = scalar(at: sp) else { break thread }
                    if s != c, !(ignoreCase && VimRegex.lower(s) == c) { break thread }
                    sp += len
                    pc += 1
                case .any:
                    guard let (_, len) = scalar(at: sp) else { break thread }
                    sp += len
                    pc += 1
                case .set(let id):
                    if sets[id].newline, let after = lineBreak(at: sp) {
                        sp = after
                        pc += 1
                        continue
                    }
                    guard let (s, len) = scalar(at: sp), sets[id].contains(s, ignoreCase: ignoreCase) else { break thread }
                    sp += len
                    pc += 1
                case .newline:
                    guard let after = lineBreak(at: sp) else { break thread }
                    sp = after
                    pc += 1
                case .bol:
                    guard sp == 0 || bytes[sp - 1] == 10 || bytes[sp - 1] == 13 else { break thread }
                    pc += 1
                case .eol:
                    guard sp == bytes.count || bytes[sp] == 10 || bytes[sp] == 13 else { break thread }
                    pc += 1
                case .wordStart:
                    guard isWord(at: sp), !isWord(before: sp) else { break thread }
                    pc += 1
                case .wordEnd:
                    guard !isWord(at: sp), isWord(before: sp) else { break thread }
                    pc += 1
                case .save(let k):
                    stack.append((-1 - k, slots[k]))
                    slots[k] = sp
                    pc += 1
                case .progress(let k):
                    if slots[k] == sp { break thread }
                    stack.append((-1 - k, slots[k]))
                    slots[k] = sp
                    pc += 1
                case .split(let a, let b):
                    stack.append((b, sp))
                    pc = a
                case .jmp(let a):
                    pc = a
                case .match:
                    let begin = slots[0] < 0 ? start : slots[0]
                    var end = slots[1] >= 0 ? slots[1] : sp
                    if end < begin { end = begin }
                    var groups: [Range<Int>?] = []
                    for g in 1...max(1, groupCount) where g <= groupCount {
                        let a = slots[g * 2], b = slots[g * 2 + 1]
                        groups.append(a >= 0 && b >= a ? a..<b : nil)
                    }
                    return (begin..<end, groups)
                }
            }
        }
        return nil
    }
}

// MARK: - Replacement

/// The replacement half of `:s`, with Vim's specials: `&` and `\0` the
/// match, `\1`…`\9` its groups, `\u` `\l` the next character's case, `\U`
/// `\L` until `\e` or `\E`, `\r` a line break, `\t` a tab, and `\&` `\\`
/// `\~` themselves. `~` (the previous replacement) is expanded by the parser.
public struct VimReplacement: Equatable {
    enum Piece: Equatable {
        case text(String)
        case group(Int)
        case caseOne(upper: Bool)
        case caseRun(upper: Bool?)  // nil ends it
    }
    var pieces: [Piece] = []

    /// Whether the text depends on the match, so must be computed per match.
    public var usesMatch: Bool {
        pieces.contains { if case .text = $0 { return false } else { return true } }
    }

    /// `source` with escapes intact (the delimiter already unescaped).
    public init(_ source: String) throws {
        var chars = Substring(source)
        var text = ""
        func flush() {
            if !text.isEmpty { pieces.append(.text(text)); text = "" }
        }
        if source.hasPrefix("\\=") { throw VimRegex.Error("\\= (expressions) is not supported") }
        while let c = chars.first {
            chars = chars.dropFirst()
            if c == "&" { flush(); pieces.append(.group(0)); continue }
            guard c == "\\" else { text.append(c); continue }
            guard let e = chars.first else { text.append("\\"); break }
            chars = chars.dropFirst()
            switch e {
            case "0"..."9": flush(); pieces.append(.group(e.wholeNumberValue!))
            case "u", "l": flush(); pieces.append(.caseOne(upper: e == "u"))
            case "U", "L": flush(); pieces.append(.caseRun(upper: e == "U"))
            case "e", "E": flush(); pieces.append(.caseRun(upper: nil))
            case "r": text.append("\n")
            case "t": text.append("\t")
            case "n": throw VimRegex.Error("\\n in a replacement inserts a NUL in Vim; use \\r for a line break")
            case "\\", "&", "~": text.append(e)
            default: text.append(e)
            }
        }
        flush()
    }

    /// The text for one match: `group(0)` is the match, `group(n)` its n-th
    /// group (empty when it took no part).
    public func expand(_ group: (Int) -> String) -> String {
        var out = ""
        var one: Bool?
        var run: Bool?
        func put(_ s: String) {
            for ch in s {
                var piece = String(ch)
                if let upper = one {
                    piece = upper ? piece.uppercased() : piece.lowercased()
                    one = nil
                } else if let upper = run {
                    piece = upper ? piece.uppercased() : piece.lowercased()
                }
                out += piece
            }
        }
        for piece in pieces {
            switch piece {
            case .text(let s): put(s)
            case .group(let n): put(group(n))
            case .caseOne(let upper): one = upper
            case .caseRun(let upper): run = upper
            }
        }
        return out
    }
}
