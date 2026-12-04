/// Computes virtual column widths for contiguous Org/Markdown pipe tables
/// without modifying the underlying buffer text.
///
/// Used by `OrgProjectionSource` and `MarkdownProjectionSource` inside
/// `prepare(for:)` so even unaligned source tables (like `| Tag | Meaning |`
/// over `| different | ... |`) render with pixel-aligned vertical borders and
/// full-width separator hairlines.
struct TableProjection {
    /// Target cell widths (between consecutive `|` characters, excluding the `|`s)
    /// for each logical line that belongs to a table.
    private(set) var lineColWidths: [Int: [Int]] = [:]

    mutating func rebuild(for text: String) {
        lineColWidths.removeAll(keepingCapacity: true)
        let lines = text.split(omittingEmptySubsequences: false, whereSeparator: { $0 == "\n" })
        var i = 0
        while i < lines.count {
            guard OrgTable.isTableLine(lines[i]) else {
                i += 1
                continue
            }
            let start = i
            while i < lines.count && OrgTable.isTableLine(lines[i]) { i += 1 }
            let end = i

            var colWidths: [Int] = []
            for row in start..<end {
                let s = lines[row]
                if OrgTable.isSeparatorLine(s) { continue }
                let pipes = pipeColumns(in: s)
                guard pipes.count >= 2 else { continue }
                let cellCount = pipes.count - 1
                if colWidths.count < cellCount {
                    colWidths.append(contentsOf: repeatElement(1, count: cellCount - colWidths.count))
                }
                for c in 0..<cellCount {
                    let rawWidth = pipes[c + 1] - pipes[c] - 1
                    if rawWidth > colWidths[c] {
                        colWidths[c] = rawWidth
                    }
                }
            }
            guard !colWidths.isEmpty else { continue }
            for row in start..<end {
                lineColWidths[row] = colWidths
            }
        }
    }

    /// Emits replacements for a separator row (`|---|---|` or `|---+---|`) so
    /// each dash segment expands/shrinks to match `colWidths[c]`, keeping every
    /// `|`/`+` junction aligned to the exact display column of data rows.
    func separatorReplacements(
        chars: [Character], span: Range<Int>, colWidths: [Int], styleIndex: Int
    ) -> [InlineReplacement] {
        var junctions: [Int] = []
        for idx in span where chars[idx] == "|" || chars[idx] == "+" {
            junctions.append(idx)
        }
        guard junctions.count >= 2 else {
            return [InlineReplacement(
                range: span,
                replacement: String(repeating: " ", count: span.count),
                styleIndex: styleIndex
            )]
        }

        var result: [InlineReplacement] = []
        result.reserveCapacity(junctions.count * 2)
        for j in 0..<junctions.count {
            let pos = junctions[j]
            result.append(InlineReplacement(range: pos..<(pos + 1), replacement: " ", styleIndex: styleIndex))
            if j + 1 < junctions.count {
                let nextPos = junctions[j + 1]
                let segLo = pos + 1
                let targetW = j < colWidths.count ? colWidths[j] : max(1, nextPos - segLo)
                result.append(InlineReplacement(
                    range: segLo..<nextPos,
                    replacement: String(repeating: " ", count: targetW),
                    styleIndex: styleIndex
                ))
            }
        }
        return result
    }

    private func pipeColumns(in line: Substring) -> [Int] {
        var cols: [Int] = []
        var col = 0
        for ch in line {
            if ch == "|" { cols.append(col) }
            col += 1
        }
        return cols
    }
}
