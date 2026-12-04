/// Stateful line-by-line lexer for live in-editor Markdown.
///
/// Reuses the shared rich `HighlightName` styles (`org.heading.*`, `org.bold`,
/// `org.italic`, `org.strike`, `org.code`, `org.link`, `org.table.*`, etc.) and
/// delegates fenced code blocks (```` ```swift ````, etc.) to `CodeLexer`.
public enum MarkdownLexerState: Hashable, Sendable {
    case normal
    case fencedCode(
        fenceChar: Character,
        fenceCount: Int,
        language: OrgLexerState.SrcLanguage?,
        codeState: CodeLexerState
    )
}

public struct MarkdownLexer: StatefulLexer {
    public static var initialState: MarkdownLexerState { .normal }

    private let headingStars = HighlightName.index(of: "org.heading.stars")
    private let heading1 = HighlightName.index(of: "org.heading.1")
    private let heading2 = HighlightName.index(of: "org.heading.2")
    private let heading3 = HighlightName.index(of: "org.heading.3")
    private let heading4 = HighlightName.index(of: "org.heading.4")
    private let meta = HighlightName.index(of: "org.meta")
    private let tablePipe = HighlightName.index(of: "org.table.pipe")
    private let tableRule = HighlightName.index(of: "org.table.rule")
    private let rule = HighlightName.index(of: "org.rule")
    private let listBullet = HighlightName.index(of: "org.list.bullet")
    private let checkboxUnchecked = HighlightName.index(of: "org.checkbox.unchecked")
    private let checkboxChecked = HighlightName.index(of: "org.checkbox.checked")
    private let bold = HighlightName.index(of: "org.bold")
    private let italic = HighlightName.index(of: "org.italic")
    private let strike = HighlightName.index(of: "org.strike")
    private let code = HighlightName.index(of: "org.code")
    private let linkMeta = HighlightName.index(of: "org.link.meta")
    private let link = HighlightName.index(of: "org.link")
    private let quote = HighlightName.index(of: "org.quote")
    private let codeBlock = HighlightName.index(of: "org.code.block")

    private let swiftLexer = CodeLexer(.swift)
    private let cLexer = CodeLexer(.c)
    private let pythonLexer = CodeLexer(.python)
    private let jsLexer = CodeLexer(.javascript)

    public init() {}

    public func highlight(
        _ line: String, state: MarkdownLexerState
    ) -> (spans: [HighlightSpan], nextState: MarkdownLexerState) {
        let chars = Array(line)
        let count = chars.count
        guard count > 0 else { return ([], state) }

        let leading = chars.firstIndex(where: { $0 != " " && $0 != "\t" }) ?? count

        // 1. Inside a fenced code block.
        if case .fencedCode(let fenceChar, let fenceCount, let lang, let codeState) = state {
            if isClosingFence(chars, leading: leading, fenceChar: fenceChar, minCount: fenceCount) {
                return ([HighlightSpan(range: leading..<count, styleIndex: meta)], .normal)
            }
            if let lang {
                let (spans, nextCodeState) = codeLexer(for: lang).highlight(line, state: codeState)
                return (spans, .fencedCode(
                    fenceChar: fenceChar, fenceCount: fenceCount, language: lang, codeState: nextCodeState
                ))
            }
            return ([HighlightSpan(range: 0..<count, styleIndex: codeBlock)], state)
        }

        // 2. Fenced code block opener (```lang or ~~~lang).
        if let opener = matchOpeningFence(chars, leading: leading) {
            return (
                [HighlightSpan(range: leading..<count, styleIndex: meta)],
                .fencedCode(
                    fenceChar: opener.char,
                    fenceCount: opener.count,
                    language: opener.language,
                    codeState: .code
                )
            )
        }

        // 3. ATX Headings: `#`..`######` followed by space.
        if leading < count, chars[leading] == "#" {
            var hashes = 0
            while leading + hashes < count && chars[leading + hashes] == "#" && hashes < 7 {
                hashes += 1
            }
            if hashes >= 1 && hashes <= 6,
               leading + hashes < count && chars[leading + hashes] == " "
            {
                var spans = [HighlightSpan(range: leading..<(leading + hashes), styleIndex: headingStars)]
                let titleStart = leading + hashes + 1
                let hStyle: Int = switch hashes {
                case 1: heading1
                case 2: heading2
                case 3: heading3
                default: heading4
                }
                if titleStart < count {
                    scanInline(chars, in: titleStart..<count, baseStyle: hStyle, into: &spans)
                }
                return (spans, .normal)
            }
        }

        // 4. Thematic break / horizontal rule: 3+ of `-`, `*`, or `_` (with optional spaces).
        if isHorizontalRule(chars, leading: leading) {
            return ([HighlightSpan(range: leading..<count, styleIndex: rule)], .normal)
        }

        // 5. Blockquote: leading `>`.
        if leading < count, chars[leading] == ">" {
            var qEnd = leading
            while qEnd < count && (chars[qEnd] == ">" || chars[qEnd] == " ") {
                if chars[qEnd] == ">" { qEnd += 1 }
                else if qEnd + 1 < count && chars[qEnd + 1] == ">" { qEnd += 1 }
                else { break }
            }
            var spans = [HighlightSpan(range: leading..<qEnd, styleIndex: listBullet)]
            let bodyStart = qEnd < count && chars[qEnd] == " " ? qEnd + 1 : qEnd
            if bodyStart < count {
                scanInline(chars, in: bodyStart..<count, baseStyle: quote, into: &spans)
            }
            return (spans, .normal)
        }

        // 6. Pipe table row (`| ... |` or `|---|---|`).
        if leading < count, chars[leading] == "|" {
            return (lexTableRow(chars, leading: leading), .normal)
        }

        // 7. Lists & task checkboxes.
        var spans: [HighlightSpan] = []
        var bodyStart = leading
        if let bulletEnd = matchListBullet(chars, from: leading) {
            spans.append(HighlightSpan(range: leading..<bulletEnd, styleIndex: listBullet))
            bodyStart = bulletEnd
            while bodyStart < count && chars[bodyStart] == " " { bodyStart += 1 }
            if bodyStart + 2 < count,
               chars[bodyStart] == "[",
               (chars[bodyStart + 1] == " " || chars[bodyStart + 1] == "x" || chars[bodyStart + 1] == "X"),
               chars[bodyStart + 2] == "]",
               bodyStart + 3 == count || chars[bodyStart + 3] == " "
            {
                let checked = chars[bodyStart + 1] == "x" || chars[bodyStart + 1] == "X"
                spans.append(HighlightSpan(
                    range: bodyStart..<(bodyStart + 3),
                    styleIndex: checked ? checkboxChecked : checkboxUnchecked
                ))
                bodyStart += 3
            }
        }

        scanInline(chars, in: bodyStart..<count, baseStyle: nil, into: &spans)
        return (spans, .normal)
    }

