/// Org-mode native pipe-table alignment and cell navigation.
///
/// Operates purely on buffer text and character offsets (no UI/font dependency)
/// so the buffer stays plain, selectable, Vim-editable Org text while `Tab`,
/// `Shift+Tab`, and `Enter` keep every column aligned.
public enum OrgTable {
    public enum Style: Sendable {
        /// Org-mode separator junction (`|---+---+---|`).
        case org
        /// GFM Markdown separator junction (`|---|---|---|`).
        case markdown
    }

    public struct Edit: Equatable, Sendable {
        /// Character offset range in the document buffer to replace.
        public var range: Range<Int>
        /// Replacement text for `range`.
        public var replacement: String
        /// Target caret offset (character offset from start of document).
        public var caret: Int

        public init(range: Range<Int>, replacement: String, caret: Int) {
            self.range = range
            self.replacement = replacement
            self.caret = caret
        }
    }

    public static func isTableLine(_ line: Substring) -> Bool {
        guard let first = line.first(where: { $0 != " " && $0 != "\t" }) else { return false }
        return first == "|"
    }

    public static func isSeparatorLine(_ line: Substring) -> Bool {
        var trimmed = line.drop(while: { $0 == " " || $0 == "\t" })
        while let last = trimmed.last, last == " " || last == "\t" { trimmed = trimmed.dropLast() }
        guard trimmed.first == "|" else { return false }
        if trimmed.hasPrefix("|-") { return true }
        // Markdown GFM separator: `| --- | :---: | ---: |` (only `|`, `-`, `:`, `+`, spaces, with at least one `-`).
        var hasDash = false
        for ch in trimmed {
            if ch == "-" { hasDash = true }
            else if ch == "|" || ch == ":" || ch == "+" || ch == " " || ch == "\t" { continue }
            else { return false }
        }
        return hasDash
    }

    /// Aligns the Org/Markdown table containing `caretOffset`, keeping the caret in its current cell.
    public static func align(in text: String, at caretOffset: Int, style: Style = .org) -> Edit? {
        transform(in: text, at: caretOffset, action: .align, style: style)
    }

    /// Aligns the Org/Markdown table containing `caretOffset` and advances to the next
    /// (or previous, when `backwards: true`) cell. Appends a new empty row when
    /// advancing past the last cell of the table.
    public static func tab(in text: String, at caretOffset: Int, backwards: Bool = false, style: Style = .org) -> Edit? {
        transform(in: text, at: caretOffset, action: backwards ? .prevCell : .nextCell, style: style)
    }

    /// Aligns the Org/Markdown table containing `caretOffset` and moves to the same column
    /// in the next row (inserting a new empty row if at the bottom of the table
    /// or directly above a separator).
    public static func newline(in text: String, at caretOffset: Int, style: Style = .org) -> Edit? {
        transform(in: text, at: caretOffset, action: .nextRow, style: style)
    }

    // MARK: - Implementation

    private enum Action {
        case align
        case nextCell
        case prevCell
        case nextRow
    }

    private enum Row {
        case separator
        case data([String])
    }

    private struct LineSlice {
        let start: Int
        let end: Int
        let text: Substring
    }

