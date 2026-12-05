#if os(WASI)
import LavaGuestCanvas
#else
import CxxCanvas
#endif

/// A shaped line plus the two mappings text editing needs.
///
/// Both directions go through HarfBuzz cluster values (byte offsets into the
/// source string), because shaping is not one-glyph-per-character: a ligature
/// is several characters and one glyph, a combining mark is one glyph with no
/// advance of its own. Any attempt to guess caret positions from character
/// counts falls apart on the first "ffi" or accented vowel.
///
/// Because this is built from the same `Font::shape` call that measurement
/// uses, hit-testing and drawing agree by construction — the invariant
/// `font.hpp` exists to protect, extended to the caret.
public struct ShapedRun {
    /// The shaped string.
    public let text: String
    /// The glyphs, in visual order, with their clusters as UTF-8 offsets into `text`.
    public let glyphs: [ShapedGlyph]

    /// Grapheme boundaries as UTF-8 offsets. HarfBuzz clusters are aligned to
    /// codepoints, not graphemes, so a cluster can land *inside* a character
    /// (an emoji ZWJ sequence, say). Carets must never sit there, so every
    /// cluster is snapped through this table.
    private let boundaries: [(utf8: Int, index: String.Index)]

    /// Every column's index and caret x — see `Columns`. Built with the
    /// run, which `UIFont.shapedRun` keeps, so a row that has not changed
    /// costs nothing to ask about on the next frame.
    public let columnTable: Columns

    /// Wraps glyphs shaped from `text`, and builds the grapheme table carets snap to.
    public init(text: String, glyphs: [ShapedGlyph]) {
        self.text = text
        self.glyphs = glyphs

        var table: [(utf8: Int, index: String.Index)] = []
        if Self.isPlainASCII(text) {
            // Every byte is a character, so no grapheme breaking is needed:
            // the walk below was most of an editor frame scrolling through
            // long rows.
            let utf8 = text.utf8
            let count = utf8.count
            table.reserveCapacity(count + 1)
            var i = utf8.startIndex
            for offset in 0..<count {
                table.append((offset, i))
                i = utf8.index(after: i)
            }
            table.append((count, text.endIndex))
        } else {
            table.reserveCapacity(text.utf8.count + 1)
            var i = text.startIndex
            while true {
                table.append((text.utf8.distance(from: text.utf8.startIndex,
                                                 to: i.samePosition(in: text.utf8)!), i))
                if i == text.endIndex { break }
                i = text.index(after: i)
            }
        }
        boundaries = table
        columnTable = Self.columns(boundaries: table, glyphs: glyphs, text: text)
    }

    /// Whether every byte is ASCII and none is a carriage return (CR LF is
    /// one character of two bytes). Sixteen bytes at a time: OR them into a
    /// vector and test the high bits once per block, and compare against CR
    /// lane-wise — no branch per byte.
    static func isPlainASCII(_ text: String) -> Bool {
        var text = text
        return text.withUTF8 { bytes in
            let count = bytes.count
            var i = 0
            let cr = SIMD16<UInt8>(repeating: 0x0D)
            let high = SIMD16<UInt8>(repeating: 0x80)
            while i + 16 <= count {
                let block = SIMD16<UInt8>(bytes[i..<(i + 16)])
                if any((block & high) .!= 0) || any(block .== cr) { return false }
                i += 16
            }
            while i < count {
                if bytes[i] >= 0x80 || bytes[i] == 0x0D { return false }
                i += 1
            }
            return true
        }
    }

    /// Total advance — where the caret sits at end of line.
    public var width: Float {
        glyphs.reduce(0) { $0 + $1.advance }
    }

    // MARK: cursor → pixels

    /// X of the caret for `index`, relative to the run origin.
    public func caretX(for index: String.Index) -> Float {
        // Sum advances of every glyph belonging to an earlier cluster. Summing
        // rather than reading the glyph's own `x` keeps the caret on the pen
        // path, so GPOS offsets (which shift ink, not the pen) don't drag it.
        Self.caretX(utf8: utf8Offset(of: index), glyphs: glyphs)
    }

    /// Every character boundary of the run with its caret x: what
    /// `caretX(for:)` and `text.index(_:offsetBy:)` answer one column at a
    /// time, for a caller asking about many columns of one line.
    ///
    /// Each of those is a walk from the start of the line, so a row drawn as
    /// a few hundred highlight spans paid the line's length a few hundred
    /// times — 80% of a frame scrolling past an 8,000-character Markdown
    /// table row. Built once per row, it is one pass.
    public struct Columns {
        /// Index of each character boundary, `count + 1` of them.
        public let indices: [String.Index]
        /// Caret x at each boundary, relative to the run's origin.
        public let x: [Float]
        /// Characters in the run.
        public var count: Int { indices.count - 1 }

        /// The text from column `range.lowerBound` to `range.upperBound`, clamped.
        public func slice(_ text: String, _ range: Range<Int>) -> Substring {
            let a = max(0, min(range.lowerBound, count)), b = max(a, min(range.upperBound, count))
            return text[indices[a]..<indices[b]]
        }

        /// Caret x at `column`, clamped to the run.
        public func caretX(_ column: Int) -> Float { x[max(0, min(column, count))] }

