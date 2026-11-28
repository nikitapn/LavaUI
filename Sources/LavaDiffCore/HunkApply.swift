/// One change of a diff carried from one side to the other — what a diff
/// view's per-change buttons do.
///
/// Revert puts the old side's lines of the change back into the new text:
/// "→" in a working-tree comparison, which edits the file, and unstaging in a
/// staged one, which edits the index. Apply puts the new side's lines into
/// the old text: staging one change of a working-tree comparison, which
/// writes the index with that change and no other.
public enum HunkApply {
    /// `new` with `hunk`'s lines replaced by the old side's.
    public static func revert(_ hunk: DiffHunk, old: TextLines, new: TextLines) -> String {
        splice(into: new, replacing: hunk.new, with: old, lines: hunk.old)
    }

    /// `old` with `hunk`'s lines replaced by the new side's.
    public static func apply(_ hunk: DiffHunk, old: TextLines, new: TextLines) -> String {
        splice(into: old, replacing: hunk.old, with: new, lines: hunk.new)
    }

    /// `target` with `range` of its lines swapped for `lines` of `source`.
    /// Whether the result ends with a newline is `target`'s, unless the
    /// change reaches the end of it — then it is `source`'s, which is the
    /// one case a change is about the last line's newline at all.
    static func splice(
        into target: TextLines, replacing range: Range<Int>, with source: TextLines, lines: Range<Int>
    ) -> String {
        let lower = min(range.lowerBound, target.lines.count)
        let upper = min(max(range.upperBound, lower), target.lines.count)
        let take = min(lines.lowerBound, source.lines.count)..<min(lines.upperBound, source.lines.count)
        let result = Array(target.lines[..<lower]) + Array(source.lines[take]) + Array(target.lines[upper...])
        let reachesEnd = upper == target.lines.count
        let newline = reachesEnd
            ? (take.upperBound == source.lines.count ? source.endsWithNewline : true)
            : target.endsWithNewline
        guard !result.isEmpty else { return "" }
        return result.joined(separator: "\n") + (newline ? "\n" : "")
    }
}