    private static func transform(in text: String, at caretOffset: Int, action: Action, style: Style) -> Edit? {
        let lines = splitLines(text)
        guard !lines.isEmpty else { return nil }

        // Locate line containing caretOffset.
        var caretLineIdx = lines.count - 1
        for (i, line) in lines.enumerated() {
            if caretOffset <= line.end {
                caretLineIdx = i
                break
            }
        }
        guard isTableLine(lines[caretLineIdx].text) else { return nil }

        // Expand contiguous table block.
        var first = caretLineIdx
        while first > 0 && isTableLine(lines[first - 1].text) { first -= 1 }
        var last = caretLineIdx
        while last + 1 < lines.count && isTableLine(lines[last + 1].text) { last += 1 }

        let indent = String(lines[first].text.prefix(while: { $0 == " " || $0 == "\t" }))
        let relCaretRow = caretLineIdx - first
        let caretColInLine = max(0, caretOffset - lines[caretLineIdx].start)

        // Parse rows.
        var rows: [Row] = []
        rows.reserveCapacity(last - first + 1)
        var maxCols = 1
        for i in first...last {
            let slice = lines[i].text
            if isSeparatorLine(slice) {
                rows.append(.separator)
            } else {
                let cells = parseCells(slice)
                maxCols = max(maxCols, cells.count)
                rows.append(.data(cells))
            }
        }

        // Determine current cell index before mutating rows.
        let currentCell = cellIndex(in: lines[caretLineIdx].text, atColumn: caretColInLine, maxCols: maxCols)

        // Apply navigation / row insertion.
        var targetRow = relCaretRow
        var targetCol = currentCell

        switch action {
        case .align:
            break

        case .nextCell:
            switch rows[relCaretRow] {
            case .separator:
                if let nextData = nextDataRow(after: relCaretRow, in: rows) {
                    targetRow = nextData
                    targetCol = 0
                } else {
                    rows.append(.data([]))
                    targetRow = rows.count - 1
                    targetCol = 0
                }
            case .data:
                if currentCell + 1 < maxCols {
                    targetRow = relCaretRow
                    targetCol = currentCell + 1
                } else if let nextData = nextDataRow(after: relCaretRow, in: rows) {
                    targetRow = nextData
                    targetCol = 0
                } else {
                    rows.append(.data([]))
                    targetRow = rows.count - 1
                    targetCol = 0
                }
            }

        case .prevCell:
            if case .data = rows[relCaretRow], currentCell > 0 {
                targetRow = relCaretRow
                targetCol = currentCell - 1
            } else if let prevData = prevDataRow(before: relCaretRow, in: rows) {
                targetRow = prevData
                targetCol = maxCols - 1
            } else if let firstData = rows.firstIndex(where: { if case .data = $0 { return true }; return false }) {
                targetRow = firstData
                targetCol = 0
            }

        case .nextRow:
            let nextIdx = relCaretRow + 1
            if nextIdx < rows.count, case .data = rows[nextIdx] {
                targetRow = nextIdx
                targetCol = currentCell
            } else {
                rows.insert(.data([]), at: nextIdx)
                targetRow = nextIdx
                targetCol = currentCell
            }
        }

        // Compute column widths and numeric alignment.
        // Rows above the first separator are headers and don't disqualify a numeric column.
        let firstSeparator = rows.firstIndex { if case .separator = $0 { return true }; return false }
        var widths = Array(repeating: 1, count: maxCols)
        var numeric = Array(repeating: true, count: maxCols)
        var hasValue = Array(repeating: false, count: maxCols)

        for (r, row) in rows.enumerated() {
            guard case .data(let cells) = row else { continue }
            let isHeader = firstSeparator.map { r < $0 } ?? false
            for c in 0..<maxCols {
                let value = c < cells.count ? cells[c] : ""
                widths[c] = max(widths[c], value.count)
                if !isHeader, !value.isEmpty {
                    hasValue[c] = true
                    if !isNumericCell(value) { numeric[c] = false }
                }
            }
        }
        for c in 0..<maxCols where !hasValue[c] { numeric[c] = false }

        // Render formatted rows and compute exact caret offset.
        let blockStart = lines[first].start
        let blockEnd = lines[last].end
        var rendered: [String] = []
        rendered.reserveCapacity(rows.count)
        var caretInBlock = 0
        var offsetInBlock = 0

        for (r, row) in rows.enumerated() {
            let lineStr: String
            switch row {
            case .separator:
                let segs = widths.map { String(repeating: "-", count: $0 + 2) }
                let junction = style == .markdown ? "|" : "+"
                lineStr = indent + "|" + segs.joined(separator: junction) + "|"
            case .data(let cells):
                let isHeader = firstSeparator.map { r < $0 } ?? false
                var parts: [String] = []
                parts.reserveCapacity(maxCols)
                for c in 0..<maxCols {
                    let val = c < cells.count ? cells[c] : ""
                    let pad = String(repeating: " ", count: widths[c] - val.count)
                    parts.append((!isHeader && numeric[c]) ? (pad + val) : (val + pad))
                }
                lineStr = indent + "| " + parts.joined(separator: " | ") + " |"
            }

            if r == targetRow {
                var colOffset = indent.count + 2 // right after "| "
                for c in 0..<min(targetCol, maxCols) {
                    colOffset += widths[c] + 3 // cell width + " | "
                }
                caretInBlock = offsetInBlock + min(colOffset, lineStr.count)
            }

            rendered.append(lineStr)
            offsetInBlock += lineStr.count + 1 // +1 for '\n'
        }

        let replacement = rendered.joined(separator: "\n")
        return Edit(range: blockStart..<blockEnd, replacement: replacement, caret: blockStart + caretInBlock)
    }

