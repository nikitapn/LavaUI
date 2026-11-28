import XCTest
@testable import LavaProjectCore

final class ListSelectionTests: XCTestCase {
    private let order = ["a", "b", "c", "d", "e"]

    func testClickSelectsOneAndAnchors() {
        var selection = ListSelection()
        selection.click("b", extend: .none, order: order)
        selection.click("d", extend: .none, order: order)
        XCTAssertEqual(selection.selected(in: order), ["d"])
        XCTAssertEqual(selection.anchor, "d")
        XCTAssertEqual(selection.focus, "d")
    }

    func testCtrlTogglesAndMovesTheAnchor() {
        var selection = ListSelection()
        selection.click("a", extend: .none, order: order)
        selection.click("c", extend: .toggle, order: order)
        selection.click("e", extend: .toggle, order: order)
        XCTAssertEqual(selection.selected(in: order), ["a", "c", "e"])
        selection.click("c", extend: .toggle, order: order)
        XCTAssertEqual(selection.selected(in: order), ["a", "e"])
        // Shift from the last Ctrl+click, as file lists do.
        selection.click("d", extend: .range, order: order)
        XCTAssertEqual(selection.selected(in: order), ["c", "d"])
    }

    func testShiftRangesEitherWayAndReplaces() {
        var selection = ListSelection()
        selection.click("c", extend: .none, order: order)
        selection.click("e", extend: .range, order: order)
        XCTAssertEqual(selection.selected(in: order), ["c", "d", "e"])
        selection.click("a", extend: .range, order: order)
        XCTAssertEqual(selection.selected(in: order), ["a", "b", "c"], "the anchor stays put")
        XCTAssertEqual(selection.focus, "a")
    }

    func testCtrlShiftAddsTheRange() {
        var selection = ListSelection()
        selection.click("a", extend: .none, order: order)
        selection.click("d", extend: .toggle, order: order)
        selection.click("e", extend: .addRange, order: order)
        XCTAssertEqual(selection.selected(in: order), ["a", "d", "e"])
    }

    func testRightClickKeepsASelectionItLandsIn() {
        var selection = ListSelection()
        selection.click("b", extend: .none, order: order)
        selection.click("d", extend: .range, order: order)
        XCTAssertEqual(selection.contextTargets("c", order: order), ["b", "c", "d"])
        XCTAssertEqual(selection.contextTargets("a", order: order), ["a"], "outside it: that row alone")
        XCTAssertEqual(selection.selected(in: order), ["a"])
    }

    func testRowsThatLeftTheListStopCounting() {
        var selection = ListSelection()
        selection.click("b", extend: .none, order: order)
        selection.click("d", extend: .range, order: order)
        let after = ["a", "c", "d", "e"]
        XCTAssertEqual(selection.selected(in: after), ["c", "d"])
        // An anchor that has gone ranges from the row itself.
        selection.click("e", extend: .none, order: order)
        selection.click("e", extend: .range, order: ["a", "e"])
        XCTAssertEqual(selection.selected(in: after), ["e"])
    }
}
