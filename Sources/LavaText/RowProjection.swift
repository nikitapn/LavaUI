/// A single display transformation on a row's character columns.
///
/// - Concealment: non-empty `range` with empty `replacement` (hides characters).
/// - Replacement: non-empty `range` with non-empty `replacement` (e.g. `[X]` → `☑`).
/// - Insertion: empty `range` (`col..<col`) with non-empty `replacement` (inlay hint).
public struct InlineReplacement: Equatable, Sendable {
    public var range: Range<Int>
    public var replacement: String
    /// Optional `HighlightName` style index for the replacement text.
    /// When `nil`, inherits the span covering `range.lowerBound` (or plain text).
    public var styleIndex: Int?

    public init(range: Range<Int>, replacement: String, styleIndex: Int? = nil) {
        self.range = range
        self.replacement = replacement
        self.styleIndex = styleIndex
    }
}

/// Supplies inline display replacements for visible editor rows.
public protocol RowProjectionSource: AnyObject {
    /// Called before projecting rows for `state`, allowing the source to
    /// refresh any per-document caches (keyed by `state.revision`).
    func prepare(for state: TextEditingState)

    /// Returns replacements in logical-line character columns for `line`.
    /// `isCaretLine` is true when the caret currently sits on this logical line,
    /// enabling cursor-aware reveal of raw markup while editing.
    func replacements(
        forLine line: Int,
        text: String,
        spans: [HighlightSpan],
        isCaretLine: Bool
    ) -> [InlineReplacement]
}

extension RowProjectionSource {
    public func prepare(for state: TextEditingState) {}
}

extension Array where Element == InlineReplacement {
    /// Clips logical-line replacements to a visual row's column slice, rebasing
    /// them to `0..<columns.count`. Replacements that straddle a soft-wrap edge
    /// are dropped rather than split across two rows.
    public func clipped(to columns: Range<Int>) -> [InlineReplacement] {
        guard !isEmpty else { return [] }
        var result: [InlineReplacement] = []
        result.reserveCapacity(count)
        for item in self {
            guard item.range.lowerBound >= columns.lowerBound,
                  item.range.upperBound <= columns.upperBound else { continue }
            result.append(InlineReplacement(
                range: (item.range.lowerBound - columns.lowerBound)..<(item.range.upperBound - columns.lowerBound),
                replacement: item.replacement,
                styleIndex: item.styleIndex
            ))
        }
        return result
    }
}

/// Bidirectional mapping between a row's buffer character columns and its
/// displayed character columns after applying inline concealments, replacements,
/// and virtual insertions.
///
/// Shared by `emitEditor` (drawing, selection, caret) and pointer hit-testing
/// (`index(atLocalX:localY:)`, `characterUnder(localX:localY:)`) so clicks and
/// selections over concealed markup always land on the right buffer characters.
public struct RowProjection: Equatable, Sendable {
    private struct Entry: Equatable, Sendable {
        let bufferRange: Range<Int>
        let displayRange: Range<Int>
        let styleIndex: Int?
    }

    public let sourceCount: Int
    public let displayText: String
    public let displayCount: Int
    private let entries: [Entry]

    public var isIdentity: Bool { entries.isEmpty }

    public static func identity(_ source: String) -> RowProjection {
        let n = source.count
        return RowProjection(sourceCount: n, displayText: source, displayCount: n, entries: [])
    }

    private init(sourceCount: Int, displayText: String, displayCount: Int, entries: [Entry]) {
        self.sourceCount = sourceCount
        self.displayText = displayText
        self.displayCount = displayCount
        self.entries = entries
    }

    /// Builds a projection from `source` and `replacements` (in character columns
    /// of `source`). Overlapping or out-of-bounds replacements are safely skipped.
    public init(source: String, replacements: [InlineReplacement]) {
        guard !replacements.isEmpty else {
            self = .identity(source)
            return
        }

        // The kept text is appended as slices of `source` from one index
        // that only moves forward: a `[Character]` copy appended a character
        // at a time was most of an editor frame, rebuilt for every row.
        let n = source.count
        let sorted = replacements.sorted {
            if $0.range.lowerBound != $1.range.lowerBound {
                return $0.range.lowerBound < $1.range.lowerBound
            }
            return $0.range.upperBound < $1.range.upperBound
        }

        var out = ""
        out.reserveCapacity(source.utf8.count)
        var built: [Entry] = []
        built.reserveCapacity(sorted.count)

        var bufCursor = 0
        var dispCursor = 0
        var at = source.startIndex
        func index(_ column: Int) -> String.Index {
            source.index(at, offsetBy: column - bufCursor)
        }

        for item in sorted {
            let lo = max(0, min(item.range.lowerBound, n))
            let hi = max(lo, min(item.range.upperBound, n))
            // Skip if this overlaps an already-applied replacement.
            guard lo >= bufCursor else { continue }

            let loIndex = index(lo)
            if lo > bufCursor {
                out.append(contentsOf: source[at..<loIndex])
                dispCursor += lo - bufCursor
            }
            at = loIndex
            bufCursor = lo

            let repCount = item.replacement.count
            if repCount > 0 {
                out.append(item.replacement)
            }
            let entry = Entry(
                bufferRange: lo..<hi,
                displayRange: dispCursor..<(dispCursor + repCount),
                styleIndex: item.styleIndex
            )
            built.append(entry)
            dispCursor += repCount
            at = index(hi)
            bufCursor = hi
        }

        if bufCursor < n {
            out.append(contentsOf: source[at...])
            dispCursor += n - bufCursor
        }

        self.sourceCount = n
        self.displayText = out
        self.displayCount = dispCursor
        self.entries = built
    }

