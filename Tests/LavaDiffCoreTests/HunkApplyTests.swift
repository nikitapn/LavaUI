import XCTest
@testable import LavaDiffCore

final class HunkApplyTests: XCTestCase {
    private func check(_ old: String, _ new: String, file: StaticString = #filePath, line: UInt = #line) {
        let o = TextLines(old), n = TextLines(new)
        let hunks = LineDiff.hunks(old: o.lines, new: n.lines)
        // Every change reverted, one at a time from the last, gives the old
        // text; applied the same way to the old one, the new text.
        var reverted = new
        for hunk in hunks.reversed() {
            let current = TextLines(reverted)
            // Recompute against the current text: earlier hunks are unchanged
            // by working from the end.
            reverted = HunkApply.revert(hunk, old: o, new: current)
        }
        XCTAssertEqual(reverted, old, "revert", file: file, line: line)
        var applied = old
        for hunk in hunks.reversed() {
            applied = HunkApply.apply(hunk, old: TextLines(applied), new: n)
        }
        XCTAssertEqual(applied, new, "apply", file: file, line: line)
    }

    func testChangedAddedAndRemovedLines() {
        check("a\nb\nc\nd\n", "a\nB\nc\nd\n")
        check("a\nb\nc\n", "a\nb\nnew\nc\n")
        check("a\nb\nc\n", "a\nc\n")
        check("one\ntwo\nthree\nfour\nfive\n", "zero\none\nTWO\nthree\nfive\nsix\n")
    }

    /// A change that reaches the end carries the newline across with it.
    /// One that is only the newline is no change to a line diff, and has no
    /// button: `a\nb` and `a\nb\n` have the same lines.
    func testTheLastLinesNewline() {
        check("a\nb", "a\nc\n")
        check("a\nb\n", "a\nc")
        check("a\nb", "a\nc")
        check("", "a\n")
        check("a\n", "")
    }

    func testOneChangeAloneLeavesTheOthers() {
        let old = TextLines("a\nb\nc\nd\ne\n"), new = TextLines("A\nb\nc\nD\ne\n")
        let hunks = LineDiff.hunks(old: old.lines, new: new.lines)
        XCTAssertEqual(hunks.count, 2)
        // Staging only the first: the index gets "A" and keeps "d".
        XCTAssertEqual(HunkApply.apply(hunks[0], old: old, new: new), "A\nb\nc\nd\ne\n")
        // Reverting only the second: the file keeps "A" and gets "d" back.
        XCTAssertEqual(HunkApply.revert(hunks[1], old: old, new: new), "A\nb\nc\nd\ne\n")
    }
}
