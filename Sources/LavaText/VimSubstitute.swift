/// A line address of an Ex command: `5`, `.`, `$`, `'<`, `'>`, each with
/// `+n`/`-n` offsets after it, or offsets alone (from the current line).
public struct VimAddress: Equatable, Sendable {
    public enum Base: Equatable, Sendable { case current, last, line(Int), visualStart, visualEnd, mark(Character) }
    public var base: Base
    public var offset = 0
}

/// The lines an Ex command addresses: none given means the current line,
/// `%` the whole buffer.
public struct VimLineRange: Equatable, Sendable {
    public var start: VimAddress
    public var end: VimAddress?

    public static let current = VimLineRange(start: VimAddress(base: .current))
    public static let whole = VimLineRange(start: VimAddress(base: .line(1)), end: VimAddress(base: .last))

    /// Zero-based lines, inclusive. `visual` is the last Visual selection's
    /// lines, if there was one.
    public func resolve(caretLine: Int, lastLine: Int, visual: ClosedRange<Int>?,
                        mark: (Character) -> Int? = { _ in nil }) throws -> ClosedRange<Int> {
        func line(_ address: VimAddress) throws -> Int {
            let base: Int
            switch address.base {
            case .current: base = caretLine
            case .last: base = lastLine
            case .line(let n): base = n - 1
            case .visualStart, .visualEnd:
                guard let visual else { throw VimRegex.Error("No Visual selection yet") }
                base = address.base == .visualStart ? visual.lowerBound : visual.upperBound
            case .mark(let name):
                guard let line = mark(name) else { throw VimRegex.Error("Mark not set: " + String(name)) }
                base = line
            }
            let resolved = base + address.offset
            guard resolved >= 0, resolved <= lastLine else { throw VimRegex.Error("Invalid range") }
            return resolved
        }
        let a = try line(start)
        let b = try end.map(line) ?? a
        guard a <= b else { throw VimRegex.Error("Backwards range") }
        return a...b
    }

    /// Reads a range at the start of `text`, returning it and what follows.
    /// Nil range when there is none.
    static func parse(_ text: Substring) -> (VimLineRange?, Substring) {
        var rest = text
        if rest.first == "%" { return (.whole, rest.dropFirst()) }
        func address() -> VimAddress? {
            var base: VimAddress.Base?
            if let c = rest.first {
                if c == "." { base = .current; rest = rest.dropFirst() }
                else if c == "$" { base = .last; rest = rest.dropFirst() }
                else if rest.hasPrefix("'<") { base = .visualStart; rest = rest.dropFirst(2) }
                else if rest.hasPrefix("'>") { base = .visualEnd; rest = rest.dropFirst(2) }
                else if c == "'", let name = rest.dropFirst().first, name.isASCII, name.isLetter || name.isNumber {
                    base = .mark(name)
                    rest = rest.dropFirst(2)
                }
                else if c.isASCII, c.isNumber {
                    let digits = rest.prefix { $0.isASCII && $0.isNumber }
                    base = .line(Int(digits) ?? 0)
                    rest = rest.dropFirst(digits.count)
                }
            }
            var offset = 0
            var sawOffset = false
            while let sign = rest.first, sign == "+" || sign == "-" {
                rest = rest.dropFirst()
                let digits = rest.prefix { $0.isASCII && $0.isNumber }
                rest = rest.dropFirst(digits.count)
                offset += (sign == "+" ? 1 : -1) * (Int(digits) ?? 1)
                sawOffset = true
            }
            guard base != nil || sawOffset else { return nil }
            return VimAddress(base: base ?? .current, offset: offset)
        }
        guard let first = address() else { return (nil, text) }
        var range = VimLineRange(start: first)
        if let sep = rest.first, sep == "," || sep == ";" {
            rest = rest.dropFirst()
            range.end = address() ?? VimAddress(base: .current)
        }
        return (range, rest)
    }
}