    /// Maps a buffer column (`0...sourceCount`) to a display column (`0...displayCount`).
    public func displayColumn(forBufferColumn column: Int, beforeInsertions: Bool = false) -> Int {
        let col = max(0, min(column, sourceCount))
        guard !entries.isEmpty else { return col }

        var delta = 0
        for entry in entries {
            if col < entry.bufferRange.lowerBound {
                break
            }
            if entry.bufferRange.isEmpty {
                if col == entry.bufferRange.lowerBound {
                    return beforeInsertions ? entry.displayRange.lowerBound : entry.displayRange.upperBound
                }
                delta += entry.displayRange.count
            } else if col < entry.bufferRange.upperBound {
                // Inside a concealed/replaced range: snap to start of its display range.
                return entry.displayRange.lowerBound
            } else {
                delta += entry.displayRange.count - entry.bufferRange.count
            }
        }
        return max(0, min(col + delta, displayCount))
    }

    /// Maps a display column (`0...displayCount`) back to a buffer column (`0...sourceCount`).
    public func bufferColumn(forDisplayColumn column: Int) -> Int {
        let dcol = max(0, min(column, displayCount))
        guard !entries.isEmpty else { return dcol }

        var delta = 0
        for entry in entries {
            if dcol < entry.displayRange.lowerBound {
                break
            }
            if entry.displayRange.isEmpty {
                // Concealed range has zero display width; if we're past it, advance buffer offset.
                if dcol == entry.displayRange.lowerBound {
                    return entry.bufferRange.lowerBound
                }
                delta += entry.bufferRange.count
            } else if dcol < entry.displayRange.upperBound {
                // Clicking inside a replacement (e.g. `☑` replacing `[X]`): map proportionally
                // so the left half lands at the start and the right half at the end.
                let half = entry.displayRange.lowerBound + entry.displayRange.count / 2
                return dcol <= half ? entry.bufferRange.lowerBound : entry.bufferRange.upperBound
            } else {
                delta += entry.bufferRange.count - entry.displayRange.count
            }
        }
        return max(0, min(dcol + delta, sourceCount))
    }

    /// Projects buffer-coordinate highlight spans into `displayText` coordinates.
    public func projectSpans(_ spans: [HighlightSpan]) -> [HighlightSpan] {
        guard !entries.isEmpty else { return spans }

        var result: [HighlightSpan] = []
        result.reserveCapacity(spans.count + entries.count)

        let sortedSpans = spans.sorted { $0.range.lowerBound < $1.range.lowerBound }

        // Helper: find the buffer span style covering `bufCol`, if any.
        func baseStyle(at bufCol: Int) -> Int? {
            for s in sortedSpans where s.range.lowerBound <= bufCol && bufCol < s.range.upperBound {
                return s.styleIndex
            }
            return nil
        }

        // 1. Emit projected portions of each buffer span that remain visible outside entries.
        var entryIdx = 0
        for span in sortedSpans {
            var pos = max(0, min(span.range.lowerBound, sourceCount))
            let end = max(pos, min(span.range.upperBound, sourceCount))
            guard pos < end else { continue }

            while entryIdx < entries.count && entries[entryIdx].bufferRange.upperBound <= pos {
                entryIdx += 1
            }

            var j = entryIdx
            while j < entries.count && entries[j].bufferRange.lowerBound < end {
                let entry = entries[j]
                if entry.bufferRange.lowerBound > pos {
                    let dLo = displayColumn(forBufferColumn: pos, beforeInsertions: false)
                    let dHi = entry.displayRange.lowerBound
                    if dHi > dLo {
                        result.append(HighlightSpan(range: dLo..<dHi, styleIndex: span.styleIndex))
                    }
                }
                pos = max(pos, entry.bufferRange.upperBound)
                j += 1
            }
            if pos < end {
                let dLo = displayColumn(forBufferColumn: pos, beforeInsertions: false)
                let dHi = displayColumn(forBufferColumn: end, beforeInsertions: true)
                if dHi > dLo {
                    result.append(HighlightSpan(range: dLo..<dHi, styleIndex: span.styleIndex))
                }
            }
        }

        // 2. Emit spans for non-empty replacement entries.
        for entry in entries where !entry.displayRange.isEmpty {
            let style = entry.styleIndex ?? baseStyle(at: entry.bufferRange.lowerBound)
            if let style {
                result.append(HighlightSpan(range: entry.displayRange, styleIndex: style))
            }
        }

        result.sort { $0.range.lowerBound < $1.range.lowerBound }
        return result
    }
}
