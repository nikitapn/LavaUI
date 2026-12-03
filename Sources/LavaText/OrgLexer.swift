/// Stateful line-by-line lexer for Org-mode documents.
///
/// Tracks multiline regions (drawers, `#+begin_src` blocks with delegated code
/// lexing, and literal/quote/comment blocks) so `SyntaxHighlighter.Cache` only
/// re-lexes from the edited line until state converges.
public enum OrgLexerState: Hashable, Sendable {
    public enum SrcLanguage: Hashable, Sendable {
        case swift, c, python, javascript

        var codeLanguage: CodeLanguage {
            switch self {
            case .swift: return .swift
            case .c: return .c
            case .python: return .python
            case .javascript: return .javascript
            }
        }

        static func parse(_ raw: String) -> SrcLanguage? {
            switch raw.lowercased() {
            case "swift": return .swift
            case "c", "cpp", "c++", "cc", "cxx", "h", "hpp", "objc", "objective-c": return .c
            case "python", "py", "python3": return .python
            case "js", "javascript", "ts", "typescript", "jsx", "tsx": return .javascript
            default: return nil
            }
        }
    }

    public enum BlockKind: Hashable, Sendable {
        case quote
        case comment
        case literal
    }

    case normal
    case drawer
    case srcBlock(language: SrcLanguage?, codeState: CodeLexerState)
    case block(kind: BlockKind, endMarker: String)
}

public struct OrgLexer: StatefulLexer {
    public static var initialState: OrgLexerState { .normal }

    // Pre-interned HighlightName indices so lexing a line never touches the registry lock.
    private let headingStars = HighlightName.index(of: "org.heading.stars")
    private let heading1 = HighlightName.index(of: "org.heading.1")
    private let heading2 = HighlightName.index(of: "org.heading.2")
    private let heading3 = HighlightName.index(of: "org.heading.3")
    private let heading4 = HighlightName.index(of: "org.heading.4")
    private let todo = HighlightName.index(of: "org.todo")
    private let done = HighlightName.index(of: "org.done")
    private let priority = HighlightName.index(of: "org.priority")
    private let tag = HighlightName.index(of: "org.tag")
    private let meta = HighlightName.index(of: "org.meta")
    private let drawer = HighlightName.index(of: "org.drawer")
    private let property = HighlightName.index(of: "org.property")
    private let tablePipe = HighlightName.index(of: "org.table.pipe")
    private let tableRule = HighlightName.index(of: "org.table.rule")
    private let rule = HighlightName.index(of: "org.rule")
    private let listBullet = HighlightName.index(of: "org.list.bullet")
    private let checkboxUnchecked = HighlightName.index(of: "org.checkbox.unchecked")
    private let checkboxChecked = HighlightName.index(of: "org.checkbox.checked")
    private let bold = HighlightName.index(of: "org.bold")
    private let italic = HighlightName.index(of: "org.italic")
    private let underline = HighlightName.index(of: "org.underline")
    private let strike = HighlightName.index(of: "org.strike")
    private let code = HighlightName.index(of: "org.code")
    private let linkMeta = HighlightName.index(of: "org.link.meta")
    private let link = HighlightName.index(of: "org.link")
    private let timestampActive = HighlightName.index(of: "org.timestamp.active")
    private let timestampInactive = HighlightName.index(of: "org.timestamp.inactive")
    private let quote = HighlightName.index(of: "org.quote")
    private let codeBlock = HighlightName.index(of: "org.code.block")
    private let comment = HighlightName.comment

    private let swiftLexer = CodeLexer(.swift)
    private let cLexer = CodeLexer(.c)
    private let pythonLexer = CodeLexer(.python)
    private let jsLexer = CodeLexer(.javascript)

    private static let todoKeywords: Set<String> = [
        "TODO", "NEXT", "IN-PROGRESS", "DOING", "WAITING", "HOLD", "FIXME", "BUG",
    ]
    private static let doneKeywords: Set<String> = [
        "DONE", "CANCELLED", "CANCELED", "KILL", "FIXED",
    ]

