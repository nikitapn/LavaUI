#if os(macOS)
import AppKit
import XCTest

@testable import LavaUI

/// What a drag may do in a window, from what AppKit says is allowed: the
/// source's operations, already cut down to the modifiers held.
@MainActor
final class CocoaDragsTests: XCTestCase {
    private func check(
        _ allowed: NSDragOperation, asks: DropOperation?, shows: NSDragOperation, line: UInt = #line
    ) {
        let answer = CocoaDrags.resolve(allowed)
        XCTAssertEqual(answer.asks, asks, line: line)
        XCTAssertEqual(answer.shows, shows, line: line)
    }

    func testAPlainDragLeavesTheChoiceToTheTarget() {
        check([.copy, .move, .generic, .link], asks: nil, shows: .generic)
        check([.copy, .move], asks: nil, shows: .move)
        check(.every, asks: nil, shows: .generic)
    }

    func testOptionCopiesAndCommandMoves() {
        check(.copy, asks: .copy, shows: .copy)
        check(.generic, asks: .move, shows: .generic)
    }

    /// A source that lets its files be copied must not lose them.
    func testASourceThatOnlyCopiesIsNeverMovedFrom() {
        check([.copy, .link], asks: .copy, shows: .copy)
    }

    func testALinkAloneIsRefused() {
        check(.link, asks: nil, shows: [])
        check([], asks: nil, shows: [])
    }

    func testADropHearsWhatWasAskedAndOnlyThen() {
        let previous = DropBridge.operation
        defer { DropBridge.operation = previous }
        DropBridge.operation = { .copy }
        let id = NodeID(raw: .max)
        var heard: DropOperation?
        DropRouter.register(id) { _ in heard = DropRouter.operation }
        defer { DropRouter.unregister(id) }
        XCTAssertTrue(DropRouter.deliver(to: id, paths: ["/a"]))
        XCTAssertEqual(heard, .copy)
        XCTAssertNil(DropRouter.operation)
    }
}
#endif
