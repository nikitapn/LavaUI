/// Semantic styles emitted by the Markdown parser.
public enum MarkdownSpanStyle: Int, Equatable, Sendable {
    /// A heading line (`# …`), covering the whole line.
    case heading
    /// `**strong**` or `__strong__` text.
    case strong
    /// `*emphasis*` or `_emphasis_` text.
    case emphasis
    /// Inline `` `code` `` or a line inside a fenced block.
    case code
    /// The text of a `[link](url)` or `<https://…>` autolink.
    case link
    /// A quote line (`> …`), covering the whole line.
    case quote
    /// `~~strikethrough~~` text.
    case strikethrough
}

/// A styled range of display text.
public struct MarkdownSpan: Equatable, Sendable {
    /// The styled characters, as character offsets into the display text.
    public var range: Range<Int>
    /// How the range is styled.
    public var style: MarkdownSpanStyle
    /// Target URL or path for `.link` spans, or `nil` for other styles.
    public var url: String?

    /// Creates a span.
    public init(range: Range<Int>, style: MarkdownSpanStyle, url: String? = nil) {
        self.range = range
        self.style = style
        self.url = url
    }
}

/// Inline-parsed display text and its non-overlapping styled spans.
public struct MarkdownInlineText: Equatable, Sendable {
    /// Plain display text with inline Markdown delimiters removed.
    public var text: String
    /// Non-overlapping styled ranges into `text`, sorted by start.
    public var spans: [MarkdownSpan]

    /// Creates an inline text run.
    public init(text: String, spans: [MarkdownSpan] = []) {
        self.text = text
        self.spans = spans
    }
}

/// Horizontal alignment of a Markdown table column.
public enum MarkdownColumnAlignment: Equatable, Sendable {
    case left
    case center
    case right
}

/// One item in a Markdown bullet, ordered, or task list.
public struct MarkdownListItem: Equatable, Sendable {
    /// Zero-based nesting depth inferred from leading indentation.
    public var depth: Int
    /// `true` for numbered lists (`1. `, `1) `), `false` for bullet lists (`- `, `* `, `+ `).
    public var ordered: Bool
    /// Ordinal number for ordered lists (1-based). Ignored for bullet lists.
    public var index: Int
    /// Task list checkbox state: `nil` for ordinary items, `false` for `[ ]`, `true` for `[x]`.
    public var checked: Bool?
    /// Inline-parsed text of the item.
    public var content: MarkdownInlineText

    /// Creates a list item.
    public init(
        depth: Int = 0,
        ordered: Bool = false,
        index: Int = 1,
        checked: Bool? = nil,
        content: MarkdownInlineText
    ) {
        self.depth = depth
        self.ordered = ordered
        self.index = index
        self.checked = checked
        self.content = content
    }
}

/// A block-level element in a parsed Markdown document.
public enum MarkdownBlock: Equatable, Sendable {
    /// ATX heading (`#` … `######`), level 1...6.
    case heading(level: Int, content: MarkdownInlineText)
    /// Soft-wrapped paragraph.
    case paragraph(MarkdownInlineText)
    /// Fenced code block (`` ``` `` or `~~~`).
    case codeBlock(language: String?, code: String)
    /// Blockquote (`> …`), containing nested blocks.
    case blockquote([MarkdownBlock])
    /// Contiguous bullet, ordered, or task list.
    case list([MarkdownListItem])
    /// GFM pipe table with header cells, column alignments, and body rows.
    case table(
        headers: [MarkdownInlineText],
        alignments: [MarkdownColumnAlignment],
        rows: [[MarkdownInlineText]]
    )
    /// Horizontal rule (`---`, `***`, `___`).
    case thematicBreak
}

/// Display text with Markdown delimiters removed and styles mapped to
/// character offsets in that display text.
public struct MarkdownDocument: Equatable, Sendable {
    /// The text to show: the source with its Markdown delimiters removed, bullets
    /// drawn as `•` and quotes prefixed with `│`.
    public var text: String
    /// The styled ranges of `text`, sorted by start.
    public var spans: [MarkdownSpan]

    /// Creates a document.
    public init(text: String, spans: [MarkdownSpan]) {
        self.text = text
        self.spans = spans
    }
}