/// `:s` (Vim roadmap, milestones 5 and 6).
///
/// One parser serves the prompt while it is typed and the command when it is
/// submitted, so the preview can never describe different edits from the ones
/// Enter makes. The pattern is a `VimRegex`; anything this does not
/// implement is reported as a `problem` rather than read some other way: a
/// command must not quietly act on other text than its author meant.
public struct VimSubstitution {
    public var range: VimLineRange
    /// The pattern as typed, with the delimiter unescaped. Empty means "the
    /// last search pattern", as in Vim.
    public var pattern: String
    /// Nil until the delimiter after the pattern is typed: the prompt is then
    /// still a search, and only matches are shown.
    public var replacement: VimReplacement?
    /// The replacement as typed, for `~` in the next one.
    public var replacementSource: String?
    public var global = false
    /// `i`/`I`; nil leaves it to the pattern (`\c`).
    public var ignoreCase: Bool?
    /// `e`: no error when nothing matches.
    public var quiet = false
    /// `c`: ask before each substitution.
    public var confirm = false
    /// Why this command cannot run; reported at submission, and the preview
    /// is withheld.
    public var problem: String?

    /// Parses a prompt that starts with `:`. Nil when it is not a substitute
    /// command, or not far enough typed to be one (`:%s`). `previous` is the
    /// last replacement, which `~` stands for.
    public static func parse(_ prompt: String, previous: String = "") -> VimSubstitution? {
        var rest = Substring(prompt)
        guard rest.first == ":" else { return nil }
        rest = rest.dropFirst().drop { $0 == " " }
        let (parsedRange, afterRange) = VimLineRange.parse(rest)
        rest = afterRange.drop { $0 == " " }
        let name = rest.prefix { $0.isLetter }
        guard !name.isEmpty, "substitute".hasPrefix(name) else { return nil }
        rest = rest.dropFirst(name.count)
        guard let delimiter = rest.first else { return nil }
        // Vim's rule for the delimiter; anything else is a different command.
        guard !delimiter.isLetter, !delimiter.isNumber, delimiter.isASCII,
              !"\\\"| ".contains(delimiter) else { return nil }
        rest = rest.dropFirst()

        var result = VimSubstitution(range: parsedRange ?? .current, pattern: "")
        func refuse(_ reason: String) { if result.problem == nil { result.problem = reason } }

        // Pattern: up to an unescaped delimiter. Escapes stay for the regex,
        // except the delimiter's own.
        var closed = false
        while let c = rest.first {
            rest = rest.dropFirst()
            if c == delimiter { closed = true; break }
            if c == "\\", let next = rest.first {
                rest = rest.dropFirst()
                if next == delimiter { result.pattern.append(next) } else { result.pattern += "\\" + String(next) }
                continue
            }
            result.pattern.append(c)
        }
        guard closed else { return result }

        // Replacement: up to an unescaped delimiter, or the end. `~` is the
        // previous replacement, as typed.
        var source = ""
        closed = false
        while let c = rest.first {
            rest = rest.dropFirst()
            if c == delimiter { closed = true; break }
            if c == "\\", let next = rest.first {
                rest = rest.dropFirst()
                source += next == delimiter ? String(next) : "\\" + String(next)
                continue
            }
            if c == "~" { source += previous; continue }
            source.append(c)
        }
        result.replacementSource = source
        do {
            result.replacement = try VimReplacement(source)
        } catch let error as VimRegex.Error {
            result.replacement = try? VimReplacement("")
            refuse(error.message)
        } catch {}
        guard closed else { return result }

        // Flags. `g` toggles, as Vim's does: `gg` is no `g` at all.
        for c in rest {
            switch c {
            case "g": result.global.toggle()
            case "i": result.ignoreCase = true
            case "I": result.ignoreCase = false
            case "e": result.quiet = true
            case "c": result.confirm = true
            case " ": continue
            default: refuse("The flag or count " + String(c) + " is not supported")
            }
        }
        return result
    }
}

/// `:g/pattern/command`, `:g!` and `:v` (its inverse): run a command on
/// every line in the range — the whole buffer unless one is given — that
/// has a match, or that has none. The commands are `d` and `s`, which is
/// what `:g` is mostly used for; anything else is a `problem`, for the same
/// reason as in `VimSubstitution`.
public struct VimGlobal {
    public enum Command {
        /// Still being typed: the pattern, or nothing after it yet.
        case none
        /// `d`, into a register if one is named (`:g/x/d a`).
        case delete(Character?)
        /// `s` on each marked line; an empty pattern is `:g`'s own.
        case substitute(VimSubstitution)
    }
    public var range: VimLineRange
    /// Empty means the last search pattern.
    public var pattern: String
    /// `:g!` and `:v`: the lines without a match.
    public var invert: Bool
    public var command: Command = .none
    public var problem: String?

