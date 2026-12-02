extension VimEditing {
    /// A rectangle in logical lines and editor columns. A tab occupies the
    /// configured number of cells, even when an edge cuts through it.
    public struct Block {
        public let lines: ClosedRange<String.Index>
        let columns: Range<Int>
        let tabWidth: Int

        struct Boundary {
            let index: String.Index
            let column: Int
            let insideTab: Int
        }

        static func width(_ text: Substring, tabWidth: Int) -> Int {
            text.reduce(0) { $0 + ($1 == "\t" ? tabWidth : 1) }
        }

        static func boundary(_ target: Int, from row: String.Index, in text: String, tabWidth: Int) -> Boundary {
            var index = row
            var column = 0
            while column < target, index < text.endIndex, !text[index].isNewline {
                let next = column + (text[index] == "\t" ? tabWidth : 1)
                if next > target {
                    return Boundary(index: index, column: target, insideTab: target - column)
                }
                column = next
                text.formIndex(after: &index)
            }
            return Boundary(index: index, column: column, insideTab: 0)
        }

        public struct Slice {
            public let range: Range<String.Index>
            public let leftFraction: Float
            public let rightFraction: Float
            let keepLeft: Int
            let keepRight: Int
            let missing: Int

            func contents(in text: String, width: Int, tabWidth: Int) -> String {
                var range = self.range
                if keepLeft > 0 || keepRight > 0, !range.isEmpty,
                   text.index(after: range.lowerBound) == range.upperBound, missing == 0 {
                    return String(repeating: " ", count: width)
                }
                var before = "", after = ""
                if keepLeft > 0 {
                    before = String(repeating: " ", count: tabWidth - keepLeft)
                    range = text.index(after: range.lowerBound)..<range.upperBound
                }
                if keepRight > 0 {
                    after = String(repeating: " ", count: tabWidth - keepRight)
                    range = range.lowerBound..<text.index(before: range.upperBound)
                }
                return before + text[range] + after + String(repeating: " ", count: missing)
            }
        }

        public func slice(from row: String.Index, in text: String) -> Slice {
            let left = Self.boundary(columns.lowerBound, from: row, in: text, tabWidth: tabWidth)
            let right = Self.boundary(columns.upperBound, from: row, in: text, tabWidth: tabWidth)
            let end = right.insideTab > 0 ? text.index(after: right.index) : right.index
            return Slice(range: left.index..<end, leftFraction: Float(left.insideTab) / Float(tabWidth),
                         rightFraction: right.insideTab > 0 ? Float(right.insideTab) / Float(tabWidth) : 1,
                         keepLeft: left.insideTab, keepRight: right.insideTab > 0 ? tabWidth - right.insideTab : 0,
                         missing: min(columns.count, columns.upperBound - right.column))
        }
    }
}