/// A compact CommonMark + GFM Markdown parser.
///
/// Handles headings, soft-wrapped paragraphs, bullet/ordered/task/nested lists,
/// GFM pipe tables, fenced code blocks, nested blockquotes, thematic breaks,
/// and inline strong, emphasis, strikethrough, code, links, images, autolinks,
/// and backslash escapes. Unknown or unclosed syntax stays visible.
public enum MarkdownParser {
    /// Parses `source` into flat display text and styled spans.
    public static func parse(_ source: String) -> MarkdownDocument {
        var output = ""
        var spans: [MarkdownSpan] = []
        var fenced = false

        let lines = splitLines(source)
        for (lineIndex, raw) in lines.enumerated() {
            var line = raw
            if line.drop(while: \.isWhitespace).hasPrefix("```") {
                fenced.toggle()
                continue
            }
            if !output.isEmpty || lineIndex > 0 { output.append("\n") }

            let lineStart = output.count
            if fenced {
                output += line
                if !line.isEmpty {
                    spans.append(MarkdownSpan(range: lineStart..<output.count, style: .code))
                }
                continue
            }

            var blockStyle: MarkdownSpanStyle?
            let trimmed = line.drop(while: { $0 == " " || $0 == "\t" })
            if let heading = parseHeading(line) {
                line = heading.text
                blockStyle = .heading
            } else if trimmed.hasPrefix("> ") {
                line = "│ " + String(trimmed.dropFirst(2))
                blockStyle = .quote
            } else if trimmed.hasPrefix("- ") || trimmed.hasPrefix("* ") || trimmed.hasPrefix("+ ") {
                line = "• " + String(trimmed.dropFirst(2))
            }

            let inlineSpanStart = spans.count
            appendInline(line, to: &output, spans: &spans)
            if let blockStyle, output.count > lineStart {
                // The renderer consumes non-overlapping spans. A block style
                // owns its whole row; inline delimiters are still removed but
                // their narrower styles do not compete with the heading/quote.
                spans.removeSubrange(inlineSpanStart..<spans.count)
                spans.append(MarkdownSpan(range: lineStart..<output.count, style: blockStyle))
            }
        }
        return MarkdownDocument(text: output, spans: spans.sorted { $0.range.lowerBound < $1.range.lowerBound })
    }

