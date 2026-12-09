import XCTest

@testable import LavaForgeCore

/// The lamp model run headless for minutes of simulated time, against what a
/// lamp is seen to do.
final class LavaLampTests: XCTestCase {
    /// The demo lamp's volume box and the lock scene's knobs.
    let box = Box(min: Vec3(-0.58, 0, -0.58), max: Vec3(0.58, 2.16, 0.58))
    let params = FluidParams(
        heaterPower: 1.52, glassCooling: 0.46, roomTemp: 0.14, buoyancy: 1.5,
        crossoverTemp: 0.43, liquidDrag: 2.0)

    func testWaxIsNeitherMadeNorLost() {
        var lamp = LavaLampModel(box: box)
        let start = lamp.totalVolume
        for _ in 0..<(60 * 240) {
            lamp.step(1.0 / 60, params)
            XCTAssertEqual(lamp.totalVolume, start, accuracy: start * 1e-3)
        }
    }

    func testEveryBlobStaysInTheBottle() {
        var lamp = LavaLampModel(box: box)
        for _ in 0..<(60 * 240) {
            lamp.step(1.0 / 60, params)
            for b in lamp.bodies {
                let (r, ry) = b.radii
                XCTAssertLessThanOrEqual(b.position.y + ry, box.max.y + 1e-3)
                XCTAssertGreaterThanOrEqual(b.position.y, box.min.y - 1e-3)
                let d = SIMD2(b.position.x, b.position.z)
                let radial = (d * d).sum().squareRoot()
                XCTAssertLessThanOrEqual(radial, lamp.bottleRadius(atY: b.position.y) - 0.85 * r + 1e-3)
            }
        }
    }

    /// Plumes let go of the pool, and the blobs they make reach the cap and
    /// stay there a while before they come down.
    func testPlumesDetachAndBlobsHangUnderTheCap() {
        var lamp = LavaLampModel(box: box)
        var detached = 0
        var hadPlume = false
        var secondsAtCap: Float = 0
        var landed = 0
        var bodies = lamp.bodies.count
        for _ in 0..<(60 * 300) {
            lamp.step(1.0 / 60, params)
            if lamp.plume != nil { hadPlume = true }
            if hadPlume, lamp.plume == nil, lamp.remnant != nil, lamp.remnant!.age < 1.0 / 30 {
                detached += 1
                hadPlume = false
            }
            if lamp.bodies.contains(where: { $0.position.y + $0.radii.vertical > lamp.ceiling - 0.03 }) {
                secondsAtCap += 1.0 / 60
            }
            if lamp.bodies.count < bodies { landed += 1 }
            bodies = lamp.bodies.count
        }
        XCTAssertGreaterThanOrEqual(detached, 4, "five minutes should see several plumes let go")
        XCTAssertGreaterThan(secondsAtCap, 60, "blobs should hang under the cap for a good part of the time")
        XCTAssertGreaterThanOrEqual(landed, 2, "blobs should come back down into the pool")
        XCTAssertLessThan(lamp.poolTop - box.min.y, 0.2 * (box.max.y - box.min.y), "the pool stays a thin layer")
    }

    /// No bone the lamp draws moves or changes size by more than a little
    /// between two frames, through every stage — a head letting go, a stem
    /// drawing to a point, a knob dripping, a blob landing — and a bone
    /// that appears starts small.
    func testNoBoneJumps() {
        var lamp = LavaLampModel(box: box)
        let height = box.max.y - box.min.y
        let limit = 0.015 * height
        for _ in 0..<60 { lamp.step(1.0 / 60, params) }
        var before: [UInt32: Bone] = [:]
        for b in lamp.bones { before[b.id] = b }
        var detached = 0
        var hadPlume = lamp.plume != nil
        for frame in 0..<(60 * 240) {
            lamp.step(1.0 / 60, params)
            if hadPlume, lamp.plume == nil { detached += 1 }
            hadPlume = lamp.plume != nil
            var now: [UInt32: Bone] = [:]
            for b in lamp.bones {
                now[b.id] = b
                guard let o = before[b.id] else {
                    XCTAssertLessThan(max(b.radius, b.endRadius), limit, "bone \(b.id) appeared at full size, frame \(frame)")
                    continue
                }
                func length(_ v: Vec3) -> Float { (v * v).sum().squareRoot() }
                let moved = max(length(b.start - o.start), length(b.end - o.end))
                let grew = max(abs(b.radius - o.radius), abs(b.endRadius - o.endRadius))
                XCTAssertLessThan(moved, limit, "bone \(b.id) jumped, frame \(frame)")
                XCTAssertLessThan(grew, limit, "bone \(b.id) changed size at once, frame \(frame)")
            }
            for (id, o) in before where now[id] == nil {
                XCTAssertLessThan(max(o.radius, o.endRadius), limit, "bone \(id) vanished at size, frame \(frame)")
            }
            before = now
        }
        XCTAssertGreaterThanOrEqual(detached, 3)
    }

    func testAnOutlinePassesThroughItsRadiiAndCurvesBetween() {
        let profile = SIMD4<Float>(1, 0.4, 0.1, 0.05)
        let ts: [Float] = [0, 1.0 / 3, 2.0 / 3, 1]
        for (k, t) in ts.enumerated() {
            XCTAssertEqual(Bone.radius(profile, at: t), profile[k], accuracy: 1e-5)
        }
        // Concave like a trumpet: below the straight line between the samples.
        XCTAssertLessThan(Bone.radius(profile, at: 1.0 / 6), (1 + 0.4) / 2)
        let rod = Bone.rod(id: 1, from: .zero, radius: 0.3, to: Vec3(0, 1, 0), endRadius: 0.1, temperature: 0)
        for t in stride(from: Float(0), through: 1, by: 0.1) {
            XCTAssertEqual(rod.radius(at: t), 0.3 - 0.2 * t, accuracy: 1e-5, "a plain rod stays a straight taper")
        }
        XCTAssertGreaterThanOrEqual(Bone.radius(SIMD4(1, 0, 0, 1), at: 0.5), 0)
    }

    func testTheRigGrowsNewBonesAndShrinksDroppedOnes() {
        var rig = BoneRig()
        rig.follow([], dt: 1.0 / 60)
        let ball = Bone.ball(id: 7, center: Vec3(0, 1, 0), radius: 0.2, radiusY: 0.2, temperature: 0.5)
        rig.follow([ball], dt: 1.0 / 60)
        XCTAssertEqual(rig.bones.count, 1)
        XCTAssertLessThan(rig.bones[0].radius, 0.05)
        XCTAssertEqual(rig.bones[0].start, ball.start)
        for _ in 0..<120 { rig.follow([ball], dt: 1.0 / 60) }
        XCTAssertEqual(rig.bones[0].radius, 0.2, accuracy: 1e-3)
        rig.follow([], dt: 1.0 / 60)
        XCTAssertEqual(rig.bones.count, 1, "a dropped bone fades rather than vanishing")
        for _ in 0..<240 { rig.follow([], dt: 1.0 / 60) }
        XCTAssertTrue(rig.bones.isEmpty)
    }

    func testTheSameSeedRunsTheSameLamp() {
        var a = LavaLampModel(box: box, seed: 7)
        var b = LavaLampModel(box: box, seed: 7)
        for _ in 0..<600 {
            a.step(1.0 / 60, params)
            b.step(1.0 / 60, params)
        }
        XCTAssertEqual(a.bones, b.bones)
    }
}
