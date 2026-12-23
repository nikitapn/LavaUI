import XCTest
@testable import LavaForgeCore

final class SignalBoardTests: XCTestCase {
    func testEachPanelHasItsOwnChannels() {
        var board = SignalBoard()
        board.add(names: ["5:4"], online: true, channels: [1: .bool(true), 2: .real(2.5)])
        board.add(names: ["6:1"], online: true, channels: [1: .bool(false)])
        XCTAssertEqual(board["5:4.ch1"], .init(value: .bool(true), online: true))
        XCTAssertEqual(board["6:1.ch1"], .init(value: .bool(false), online: true))
        XCTAssertEqual(board["5:4.ch2"]?.value.number, 2.5)
        XCTAssertNil(board["6:1.ch2"])
        XCTAssertNil(board["7:1.ch1"])
    }

    func testABareChannelIsTheFirstSenderOnline() {
        var board = SignalBoard()
        board.add(names: ["laptop", "Laptop PLC"], online: false, channels: [1: .real(9)])
        XCTAssertEqual(board["ch1"], .init(value: .real(9), online: false), "its last word, marked as such")
        board.add(names: ["5:4"], online: true, channels: [1: .bool(true)])
        board.add(names: ["6:1"], online: true, channels: [1: .bool(false)])
        XCTAssertEqual(board["ch1"], .init(value: .bool(true), online: true))
        XCTAssertEqual(board["Laptop PLC.ch1"], .init(value: .real(9), online: false))
    }
}