    /// Parses `source` into structured blocks for rich rendering.
    public static func parseBlocks(_ source: String) -> [MarkdownBlock] {
        let lines = splitLines(source)
        var blocks: [MarkdownBlock] = []
        var i = 0

        while i < lines.count {
            let line = lines[i]
            if isBlank(line) {
                i += 1
                continue
            }

            // 1. Fenced code block (``` or ~~~)
            if let fence = parseFenceOpen(line) {
                i += 1
                var codeLines: [String] = []
                while i < lines.count {
                    if isFenceClose(lines[i], char: fence.char, minCount: fence.count) {
                        i += 1
                        break
                    }
                    codeLines.append(lines[i])
                    i += 1
                }
                blocks.append(.codeBlock(
                    language: fence.language.isEmpty ? nil : fence.language,
                    code: codeLines.joined(separator: "\n")
                ))
                continue
            }

            // 2. ATX Heading (# ... ######)
            if let heading = parseHeading(line) {
                blocks.append(.heading(level: heading.level, content: parseInline(heading.text)))
                i += 1
                continue
            }

            // 3. Thematic break (---, ***, ___)
            if isThematicBreak(line) {
                blocks.append(.thematicBreak)
                i += 1
                continue
            }

            // 4. GFM Pipe Table (header row + delimiter row + optional body rows)
            if i + 1 < lines.count,
               let headerCells = parseTableCells(line),
               let alignments = parseTableDelimiter(lines[i + 1], expectedColumns: headerCells.count)
            {
                let headers = headerCells.map { parseInline($0) }
                let colCount = headers.count
                i += 2
                var rows: [[MarkdownInlineText]] = []
                while i < lines.count {
                    let rowLine = lines[i]
                    if isBlank(rowLine) || startsSpecialBlock(rowLine) { break }
                    guard let cells = parseTableCells(rowLine) else { break }
                    var parsedRow = cells.prefix(colCount).map { parseInline($0) }
                    while parsedRow.count < colCount {
                        parsedRow.append(MarkdownInlineText(text: ""))
                    }
                    rows.append(parsedRow)
                    i += 1
                }
                blocks.append(.table(headers: headers, alignments: alignments, rows: rows))
                continue
            }

            // 5. Blockquote (> ...)
            if isBlockquoteLine(line) {
                var quoteLines: [String] = []
                while i < lines.count, isBlockquoteLine(lines[i]) {
                    quoteLines.append(stripBlockquotePrefix(lines[i]))
                    i += 1
                }
                let inner = parseBlocks(quoteLines.joined(separator: "\n"))
                if !inner.isEmpty {
                    blocks.append(.blockquote(inner))
                }
                continue
            }

            // 6. List (unordered, ordered, task, nested)
            if parseListMarker(line) != nil {
                var rawItems: [(indent: Int, ordered: Bool, index: Int, checked: Bool?, lines: [String])] = []
                while i < lines.count {
                    let current = lines[i]
                    if isBlank(current) {
                        // A blank line ends the list unless the next non-blank line is another list item.
                        var look = i + 1
                        while look < lines.count, isBlank(lines[look]) { look += 1 }
                        if look < lines.count, parseListMarker(lines[look]) != nil {
                            i = look
                            continue
                        }
                        break
                    }
                    if let marker = parseListMarker(current) {
                        rawItems.append((
                            indent: marker.indent,
                            ordered: marker.ordered,
                            index: marker.index,
                            checked: marker.checked,
                            lines: [marker.rest]
                        ))
                        i += 1
                        continue
                    }
                    // Continuation line for the current list item
                    if startsSpecialBlock(current) || isThematicBreak(current) { break }
                    if i + 1 < lines.count,
                       let cells = parseTableCells(current),
                       parseTableDelimiter(lines[i + 1], expectedColumns: cells.count) != nil
                    {
                        break
                    }
                    if !rawItems.isEmpty {
                        rawItems[rawItems.count - 1].lines.append(
                            String(current.drop(while: { $0 == " " || $0 == "\t" }))
                        )
                        i += 1
                    } else {
                        break
                    }
                }

                // Map raw indentation counts to clean 0-based depths.
                var indentStack: [Int] = []
                var items: [MarkdownListItem] = []
                for raw in rawItems {
                    while let top = indentStack.last, raw.indent < top {
                        indentStack.removeLast()
                    }
                    if indentStack.isEmpty || raw.indent > (indentStack.last ?? 0) {
                        indentStack.append(raw.indent)
                    }
                    let depth = max(0, indentStack.count - 1)
                    let joined = joinParagraphLines(raw.lines)
                    items.append(MarkdownListItem(
                        depth: depth,
                        ordered: raw.ordered,
                        index: raw.index,
                        checked: raw.checked,
                        content: parseInline(joined)
                    ))
                }
                blocks.append(.list(items))
                continue
            }

            // 7. Paragraph (soft-wraps joined with space, hard breaks preserved)
            var paraLines: [String] = []
            while i < lines.count {
                let current = lines[i]
                if isBlank(current) { break }
                if !paraLines.isEmpty {
                    if startsSpecialBlock(current) || isThematicBreak(current) || parseListMarker(current) != nil {
                        break
                    }
                    if i + 1 < lines.count,
                       let cells = parseTableCells(current),
                       parseTableDelimiter(lines[i + 1], expectedColumns: cells.count) != nil
                    {
                        break
                    }
                }
                paraLines.append(current)
                i += 1
            }
            let joined = joinParagraphLines(paraLines)
            blocks.append(.paragraph(parseInline(joined)))
        }

        return blocks
    }

    /// Parses inline Markdown syntax in a single string.
    public static func parseInline(_ source: String) -> MarkdownInlineText {
        var output = ""
        var spans: [MarkdownSpan] = []
        appendInline(source, to: &output, spans: &spans)
        return MarkdownInlineText(
            text: output,
            spans: spans.sorted { $0.range.lowerBound < $1.range.lowerBound }
        )
    }

    // MARK: - Block helpers

    private static func splitLines(_ source: String) -> [String] {
        var lines: [String] = []
        var current = ""
        let scalars = Array(source.unicodeScalars)
        var i = 0
        while i < scalars.count {
            let s = scalars[i]
            if s == "\r" {
                lines.append(current)
                current = ""
                if i + 1 < scalars.count, scalars[i + 1] == "\n" { i += 1 }
            } else if s == "\n" {
                lines.append(current)
                current = ""
            } else {
                current.unicodeScalars.append(s)
            }
            i += 1
        }
        lines.append(current)
        return lines
    }