    public static func parse(_ prompt: String, previous: String = "") -> VimGlobal? {
        var rest = Substring(prompt)
        guard rest.first == ":" else { return nil }
        rest = rest.dropFirst().drop { $0 == " " }
        let (parsedRange, afterRange) = VimLineRange.parse(rest)
        rest = afterRange.drop { $0 == " " }
        let name = rest.prefix { $0.isLetter }
        let isGlobal = !name.isEmpty && "global".hasPrefix(name)
        let isInverse = !name.isEmpty && name.first == "v" && "vglobal".hasPrefix(name)
        guard isGlobal || isInverse else { return nil }
        rest = rest.dropFirst(name.count)
        var invert = isInverse
        if rest.first == "!" {
            // `:v!` is not a command; `:g!` is `:v`.
            guard isGlobal else { return nil }
            invert = true
            rest = rest.dropFirst()
        }
        guard let delimiter = rest.first else { return nil }
        guard delimiter.isASCII, !delimiter.isLetter, !delimiter.isNumber,
              !"\\\"| ".contains(delimiter) else { return nil }
        rest = rest.dropFirst()

        var result = VimGlobal(range: parsedRange ?? .whole, pattern: "", invert: invert)
        var closed = false
        while let c = rest.first {
            rest = rest.dropFirst()
            if c == delimiter { closed = true; break }
            if c == "\\", let next = rest.first {
                rest = rest.dropFirst()
                if next == delimiter { result.pattern.append(next) } else { result.pattern += "\\" + String(next) }
                continue
            }
            result.pattern.append(c)
        }
        guard closed else { return result }

        let command = rest.drop { $0 == " " }
        if command.isEmpty { return result }
        let commandName = command.prefix { $0.isLetter }
        // `s` on its way to its delimiter.
        if command.count == commandName.count, "substitute".hasPrefix(commandName) { return result }
        if VimExName.resolve(commandName) == "delete" {
            let argument = command.dropFirst(commandName.count).filter { $0 != " " }
            if argument.isEmpty {
                result.command = .delete(nil)
                return result
            }
            if argument.count == 1, let register = argument.first, !register.isNumber,
               VimRegisters.isRegisterName(register) {
                result.command = .delete(register)
                return result
            }
        }
        if let substitution = VimSubstitution.parse(":" + command, previous: previous) {
            if VimLineRange.parse(command).0 != nil {
                result.problem = "A range inside :g is not supported"
            }
            result.command = .substitute(substitution)
            return result
        }
        result.problem = "Only d and s are supported after :g"
        return result
    }
}

/// What a `:` prompt is, as far as the parts this implements go.
public enum VimExCommand {
    case write
    /// `:q`, `:q!`, `:wq`, `:x`: close the tab, writing first for `wq` (and
    /// for `x` when modified); `force` discards unsaved changes.
    case quit(write: Bool, onlyIfModified: Bool, force: Bool)
    /// `:e path`, `:e` (the file again), `:e!` (discarding changes).
    case edit(path: String, force: Bool)
    /// `:bn`, `:bp`: the next or previous tab.
    case buffer(next: Bool)
    /// `:noh`: hide the search highlight until the next search.
    case noHighlight
    /// `:sort` with its flags: `!` reverse, `i` ignore case, `n` numeric,
    /// `u` unique. No range means the whole buffer.
    case sort(VimLineRange, reverse: Bool, ignoreCase: Bool, numeric: Bool, unique: Bool)
    case substitute(VimSubstitution)
    case global(VimGlobal)
    /// `:reg`, `:di`, with the registers to show (all when empty).
    case registers(String)
    /// `:[range]d [x] [count]`.
    case deleteLines(VimLineRange, register: Character?, count: Int?)
    /// `:[range]y [x] [count]`.
    case yankLines(VimLineRange, register: Character?, count: Int?)
    /// `:[line]pu[t][!] [x]`: the register as whole lines, below the line or
    /// (with `!`) above it. A nil line is `:0put`, above the first.
    case put(VimLineRange?, above: Bool, register: Character?)
    /// `:split`, `:vsplit`, `:new`, `:vnew`, `:only`, `:close`.
    case window(VimWindowCommand)
    /// `:42`, `:$`, `:'<`: go to that line.
    case line(VimLineRange)
    /// Still on its way to a command this knows.
    case incomplete
    case unknown