    public init() {}

    public func highlight(
        _ line: String, state: OrgLexerState
    ) -> (spans: [HighlightSpan], nextState: OrgLexerState) {
        let chars = Array(line)
        let count = chars.count
        guard count > 0 else { return ([], state) }

        let leading = chars.firstIndex(where: { $0 != " " && $0 != "\t" }) ?? count
        let trimmed = leading < count ? String(chars[leading..<count]) : ""
        let lowerTrimmed = trimmed.lowercased()

        // 1. Inside multiline states.
        switch state {
        case .drawer:
            if lowerTrimmed.trimmingTrailingSpaces == ":end:" {
                return ([HighlightSpan(range: leading..<count, styleIndex: drawer)], .normal)
            }
            if leading < count, chars[leading] == ":",
               let secondColon = chars[(leading + 1)..<count].firstIndex(of: ":")
            {
                var spans = [HighlightSpan(range: leading..<(secondColon + 1), styleIndex: property)]
                if secondColon + 1 < count {
                    spans.append(HighlightSpan(range: (secondColon + 1)..<count, styleIndex: drawer))
                }
                return (spans, .drawer)
            }
            return ([HighlightSpan(range: 0..<count, styleIndex: drawer)], .drawer)

        case .srcBlock(let lang, let codeState):
            if lowerTrimmed.hasPrefix("#+end_src") &&
                (lowerTrimmed.count == 9 || lowerTrimmed.dropFirst(9).allSatisfy { $0 == " " || $0 == "\t" })
            {
                return ([HighlightSpan(range: leading..<count, styleIndex: meta)], .normal)
            }
            if let lang {
                let (spans, nextCodeState) = codeLexer(for: lang).highlight(line, state: codeState)
                return (spans, .srcBlock(language: lang, codeState: nextCodeState))
            }
            return ([HighlightSpan(range: 0..<count, styleIndex: codeBlock)], state)

        case .block(let kind, let endMarker):
            if lowerTrimmed.hasPrefix(endMarker) &&
                (lowerTrimmed.count == endMarker.count || lowerTrimmed.dropFirst(endMarker.count).allSatisfy { $0 == " " || $0 == "\t" })
            {
                return ([HighlightSpan(range: leading..<count, styleIndex: meta)], .normal)
            }
            switch kind {
            case .comment:
                return ([HighlightSpan(range: 0..<count, styleIndex: comment)], state)
            case .literal:
                return ([HighlightSpan(range: 0..<count, styleIndex: codeBlock)], state)
            case .quote:
                var spans: [HighlightSpan] = []
                scanInline(chars, in: 0..<count, baseStyle: quote, into: &spans)
                return (spans, state)
            }

        case .normal:
            break
        }

        // 2. Headings: one or more '*' at column 0 followed by a space.
        if chars[0] == "*" {
            var stars = 0
            while stars < count && chars[stars] == "*" { stars += 1 }
            if stars < count && chars[stars] == " " {
                return (lexHeading(chars, stars: stars), .normal)
            }
        }

        // 3. Directives & block openers: `#+...`
        if lowerTrimmed.hasPrefix("#+") {
            return lexDirective(chars, leading: leading, lowerTrimmed: lowerTrimmed)
        }

        // 4. Comments: `#` followed by space or end of line.
        if leading < count, chars[leading] == "#",
           leading + 1 == count || chars[leading + 1] == " " || chars[leading + 1] == "\t"
        {
            return ([HighlightSpan(range: leading..<count, styleIndex: comment)], .normal)
        }

        // 5. Drawer opener: `:NAME:` on its own line (e.g. `:PROPERTIES:`, `:LOGBOOK:`).
        if isDrawerOpener(chars, leading: leading) {
            return ([HighlightSpan(range: leading..<count, styleIndex: drawer)], .drawer)
        }

        // 6. Horizontal rule: 5+ hyphens alone on a line.
        if leading < count, chars[leading] == "-",
           trimmed.trimmingTrailingSpaces.count >= 5,
           trimmed.trimmingTrailingSpaces.allSatisfy({ $0 == "-" })
        {
            return ([HighlightSpan(range: leading..<count, styleIndex: rule)], .normal)
        }

        // 7. Table rows: leading `|`.
        if leading < count, chars[leading] == "|" {
            return (lexTableRow(chars, leading: leading), .normal)
        }

        // 8. Normal line (possibly a list item with optional checkbox / description term).
        var spans: [HighlightSpan] = []
        var bodyStart = leading
        if let bulletEnd = matchListBullet(chars, from: leading) {
            spans.append(HighlightSpan(range: leading..<bulletEnd, styleIndex: listBullet))
            bodyStart = bulletEnd
            while bodyStart < count && chars[bodyStart] == " " { bodyStart += 1 }
            // Optional checkbox: `[ ]`, `[-]`, `[X]` followed by space or EOL.
            if bodyStart + 2 < count,
               chars[bodyStart] == "[",
               (chars[bodyStart + 1] == " " || chars[bodyStart + 1] == "-" || chars[bodyStart + 1] == "X" || chars[bodyStart + 1] == "x"),
               chars[bodyStart + 2] == "]",
               bodyStart + 3 == count || chars[bodyStart + 3] == " "
            {
                let isChecked = chars[bodyStart + 1] == "X" || chars[bodyStart + 1] == "x"
                spans.append(HighlightSpan(
                    range: bodyStart..<(bodyStart + 3),
                    styleIndex: isChecked ? checkboxChecked : checkboxUnchecked
                ))
                bodyStart += 3
            } else if let descSep = findDescriptionSeparator(chars, from: bodyStart) {
                if descSep > bodyStart {
                    spans.append(HighlightSpan(range: bodyStart..<descSep, styleIndex: bold))
                }
                spans.append(HighlightSpan(range: descSep..<(descSep + 2), styleIndex: listBullet))
                bodyStart = descSep + 2
            }
        }

        scanInline(chars, in: bodyStart..<count, baseStyle: nil, into: &spans)
        return (spans, .normal)
    }

