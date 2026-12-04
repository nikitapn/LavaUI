/// Pure Markdown structural actions: heading & fenced-block folding and
/// task-list checkbox toggling.
public enum MarkdownActions {
    /// Returns the logical line range hidden when folding the heading or fenced
    /// code block at `line` (0-based), or `nil` if `line` is not foldable.
    public static func foldableRange(in text: String, atLine line: Int) -> Range<Int>? {
        let lines = text.split(omittingEmptySubsequences: false, whereSeparator: { $0 == "\n" })
        return foldableRange(in: lines, atLine: line)
    }

    /// Returns all top-level (H1/H2 heading or top-level fence) foldable header
    /// line indices in `text`, for global visibility cycling (`Shift+Tab`).
    public static func topLevelFoldHeaders(in text: String) -> [Int] {
        let lines = text.split(omittingEmptySubsequences: false, whereSeparator: { $0 == "\n" })
        // Prefer level-1 headings if any exist; otherwise fold the shallowest heading level present.
        var minLevel = Int.max
        for s in lines {
            if let lvl = headingLevel(s) { minLevel = min(minLevel, lvl) }
        }
        var headers: [Int] = []
        var i = 0
        while i < lines.count {
            let s = lines[i]
            if let lvl = headingLevel(s), lvl == minLevel, let r = foldableRange(in: lines, atLine: i) {
                headers.append(i)
                i = r.upperBound
                continue
            }
            if fenceOpener(s) != nil, let r = foldableRange(in: lines, atLine: i) {
                headers.append(i)
                i = r.upperBound
                continue
            }
            i += 1
        }
        return headers
    }

    /// Resolves a set of folded header logical line indices into normalized
    /// logical hidden line ranges.
    public static func foldedLineRanges(in text: String, foldedHeaders: Set<Int>) -> [Range<Int>] {
        guard !foldedHeaders.isEmpty else { return [] }
        let lines = text.split(omittingEmptySubsequences: false, whereSeparator: { $0 == "\n" })
        var ranges: [Range<Int>] = []
        for header in foldedHeaders.sorted() {
            if let r = foldableRange(in: lines, atLine: header) {
                ranges.append(r)
            }
        }
        return FoldMap(ranges).ranges
    }

    // MARK: - Helpers

    private static func foldableRange(in lines: [Substring], atLine line: Int) -> Range<Int>? {
        guard line >= 0, line < lines.count else { return nil }
        let s = lines[line]

        // 1. ATX heading (`#`..`######`).
        if let level = headingLevel(s) {
            var end = line + 1
            var inFence: (char: Character, count: Int)?
            while end < lines.count {
                if let fence = inFence {
                    if isClosingFence(lines[end], char: fence.char, minCount: fence.count) {
                        inFence = nil
                    }
                } else if let opened = fenceOpener(lines[end]) {
                    inFence = opened
                } else if let nextLevel = headingLevel(lines[end]), nextLevel <= level {
                    break
                }
                end += 1
            }
            return end > line + 1 ? (line + 1)..<end : nil
        }

        // 2. Fenced code block (``` or ~~~).
        if let fence = fenceOpener(s) {
            var end = line + 1
            while end < lines.count {
                if isClosingFence(lines[end], char: fence.char, minCount: fence.count) {
                    return (line + 1)..<(end + 1)
                }
                end += 1
            }
            return nil
        }

        return nil
    }

    private static func headingLevel(_ line: Substring) -> Int? {
        let trimmed = line.drop(while: { $0 == " " || $0 == "\t" })
        guard trimmed.first == "#" else { return nil }
        var hashes = 0
        for ch in trimmed {
            if ch == "#" { hashes += 1 }
            else if ch == " " { return hashes <= 6 ? hashes : nil }
            else { return nil }
        }
        return nil
    }

    private static func fenceOpener(_ line: Substring) -> (char: Character, count: Int)? {
        let trimmed = line.drop(while: { $0 == " " || $0 == "\t" })
        guard let first = trimmed.first, first == "`" || first == "~" else { return nil }
        var n = 0
        for ch in trimmed {
            if ch == first { n += 1 } else { break }
        }
        return n >= 3 ? (first, n) : nil
    }

    private static func isClosingFence(_ line: Substring, char: Character, minCount: Int) -> Bool {
        let trimmed = line.drop(while: { $0 == " " || $0 == "\t" })
        guard trimmed.first == char else { return false }
        var n = 0
        for ch in trimmed {
            if ch == char { n += 1 }
            else if ch == " " || ch == "\t" { continue }
            else { return false }
        }
        return n >= minCount
    }
}
