import XCTest

@testable import LavaForgeCore

/// Clips: their interpolation, and the lamp playing the demo's own.
final class LampClipTests: XCTestCase {
    let box = Box(min: Vec3(-0.58, 0, -0.58), max: Vec3(0.58, 2.16, 0.58))
    let params = FluidParams(
        heaterPower: 1.52, glassCooling: 0.46, roomTemp: 0.14, buoyancy: 1.5,
        crossoverTemp: 0.43, liquidDrag: 2.0)

    /// The clips the demo and the lock screen ship with.
    func demoClips() throws -> [LampClip] {
        let url = URL(fileURLWithPath: #filePath)
            .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
            .appendingPathComponent("Examples/ForgeDemo/lock_lamp.json")
        let file = try JSONDecoder().decode(SceneDocument.self, from: Data(contentsOf: url))
        let clips = file.nodes.compactMap { $0.volume?.clips }.first ?? []
        XCTAssertFalse(clips.isEmpty)
        return clips
    }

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

    /// The demo's clips play: heads and knobs are released, wax is kept,
    /// and nothing the lamp draws jumps.
    func testTheDemoClipsPlayWithoutJumpsOrLostWax() throws {
        var lamp = LavaLampModel(box: box, clips: try demoClips())
        lamp.step(1.0 / 60, params)
        let height = box.max.y - box.min.y
        let limit = 0.015 * height
        let start = lamp.totalVolume
        var played = Set<String>()
        var released = 0
        var before: [UInt32: Bone] = [:]
        for b in lamp.bones { before[b.id] = b }
        var count = lamp.bodies.count
        for frame in 0..<(60 * 300) {
            lamp.step(1.0 / 60, params)
            if let p = lamp.playing { played.insert(p.clip.name) }
            if lamp.bodies.count > count { released += lamp.bodies.count - count }
            count = lamp.bodies.count
            XCTAssertEqual(lamp.totalVolume, start, accuracy: start * 1e-3)
            func length(_ v: Vec3) -> Float { (v * v).sum().squareRoot() }
            var now: [UInt32: Bone] = [:]
            for b in lamp.bones {
                now[b.id] = b
                guard let o = before[b.id] else {
                    XCTAssertLessThan(max(b.radius, b.endRadius), limit, "bone \(b.id) appeared at size, frame \(frame)")
                    continue
                }
                XCTAssertLessThan(max(length(b.start - o.start), length(b.end - o.end)), limit,
                                  "bone \(b.id) jumped, frame \(frame)")
            }
            before = now
        }
        XCTAssertGreaterThanOrEqual(played.count, 2, "five minutes should see more than one clip: \(played)")
        XCTAssertGreaterThanOrEqual(released, 5)
        for b in lamp.bodies {
            let d = SIMD2(b.position.x, b.position.z)
            XCTAssertLessThanOrEqual((d * d).sum().squareRoot(),
                                     lamp.bottleRadius(atY: b.position.y) - 0.85 * b.radii.horizontal + 1e-3)
        }
    }

    func testAPlayingIsReproducible() throws {
        let clips = try demoClips()
        var a = LavaLampModel(box: box, seed: 3, clips: clips)
        var b = LavaLampModel(box: box, seed: 3, clips: clips)
        for _ in 0..<1200 {
            a.step(1.0 / 60, params)
            b.step(1.0 / 60, params)
        }
        XCTAssertEqual(a.bones, b.bones)
    }

    /// Holding a clip stands it still at the time asked and releases
    /// nothing; letting go gives the wax back.
    func testHoldingAClipStandsItStill() throws {
        let clips = try demoClips()
        var lamp = LavaLampModel(box: box, clips: clips)
        let start = lamp.totalVolume
        let name = clips[0].name
        let release = clips[0].releases![0].time
        lamp.setAudition(.hold(clip: name, time: release + 0.5))
        let bodies = lamp.bodies.count
        for _ in 0..<120 { lamp.step(1.0 / 60, params) }
        XCTAssertEqual(lamp.playback?.clip, name)
        XCTAssertEqual(lamp.playback?.time ?? 0, release + 0.5, accuracy: 1e-5)
        XCTAssertLessThanOrEqual(lamp.bodies.count, bodies, "a held clip releases nothing")
        lamp.setAudition(.hold(clip: name, time: 1))
        lamp.step(1.0 / 60, params)
        XCTAssertEqual(lamp.playback?.time ?? 0, 1, accuracy: 1e-5)
        lamp.setAudition(.off)
        XCTAssertNil(lamp.playback)
        XCTAssertEqual(lamp.totalVolume, start, accuracy: start * 1e-3)
    }

    /// Playing a clip starts it now and releases what it keys; looping
    /// starts it again; once, and the lamp chooses again after.
    func testPlayingAClipOnceAndLooping() throws {
        let clips = try demoClips()
        let clip = clips[1]
        var lamp = LavaLampModel(box: box, clips: clips)
        lamp.setAudition(.play(clip: clip.name, from: 0, loop: true))
        var restarts = 0
        var last: Float = 0
        for _ in 0..<(60 * 60) {
            lamp.step(1.0 / 60, params)
            guard let p = lamp.playback else { continue }
            XCTAssertEqual(p.clip, clip.name, "a looping clip is the only one played")
            if p.time < last { restarts += 1 }
            last = p.time
        }
        XCTAssertGreaterThanOrEqual(restarts, 2)
        lamp.setAudition(.play(clip: clip.name, from: clip.length - 0.5, loop: false))
        for _ in 0..<60 { lamp.step(1.0 / 60, params) }
        XCTAssertEqual(lamp.audition, .off, "played once, the choice goes back to the lamp")
    }

    /// An edit replaces a clip while it plays, under the same bone ids.
    func testEditingAPlayingClipKeepsItsBones() throws {
        var clips = try demoClips()
        var lamp = LavaLampModel(box: box, clips: clips)
        lamp.setAudition(.hold(clip: clips[0].name, time: 3))
        for _ in 0..<30 { lamp.step(1.0 / 60, params) }
        let ids = Set(lamp.bones.map(\.id))
        clips[0].keys[1].bones[0].radius *= 1.2
        lamp.setClips(clips)
        for _ in 0..<5 { lamp.step(1.0 / 60, params) }
        XCTAssertEqual(Set(lamp.bones.map(\.id)), ids)
        XCTAssertEqual(lamp.playback?.clip, clips[0].name)
        clips.remove(at: 0)
        lamp.setClips(clips)
        XCTAssertNil(lamp.playback, "a clip deleted while held stops")
    }
}