    private static func trimSpaces<S: StringProtocol>(_ s: S) -> String {
        let start = s.drop(while: { $0 == " " || $0 == "\t" })
        var end = start.endIndex
        while end > start.startIndex {
            let prev = start.index(before: end)
            if start[prev] == " " || start[prev] == "\t" {
                end = prev
            } else {
                break
            }
        }
        return String(start[..<end])
    }

    private static func isBlank(_ line: String) -> Bool {
        line.allSatisfy { $0 == " " || $0 == "\t" }
    }

    private static func leadingIndent(_ line: String) -> Int {
        var count = 0
        for ch in line {
            if ch == " " { count += 1 }
            else if ch == "\t" { count += 4 }
            else { break }
        }
        return count
    }

    private static func parseFenceOpen(_ line: String) -> (char: Character, count: Int, language: String)? {
        let trimmed = line.drop(while: { $0 == " " || $0 == "\t" })
        guard let first = trimmed.first, first == "`" || first == "~" else { return nil }
        let count = trimmed.prefix(while: { $0 == first }).count
        guard count >= 3 else { return nil }
        let rest = trimSpaces(trimmed.dropFirst(count))
        // Backtick info strings cannot contain backticks (otherwise it's an inline code span).
        if first == "`", rest.contains("`") { return nil }
        let language = rest.split(whereSeparator: \.isWhitespace).first.map(String.init) ?? ""
        return (first, count, language)
    }

    private static func isFenceClose(_ line: String, char: Character, minCount: Int) -> Bool {
        let trimmed = line.drop(while: { $0 == " " || $0 == "\t" })
        let count = trimmed.prefix(while: { $0 == char }).count
        guard count >= minCount else { return false }
        return trimmed.dropFirst(count).allSatisfy { $0 == " " || $0 == "\t" }
    }

    private static func parseHeading(_ line: String) -> (level: Int, text: String)? {
        let trimmed = line.drop(while: { $0 == " " || $0 == "\t" })
        guard trimmed.first == "#" else { return nil }
        let level = trimmed.prefix(while: { $0 == "#" }).count
        guard level >= 1 && level <= 6 else { return nil }
        let rest = trimmed.dropFirst(level)
        guard rest.isEmpty || rest.first == " " || rest.first == "\t" else { return nil }
        var text = String(rest.drop(while: { $0 == " " || $0 == "\t" }))
        // Strip optional closing `#` sequence preceded by whitespace.
        while text.last == " " || text.last == "\t" { text.removeLast() }
        if text.last == "#" {
            let withoutTrailing = text.reversed().drop(while: { $0 == "#" }).reversed()
            if withoutTrailing.isEmpty || withoutTrailing.last == " " || withoutTrailing.last == "\t" {
                text = trimSpaces(String(withoutTrailing))
            }
        }
        return (level, text)
    }

    private static func isThematicBreak(_ line: String) -> Bool {
        let trimmed = line.drop(while: { $0 == " " || $0 == "\t" })
        guard let marker = trimmed.first, marker == "-" || marker == "*" || marker == "_" else {
            return false
        }
        var count = 0
        for ch in trimmed {
            if ch == marker { count += 1 }
            else if ch == " " || ch == "\t" { continue }
            else { return false }
        }
        return count >= 3
    }

    private static func isBlockquoteLine(_ line: String) -> Bool {
        let trimmed = line.drop(while: { $0 == " " || $0 == "\t" })
        return trimmed.first == ">"
    }

    private static func stripBlockquotePrefix(_ line: String) -> String {
        let trimmed = line.drop(while: { $0 == " " || $0 == "\t" })
        guard trimmed.first == ">" else { return line }
        let after = trimmed.dropFirst()
        if after.first == " " { return String(after.dropFirst()) }
        return String(after)
    }

    private static func parseListMarker(
        _ line: String
    ) -> (indent: Int, ordered: Bool, index: Int, checked: Bool?, rest: String)? {
        let indent = leadingIndent(line)
        let trimmed = line.drop(while: { $0 == " " || $0 == "\t" })
        guard let first = trimmed.first else { return nil }

        // Unordered: `- `, `* `, `+ `
        if first == "-" || first == "*" || first == "+" {
            let after = trimmed.dropFirst()
            guard after.first == " " || after.first == "\t" else { return nil }
            let body = String(after.dropFirst())
            let (checked, text) = parseTaskPrefix(body)
            return (indent, false, 1, checked, text)
        }

        // Ordered: `1. ` or `1) `
        if first.isNumber {
            let digits = trimmed.prefix(while: \.isNumber)
            guard digits.count <= 9, let num = Int(digits) else { return nil }
            let afterDigits = trimmed.dropFirst(digits.count)
            guard let punct = afterDigits.first, punct == "." || punct == ")" else { return nil }
            let afterPunct = afterDigits.dropFirst()
            guard afterPunct.first == " " || afterPunct.first == "\t" else { return nil }
            let body = String(afterPunct.dropFirst())
            let (checked, text) = parseTaskPrefix(body)
            return (indent, true, num, checked, text)
        }

        return nil
    }

