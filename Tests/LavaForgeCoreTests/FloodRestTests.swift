import XCTest
import LavaForgeCore

final class FloodRestTests: XCTestCase {
    func testReversingLakeExchangeCanSleepButSustainedFlowCannot() {
        func sleeps(volume: Double = 40000, peak: Double = 2, rms: Double = 0.04,
                    loss: Double = 0, trade: (Int) -> Double) -> Bool {
            var rest = FloodRest()
            for i in 0...120 {
                let amount = trade(i)
                if rest.observe(peak: peak, rms: rms, stored: volume + amount - loss * Double(i),
                                exchanged: amount, pending: 0, dispersed: loss * Double(i)) { return true }
            }
            return false
        }
        let slosh = { (i: Int) in Double(abs(i % 20 - 10)) }
        XCTAssertTrue(sleeps(trade: slosh))
        XCTAssertFalse(sleeps(volume: 100, trade: slosh))
        XCTAssertFalse(sleeps(peak: 26, trade: slosh))
        XCTAssertFalse(sleeps(rms: 0.2, trade: slosh))
        XCTAssertFalse(sleeps(loss: 0.005, trade: slosh))
        XCTAssertFalse(sleeps { Double($0) * 0.1 })
        XCTAssertTrue(sleeps { _ in 0 })
    }
}
