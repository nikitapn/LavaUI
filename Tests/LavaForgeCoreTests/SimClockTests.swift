@testable import LavaForgeCore
import XCTest

final class SimClockTests: XCTestCase {
    /// As many ticks in a second at any frame rate, numbered without a gap.
    func testTheFramesDoNotMatter() {
        for rate in [24.0, 30, 59, 60, 61, 75, 144, 240] {
            var clock = SimClock(), next = 0
            for _ in 0..<Int(rate * 10) {
                let ticks = clock.advance(by: 1 / rate)
                XCTAssertEqual(ticks.lowerBound, next)
                XCTAssertTrue(clock.owed >= 0 && clock.owed < SimClock.step, "\(rate): \(clock.owed)")
                next = ticks.upperBound
            }
            // Near the display's own rate, one each frame.
            let wanted = abs(rate - 60) < 5 ? Int(rate * 10) : 600
            XCTAssertLessThanOrEqual(abs(clock.tick - wanted), 1, "\(rate)")
        }
    }

    func testAStallIsNotMadeUpFor() {
        var clock = SimClock()
        XCTAssertEqual(clock.advance(by: 5).count, SimClock.most)
        XCTAssertEqual(clock.advance(by: 1.0 / 60).count, 1)
        XCTAssertEqual(clock.advance(by: 0).count, 0)
        XCTAssertEqual(clock.advance(by: -1).count, 0)
    }

    /// What happens every sixth tick does once in each six, however they are
    /// shared out among frames.
    func testWhatIsDueNowAndThen() {
        for rate in [13.0, 30, 50, 60, 144] {
            var clock = SimClock(), done = 0
            while clock.tick < 600 {
                if SimClock.due(every: 6, in: clock.advance(by: 1 / rate)) { done += 1 }
            }
            XCTAssertLessThanOrEqual(abs(done - 100), 1, "\(rate)")
        }
        XCTAssertTrue(SimClock.due(every: 6, in: 0..<1))
        XCTAssertFalse(SimClock.due(every: 6, in: 1..<6))
        XCTAssertTrue(SimClock.due(every: 6, in: 5..<7))
        XCTAssertFalse(SimClock.due(every: 6, in: 6..<6))
    }
}
