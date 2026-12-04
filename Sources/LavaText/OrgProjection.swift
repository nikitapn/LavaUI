/// Cursor-aware Org-mode concealment and symbol prettification.
///
/// On non-caret lines:
/// - Heading stars (`*`, `**`, `***`, …) → indented bullet (`◉`, ` ○`, `  ✸`, `   ✿`)
/// - Inline emphasis delimiters (`*bold*`, `/italic/`, `_under_`, `+strike+`, `~code~`, `=verb=`) → concealed
/// - Links (`[[target][label]]`, `[[target]]`) → metadata concealed, showing only `label` / `target`
/// - Checkboxes (`[ ]`, `[-]`, `[X]`) → `☐`, `⊟`, `☑`
/// - Unordered list bullets (`-`, `+`) → `•`
///
/// On the caret's logical line (`isCaretLine == true`), returns `[]` so the
/// raw Org syntax pops open for predictable editing and Vim motions.
public final class OrgProjectionSource: RowProjectionSource {
    private let headingStars = HighlightName.index(of: "org.heading.stars")
    private let bold = HighlightName.index(of: "org.bold")
    private let italic = HighlightName.index(of: "org.italic")
    private let underline = HighlightName.index(of: "org.underline")
    private let strike = HighlightName.index(of: "org.strike")
    private let code = HighlightName.index(of: "org.code")
    private let linkMeta = HighlightName.index(of: "org.link.meta")
    private let checkboxUnchecked = HighlightName.index(of: "org.checkbox.unchecked")
    private let checkboxChecked = HighlightName.index(of: "org.checkbox.checked")
    private let listBullet = HighlightName.index(of: "org.list.bullet")
    private let tablePipe = HighlightName.index(of: "org.table.pipe")
    private let tableRule = HighlightName.index(of: "org.table.rule")

    private var cachedRevision: UInt64?
    /// Virtual leading spaces for each logical line (`org-indent-mode`):
    /// 0 for preamble, headings, and empty lines; `level + 1` for body lines
    /// under a heading of `level` stars so content aligns under the heading title.
    private var bodyIndent: [Int] = []
    private var tables = TableProjection()

    public init() {}

    public func prepare(for state: TextEditingState) {
        if cachedRevision == state.revision { return }
        cachedRevision = state.revision
        tables.rebuild(for: state.text)
        let lines = state.text.split(omittingEmptySubsequences: false, whereSeparator: { $0 == "\n" })
        var indents: [Int] = []
        indents.reserveCapacity(lines.count)
        var currentLevel = 0
        for line in lines {
            if line.first == "*" {
                var stars = 0
                var isHeading = false
                for ch in line {
                    if ch == "*" { stars += 1 }
                    else if ch == " " { isHeading = true; break }
                    else { break }
                }
                if isHeading {
                    currentLevel = stars
                    indents.append(0)
                    continue
                }
            }
            indents.append(currentLevel > 0 && !line.isEmpty ? currentLevel + 1 : 0)
        }
        bodyIndent = indents
    }

    public func replacements(
        forLine line: Int,
        text: String,
        spans: [HighlightSpan],
        isCaretLine: Bool
    ) -> [InlineReplacement] {
        var result: [InlineReplacement] = []
        if line >= 0, line < bodyIndent.count {
            let indent = bodyIndent[line]
            if indent > 0 {
                result.append(InlineReplacement(range: 0..<0, replacement: String(repeating: " ", count: indent)))
            }
        }
        guard !isCaretLine, !spans.isEmpty else { return result }

        let chars = Array(text)
        let n = chars.count
        result.reserveCapacity(result.count + spans.count)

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
            } else if s == bold || s == italic || s == underline || s == strike || s == code {
                if hi - lo >= 3, chars[lo] == chars[hi - 1], isEmphasisMarker(chars[lo]) {
                    result.append(InlineReplacement(range: lo..<(lo + 1), replacement: ""))
                    result.append(InlineReplacement(range: (hi - 1)..<hi, replacement: ""))
                    if isTableRow { cellConcealedDelta += 2 }
                }
            } else if s == checkboxUnchecked, hi - lo == 3 {
                let glyph = chars[lo + 1] == "-" ? "⊟" : "☐"
                result.append(InlineReplacement(range: lo..<hi, replacement: glyph, styleIndex: checkboxUnchecked))
                if isTableRow { cellConcealedDelta += 2 }
            } else if s == checkboxChecked, hi - lo == 3 {
                result.append(InlineReplacement(range: lo..<hi, replacement: "☑", styleIndex: checkboxChecked))
                if isTableRow { cellConcealedDelta += 2 }
            } else if s == listBullet, hi - lo == 1, chars[lo] == "-" || chars[lo] == "+" {
                result.append(InlineReplacement(range: lo..<hi, replacement: "•", styleIndex: listBullet))
            }
        }

        return result
    }

    private func isEmphasisMarker(_ c: Character) -> Bool {
        c == "*" || c == "/" || c == "_" || c == "+" || c == "~" || c == "="
    }
}
