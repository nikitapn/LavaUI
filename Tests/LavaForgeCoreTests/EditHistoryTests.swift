import XCTest
@testable import LavaForgeCore

final class EditHistoryTests: XCTestCase {
    func testUndoRedoWalksBackAndForth() {
        var h = EditHistory<Int>()
        h.record(before: 0, after: 1, label: "one", now: 0)
        h.record(before: 1, after: 2, label: "two", now: 10)
        XCTAssertEqual(h.undoLabel, "two")
        XCTAssertEqual(h.undo(from: 2), 1)
        XCTAssertEqual(h.undo(from: 1), 0)
        XCTAssertNil(h.undo(from: 0))
        XCTAssertEqual(h.redoLabel, "one")
        XCTAssertEqual(h.redo(from: 0), 1)
        XCTAssertEqual(h.redo(from: 1), 2)
        XCTAssertNil(h.redo(from: 2))
    }

    func testNoChangeIsNoStep() {
        var h = EditHistory<Int>()
        h.record(before: 3, after: 3, label: "nothing", now: 0)
        XCTAssertNil(h.undoLabel)
    }

    func testANewEditDropsRedo() {
        var h = EditHistory<Int>()
        h.record(before: 0, after: 1, label: "one", now: 0)
        _ = h.undo(from: 1)
        h.record(before: 0, after: 5, label: "five", now: 1)
        XCTAssertNil(h.redoLabel)
        XCTAssertEqual(h.undo(from: 5), 0)
    }

    func testSameKeyCloseTogetherIsOneStep() {
        var h = EditHistory<Int>()
        // A slider dragged: a value a frame, each within the window of the last.
        for v in 1...30 { h.record(before: v - 1, after: v, label: "slide", key: "k", now: Double(v) * 0.5) }
        XCTAssertEqual(h.undoSteps.count, 1)
        XCTAssertEqual(h.undo(from: 30), 0)
    }

    func testSameKeyAfterAPauseIsANewStep() {
        var h = EditHistory<Int>()
        h.record(before: 0, after: 1, label: "slide", key: "k", now: 0)
        h.record(before: 1, after: 2, label: "slide", key: "k", now: 5)
        XCTAssertEqual(h.undoSteps.count, 2)
    }

    func testOtherKeyIsANewStep() {
        var h = EditHistory<Int>()
        h.record(before: 0, after: 1, label: "a", key: "a", now: 0)
        h.record(before: 1, after: 2, label: "b", key: "b", now: 0.1)
        h.record(before: 2, after: 3, label: "a", key: "a", now: 0.2)
        XCTAssertEqual(h.undoSteps.count, 3)
    }

    func testJoinedEditBackToTheStartRemovesTheStep() {
        var h = EditHistory<Int>()
        h.record(before: 0, after: 1, label: "slide", key: "k", now: 0)
        h.record(before: 1, after: 0, label: "slide", key: "k", now: 0.1)
        XCTAssertNil(h.undoLabel)
    }

    func testUndoneStepDoesNotJoinTheNextEdit() {
        var h = EditHistory<Int>()
        h.record(before: 0, after: 1, label: "slide", key: "k", now: 0)
        h.record(before: 1, after: 2, label: "other", key: "o", now: 0.1)
        _ = h.undo(from: 2)
        h.record(before: 1, after: 7, label: "slide", key: "k", now: 0.2)
        // Not joined to the "slide" step under it: undo goes back to 1.
        XCTAssertEqual(h.undoSteps.count, 2)
        XCTAssertEqual(h.undo(from: 7), 1)
    }

    func testOldestStepsAreForgotten() {
        var h = EditHistory<Int>(limit: 3)
        for v in 1...5 { h.record(before: v - 1, after: v, label: "\(v)", now: Double(v) * 10) }
        XCTAssertEqual(h.undoSteps.map(\.state), [2, 3, 4])
    }

    func testScenesCompareByContent() {
        var a = Scene()
        a.add("Cube")
        var b = a
        XCTAssertEqual(a, b)
        b.update(1) { $0.transform.position = Vec3(1, 0, 0) }
        XCTAssertNotEqual(a, b)
    }
}