    // MARK: - Headings

    private func lexHeading(_ chars: [Character], stars: Int) -> [HighlightSpan] {
        let count = chars.count
        var spans: [HighlightSpan] = []
        spans.append(HighlightSpan(range: 0..<stars, styleIndex: headingStars))

        var pos = stars
        while pos < count && chars[pos] == " " { pos += 1 }

        // Optional TODO / DONE keyword.
        if pos < count {
            var wordEnd = pos
            while wordEnd < count && chars[wordEnd] != " " && chars[wordEnd] != "\t" { wordEnd += 1 }
            let word = String(chars[pos..<wordEnd])
            if Self.todoKeywords.contains(word) {
                spans.append(HighlightSpan(range: pos..<wordEnd, styleIndex: todo))
                pos = wordEnd
                while pos < count && chars[pos] == " " { pos += 1 }
            } else if Self.doneKeywords.contains(word) {
                spans.append(HighlightSpan(range: pos..<wordEnd, styleIndex: done))
                pos = wordEnd
                while pos < count && chars[pos] == " " { pos += 1 }
            }
        }

        // Optional priority cookie `[#A]`.
        if pos + 3 < count,
           chars[pos] == "[", chars[pos + 1] == "#", chars[pos + 3] == "]",
           chars[pos + 2].isLetter,
           pos + 4 == count || chars[pos + 4] == " "
        {
            spans.append(HighlightSpan(range: pos..<(pos + 4), styleIndex: priority))
            pos += 4
            while pos < count && chars[pos] == " " { pos += 1 }
        }

        // Optional trailing tags `:tag1:tag2:` at end of line.
        var titleEnd = count
        var tagRange: Range<Int>?
        var end = count
        while end > pos && (chars[end - 1] == " " || chars[end - 1] == "\t") { end -= 1 }
        if end > pos + 2, chars[end - 1] == ":" {
            var tagStart = end - 1
            while tagStart > pos && chars[tagStart - 1] != " " && chars[tagStart - 1] != "\t" {
                tagStart -= 1
            }
            if tagStart > pos, chars[tagStart] == ":", chars[tagStart - 1] == " " || chars[tagStart - 1] == "\t" {
                let candidate = chars[tagStart..<end]
                if candidate.count >= 3,
                   candidate.allSatisfy({ $0 == ":" || $0 == "_" || $0 == "@" || $0 == "#" || $0 == "%" || $0.isLetter || $0.isNumber })
                {
                    tagRange = tagStart..<end
                    titleEnd = tagStart
                }
            }
        }

        let headingStyle: Int = switch stars {
        case 1: heading1
        case 2: heading2
        case 3: heading3
        default: heading4
        }
        if pos < titleEnd {
            scanInline(chars, in: pos..<titleEnd, baseStyle: headingStyle, into: &spans)
        }
        if let tagRange {
            spans.append(HighlightSpan(range: tagRange, styleIndex: tag))
        }
        return spans
    }

