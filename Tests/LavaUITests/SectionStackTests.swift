import XCTest

@testable import LavaUI

final class SectionStackTests: XCTestCase {
    /// Headers are 20pt tall, dividers 10pt, so the arithmetic is readable.
    private func section(_ id: String, collapsed: Bool = false, minHeight: Float = 20,
                         weight: Float = 1) -> SectionStack.Section {
        SectionStack.Section(id: id, header: VStack(height: .pt(20)) { EmptyView() }, isCollapsed: collapsed,
                             minHeight: minHeight, initialWeight: weight) { EmptyView() }
    }

    private func bodies(_ frames: [LayoutFrame]) -> [LayoutFrame] {
        frames.filter { $0.label == "SectionBody" }
    }

    private let style = SplitStyle(thickness: 10)

    func testOpenSectionsShareWhatTheHeadersLeaveByWeight() {
        let host = LayoutHost()
        host.setRoot(SectionStack(style: style, sections: [
            section("a"), section("b", weight: 3),
        ]))
        // 410 − two 20pt headers − one 10pt divider = 360, a quarter and three.
        let frames = bodies(host.calculateLayout(width: 200, height: 410))
        XCTAssertEqual(frames.count, 2)
        XCTAssertEqual(frames[0].h, 90, accuracy: 0.01)
        XCTAssertEqual(frames[1].h, 270, accuracy: 0.01)
        XCTAssertEqual(frames[1].y, 20 + 90 + 10 + 20, accuracy: 0.01)
    }

    func testACollapsedSectionKeepsItsHeaderAndGivesItsRoomAway() {
        let host = LayoutHost()
        host.setRoot(SectionStack(style: style, sections: [
            section("a"), section("b", collapsed: true), section("c"),
        ]))
        let frames = host.calculateLayout(width: 200, height: 420)
        let open = bodies(frames)
        // 420 − three headers − two dividers = 340, halved between a and c.
        XCTAssertEqual(open.count, 2)
        XCTAssertEqual(open[0].h, 170, accuracy: 0.01)
        XCTAssertEqual(open[1].h, 170, accuracy: 0.01)
    }

    func testTheOnlyOpenSectionFillsTheStackWhateverItsWeight() {
        // Weights from a drag that left this one small, then its neighbour folded.
        var stored: [String: Float] = ["a": 0.3, "b": 1.7]
        let binding = Binding(get: { stored }, set: { stored = $0 })
        let host = LayoutHost()
        host.setRoot(SectionStack(weights: binding, style: style, sections: [
            section("a"), section("b", collapsed: true),
        ]))
        // 410 − two headers − one divider.
        let open = bodies(host.calculateLayout(width: 200, height: 410))
        XCTAssertEqual(open.count, 1)
        XCTAssertEqual(open[0].h, 360, accuracy: 0.01)
    }

    func testDraggingMovesHeightBetweenTheNearestOpenSectionsAndCommitsOnRelease() throws {
        var stored: [String: Float] = [:]
        let binding = Binding(get: { stored }, set: { stored = $0 })
        let host = LayoutHost()
        host.setRoot(SectionStack(weights: binding, style: style, sections: [
            section("a"), section("b", collapsed: true), section("c"),
        ]))
        _ = host.calculateLayout(width: 200, height: 420)
        // The divider above c: under a's header (20), a's body (170), the
        // divider above b (10) and b's header (20) — 220 to 230. b is
        // collapsed, so it moves a and c.
        let press = try XCTUnwrap(host.hitTestClick(x: 100, y: 225))
        press()
        XCTAssertTrue(PointerCapture.isActive)
        PointerCapture.move(x: 100, y: 255)
        var open = bodies(host.calculateLayout(width: 200, height: 420))
        XCTAssertEqual(open[0].h, 200, accuracy: 0.01)
        XCTAssertEqual(open[1].h, 140, accuracy: 0.01)
        XCTAssertTrue(stored.isEmpty, "nothing is written until release")

        PointerCapture.release()
        // Normalised to average 1 over the open sections.
        XCTAssertEqual(try XCTUnwrap(stored["a"]), 2 * 200 / 340, accuracy: 0.001)
        XCTAssertEqual(try XCTUnwrap(stored["c"]), 2 * 140 / 340, accuracy: 0.001)
        open = bodies(host.calculateLayout(width: 200, height: 420))
        XCTAssertEqual(open[0].h, 200, accuracy: 0.01)
    }

    func testDragStopsAtEachSectionsMinimum() throws {
        let host = LayoutHost()
        host.setRoot(SectionStack(style: style, sections: [
            section("a", minHeight: 50), section("b", minHeight: 80),
        ]))
        _ = host.calculateLayout(width: 200, height: 410)
        // a's body is 180 (360 halved), so the divider is at 200–210.
        let press = try XCTUnwrap(host.hitTestClick(x: 100, y: 205))
        press()
        PointerCapture.move(x: 100, y: 4000)
        var open = bodies(host.calculateLayout(width: 200, height: 410))
        XCTAssertEqual(open[1].h, 80, accuracy: 0.01)
        PointerCapture.move(x: 100, y: -4000)
        open = bodies(host.calculateLayout(width: 200, height: 410))
        XCTAssertEqual(open[0].h, 50, accuracy: 0.01)
        PointerCapture.release()
    }

    func testADividerWithNoOpenSectionAboveDoesNothing() {
        let host = LayoutHost()
        host.setRoot(SectionStack(style: style, sections: [
            section("a", collapsed: true), section("b"),
        ]))
        _ = host.calculateLayout(width: 200, height: 400)
        // a's header 0–20, the divider 20–30.
        host.hitTestClick(x: 100, y: 25)?()
        XCTAssertFalse(PointerCapture.isActive)
    }

    func testASectionAddedLaterTakesAnOrdinaryShare() {
        var stored: [String: Float] = ["a": 1.5, "b": 0.5]
        let binding = Binding(get: { stored }, set: { stored = $0 })
        let host = LayoutHost()
        host.setRoot(SectionStack(weights: binding, style: style, sections: [
            section("a"), section("b"), section("ext"),
        ]))
        // 430 − 60 of headers − 20 of dividers = 350, by 1.5 : 0.5 : 1.
        let open = bodies(host.calculateLayout(width: 200, height: 430))
        XCTAssertEqual(open.map(\.h), [175, 58.333, 116.667].map { Float($0) }, accuracy: 1)  // whole pixels
    }

    func testSectionsAreKeyedByID() throws {
        func tree(_ ids: [String]) -> SectionStack {
            SectionStack(style: style, sections: ids.map { section($0) })
        }
        let stack = try XCTUnwrap(tree(["a", "b"]).mountPrimitive() as? SectionStackNode)
        let b = stack.entries[1]
        XCTAssertTrue(tree(["ext", "a", "b"]).reconcilePrimitive(stack) === stack)
        XCTAssertEqual(stack.entries.map(\.id), ["ext", "a", "b"])
        XCTAssertTrue(stack.entries[2] === b, "b keeps its nodes when a section is put in front")
    }
}

private func XCTAssertEqual(_ a: [Float], _ b: [Float], accuracy: Float,
                            file: StaticString = #filePath, line: UInt = #line) {
    XCTAssertEqual(a.count, b.count, file: file, line: line)
    for (x, y) in zip(a, b) { XCTAssertEqual(x, y, accuracy: accuracy, file: file, line: line) }
}