        /// The first column whose caret is at or past `position`: where a
        /// piece of the line starting off the left edge first shows.
        public func firstColumn(atOrAfter position: Float) -> Int {
            var low = 0, high = count
            while low < high {
                let mid = (low + high) / 2
                if x[mid] < position { low = mid + 1 } else { high = mid }
            }
            return low
        }
    }

    /// Every column's index and caret x. Built with the run.
    public func columns() -> Columns { columnTable }

    private static func columns(boundaries: [(utf8: Int, index: String.Index)], glyphs: [ShapedGlyph],
                                text: String) -> Columns {
        let indices = boundaries.map(\.index)
        var xs = [Float](repeating: 0, count: boundaries.count)
        // Left to right, clusters never go backwards, and `caretX(for:)` is
        // then the sum of the glyphs before the first one at or past the
        // boundary — one pass with two cursors. Anything else (a
        // right-to-left run) asks it column by column, as before.
        var ordered = true
        for i in glyphs.indices.dropFirst() where glyphs[i].cluster < glyphs[i - 1].cluster {
            ordered = false
            break
        }
        if ordered {
            var g = 0
            var pen: Float = 0
            for (i, boundary) in boundaries.enumerated() {
                while g < glyphs.count, Int(glyphs[g].cluster) < boundary.utf8 {
                    pen += glyphs[g].advance
                    g += 1
                }
                xs[i] = pen
            }
        } else {
            for (i, boundary) in boundaries.enumerated() {
                xs[i] = caretX(utf8: boundary.utf8, glyphs: glyphs)
            }
        }
        return Columns(indices: indices, x: xs)
    }

    private static func caretX(utf8 target: Int, glyphs: [ShapedGlyph]) -> Float {
        var x: Float = 0
        for glyph in glyphs {
            if Int(glyph.cluster) >= target { break }
            x += glyph.advance
        }
        return x
    }

    // MARK: pixels → cursor

    /// Nearest cursor position to `x`, snapped to a grapheme boundary.
    public func index(atX x: Float) -> String.Index {
        guard !glyphs.isEmpty else { return text.startIndex }
        if x <= 0 { return text.startIndex }

        var penX: Float = 0
        for glyph in glyphs {
            let mid = penX + glyph.advance / 2
            if x < mid {
                return snap(utf8: Int(glyph.cluster))
            }
            // Past this glyph's midpoint: the caret belongs after it, which is
            // the *next* cluster, not this one.
            penX += glyph.advance
        }
        return text.endIndex
    }

    /// One advance per Character, which is what `SoftWrap` consumes.
    ///
    /// Glyphs are not characters: a ligature is one glyph spanning several,
    /// and a combining mark is a glyph with no advance of its own. Summing by
    /// cluster is what keeps the two aligned.
    public var characterAdvances: [Float] {
        // Hoisted, and this is not a style point: `String.count` is a grapheme
        // walk of the whole line, and as the `where` clause below it was
        // re-walked once per boundary — quadratic in the line's length, for a
        // bound the line's own boundary table already knows. Soft wrap asks
        // for this once per line, so a 4 MB log paid it 11,631 times over:
        // turning wrapping on took 4.0 s, nearly all of it here.
        let count = text.count
        guard count > 0 else { return [] }
        var result = [Float](repeating: 0, count: count)
        var current = 0
        for glyph in glyphs {
            // `boundaries` is already sorted by UTF-8 offset, so this is the
            // lookup the per-line dictionary was doing — without hashing a few
            // hundred keys and building a table per line, which is most of
            // what wrapping a whole file spent its time on. A cluster that is
            // *not* on a boundary leaves `current` alone, the same as a
            // dictionary miss did: its glyph belongs to the character that
            // cluster started inside.
            if let n = boundaryIndex(ofUTF8: Int(glyph.cluster)), n < count {
                current = n
            }
            if current < result.count { result[current] += glyph.advance }
        }
        return result
    }

    /// Position of `offset` in `boundaries`, or nil when no character starts
    /// there. Binary search rather than a forward walk: HarfBuzz clusters run
    /// backwards through a right-to-left run, and a cursor that only moved
    /// forward would answer for the wrong character there.
    private func boundaryIndex(ofUTF8 offset: Int) -> Int? {
        var low = 0
        var high = boundaries.count
        while low < high {
            let mid = low + (high - low) / 2
            let value = boundaries[mid].utf8
            if value == offset { return mid }
            if value < offset { low = mid + 1 } else { high = mid }
        }
        return nil
    }

    // MARK: Helpers

    private func utf8Offset(of index: String.Index) -> Int {
        guard let u = index.samePosition(in: text.utf8) else { return 0 }
        return text.utf8.distance(from: text.utf8.startIndex, to: u)
    }

    /// Rounds a byte offset down to the nearest grapheme boundary.
    private func snap(utf8 offset: Int) -> String.Index {
        var candidate = text.startIndex
        for entry in boundaries {
            if entry.utf8 > offset { break }
            candidate = entry.index
        }
        return candidate
    }
}

extension UIFont {
    /// Shapes `line` and wraps it with the cursor mappings, both cached.
    public func shapedRun(_ line: String) -> ShapedRun {
        cachedRun(line) ?? remember(ShapedRun(text: line, glyphs: shape(line)))
    }
}