    // MARK: - Directives & Blocks

    private func lexDirective(
        _ chars: [Character], leading: Int, lowerTrimmed: String
    ) -> (spans: [HighlightSpan], nextState: OrgLexerState) {
        let count = chars.count

        if lowerTrimmed.hasPrefix("#+begin_src") {
            let rest = lowerTrimmed.dropFirst(11).trimmingLeadingSpaces
            let langToken = rest.prefix(while: { $0 != " " && $0 != "\t" })
            let lang = OrgLexerState.SrcLanguage.parse(String(langToken))
            return (
                [HighlightSpan(range: leading..<count, styleIndex: meta)],
                .srcBlock(language: lang, codeState: .code)
            )
        }

        if lowerTrimmed.hasPrefix("#+begin_") {
            let token = String(lowerTrimmed.prefix(while: { $0 != " " && $0 != "\t" }))
            let name = String(token.dropFirst(8))
            if !name.isEmpty {
                let kind: OrgLexerState.BlockKind = switch name {
                case "quote": .quote
                case "comment": .comment
                default: .literal
                }
                return (
                    [HighlightSpan(range: leading..<count, styleIndex: meta)],
                    .block(kind: kind, endMarker: "#+end_" + name)
                )
            }
        }

        if lowerTrimmed.hasPrefix("#+title:") {
            let colonIdx = leading + 8
            var spans = [HighlightSpan(range: leading..<min(colonIdx, count), styleIndex: meta)]
            var valStart = colonIdx
            while valStart < count && (chars[valStart] == " " || chars[valStart] == "\t") { valStart += 1 }
            if valStart < count {
                spans.append(HighlightSpan(range: valStart..<count, styleIndex: heading1))
            }
            return (spans, .normal)
        }

        return ([HighlightSpan(range: leading..<count, styleIndex: meta)], .normal)
    }

    // MARK: - Tables

    private func lexTableRow(_ chars: [Character], leading: Int) -> [HighlightSpan] {
        let count = chars.count
        // Table horizontal rule: `|---+---|`
        if leading + 1 < count, chars[leading + 1] == "-" {
            return [HighlightSpan(range: leading..<count, styleIndex: tableRule)]
        }
        var spans: [HighlightSpan] = []
        var cellStart = leading
        var i = leading
        while i < count {
            if chars[i] == "|" {
                if i > cellStart {
                    scanInline(chars, in: cellStart..<i, baseStyle: nil, into: &spans)
                }
                spans.append(HighlightSpan(range: i..<(i + 1), styleIndex: tablePipe))
                cellStart = i + 1
            }
            i += 1
        }
        if cellStart < count {
            scanInline(chars, in: cellStart..<count, baseStyle: nil, into: &spans)
        }
        return spans
    }

    // MARK: - Inline Markup Scanner