    private static func parseTaskPrefix(_ text: String) -> (checked: Bool?, rest: String) {
        if text.hasPrefix("[ ] ") { return (false, String(text.dropFirst(4))) }
        if text.hasPrefix("[x] ") || text.hasPrefix("[X] ") { return (true, String(text.dropFirst(4))) }
        return (nil, text)
    }

    private static func startsSpecialBlock(_ line: String) -> Bool {
        parseFenceOpen(line) != nil
            || parseHeading(line) != nil
            || isBlockquoteLine(line)
    }

    private static func parseTableCells(_ line: String) -> [String]? {
        guard line.contains("|") else { return nil }
        let chars = Array(line)
        var cells: [String] = []
        var current = ""
        var i = 0
        var sawUnescapedPipe = false
        while i < chars.count {
            if chars[i] == "\\", i + 1 < chars.count, chars[i + 1] == "|" {
                current.append("|")
                i += 2
            } else if chars[i] == "|" {
                sawUnescapedPipe = true
                cells.append(current)
                current = ""
                i += 1
            } else {
                current.append(chars[i])
                i += 1
            }
        }
        cells.append(current)
        guard sawUnescapedPipe else { return nil }

        // Strip empty outer cells produced by leading / trailing pipes.
        if let first = cells.first, trimSpaces(first).isEmpty {
            cells.removeFirst()
        }
        if let last = cells.last, trimSpaces(last).isEmpty {
            cells.removeLast()
        }
        guard !cells.isEmpty else { return nil }
        return cells.map { trimSpaces($0) }
    }

    private static func parseTableDelimiter(
        _ line: String, expectedColumns: Int
    ) -> [MarkdownColumnAlignment]? {
        guard let cells = parseTableCells(line), cells.count == expectedColumns else { return nil }
        var alignments: [MarkdownColumnAlignment] = []
        alignments.reserveCapacity(cells.count)
        for cell in cells {
            guard !cell.isEmpty else { return nil }
            let leftColon = cell.first == ":"
            let rightColon = cell.last == ":" && cell.count > 1
            var inner = cell[...]
            if leftColon { inner = inner.dropFirst() }
            if rightColon { inner = inner.dropLast() }
            guard !inner.isEmpty, inner.allSatisfy({ $0 == "-" }) else { return nil }
            if leftColon && rightColon {
                alignments.append(.center)
            } else if rightColon {
                alignments.append(.right)
            } else {
                alignments.append(.left)
            }
        }
        return alignments
    }

    private static func joinParagraphLines(_ lines: [String]) -> String {
        guard !lines.isEmpty else { return "" }
        var result = ""
        for (idx, raw) in lines.enumerated() {
            let trimmedLead = idx == 0 ? raw : String(raw.drop(while: { $0 == " " || $0 == "\t" }))
            if idx == lines.count - 1 {
                result += trimmedLead
            } else if trimmedLead.hasSuffix("  ") {
                result += trimSpaces(trimmedLead)
                result += "\n"
            } else if trimmedLead.hasSuffix("\\") {
                result += String(trimmedLead.dropLast())
                result += "\n"
            } else {
                result += trimmedLead
                result += " "
            }
        }
        return result
    }

    // MARK: - Inline parser

