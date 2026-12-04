import XCTest
@testable import LavaText

final class FoldMapTests: XCTestCase {
    func testFoldMapMergesAndMapsVisibleIndicesAndRows() {
        // Hide rows 2..<5 (3 rows) and 7..<10 (3 rows); overlapping 4..<6 merges into 2..<6.
        let folds = FoldMap([7..<10, 2..<5, 4..<6])
        XCTAssertEqual(folds.ranges, [2..<6, 7..<10])
        XCTAssertEqual(folds.totalHidden, 7)

        XCTAssertFalse(folds.isHidden(1))
        XCTAssertTrue(folds.isHidden(2))
        XCTAssertTrue(folds.isHidden(5))
        XCTAssertFalse(folds.isHidden(6))
        XCTAssertTrue(folds.isHidden(7))
        XCTAssertFalse(folds.isHidden(10))

        XCTAssertEqual(folds.foldedCount(afterRow: 1), 4)
        XCTAssertEqual(folds.foldedCount(afterRow: 6), 3)
        XCTAssertNil(folds.foldedCount(afterRow: 0))

        // Visible rows are: 0, 1, 6, 10, 11, ...
        XCTAssertEqual(folds.visibleIndex(ofRow: 0), 0)
        XCTAssertEqual(folds.visibleIndex(ofRow: 1), 1)
        XCTAssertEqual(folds.visibleIndex(ofRow: 6), 2)
        XCTAssertEqual(folds.visibleIndex(ofRow: 10), 3)

        XCTAssertEqual(folds.row(atVisibleIndex: 0), 0)
        XCTAssertEqual(folds.row(atVisibleIndex: 1), 1)
        XCTAssertEqual(folds.row(atVisibleIndex: 2), 6)
        XCTAssertEqual(folds.row(atVisibleIndex: 3), 10)
        XCTAssertEqual(folds.row(atVisibleIndex: 4), 11)
    }

    func testOrgActionsFoldableRangesForHeadingsDrawersAndBlocks() {
        let doc = """
        :PROPERTIES:
        :ID: abc
        :END:
        * Section 1
        Body line
        ** Sub 1.1
        Sub body
        #+begin_src swift
        let x = 1
        #+end_src
        * Section 2
        Tail
        """
        // Drawer at line 0 hides lines 1..<3.
        XCTAssertEqual(OrgActions.foldableRange(in: doc, atLine: 0), 1..<3)
        // Level-1 heading at line 3 hides lines 4..<10 (stops before `* Section 2` at line 10).
        XCTAssertEqual(OrgActions.foldableRange(in: doc, atLine: 3), 4..<10)
        // Level-2 heading at line 5 hides lines 6..<10.
        XCTAssertEqual(OrgActions.foldableRange(in: doc, atLine: 5), 6..<10)
        // Src block at line 7 hides lines 8..<10.
        XCTAssertEqual(OrgActions.foldableRange(in: doc, atLine: 7), 8..<10)
        // Top-level fold headers: drawer (0), Section 1 (3), Section 2 (10).
        XCTAssertEqual(OrgActions.topLevelFoldHeaders(in: doc), [0, 3, 10])
    }

    func testOrgActionsCycleTodoAndToggleCheckbox() throws {
        func apply(_ edit: OrgActions.Edit, to text: String) -> String {
            let lo = text.index(text.startIndex, offsetBy: edit.range.lowerBound)
            let hi = text.index(text.startIndex, offsetBy: edit.range.upperBound)
            var out = text
            out.replaceSubrange(lo..<hi, with: edit.replacement)
            return out
        }

        var heading = "* Build Org mode"
        let e1 = try XCTUnwrap(OrgActions.cycleTodo(in: heading, at: 3))
        heading = apply(e1, to: heading)
        XCTAssertEqual(heading, "* TODO Build Org mode")

        let e2 = try XCTUnwrap(OrgActions.cycleTodo(in: heading, at: 3))
        heading = apply(e2, to: heading)
        XCTAssertEqual(heading, "* IN-PROGRESS Build Org mode")

        let e3 = try XCTUnwrap(OrgActions.cycleTodo(in: heading, at: 3))
        heading = apply(e3, to: heading)
        XCTAssertEqual(heading, "* DONE Build Org mode")

        let e4 = try XCTUnwrap(OrgActions.cycleTodo(in: heading, at: 3))
        heading = apply(e4, to: heading)
        XCTAssertEqual(heading, "* Build Org mode")

        var item = "  - [ ] Write tests"
        let c1 = try XCTUnwrap(OrgActions.toggleCheckbox(in: item, at: 10))
        item = apply(c1, to: item)
        XCTAssertEqual(item, "  - [X] Write tests")

        let c2 = try XCTUnwrap(OrgActions.toggleCheckbox(in: item, at: 10))
        item = apply(c2, to: item)
        XCTAssertEqual(item, "  - [ ] Write tests")
    }
}