    public static func parse(_ prompt: String, previous: String = "") -> VimExCommand {
        if let substitution = VimSubstitution.parse(prompt, previous: previous) { return .substitute(substitution) }
        if let global = VimGlobal.parse(prompt, previous: previous) { return .global(global) }
        var rest = Substring(prompt.dropFirst()).drop { $0 == " " }
        if rest.isEmpty { return .incomplete }
        let (range, after) = VimLineRange.parse(rest)
        rest = after.drop { $0 == " " }
        if rest.isEmpty { return range.map(VimExCommand.line) ?? .incomplete }
        let typed = rest.prefix { $0.isLetter }
        let tail = rest.dropFirst(typed.count)
        let bang = tail.first == "!"
        let argument = String((bang ? tail.dropFirst() : tail).drop { $0 == " " })
        // A digit may follow `:d` and `:y` directly, as a count (`:d3`).
        let separated = tail.isEmpty || bang || tail.first == " " || tail.first?.isNumber == true
        guard let name = VimExName.resolve(typed), separated else {
            // `:'` waiting for its mark, or a name still on its way to the
            // shortest form it may take (`:re` of `:reg`).
            if rest == "'" || (tail.isEmpty && VimExName.isPartial(typed)) { return .incomplete }
            return .unknown
        }
        switch name {
        case "write" where range == nil && tail.isEmpty: return .write
        case "edit" where range == nil: return .edit(path: argument, force: bang)
        case "quit" where range == nil && argument.isEmpty:
            return .quit(write: false, onlyIfModified: false, force: bang)
        case "wq" where range == nil && argument.isEmpty: return .quit(write: true, onlyIfModified: false, force: bang)
        case "xit" where range == nil && argument.isEmpty: return .quit(write: true, onlyIfModified: true, force: bang)
        case "bnext" where range == nil && argument.isEmpty: return .buffer(next: true)
        case "bprevious", "bNext": return range == nil && argument.isEmpty ? .buffer(next: false) : .unknown
        case "nohlsearch" where range == nil && argument.isEmpty && !bang: return .noHighlight
        case "sort":
            let flags = argument.filter { $0 != " " }
            guard flags.allSatisfy({ "inu".contains($0) }) else { return .unknown }
            return .sort(range ?? .whole, reverse: bang, ignoreCase: flags.contains("i"),
                         numeric: flags.contains("n"), unique: flags.contains("u"))
        case "registers", "display":
            guard range == nil, !bang else { return .unknown }
            return .registers(argument.filter { $0 != " " })
        case "delete", "yank":
            guard !bang, let (register, count) = registerAndCount(argument) else { return .unknown }
            return name == "delete" ? .deleteLines(range ?? .current, register: register, count: count)
                                    : .yankLines(range ?? .current, register: register, count: count)
        case "put":
            let register: Character?
            switch argument.count {
            case 0: register = nil
            case 1 where VimRegisters.isRegisterName(argument.first!): register = argument.first
            default: return .unknown
            }
            // `:0put` goes above the first line, an address no other
            // command takes.
            if let start = range?.start, start == VimAddress(base: .line(0)), range?.end == nil {
                return .put(nil, above: true, register: register)
            }
            return .put(range ?? .current, above: bang, register: register)
        case "split", "vsplit":
            guard range == nil else { return .unknown }
            return .window(.split(columns: name == "vsplit", path: argument.isEmpty ? nil : argument))
        case "new", "vnew":
            guard range == nil, argument.isEmpty else { return .unknown }
            return .window(.new(columns: name == "vnew"))
        case "only", "close":
            guard range == nil, argument.isEmpty else { return .unknown }
            return .window(name == "only" ? .only : .close)
        case "substitute", "global", "vglobal":
            // Their own parsers took them once the delimiter is typed.
            return tail.isEmpty ? .incomplete : .unknown
        default:
            return .unknown
        }
    }

