/// Where a diff line starts: among headers, or inside a hunk with so many
/// old and new lines still to come.
public enum DiffLexerState: Hashable, Sendable {
    case headers
    /// The counts come from the hunk's `@@ -a,b +c,d @@`; nil when it did
    /// not say, and then the hunk lasts while lines look like a hunk's.
    case hunk(old: Int?, new: Int?)
}

/// Colours unified diffs and patches (`git diff`, `git format-patch`,
/// `diff -u`): added and removed lines, hunk headers with the function
/// name after them, file headers, the `\ No newline` marker, a patch
/// mail's `From:`/`Subject:` lines and its diffstat.
///
/// The hunk's line counts are followed, so a removed line that reads
/// `--- a` stays a removed line rather than a file header, and the patch's
/// `-- ` signature after the last hunk is not a removal.
public struct DiffLexer: StatefulLexer {
    public static var initialState: DiffLexerState { .headers }

    private let plus = HighlightName.index(of: "diff.plus")
    private let minus = HighlightName.index(of: "diff.minus")
    private let header = HighlightName.index(of: "diff.header")
    private let hunk = HighlightName.index(of: "diff.hunk")
    private let context = HighlightName.function
    private let comment = HighlightName.comment
    private let field = HighlightName.property

    public init() {}

    public func highlight(_ line: String, state: DiffLexerState) -> (spans: [HighlightSpan], nextState: DiffLexerState) {
        let chars = Array(line)
        let length = chars.count
        func whole(_ style: Int) -> [HighlightSpan] {
            length == 0 ? [] : [HighlightSpan(range: 0..<length, styleIndex: style)]
        }

        if case .hunk(let old, let new) = state, let first = chars.first ?? (old != nil ? " " : nil) {
            // A blank line in a hunk is a context line whose space was
            // stripped (editors and mail do that) — only while the counts
            // say lines remain.
            switch first {
            case "+": return (whole(plus), Self.after(old: old, new: new.map { $0 - 1 }))
            case "-": return (whole(minus), Self.after(old: old.map { $0 - 1 }, new: new))
            case " ": return ([], Self.after(old: old.map { $0 - 1 }, new: new.map { $0 - 1 }))
            case "\\": return (whole(comment), state)
            default: break
            }
        }

        if line.hasPrefix("@@") { return hunkHeader(chars) }
        if line.hasPrefix("diff ") || line.hasPrefix("--- ") || line.hasPrefix("+++ ")
            || line.hasPrefix("index ") || line.hasPrefix("Index: ") || line == "---" || line.hasPrefix("===") {
            return (whole(header), .headers)
        }
        for prefix in ["new file mode", "deleted file mode", "old mode", "new mode", "similarity index",
                       "dissimilarity index", "rename from", "rename to", "copy from", "copy to", "Binary files"] {
            if line.hasPrefix(prefix) { return (whole(comment), .headers) }
        }
        if line.hasPrefix("\\") { return (whole(comment), .headers) }
        // A patch mail's header lines.
        for key in ["From:", "Subject:", "Date:", "To:", "Cc:", "Signed-off-by:", "Co-Authored-By:", "Reviewed-by:"] {
            if line.hasPrefix(key) {
                return ([HighlightSpan(range: 0..<key.count, styleIndex: field)], .headers)
            }
        }
        if line.hasPrefix("From "), length > 45 {
            return ([HighlightSpan(range: 0..<length, styleIndex: comment)], .headers)
        }
        return (diffstat(chars), .headers)
    }

    /// The state after a line of a hunk: headers again once both counts
    /// are used up.
    private static func after(old: Int?, new: Int?) -> DiffLexerState {
        if let old, let new, old <= 0, new <= 0 { return .headers }
        return .hunk(old: old, new: new)
    }

    /// `@@ -12,7 +12,8 @@ func name()`: the ranges, then the heading git
    /// puts after them. `@@@` for a combined diff counts the same way.
    private func hunkHeader(_ chars: [Character]) -> (spans: [HighlightSpan], nextState: DiffLexerState) {
        var at = 0
        while at < chars.count, chars[at] == "@" { at += 1 }
        let marker = at
        var end = at
        // Find the closing run of as many `@`.
        var closed = -1, closeStart = chars.count
        while end < chars.count {
            if chars[end] == "@" {
                var run = end
                while run < chars.count, chars[run] == "@" { run += 1 }
                if run - end >= marker { closed = run; closeStart = end; break }
                end = run
            } else {
                end += 1
            }
        }
        let rangesEnd = closed < 0 ? chars.count : closed
        var spans = [HighlightSpan(range: 0..<rangesEnd, styleIndex: hunk)]
        if rangesEnd < chars.count {
            spans.append(HighlightSpan(range: rangesEnd..<chars.count, styleIndex: context))
        }
        // Counts: `-a,b` and `+c,d`; a missing `,b` means 1.
        let ranges = String(chars[marker..<closeStart])
        var old: Int?, new: Int?
        for word in ranges.split(separator: " ") {
            guard let sign = word.first, sign == "-" || sign == "+" else { continue }
            let parts = word.dropFirst().split(separator: ",", omittingEmptySubsequences: false)
            let count = parts.count > 1 ? Int(parts[1]) : (Int(parts.first ?? "") != nil ? 1 : nil)
            if sign == "-" { old = count } else { new = count }
        }
        return (spans, .hunk(old: old, new: new))
    }

    /// ` path/to/file | 12 +++++-----`: the pluses and minuses coloured.
    private func diffstat(_ chars: [Character]) -> [HighlightSpan] {
        guard let bar = chars.lastIndex(of: "|"), chars.first == " " else { return [] }
        var at = bar + 1
        while at < chars.count, chars[at] == " " { at += 1 }
        let digits = at
        while at < chars.count, chars[at].isASCII, chars[at].isNumber { at += 1 }
        guard at > digits else { return [] }
        while at < chars.count, chars[at] == " " { at += 1 }
        var spans: [HighlightSpan] = []
        var start = at
        while start < chars.count {
            let sign = chars[start]
            guard sign == "+" || sign == "-" else { return [] }
            var end = start
            while end < chars.count, chars[end] == sign { end += 1 }
            spans.append(HighlightSpan(range: start..<end, styleIndex: sign == "+" ? plus : minus))
            start = end
        }
        return spans
    }
}
