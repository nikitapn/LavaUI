import XCTest

@testable import LavaForgeCore

final class LampClipEditingTests: XCTestCase {
    func testAKeyMadeAtThePlayheadChangesNothing() {
        var clip = LampClip.starter(named: "s")
        let t: Float = 5.3
        let before = clip.boneNames.map { clip.pose(of: $0, at: t) }
        let i = clip.insertKey(at: t)
        XCTAssertEqual(clip.keys[i].time, t)
        XCTAssertEqual(clip.keys.map(\.time), clip.keys.map(\.time).sorted())
        for (name, old) in zip(clip.boneNames, before) {
            let new = clip.pose(of: name, at: t)
            XCTAssertEqual(new?.at ?? .zero, old?.at ?? .zero)
            XCTAssertEqual(new?.radius ?? 0, old?.radius ?? 0, accuracy: 1e-5)
            XCTAssertEqual(new?.middleRadii.x ?? 0, old?.middleRadii.x ?? 0, accuracy: 1e-5)
        }
        XCTAssertEqual(clip.insertKey(at: t + 0.01), i, "a key already there is the one")
    }

    func testRetimingKeepsKeysOrderedAndApart() {
        var clip = LampClip.starter(named: "s")
        let first = clip.keys[0]
        let i = clip.setKeyTime(0, 5)
        XCTAssertEqual(clip.keys[i].bones, first.bones)
        XCTAssertEqual(clip.keys.map(\.time), clip.keys.map(\.time).sorted())
        let j = clip.setKeyTime(i, clip.keys[i + 1].time)
        XCTAssertGreaterThan(abs(clip.keys[j].time - clip.keys[j + 1 < clip.keys.count ? j + 1 : j - 1].time), 0.005)
    }

    func testRenamingABoneRenamesItEverywhere() {
        var clip = LampClip.starter(named: "s")
        XCTAssertFalse(clip.renameBone("head", to: "stem"))
        XCTAssertTrue(clip.renameBone("head", to: "cap"))
        XCTAssertFalse(clip.boneNames.contains("head"))
        XCTAssertEqual(clip.releases?.first?.bone, "cap")
        XCTAssertEqual(clip.unusedBoneName("cap"), "cap2")
    }

    func testABonePoseRoundTripsThroughAPose() {
        let rod = LampClip.BonePose(name: "r", at: [0, 0, 0], to: [0, 1, 0], radius: 0.3, profile: [0.4, 0.2, 0.1, 0.05])
        let clip = LampClip(name: "c", keys: [.init(time: 0, bones: [rod])])
        let back = LampClip.BonePose(name: "r", pose: clip.pose(of: "r", at: 0)!)
        XCTAssertEqual(back.radii, [0.4, 0.2, 0.1, 0.05])
        XCTAssertTrue(back.isRod)
        let straight = LampClip.BonePose(name: "s", at: [0, 0, 0], to: [0, 1, 0], radius: 0.3, endRadius: 0.1)
        let c2 = LampClip(name: "c", keys: [.init(time: 0, bones: [straight])])
        XCTAssertNil(LampClip.BonePose(name: "s", pose: c2.pose(of: "s", at: 0)!).profile)
    }
}