    private func scanInline(
        _ chars: [Character], in range: Range<Int>, baseStyle: Int?, into spans: inout [HighlightSpan]
    ) {
        var i = range.lowerBound
        var plainStart = i

        func flushPlain(upTo end: Int) {
            if let baseStyle, end > plainStart {
                spans.append(HighlightSpan(range: plainStart..<end, styleIndex: baseStyle))
            }
        }

        while i < range.upperBound {
            let c = chars[i]

            // Org link: `[[target][description]]` or `[[target]]`
            if c == "[", i + 1 < range.upperBound, chars[i + 1] == "[" {
                if let match = matchLink(chars, from: i, limit: range.upperBound) {
                    flushPlain(upTo: i)
                    if let desc = match.description {
                        spans.append(HighlightSpan(range: i..<desc.lowerBound, styleIndex: linkMeta))
                        spans.append(HighlightSpan(range: desc, styleIndex: link))
                        spans.append(HighlightSpan(range: desc.upperBound..<match.end, styleIndex: linkMeta))
                    } else {
                        spans.append(HighlightSpan(range: i..<(i + 2), styleIndex: linkMeta))
                        if i + 2 < match.end - 2 {
                            spans.append(HighlightSpan(range: (i + 2)..<(match.end - 2), styleIndex: link))
                        }
                        spans.append(HighlightSpan(range: (match.end - 2)..<match.end, styleIndex: linkMeta))
                    }
                    i = match.end
                    plainStart = i
                    continue
                }
            }

            // Timestamps: `<2026-12-04 ...>` or `[2026-12-04 ...]`
            if c == "<" || c == "[" {
                if let end = matchTimestamp(chars, from: i, limit: range.upperBound) {
                    flushPlain(upTo: i)
                    spans.append(HighlightSpan(
                        range: i..<end,
                        styleIndex: c == "<" ? timestampActive : timestampInactive
                    ))
                    i = end
                    plainStart = i
                    continue
                }
            }

            // Emphasis markers: *bold*, /italic/, _underline_, +strike+, ~code~, =verbatim=
            if let style = emphasisStyle(for: c),
               isValidPreBoundary(chars, at: i),
               let close = findEmphasisClose(chars, marker: c, open: i, limit: range.upperBound)
            {
                flushPlain(upTo: i)
                spans.append(HighlightSpan(range: i..<(close + 1), styleIndex: style))
                i = close + 1
                plainStart = i
                continue
            }

            i += 1
        }
        flushPlain(upTo: range.upperBound)
    }

    private func emphasisStyle(for marker: Character) -> Int? {
        switch marker {
        case "*": return bold
        case "/": return italic
        case "_": return underline
        case "+": return strike
        case "~", "=": return code
        default: return nil
        }
    }

    private func isValidPreBoundary(_ chars: [Character], at i: Int) -> Bool {
        guard i > 0 else { return true }
        let prev = chars[i - 1]
        return prev == " " || prev == "\t" || prev == "(" || prev == "{" || prev == "'" || prev == "\"" || prev == "-" || prev == "|"
    }

    private func isValidPostBoundary(_ chars: [Character], after close: Int) -> Bool {
        let next = close + 1
        guard next < chars.count else { return true }
        let c = chars[next]
        return c == " " || c == "\t" || c == "-" || c == "." || c == "," || c == ":" || c == ";" || c == "!" || c == "?" || c == "'" || c == "\"" || c == ")" || c == "}" || c == "[" || c == "|"
    }

    private func findEmphasisClose(
        _ chars: [Character], marker: Character, open: Int, limit: Int
    ) -> Int? {
        let contentStart = open + 1
        guard contentStart < limit else { return nil }
        let first = chars[contentStart]
        // Opening marker cannot be immediately followed by whitespace or itself.
        guard first != " " && first != "\t" && first != marker else { return nil }

        var j = contentStart + 1
        while j < limit {
            if chars[j] == marker {
                let before = chars[j - 1]
                if before != " " && before != "\t" && isValidPostBoundary(chars, after: j) {
                    return j
                }
            }
            j += 1
        }
        return nil
    }