    /// `:d` and `:y`'s argument: a register, a count, or both (`:d a 3`).
    /// A digit is a count, never a numbered register, as in Vim.
    static func registerAndCount(_ argument: String) -> (Character?, Int?)? {
        var rest = Substring(argument)
        var register: Character?
        if let first = rest.first, !first.isNumber {
            guard VimRegisters.isRegisterName(first) else { return nil }
            register = first
            rest = rest.dropFirst().drop { $0 == " " }
        }
        guard !rest.isEmpty else { return (register, nil) }
        guard let count = Int(rest), count > 0 else { return nil }
        return (register, count)
    }
}

/// Ex command names, and the shortest each may be typed as — Vim's
/// `:reg[isters]`. Not a prefix tree: Vim's rule is not "shortest unique
/// prefix" (`:s` is substitute although `:sort` and `:set` start with it),
/// so the shortest form is part of each name, and resolving is one pass
/// over a short table — a few hundred nanoseconds, against a keystroke.
public enum VimExName {
    static let table: [(name: String, shortest: Int)] = [
        ("bNext", 2), ("bnext", 2), ("bprevious", 2), ("close", 3), ("delete", 1), ("display", 2),
        ("edit", 1), ("global", 1), ("new", 3), ("nohlsearch", 3), ("only", 2), ("put", 2), ("quit", 1),
        ("registers", 3), ("sort", 3), ("split", 2), ("substitute", 1), ("vglobal", 1), ("vnew", 3),
        ("vsplit", 2), ("wq", 2), ("write", 1), ("xit", 1), ("yank", 1),
    ]

    /// The full name `typed` stands for, or nil.
    public static func resolve(_ typed: Substring) -> String? {
        guard !typed.isEmpty else { return nil }
        return table.first { typed.count >= $0.shortest && $0.name.hasPrefix(typed) }?.name
    }

    /// Whether `typed` is on its way to a name, but shorter than it may be.
    static func isPartial(_ typed: Substring) -> Bool {
        !typed.isEmpty && table.contains { $0.name.hasPrefix(typed) }
    }
}

/// Logical-line arithmetic over a whole buffer, as LavaText's own model
/// counts lines: every `Character.isNewline` ends one, so CRLF is one break.
public enum TextLines {
    /// The zero-based line of each character offset in `offsets`, which must
    /// be ascending. One pass over the text, over bytes when it is ASCII.
    public static func lineNumbers(of offsets: [Int], in text: String) -> [Int] {
        guard !offsets.isEmpty else { return [] }
        var result: [Int] = []
        result.reserveCapacity(offsets.count)
        var line = 0
        var position = 0
        var next = 0
        let utf8 = text.utf8
        if utf8.count == text.count {
            // One byte per character, and no CRLF (it would be two bytes and
            // one character): byte offsets are character offsets.
            let fast: [Int]? = utf8.withContiguousStorageIfAvailable { bytes in
                var out: [Int] = []
                out.reserveCapacity(offsets.count)
                for i in 0..<bytes.count {
                    while next < offsets.count, offsets[next] <= i { out.append(line); next += 1 }
                    if next == offsets.count { break }
                    let b = bytes[i]
                    if b == 10 || b == 13 || b == 11 || b == 12 { line += 1 }
                }
                while next < offsets.count { out.append(line); next += 1 }
                return out
            }
            if let fast { return fast }
            line = 0
            next = 0
        }
        for c in text {
            while next < offsets.count, offsets[next] <= position { result.append(line); next += 1 }
            if next == offsets.count { break }
            if c.isNewline { line += 1 }
            position += 1
        }
        while next < offsets.count { result.append(line); next += 1 }
        return result
    }
}

/// What a Vim prompt shows in the document while it is being typed: the
/// matches of a `/` search, or of a substitute's pattern, and — once the
/// replacement has started — each match struck through with its replacement
/// beside it. Character offsets into the buffer at `revision`.
public struct VimPreview: Equatable {
    public var revision: UInt64
    public var matches: [Range<Int>]
    /// One per match once the replacement has started; nil while only the
    /// pattern is known.
    public var replacements: [String]?
    /// The match a search would land on, for highlighting and revealing.
    public var current: Int?
}