    private static func appendInline(
        _ source: String, to output: inout String, spans: inout [MarkdownSpan]
    ) {
        let chars = Array(source)
        var i = 0
        while i < chars.count {
            // 1. Backslash escape
            if chars[i] == "\\", i + 1 < chars.count, isEscapable(chars[i + 1]) {
                output.append(chars[i + 1])
                i += 2
                continue
            }

            // 2. Code span (`...` or ``...``)
            if chars[i] == "`" {
                var ticks = 0
                while i + ticks < chars.count, chars[i + ticks] == "`" { ticks += 1 }
                if let end = findBackticks(ticks, in: chars, after: i + ticks) {
                    var inner = String(chars[(i + ticks)..<end])
                    if inner.count >= 2, inner.first == " ", inner.last == " ",
                       !inner.allSatisfy({ $0 == " " })
                    {
                        inner = String(inner.dropFirst().dropLast())
                    }
                    let start = output.count
                    output += inner
                    if output.count > start {
                        spans.append(MarkdownSpan(range: start..<output.count, style: .code))
                    }
                    i = end + ticks
                    continue
                }
                // Unclosed backticks stay literal.
                for _ in 0..<ticks { output.append("`") }
                i += ticks
                continue
            }

            // 3. Image: ![alt](url)
            if chars[i] == "!", i + 1 < chars.count, chars[i + 1] == "[",
               let (label, url, nextIndex) = parseLink(in: chars, from: i + 1)
            {
                let start = output.count
                output += label
                if output.count > start {
                    spans.append(MarkdownSpan(range: start..<output.count, style: .link, url: url))
                }
                i = nextIndex
                continue
            }

            // 4. Link: [label](url)
            if chars[i] == "[", let (label, url, nextIndex) = parseLink(in: chars, from: i) {
                let start = output.count
                let beforeSpans = spans.count
                appendInline(label, to: &output, spans: &spans)
                if output.count > start {
                    // Link owns the span so the renderer underlines and colours the whole label.
                    spans.removeSubrange(beforeSpans..<spans.count)
                    spans.append(MarkdownSpan(range: start..<output.count, style: .link, url: url))
                }
                i = nextIndex
                continue
            }

            // 5. Autolink: <https://...> or <http://...>
            if chars[i] == "<", let close = chars[(i + 1)...].firstIndex(of: ">") {
                let candidate = String(chars[(i + 1)..<close])
                if (candidate.hasPrefix("https://") || candidate.hasPrefix("http://")),
                   !candidate.contains(where: \.isWhitespace)
                {
                    let start = output.count
                    output += candidate
                    spans.append(MarkdownSpan(range: start..<output.count, style: .link, url: candidate))
                    i = close + 1
                    continue
                }
            }

            // 6. Strikethrough: ~~text~~
            if i + 1 < chars.count, chars[i] == "~", chars[i + 1] == "~",
               let end = find("~~", in: chars, after: i + 2), end > i + 2
            {
                let start = output.count
                output += String(chars[(i + 2)..<end])
                spans.append(MarkdownSpan(range: start..<output.count, style: .strikethrough))
                i = end + 2
                continue
            }

            // 7. Bold + Italic: ***text***
            if i + 2 < chars.count, chars[i] == "*", chars[i + 1] == "*", chars[i + 2] == "*",
               let end = find("***", in: chars, after: i + 3), end > i + 3
            {
                let start = output.count
                output += String(chars[(i + 3)..<end])
                spans.append(MarkdownSpan(range: start..<output.count, style: .strong))
                i = end + 3
                continue
            }

            // 8. Strong: **text** or __text__
            if i + 1 < chars.count,
               (chars[i] == "*" && chars[i + 1] == "*")
               || (chars[i] == "_" && chars[i + 1] == "_" && isWordBoundaryBefore(chars, at: i))
            {
                let delim = String([chars[i], chars[i + 1]])
                if let end = findClosingDelimiter(delim, in: chars, after: i + 2, requireBoundary: chars[i] == "_"),
                   end > i + 2
                {
                    let start = output.count
                    output += String(chars[(i + 2)..<end])
                    spans.append(MarkdownSpan(range: start..<output.count, style: .strong))
                    i = end + 2
                    continue
                }
            }

            // 9. Emphasis: *text* or _text_ (underscore requires word boundaries so snake_case stays intact)
            if (chars[i] == "*" || (chars[i] == "_" && isWordBoundaryBefore(chars, at: i))),
               (i + 1 >= chars.count || chars[i + 1] != chars[i]),
               i + 1 < chars.count, !chars[i + 1].isWhitespace
            {
                let ch = chars[i]
                if let end = findClosingChar(ch, in: chars, after: i + 1, requireBoundary: ch == "_"),
                   end > i + 1, !chars[end - 1].isWhitespace
                {
                    let start = output.count
                    output += String(chars[(i + 1)..<end])
                    spans.append(MarkdownSpan(range: start..<output.count, style: .emphasis))
                    i = end + 1
                    continue
                }
            }

            output.append(chars[i])
            i += 1
        }
    }

