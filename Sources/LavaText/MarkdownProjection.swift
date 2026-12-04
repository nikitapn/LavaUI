/// Cursor-aware live Markdown concealment and symbol prettification.
///
/// On non-caret lines:
/// - Heading `#` markers → indented bullets (`◉`, ` ○`, `  ✸`, `   ✿`)
/// - Inline emphasis delimiters (`**`, `__`, `*`, `_`, `~~`, `` ` ``) → concealed
/// - Links (`[label](url)`) → `[` and `](url)` concealed, showing underlined `label`
/// - Checkboxes (`[ ]`, `[x]`/`[X]`) → `☐`, `☑`
/// - Unordered list bullets (`-`, `+`, `*`) → `•`, blockquote `>` → `▎`
/// - Table pipes & separator rules → column-locked spaces for vector grid chrome
///
/// On the caret's logical line (`isCaretLine == true`), raw Markdown syntax
/// pops open for predictable editing and Vim motions.
public final class MarkdownProjectionSource: RowProjectionSource {
    private let headingStars = HighlightName.index(of: "org.heading.stars")
    private let bold = HighlightName.index(of: "org.bold")
    private let italic = HighlightName.index(of: "org.italic")
    private let strike = HighlightName.index(of: "org.strike")
    private let code = HighlightName.index(of: "org.code")
    private let linkMeta = HighlightName.index(of: "org.link.meta")
    private let checkboxUnchecked = HighlightName.index(of: "org.checkbox.unchecked")
    private let checkboxChecked = HighlightName.index(of: "org.checkbox.checked")
    private let listBullet = HighlightName.index(of: "org.list.bullet")
    private let tablePipe = HighlightName.index(of: "org.table.pipe")
    private let tableRule = HighlightName.index(of: "org.table.rule")

    private var cachedRevision: UInt64?
    private var tables = TableProjection()

    public init() {}

    public func prepare(for state: TextEditingState) {
        if cachedRevision == state.revision { return }
        cachedRevision = state.revision
        tables.rebuild(for: state.text)
    }

    public func replacements(
        forLine line: Int,
        text: String,
        spans: [HighlightSpan],
        isCaretLine: Bool
    ) -> [InlineReplacement] {
        guard !isCaretLine, !spans.isEmpty else { return [] }

        let chars = Array(text)
        let n = chars.count
        var result: [InlineReplacement] = []
        result.reserveCapacity(spans.count)

        let isTableRow = spans.contains { $0.styleIndex == tablePipe }
        let colWidths = tables.lineColWidths[line]
        var lastPipeCol: Int?
        var cellIndex = 0
        var cellConcealedDelta = 0

        for span in spans {
            let lo = span.range.lowerBound
            let hi = span.range.upperBound
            guard lo >= 0, hi <= n, lo < hi else { continue }

            let s = span.styleIndex
            if s == tableRule {
                if let colWidths {
                    result.append(contentsOf: tables.separatorReplacements(
                        chars: chars, span: lo..<hi, colWidths: colWidths, styleIndex: tableRule
                    ))
                } else {
                    result.append(InlineReplacement(
                        range: lo..<hi,
                        replacement: String(repeating: " ", count: hi - lo),
                        styleIndex: tableRule
                    ))
                }
            } else if s == tablePipe {
                if let prevPipe = lastPipeCol {
                    let rawCellWidth = lo - prevPipe - 1
                    let alignPad = (colWidths != nil && cellIndex < colWidths!.count)
                        ? max(0, colWidths![cellIndex] - rawCellWidth) : 0
                    let totalPad = alignPad + cellConcealedDelta
                    if totalPad > 0 {
                        result.append(InlineReplacement(
                            range: lo..<lo,
                            replacement: String(repeating: " ", count: totalPad)
                        ))
                    }
                    cellConcealedDelta = 0
                    cellIndex += 1
                }
                lastPipeCol = lo
                result.append(InlineReplacement(range: lo..<hi, replacement: " ", styleIndex: tablePipe))
            } else if s == headingStars {
                let level = hi - lo
                let bullet: String = switch level {
                case 1: "◉"
                case 2: "○"
                case 3: "✸"
                default: "✿"
                }
                let prefix = level > 1 ? String(repeating: " ", count: level - 1) + bullet : bullet
                result.append(InlineReplacement(range: lo..<hi, replacement: prefix, styleIndex: headingStars))
            } else if s == linkMeta {
                result.append(InlineReplacement(range: lo..<hi, replacement: ""))
                if isTableRow { cellConcealedDelta += hi - lo }
            } else if s == bold || s == strike {
                if hi - lo >= 5,
                   chars[lo] == chars[lo + 1],
                   chars[hi - 1] == chars[lo],
                   chars[hi - 2] == chars[lo]
                {
                    result.append(InlineReplacement(range: lo..<(lo + 2), replacement: ""))
                    result.append(InlineReplacement(range: (hi - 2)..<hi, replacement: ""))
                    if isTableRow { cellConcealedDelta += 4 }
                }
            } else if s == italic || s == code {
                if hi - lo >= 3, chars[lo] == chars[hi - 1] {
                    result.append(InlineReplacement(range: lo..<(lo + 1), replacement: ""))
                    result.append(InlineReplacement(range: (hi - 1)..<hi, replacement: ""))
                    if isTableRow { cellConcealedDelta += 2 }
                }
            } else if s == checkboxUnchecked, hi - lo == 3 {
                result.append(InlineReplacement(range: lo..<hi, replacement: "☐", styleIndex: checkboxUnchecked))
                if isTableRow { cellConcealedDelta += 2 }
            } else if s == checkboxChecked, hi - lo == 3 {
                result.append(InlineReplacement(range: lo..<hi, replacement: "☑", styleIndex: checkboxChecked))
                if isTableRow { cellConcealedDelta += 2 }
            } else if s == listBullet {
                if hi - lo == 1, chars[lo] == "-" || chars[lo] == "+" || chars[lo] == "*" {
                    result.append(InlineReplacement(range: lo..<hi, replacement: "•", styleIndex: listBullet))
                } else if chars[lo] == ">" {
                    let bar = String(chars[lo..<hi].map { $0 == ">" ? "▎" : $0 })
                    result.append(InlineReplacement(range: lo..<hi, replacement: bar, styleIndex: listBullet))
                }
            }
        }

        return result
    }
}
