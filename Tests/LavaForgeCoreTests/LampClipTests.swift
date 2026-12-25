import XCTest

@testable import LavaForgeCore

/// How clips go from one key to the next.
final class LampClipTests: XCTestCase {
    func testABoneMissingFromAKeyGrowsInAndShrinksOutInPlace() {
        let clip = LampClip(name: "t", keys: [
            .init(time: 0, bones: []),
            .init(time: 2, ease: "linear", bones: [.init(name: "a", at: [0, 1, 0], radius: 0.4)]),
            .init(time: 4, ease: "linear", bones: []),
        ])
        let half = clip.pose(of: "a", at: 1)!
        XCTAssertEqual(half.radius, 0.2, accuracy: 1e-5)
        XCTAssertEqual(half.at.y, 1, accuracy: 1e-5, "grows where it will be, not from the origin")
        XCTAssertEqual(clip.pose(of: "a", at: 2)!.radius, 0.4, accuracy: 1e-5)
        XCTAssertEqual(clip.pose(of: "a", at: 3)!.radius, 0.2, accuracy: 1e-5)
        XCTAssertNil(clip.pose(of: "a", at: 5))
    }

    func testSmoothKeysEaseInAndOut() {
        let clip = LampClip(name: "t", keys: [
            .init(time: 0, bones: [.init(name: "a", at: [0, 0, 0], radius: 0.1)]),
            .init(time: 1, bones: [.init(name: "a", at: [0, 1, 0], radius: 0.1)]),
        ])
        XCTAssertEqual(clip.pose(of: "a", at: 0.5)!.at.y, 0.5, accuracy: 1e-5)
        XCTAssertLessThan(clip.pose(of: "a", at: 0.1)!.at.y, 0.1)
    }
}
