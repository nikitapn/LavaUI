/// Pure Org-mode structural actions: foldable range detection, TODO cycling,
/// checkbox toggling, and link target extraction.
public enum OrgActions {
    public struct Edit: Equatable, Sendable {
        public var range: Range<Int>
        public var replacement: String
        public var caret: Int

        public init(range: Range<Int>, replacement: String, caret: Int) {
            self.range = range
            self.replacement = replacement
            self.caret = caret
        }
    }

    private static let todoCycle = ["", "TODO", "IN-PROGRESS", "DONE"]

    /// Returns the logical line range hidden when folding the header/opener at
    /// `line` (0-based), or `nil` if `line` is not foldable or has no body.
    ///
    /// Supports:
    /// - Headings (`*`, `**`, …): folds until the next heading of same/higher level
    /// - Drawers (`:PROPERTIES:`, `:LOGBOOK:`, …): folds through `:END:`
    /// - Blocks (`#+begin_src`, `#+begin_quote`, etc.): folds through `#+end_...`
    public static func foldableRange(in text: String, atLine line: Int) -> Range<Int>? {
        let lines = text.split(omittingEmptySubsequences: false, whereSeparator: { $0 == "\n" })
        return foldableRange(in: lines, atLine: line)
    }

    /// Returns all top-level (level-1 heading + preamble drawer/block) foldable
    /// header line indices in `text`, for global visibility cycling (`Shift+Tab`).
    public static func topLevelFoldHeaders(in text: String) -> [Int] {
        let lines = text.split(omittingEmptySubsequences: false, whereSeparator: { $0 == "\n" })
        var headers: [Int] = []
        var i = 0
        while i < lines.count {
            let s = lines[i]
            if headingLevel(s) == 1, let r = foldableRange(in: lines, atLine: i) {
                headers.append(i)
                i = r.upperBound
                continue
            }
            if (isDrawerOpener(s) || blockEndMarker(for: s) != nil),
               let r = foldableRange(in: lines, atLine: i)
            {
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

    /// Cycles the TODO keyword on the heading containing `caretOffset`:
    /// `(none)` → `TODO` → `IN-PROGRESS` → `DONE` → `(none)`.
    public static func cycleTodo(in text: String, at caretOffset: Int) -> Edit? {
        let (lineStart, _, line) = lineSlice(in: text, at: caretOffset)
        guard let level = headingLevel(line) else { return nil }

        let chars = Array(line)
        var pos = level
        while pos < chars.count && chars[pos] == " " { pos += 1 }

        var wordEnd = pos
        while wordEnd < chars.count && chars[wordEnd] != " " && chars[wordEnd] != "\t" {
            wordEnd += 1
        }
        let firstWord = String(chars[pos..<wordEnd])
        let currentIdx = todoCycle.firstIndex(of: firstWord) ?? 0
        let nextKeyword = todoCycle[(currentIdx + 1) % todoCycle.count]

        if currentIdx == 0 {
            // Insert new keyword right after `* `.
            let insertAt = lineStart + pos
            let replacement = nextKeyword + " "
            return Edit(range: insertAt..<insertAt, replacement: replacement, caret: insertAt + replacement.count)
        } else if nextKeyword.isEmpty {
            // Remove keyword and one trailing space if present.
            let removeEnd = (wordEnd < chars.count && chars[wordEnd] == " ") ? wordEnd + 1 : wordEnd
            return Edit(
                range: (lineStart + pos)..<(lineStart + removeEnd),
                replacement: "",
                caret: lineStart + pos
            )
        } else {
            return Edit(
                range: (lineStart + pos)..<(lineStart + wordEnd),
                replacement: nextKeyword,
                caret: lineStart + pos + nextKeyword.count
            )
        }
    }

    /// Toggles a checkbox (`[ ]` / `[-]` ↔ `[X]`) on the line containing `caretOffset`.
    public static func toggleCheckbox(in text: String, at caretOffset: Int) -> Edit? {
        let (lineStart, _, line) = lineSlice(in: text, at: caretOffset)
        let chars = Array(line)
        let n = chars.count
        var i = 0
        while i < n && (chars[i] == " " || chars[i] == "\t") { i += 1 }
        guard i < n else { return nil }

        // Match list bullet: `- `, `+ `, `* `, or `1. ` / `1) `.
        if chars[i] == "-" || chars[i] == "+" || chars[i] == "*" {
            guard i + 1 < n && chars[i + 1] == " " else { return nil }
            i += 1
        } else if chars[i].isASCII && chars[i].isNumber {
            while i < n && chars[i].isASCII && chars[i].isNumber { i += 1 }
            guard i + 1 < n && (chars[i] == "." || chars[i] == ")") && chars[i + 1] == " " else { return nil }
            i += 1
        } else {
            return nil
        }

        while i < n && chars[i] == " " { i += 1 }
        guard i + 2 < n,
              chars[i] == "[",
              chars[i + 2] == "]",
              chars[i + 1] == " " || chars[i + 1] == "-" || chars[i + 1] == "X" || chars[i + 1] == "x",
              i + 3 == n || chars[i + 3] == " "
        else { return nil }

        let next = (chars[i + 1] == "X" || chars[i + 1] == "x") ? "[ ]" : "[X]"
        let lo = lineStart + i
        return Edit(range: lo..<(lo + 3), replacement: next, caret: caretOffset)
    }

    // MARK: - Helpers

    private static func foldableRange(in lines: [Substring], atLine line: Int) -> Range<Int>? {
        guard line >= 0, line < lines.count else { return nil }
        let s = lines[line]

        // 1. Heading subtree.
        if let level = headingLevel(s) {
            var end = line + 1
            while end < lines.count {
                if let nextLevel = headingLevel(lines[end]), nextLevel <= level {
                    break
                }
                end += 1
            }
            // Trim trailing blank lines? Keep them inside the fold like Emacs Org-mode!
            return end > line + 1 ? (line + 1)..<end : nil
        }

        // 2. Drawer (`:PROPERTIES:` ... `:END:`).
        if isDrawerOpener(s) {
            var end = line + 1
            while end < lines.count {
                let trimmed = lines[end].trimmingWhitespace.lowercased()
                if trimmed == ":end:" {
                    return (line + 1)..<(end + 1)
                }
                end += 1
            }
            return nil
        }

        // 3. Block (`#+begin_...` ... `#+end_...`).
        if let endMarker = blockEndMarker(for: s) {
            var end = line + 1
            while end < lines.count {
                let trimmed = lines[end].trimmingWhitespace.lowercased()
                if trimmed == endMarker || trimmed.hasPrefix(endMarker + " ") {
                    return (line + 1)..<(end + 1)
                }
                end += 1
            }
            return nil
        }

        return nil
    }

    private static func headingLevel(_ line: Substring) -> Int? {
        guard line.first == "*" else { return nil }
        var stars = 0
        for ch in line {
            if ch == "*" { stars += 1 }
            else if ch == " " { return stars }
            else { return nil }
        }
        return nil
    }

    private static func isDrawerOpener(_ line: Substring) -> Bool {
        let trimmed = line.trimmingWhitespace
        guard trimmed.count >= 3, trimmed.first == ":", trimmed.last == ":" else { return false }
        let lower = trimmed.lowercased()
        if lower == ":end:" { return false }
        return trimmed.dropFirst().dropLast().allSatisfy {
            $0.isLetter || $0.isNumber || $0 == "_" || $0 == "-"
        }
    }

    private static func blockEndMarker(for line: Substring) -> String? {
        let trimmed = line.trimmingWhitespace.lowercased()
        guard trimmed.hasPrefix("#+begin_") else { return nil }
        let token = trimmed.prefix(while: { $0 != " " && $0 != "\t" })
        let name = token.dropFirst(8)
        guard !name.isEmpty else { return nil }
        return "#+end_" + name
    }

    private static func lineSlice(in text: String, at caretOffset: Int) -> (start: Int, end: Int, text: Substring) {
        let clamped = max(0, min(caretOffset, text.count))
        let caretIdx = text.index(text.startIndex, offsetBy: clamped)
        let startIdx = text[..<caretIdx].lastIndex(of: "\n").map { text.index(after: $0) } ?? text.startIndex
        let endIdx = text[caretIdx...].firstIndex(of: "\n") ?? text.endIndex
        let startOff = text.distance(from: text.startIndex, to: startIdx)
        let endOff = startOff + text.distance(from: startIdx, to: endIdx)
        return (startOff, endOff, text[startIdx..<endIdx])
    }
}

private extension Substring {
    var trimmingWhitespace: Substring {
        var s = drop(while: { $0 == " " || $0 == "\t" })
        while let last = s.last, last == " " || last == "\t" { s = s.dropLast() }
        return s
    }
}