    private static func isEscapable(_ ch: Character) -> Bool {
        "\\`*_{}[]()#+-.!|~>".contains(ch)
    }

    private static func isWordChar(_ ch: Character) -> Bool {
        ch.isLetter || ch.isNumber
    }

    private static func isWordBoundaryBefore(_ chars: [Character], at index: Int) -> Bool {
        index == 0 || !isWordChar(chars[index - 1])
    }

    private static func isWordBoundaryAfter(_ chars: [Character], at index: Int) -> Bool {
        index + 1 >= chars.count || !isWordChar(chars[index + 1])
    }

    private static func findBackticks(_ count: Int, in chars: [Character], after start: Int) -> Int? {
        var i = start
        while i < chars.count {
            if chars[i] == "`" {
                var run = 0
                while i + run < chars.count, chars[i + run] == "`" { run += 1 }
                if run == count { return i }
                i += run
            } else {
                i += 1
            }
        }
        return nil
    }

    private static func parseLink(
        in chars: [Character], from openBracket: Int
    ) -> (label: String, url: String?, nextIndex: Int)? {
        // Find matching `]` allowing nested `[...]` and inline code.
        var depth = 0
        var closeBracket: Int?
        var j = openBracket
        while j < chars.count {
            if chars[j] == "\\", j + 1 < chars.count {
                j += 2
                continue
            }
            if chars[j] == "[" { depth += 1 }
            else if chars[j] == "]" {
                depth -= 1
                if depth == 0 {
                    closeBracket = j
                    break
                }
            }
            j += 1
        }
        guard let close = closeBracket, close + 1 < chars.count, chars[close + 1] == "(" else {
            return nil
        }
        // Find matching `)` allowing balanced nested parentheses in URLs.
        var parenDepth = 0
        var closeParen: Int?
        var k = close + 1
        while k < chars.count {
            if chars[k] == "\\", k + 1 < chars.count {
                k += 2
                continue
            }
            if chars[k] == "(" { parenDepth += 1 }
            else if chars[k] == ")" {
                parenDepth -= 1
                if parenDepth == 0 {
                    closeParen = k
                    break
                }
            }
            k += 1
        }
        guard let end = closeParen else { return nil }
        let label = String(chars[(openBracket + 1)..<close])
        let rawDest = trimSpaces(String(chars[(close + 2)..<end]))
        let url = extractLinkDestination(rawDest)
        return (label, url.isEmpty ? nil : url, end + 1)
    }

    /// Extracts the destination from `(url "optional title")` or `(<url>)`.
    private static func extractLinkDestination(_ raw: String) -> String {
        guard !raw.isEmpty else { return "" }
        if raw.first == "<", let close = raw.dropFirst().firstIndex(of: ">") {
            return String(raw[raw.index(after: raw.startIndex)..<close])
        }
        // Strip optional title after whitespace (`url "title"` or `url 'title'`).
        if let space = raw.firstIndex(where: { $0 == " " || $0 == "\t" }) {
            return String(raw[..<space])
        }
        return raw
    }

    private static func find(_ needle: String, in chars: [Character], after start: Int) -> Int? {
        let wanted = Array(needle)
        guard !wanted.isEmpty, start <= chars.count - wanted.count else { return nil }
        for i in start...(chars.count - wanted.count) where Array(chars[i..<(i + wanted.count)]) == wanted {
            return i
        }
        return nil
    }

    private static func findClosingDelimiter(
        _ needle: String, in chars: [Character], after start: Int, requireBoundary: Bool
    ) -> Int? {
        let wanted = Array(needle)
        guard !wanted.isEmpty, start <= chars.count - wanted.count else { return nil }
        for i in start...(chars.count - wanted.count) where Array(chars[i..<(i + wanted.count)]) == wanted {
            if !requireBoundary || isWordBoundaryAfter(chars, at: i + wanted.count - 1) {
                return i
            }
        }
        return nil
    }

    private static func findClosingChar(
        _ ch: Character, in chars: [Character], after start: Int, requireBoundary: Bool
    ) -> Int? {
        guard start < chars.count else { return nil }
        var i = start
        while i < chars.count {
            if chars[i] == "\\", i + 1 < chars.count {
                i += 2
                continue
            }
            if chars[i] == ch, !requireBoundary || isWordBoundaryAfter(chars, at: i) {
                return i
            }
            i += 1
        }
        return nil
    }
}