    private func matchLink(
        _ chars: [Character], from start: Int, limit: Int
    ) -> (end: Int, description: Range<Int>?)? {
        var i = start + 2
        var splitAt: Int?
        while i + 1 < limit {
            if chars[i] == "]" && chars[i + 1] == "[" && splitAt == nil {
                splitAt = i
                i += 2
                continue
            }
            if chars[i] == "]" && chars[i + 1] == "]" {
                let end = i + 2
                if let splitAt {
                    let descStart = splitAt + 2
                    let desc = descStart < i ? descStart..<i : nil
                    return (end, desc)
                }
                return (end, nil)
            }
            i += 1
        }
        return nil
    }

    private func matchTimestamp(_ chars: [Character], from start: Int, limit: Int) -> Int? {
        // Must start with `<YYYY-MM-DD` or `[YYYY-MM-DD` (11 chars min + closing `>`/`]`).
        guard start + 11 < limit else { return nil }
        let closeChar: Character = chars[start] == "<" ? ">" : "]"
        guard chars[start + 1].isASCII && chars[start + 1].isNumber,
              chars[start + 2].isASCII && chars[start + 2].isNumber,
              chars[start + 3].isASCII && chars[start + 3].isNumber,
              chars[start + 4].isASCII && chars[start + 4].isNumber,
              chars[start + 5] == "-",
              chars[start + 6].isASCII && chars[start + 6].isNumber,
              chars[start + 7].isASCII && chars[start + 7].isNumber,
              chars[start + 8] == "-",
              chars[start + 9].isASCII && chars[start + 9].isNumber,
              chars[start + 10].isASCII && chars[start + 10].isNumber
        else { return nil }

        var j = start + 11
        while j < limit && j - start < 40 {
            if chars[j] == closeChar { return j + 1 }
            j += 1
        }
        return nil
    }

    // MARK: - Structural Helpers

    private func isDrawerOpener(_ chars: [Character], leading: Int) -> Bool {
        var end = chars.count
        while end > leading && (chars[end - 1] == " " || chars[end - 1] == "\t") { end -= 1 }
        guard end - leading >= 3, chars[leading] == ":", chars[end - 1] == ":" else { return false }
        for i in (leading + 1)..<(end - 1) {
            let c = chars[i]
            if !(c.isLetter || c.isNumber || c == "_" || c == "-") { return false }
        }
        return true
    }

    private func matchListBullet(_ chars: [Character], from leading: Int) -> Int? {
        let count = chars.count
        guard leading < count else { return nil }
        let c = chars[leading]
        if (c == "-" || c == "+") || (c == "*" && leading > 0) {
            if leading + 1 < count && chars[leading + 1] == " " {
                return leading + 1
            }
        }
        if c.isASCII && c.isNumber {
            var i = leading
            while i < count && chars[i].isASCII && chars[i].isNumber { i += 1 }
            if i + 1 < count && (chars[i] == "." || chars[i] == ")") && chars[i + 1] == " " {
                return i + 1
            }
        }
        return nil
    }

    private func findDescriptionSeparator(_ chars: [Character], from start: Int) -> Int? {
        var i = start
        while i + 2 < chars.count {
            if chars[i] == " " && chars[i + 1] == ":" && chars[i + 2] == ":" &&
                (i + 3 == chars.count || chars[i + 3] == " ")
            {
                return i + 1
            }
            i += 1
        }
        return nil
    }

    private func codeLexer(for language: OrgLexerState.SrcLanguage) -> CodeLexer {
        switch language {
        case .swift: return swiftLexer
        case .c: return cLexer
        case .python: return pythonLexer
        case .javascript: return jsLexer
        }
    }
}

private extension String {
    var trimmingTrailingSpaces: String {
        var end = endIndex
        while end > startIndex {
            let prev = index(before: end)
            if self[prev] == " " || self[prev] == "\t" { end = prev } else { break }
        }
        return String(self[..<end])
    }
}

private extension Substring {
    var trimmingLeadingSpaces: Substring {
        drop(while: { $0 == " " || $0 == "\t" })
    }
}