    // MARK: - Tables

    private func lexTableRow(_ chars: [Character], leading: Int) -> [HighlightSpan] {
        let count = chars.count
        if OrgTable.isSeparatorLine(Substring(chars[leading..<count])) {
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

            // Inline code: `code`
            if c == "`" {
                var close = i + 1
                while close < range.upperBound && chars[close] != "`" { close += 1 }
                if close < range.upperBound && close > i + 1 {
                    flushPlain(upTo: i)
                    spans.append(HighlightSpan(range: i..<(close + 1), styleIndex: code))
                    i = close + 1
                    plainStart = i
                    continue
                }
            }

            // Markdown link / image: `[label](url)` or `![alt](url)`
            if c == "[" || (c == "!" && i + 1 < range.upperBound && chars[i + 1] == "[") {
                if let match = matchLink(chars, from: i, limit: range.upperBound) {
                    flushPlain(upTo: i)
                    spans.append(HighlightSpan(range: i..<match.label.lowerBound, styleIndex: linkMeta))
                    if !match.label.isEmpty {
                        spans.append(HighlightSpan(range: match.label, styleIndex: link))
                    }
                    spans.append(HighlightSpan(range: match.label.upperBound..<match.end, styleIndex: linkMeta))
                    i = match.end
                    plainStart = i
                    continue
                }
            }

            // Strikethrough: `~~text~~`
            if c == "~", i + 1 < range.upperBound, chars[i + 1] == "~" {
                if let close = findDoubleClose(chars, marker: "~", open: i, limit: range.upperBound) {
                    flushPlain(upTo: i)
                    spans.append(HighlightSpan(range: i..<(close + 2), styleIndex: strike))
                    i = close + 2
                    plainStart = i
                    continue
                }
            }

            // Bold: `**text**` or `__text__`
            if (c == "*" || c == "_"), i + 1 < range.upperBound, chars[i + 1] == c {
                if c == "_" && !isWordBoundaryBefore(chars, at: i) {
                    i += 1
                    continue
                }
                if let close = findDoubleClose(chars, marker: c, open: i, limit: range.upperBound),
                   c == "*" || isWordBoundaryAfter(chars, after: close + 1)
                {
                    flushPlain(upTo: i)
                    spans.append(HighlightSpan(range: i..<(close + 2), styleIndex: bold))
                    i = close + 2
                    plainStart = i
                    continue
                }
            }

            // Italic: `*text*` or `_text_`
            if c == "*" || c == "_" {
                if c == "_" && !isWordBoundaryBefore(chars, at: i) {
                    i += 1
                    continue
                }
                if let close = findSingleClose(chars, marker: c, open: i, limit: range.upperBound),
                   c == "*" || isWordBoundaryAfter(chars, after: close)
                {
                    flushPlain(upTo: i)
                    spans.append(HighlightSpan(range: i..<(close + 1), styleIndex: italic))
                    i = close + 1
                    plainStart = i
                    continue
                }
            }

            i += 1
        }
        flushPlain(upTo: range.upperBound)
    }

