/// Folded (hidden) row ranges in an editor — e.g. collapsed Org-mode subtrees,
/// `:PROPERTIES:` drawers, and `#+begin_src` blocks.
///
/// Each range `lowerBound..<upperBound` hides those visual rows while keeping
/// the header row at `lowerBound - 1` visible (with a `⋯ N` badge).
public struct FoldMap: Equatable, Sendable {
    /// Sorted, disjoint, non-empty hidden row ranges.
    public private(set) var ranges: [Range<Int>] = []
    /// Cumulative hidden rows through `ranges[i]`.
    private var hiddenThrough: [Int] = []

    public init() {}

    /// Builds a normalized `FoldMap` from unsorted or overlapping hidden ranges.
    public init(_ raw: [Range<Int>]) {
        let nonEmpty = raw.filter { $0.lowerBound < $0.upperBound && $0.lowerBound > 0 }
        guard !nonEmpty.isEmpty else { return }
        let sorted = nonEmpty.sorted { $0.lowerBound < $1.lowerBound }
        var merged: [Range<Int>] = []
        merged.reserveCapacity(sorted.count)
        for r in sorted {
            if let last = merged.last, r.lowerBound <= last.upperBound {
                merged[merged.count - 1] = last.lowerBound..<max(last.upperBound, r.upperBound)
            } else {
                merged.append(r)
            }
        }
        ranges = merged
        var total = 0
        hiddenThrough = merged.map { total += $0.count; return total }
    }

    public var isEmpty: Bool { ranges.isEmpty }
    public var totalHidden: Int { hiddenThrough.last ?? 0 }

    /// Returns the fold range containing `row`, or `nil` if `row` is visible.
    public func fold(containing row: Int) -> Range<Int>? {
        guard !ranges.isEmpty else { return nil }
        var low = 0, high = ranges.count
        while low < high {
            let mid = (low + high) / 2
            if ranges[mid].upperBound <= row { low = mid + 1 } else { high = mid }
        }
        guard low < ranges.count, ranges[low].contains(row) else { return nil }
        return ranges[low]
    }

    public func isHidden(_ row: Int) -> Bool {
        fold(containing: row) != nil
    }

    /// Number of hidden rows strictly before `row`.
    public func hiddenBefore(row: Int) -> Int {
        guard !ranges.isEmpty else { return 0 }
        var low = 0, high = ranges.count
        while low < high {
            let mid = (low + high) / 2
            if ranges[mid].upperBound <= row { low = mid + 1 } else { high = mid }
        }
        let completed = low > 0 ? hiddenThrough[low - 1] : 0
        if low < ranges.count, row > ranges[low].lowerBound {
            return completed + (row - ranges[low].lowerBound)
        }
        return completed
    }

    /// Visible index (0-based) of `row`. If `row` is hidden, snaps to the
    /// visible header row immediately before its fold (`fold.lowerBound - 1`).
    public func visibleIndex(ofRow row: Int) -> Int {
        guard !ranges.isEmpty else { return max(0, row) }
        if let f = fold(containing: row) {
            let header = max(0, f.lowerBound - 1)
            return header - hiddenBefore(row: header)
        }
        return max(0, row - hiddenBefore(row: row))
    }

    /// The visible row at 0-based `visibleIndex`.
    public func row(atVisibleIndex visible: Int) -> Int {
        let target = max(0, visible)
        guard !ranges.isEmpty else { return target }
        // Find the last fold whose first visible index after it is <= target.
        // Fold `i` starts at visible index `ranges[i].lowerBound - (i == 0 ? 0 : hiddenThrough[i - 1])`.
        var low = 0, high = ranges.count
        while low < high {
            let mid = (low + high) / 2
            let before = mid == 0 ? 0 : hiddenThrough[mid - 1]
            let foldVisStart = ranges[mid].lowerBound - before
            if foldVisStart <= target { low = mid + 1 } else { high = mid }
        }
        let hidden = low == 0 ? 0 : hiddenThrough[low - 1]
        return target + hidden
    }

    /// If a fold starts immediately after `row` (`range.lowerBound == row + 1`),
    /// returns the number of hidden rows in that fold.
    public func foldedCount(afterRow row: Int) -> Int? {
        guard !ranges.isEmpty else { return nil }
        let target = row + 1
        var low = 0, high = ranges.count
        while low < high {
            let mid = (low + high) / 2
            if ranges[mid].lowerBound < target { low = mid + 1 } else { high = mid }
        }
        guard low < ranges.count, ranges[low].lowerBound == target else { return nil }
        return ranges[low].count
    }
}
