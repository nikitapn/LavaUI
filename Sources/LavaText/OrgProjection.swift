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

    public init() {}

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

        for span in spans {
            let lo = span.range.lowerBound
            let hi = span.range.upperBound
            guard lo >= 0, hi <= n, lo < hi else { continue }

            let s = span.styleIndex
            if s == headingStars {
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
            } else if s == bold || s == italic || s == underline || s == strike || s == code {
                if hi - lo >= 3, chars[lo] == chars[hi - 1], isEmphasisMarker(chars[lo]) {
                    result.append(InlineReplacement(range: lo..<(lo + 1), replacement: ""))
                    result.append(InlineReplacement(range: (hi - 1)..<hi, replacement: ""))
                }
            } else if s == checkboxUnchecked, hi - lo == 3 {
                let glyph = chars[lo + 1] == "-" ? "⊟" : "☐"
                result.append(InlineReplacement(range: lo..<hi, replacement: glyph, styleIndex: checkboxUnchecked))
            } else if s == checkboxChecked, hi - lo == 3 {
                result.append(InlineReplacement(range: lo..<hi, replacement: "☑", styleIndex: checkboxChecked))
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