    private static func splitLines(_ text: String) -> [LineSlice] {
        var result: [LineSlice] = []
        var lineStart = text.startIndex
        var lineStartOffset = 0
        var offset = 0
        var i = text.startIndex
        while i < text.endIndex {
            if text[i] == "\n" {
                result.append(LineSlice(start: lineStartOffset, end: offset, text: text[lineStart..<i]))
                i = text.index(after: i)
                offset += 1
                lineStart = i
                lineStartOffset = offset
            } else {
                i = text.index(after: i)
                offset += 1
            }
        }
        result.append(LineSlice(start: lineStartOffset, end: offset, text: text[lineStart..<text.endIndex]))
        return result
    }

    private static func parseCells(_ line: Substring) -> [String] {
        var trimmed = line.drop(while: { $0 == " " || $0 == "\t" })
        while let last = trimmed.last, last == " " || last == "\t" {
            trimmed = trimmed.dropLast()
        }
        if trimmed.first == "|" { trimmed = trimmed.dropFirst() }
        if trimmed.last == "|" { trimmed = trimmed.dropLast() }
        let raw = trimmed.split(separator: "|", omittingEmptySubsequences: false)
        if raw.isEmpty { return [""] }
        return raw.map { cell in
            var s = cell.drop(while: { $0 == " " || $0 == "\t" })
            while let last = s.last, last == " " || last == "\t" { s = s.dropLast() }
            return String(s)
        }
    }

    private static func cellIndex(in line: Substring, atColumn column: Int, maxCols: Int) -> Int {
        var pipesBefore = 0
        var col = 0
        for ch in line {
            if col >= column { break }
            if ch == "|" { pipesBefore += 1 }
            col += 1
        }
        // Before the first pipe or right after it is cell 0.
        let cell = max(0, pipesBefore - 1)
        return min(cell, max(0, maxCols - 1))
    }

    private static func nextDataRow(after row: Int, in rows: [Row]) -> Int? {
        guard row + 1 < rows.count else { return nil }
        for i in (row + 1)..<rows.count {
            if case .data = rows[i] { return i }
        }
        return nil
    }

    private static func prevDataRow(before row: Int, in rows: [Row]) -> Int? {
        guard row > 0 else { return nil }
        for i in stride(from: row - 1, through: 0, by: -1) {
            if case .data = rows[i] { return i }
        }
        return nil
    }

    private static func isNumericCell(_ value: String) -> Bool {
        var s = value[...]
        if s.first == "+" || s.first == "-" || s.first == "$" || s.first == "€" { s = s.dropFirst() }
        if s.last == "%" { s = s.dropLast() }
        guard !s.isEmpty else { return false }
        var seenDigit = false
        var seenDot = false
        for ch in s {
            if ch.isASCII && ch.isNumber {
                seenDigit = true
            } else if ch == "." && !seenDot {
                seenDot = true
            } else if ch == "," || ch == "_" {
                continue
            } else {
                return false
            }
        }
        return seenDigit
    }
}
