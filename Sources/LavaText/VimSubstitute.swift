/// `:s` and `:%s` with a literal pattern (Vim roadmap, milestone 5).
///
/// One parser serves the prompt while it is typed and the command when it is
/// submitted, so the preview can never describe different edits from the ones
/// Enter makes. Until regex support lands, anything Vim would read as pattern
/// or replacement magic is reported as unsupported rather than taken
/// literally: a command must not quietly act on other text than its author
/// meant.
public struct VimSubstitution: Equatable {
    public enum Scope: Equatable { case line, all }

    public var scope: Scope
    /// The literal text to find, escapes resolved. Empty means "the last
    /// search pattern", as in Vim.
    public var pattern: String
    /// Nil until the delimiter after the pattern is typed: the prompt is then
    /// still a search, and only matches are shown.
    public var replacement: String?
    public var global = false
    public var ignoreCase = false
    /// `e`: no error when nothing matches.
    public var quiet = false
    /// Why this command cannot run yet; reported at submission, and the
    /// preview is withheld.
    public var unsupported: String?

    /// Parses a prompt that starts with `:`. Nil when it is not a substitute
    /// command, or not far enough typed to be one (`:%s`).
    public static func parse(_ prompt: String) -> VimSubstitution? {
        var rest = Substring(prompt)
        guard rest.first == ":" else { return nil }
        rest = rest.dropFirst().drop { $0 == " " }
        var scope = Scope.line
        if rest.first == "%" { scope = .all; rest = rest.dropFirst() }
        let name = rest.prefix { $0.isLetter }
        guard !name.isEmpty, "substitute".hasPrefix(name) else { return nil }
        rest = rest.dropFirst(name.count)
        guard let delimiter = rest.first else { return nil }
        // Vim's rule for the delimiter; anything else is a different command.
        guard !delimiter.isLetter, !delimiter.isNumber, delimiter.isASCII,
              !"\\\"| ".contains(delimiter) else { return nil }
        rest = rest.dropFirst()

        var result = VimSubstitution(scope: scope, pattern: "")
        func refuse(_ reason: String) { if result.unsupported == nil { result.unsupported = reason } }

        // Pattern: up to an unescaped delimiter.
        var closed = false
        let magic: Set<Character> = [".", "*", "[", "~"]
        while let c = rest.first {
            rest = rest.dropFirst()
            if c == delimiter { closed = true; break }
            if c == "\\" {
                guard let next = rest.first else { refuse("a trailing \\ in the pattern"); break }
                rest = rest.dropFirst()
                if next == delimiter, !magic.contains(next), next != "^", next != "$" {
                    result.pattern.append(next)
                } else if next == "\\" {
                    result.pattern.append("\\")
                } else {
                    refuse("\\" + String(next) + " in the pattern")
                }
                continue
            }
            if magic.contains(c) { refuse(String(c) + " in the pattern (regular expressions)") }
            if c == "^", result.pattern.isEmpty { refuse("^ in the pattern (regular expressions)") }
            if c == "$", rest.isEmpty || rest.first == delimiter { refuse("$ in the pattern (regular expressions)") }
            result.pattern.append(c)
        }
        guard closed else { return result }

        // Replacement: up to an unescaped delimiter, or the end.
        var replacement = ""
        closed = false
        while let c = rest.first {
            rest = rest.dropFirst()
            if c == delimiter { closed = true; break }
            if c == "\\" {
                guard let next = rest.first else { refuse("a trailing \\ in the replacement"); break }
                rest = rest.dropFirst()
                switch next {
                case delimiter, "\\", "&", "~": replacement.append(next)
                // The whole match. A literal pattern's match is the pattern
                // itself, except for its case under `i`, resolved per match.
                case "0": replacement.append(Self.wholeMatch)
                default: refuse("\\" + String(next) + " in the replacement")
                }
                continue
            }
            if c == "&" { replacement.append(Self.wholeMatch); continue }
            if c == "~" { refuse("~ in the replacement (the previous replacement)") }
            replacement.append(c)
        }
        result.replacement = replacement
        guard closed else { return result }

        // Flags. `g` toggles, as Vim's does: `gg` is no `g` at all.
        for c in rest {
            switch c {
            case "g": result.global.toggle()
            case "i": result.ignoreCase = true
            case "I": result.ignoreCase = false
            case "e": result.quiet = true
            case " ": continue
            default: refuse("the flag or count " + String(c))
            }
        }
        return result
    }

    /// Stands for the matched text inside `replacement`. A private-use
    /// scalar, so nothing typed collides with it.
    static let wholeMatch: Character = "\u{F8FF}"

    /// The text that replaces `match`.
    public func replacement(for match: Substring) -> String? {
        guard let replacement else { return nil }
        guard replacement.contains(Self.wholeMatch) else { return replacement }
        var out = ""
        for c in replacement {
            if c == Self.wholeMatch { out += match } else { out.append(c) }
        }
        return out
    }

    /// The matches this command addresses in `text`, in order, as character
    /// offsets. `caretLine` is the zero-based logical line `:s` acts on.
    /// `everyMatch` ignores the `g` flag, for highlighting while only the
    /// pattern has been typed.
    public func matches(in text: String, pattern: String, caretLine: Int, everyMatch: Bool = false,
                        wholeWord: Bool = false) -> [Range<Int>] {
        var found = TextSearch.locate(pattern, in: text, caseSensitive: !ignoreCase)
        if wholeWord { found = TextLines.wholeWords(found, in: text) }
        guard !found.isEmpty else { return [] }
        let lines = TextLines.lineNumbers(of: found.map(\.lowerBound), in: text)
        var result: [Range<Int>] = []
        var lastLine = -1
        for (match, line) in zip(found, lines) {
            if scope == .line, line != caretLine { continue }
            if !global, !everyMatch, line == lastLine { continue }
            lastLine = line
            result.append(match)
        }
        return result
    }
}

/// Logical-line arithmetic over a whole buffer, as LavaText's own model
/// counts lines: every `Character.isNewline` ends one, so CRLF is one break.
public enum TextLines {
    /// The matches, ascending, that are whole words: no word character
    /// (`TextEditingState.isWordCharacter`) touches either end. One pass.
    public static func wholeWords(_ matches: [Range<Int>], in text: String) -> [Range<Int>] {
        guard !matches.isEmpty else { return [] }
        // The character at each offset either side of every match, in order.
        var probes: [Int] = []
        probes.reserveCapacity(matches.count * 2)
        for match in matches {
            if match.lowerBound > 0 { probes.append(match.lowerBound - 1) }
            probes.append(match.upperBound)
        }
        probes.sort()
        var isWord: [Int: Bool] = [:]
        var next = 0, offset = 0
        for c in text {
            while next < probes.count, probes[next] < offset { next += 1 }
            if next == probes.count { break }
            if probes[next] == offset { isWord[offset] = TextEditingState.isWordCharacter(c) }
            offset += 1
        }
        return matches.filter { match in
            (match.lowerBound == 0 || isWord[match.lowerBound - 1] != true) && isWord[match.upperBound] != true
        }
    }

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
