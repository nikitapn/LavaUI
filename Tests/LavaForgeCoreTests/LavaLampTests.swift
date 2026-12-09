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

    /// The stem a head leaves behind carries on from the plume's stem: the
    /// same balls, a frame's motion apart, not a stem of another shape.
    func testTheStemDoesNotJumpWhenTheHeadLetsGo() {
        var lamp = LavaLampModel(box: box)
        let height = box.max.y - box.min.y
        var snaps = 0
        var before = lamp.blobs
        var hadPlume = lamp.plume != nil
        for _ in 0..<(60 * 240) {
            lamp.step(1.0 / 60, params)
            let after = lamp.blobs
            if hadPlume, lamp.plume == nil, lamp.remnant != nil {
                snaps += 1
                // Before: pool (2), head, its rim, stem (8). After: pool (2), stem (8).
                let old = Array(before[4..<12]), new = Array(after[2..<10])
                for (o, n) in zip(old, new) {
                    XCTAssertEqual(o.center.y, n.center.y, accuracy: 0.01 * height)
                    XCTAssertEqual(o.radius, n.radius, accuracy: 0.01 * height)
                }
            }
            hadPlume = lamp.plume != nil
            before = after
        }
        XCTAssertGreaterThanOrEqual(snaps, 3)
    }

    func testTheSameSeedRunsTheSameLamp() {
        var a = LavaLampModel(box: box, seed: 7)
        var b = LavaLampModel(box: box, seed: 7)
        for _ in 0..<600 {
            a.step(1.0 / 60, params)
            b.step(1.0 / 60, params)
        }
        XCTAssertEqual(a.blobs, b.blobs)
    }
}