    private func isWordBoundaryBefore(_ chars: [Character], at i: Int) -> Bool {
        guard i > 0 else { return true }
        let prev = chars[i - 1]
        return !(prev.isLetter || prev.isNumber)
    }

    private func isWordBoundaryAfter(_ chars: [Character], after close: Int) -> Bool {
        let next = close + 1
        guard next < chars.count else { return true }
        let c = chars[next]
        return !(c.isLetter || c.isNumber)
    }

    private func findDoubleClose(
        _ chars: [Character], marker: Character, open: Int, limit: Int
    ) -> Int? {
        let contentStart = open + 2
        guard contentStart < limit, chars[contentStart] != " ", chars[contentStart] != marker else {
            return nil
        }
        var j = contentStart + 1
        while j + 1 < limit {
            if chars[j] == marker && chars[j + 1] == marker && chars[j - 1] != " " {
                return j
            }
            j += 1
        }
        return nil
    }

    private func findSingleClose(
        _ chars: [Character], marker: Character, open: Int, limit: Int
    ) -> Int? {
        let contentStart = open + 1
        guard contentStart < limit, chars[contentStart] != " ", chars[contentStart] != marker else {
            return nil
        }
        var j = contentStart + 1
        while j < limit {
            if chars[j] == marker && chars[j - 1] != " " {
                return j
            }
            j += 1
        }
        return nil
    }

    private func matchLink(
        _ chars: [Character], from start: Int, limit: Int
    ) -> (label: Range<Int>, end: Int)? {
        let bracketStart = chars[start] == "!" ? start + 1 : start
        var i = bracketStart + 1
        while i < limit && chars[i] != "]" {
            if chars[i] == "[" { return nil }
            i += 1
        }
        guard i + 2 < limit, chars[i] == "]", chars[i + 1] == "(" else { return nil }
        let labelRange = (bracketStart + 1)..<i
        var j = i + 2
        var depth = 1
        while j < limit {
            if chars[j] == "(" { depth += 1 }
            else if chars[j] == ")" {
                depth -= 1
                if depth == 0 { return (labelRange, j + 1) }
            }
            j += 1
        }
        return nil
    }

    // MARK: - Structural Helpers

    private func matchOpeningFence(
        _ chars: [Character], leading: Int
    ) -> (char: Character, count: Int, language: OrgLexerState.SrcLanguage?)? {
        guard leading < chars.count else { return nil }
        let c = chars[leading]
        guard c == "`" || c == "~" else { return nil }
        var n = 0
        while leading + n < chars.count && chars[leading + n] == c { n += 1 }
        guard n >= 3 else { return nil }
        let infoStart = leading + n
        var i = infoStart
        while i < chars.count && (chars[i] == " " || chars[i] == "\t") { i += 1 }
        var end = i
        while end < chars.count && chars[end] != " " && chars[end] != "\t" { end += 1 }
        let token = i < end ? String(chars[i..<end]) : ""
        return (c, n, OrgLexerState.SrcLanguage.parse(token))
    }

    private func isClosingFence(
        _ chars: [Character], leading: Int, fenceChar: Character, minCount: Int
    ) -> Bool {
        guard leading < chars.count, chars[leading] == fenceChar else { return false }
        var n = 0
        while leading + n < chars.count && chars[leading + n] == fenceChar { n += 1 }
        guard n >= minCount else { return false }
        for i in (leading + n)..<chars.count {
            if chars[i] != " " && chars[i] != "\t" { return false }
        }
        return true
    }

    private func isHorizontalRule(_ chars: [Character], leading: Int) -> Bool {
        guard leading < chars.count else { return false }
        let marker = chars[leading]
        guard marker == "-" || marker == "*" || marker == "_" else { return false }
        var markers = 0
        for i in leading..<chars.count {
            let c = chars[i]
            if c == marker { markers += 1 }
            else if c == " " || c == "\t" { continue }
            else { return false }
        }
        return markers >= 3
    }

    private func matchListBullet(_ chars: [Character], from leading: Int) -> Int? {
        let count = chars.count
        guard leading < count else { return nil }
        let c = chars[leading]
        if c == "-" || c == "+" || c == "*" {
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

    private func codeLexer(for language: OrgLexerState.SrcLanguage) -> CodeLexer {
        switch language {
        case .swift: return swiftLexer
        case .c: return cLexer
        case .python: return pythonLexer
        case .javascript: return jsLexer
        }
    }
}
