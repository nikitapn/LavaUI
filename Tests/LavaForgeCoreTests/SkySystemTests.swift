import Foundation
import XCTest
@testable import LavaForgeCore

final class SkySystemTests: XCTestCase {
    private let sky = SkySystem(homeRadius: 10_000)
    private func length(_ v: SIMD3<Double>) -> Double { (v * v).sum().squareRoot() }

    func testAnOrbitClosesAndKeepsKeplersLaws() {
        let mu = 9.81e8
        let orbit = Orbit(semiMajor: 1e5, eccentricity: 0.6, inclination: 0.4, ascendingNode: 1, periapsis: 2, phase: 0.3)
        let period = orbit.period(around: mu)
        XCTAssertEqual(period, 6343.739849, accuracy: 1e-5)
        XCTAssertLessThan(length(orbit.position(at: 0, around: mu) - orbit.position(at: period, around: mu)), 1e-3)
        XCTAssertLessThan(length(orbit.position(at: 777, around: mu) - orbit.position(at: 777 + 1000 * period, around: mu)), 1)
        // Energy and the area swept a second are the same all the way around.
        var energies: [Double] = [], areas: [Double] = []
        for k in 0..<40 {
            let t = period * Double(k) / 40, h = 0.01
            let r = orbit.position(at: t, around: mu)
            let v = (orbit.position(at: t + h, around: mu) - orbit.position(at: t - h, around: mu)) / (2 * h)
            energies.append(0.5 * length(v) * length(v) - mu / length(r))
            let c = SIMD3(r.y * v.z - r.z * v.y, r.z * v.x - r.x * v.z, r.x * v.y - r.y * v.x)
            areas.append(length(c))
        }
        for e in energies { XCTAssertEqual(e, -mu / 2e5, accuracy: 1e-3 * mu / 2e5) }
        for a in areas { XCTAssertEqual(a, areas[0], accuracy: 1e-5 * areas[0]) }
    }

    func testAnotherGravityLeavesTheMoonsWhereTheyAreAndChangesTheirPace() {
        let now = 123_456.0
        var light = sky
        light.setGravity(9.81 / 4, of: 1, at: now)
        XCTAssertNil(light.problem)
        for (a, b) in zip(sky.positions(at: now), light.positions(at: now)) { XCTAssertLessThan(length(a - b), 0.01) }
        for i in sky.bodies.indices {
            let same = sky.bodies[i].parent != sky.home
            if let orbit = sky.bodies[i].orbit, let changed = light.bodies[i].orbit, let parent = sky.bodies[i].parent {
                XCTAssertEqual(changed.period(around: light.bodies[parent].mu) / orbit.period(around: sky.bodies[parent].mu),
                               same ? 1 : 2, accuracy: 1e-9)
            }
        }
        light.setGravity(9.81, of: 1, at: now)
        for (a, b) in zip(sky.positions(at: now + 5000), light.positions(at: now + 5000)) { XCTAssertLessThan(length(a - b), 0.01) }
    }

    func testTheSunRisesInTheEastAndADayIsADay() {
        let place = SIMD3<Double>(10_000, 0, 0), east = SIMD3<Double>(0, 0, -1) // north is +y
        for start in [0.0, 5e5, 1e9] {
            let six = sky.time(ofHour: 6, over: place, from: start)
            XCTAssertGreaterThanOrEqual(six, start - 1)
            XCTAssertLessThan(six, start + 1.05 * sky.dayLength)
            let dawn = sky.state(at: six, from: place).sun.direction
            XCTAssertGreaterThan((dawn * east).sum(), 0.9)
            let noon = sky.state(at: sky.time(ofHour: 12, over: place, from: start), from: place).sun.direction
            XCTAssertGreaterThan(noon.x, 0.9)
            let dusk = sky.state(at: sky.time(ofHour: 18, over: place, from: start), from: place).sun.direction
            XCTAssertLessThan((dusk * east).sum(), -0.9)
            for hour in [0.0, 3.5, 12, 23.9] {
                let t = sky.time(ofHour: hour, over: place, from: start)
                XCTAssertEqual(remainder(sky.hour(at: t, over: place) - hour, 24), 0, accuracy: 0.01)
            }
        }
        // Noon to noon, over a year.
        let first = sky.time(ofHour: 12, over: place, from: 0)
        var t = first
        for _ in 0..<30 { t = sky.time(ofHour: 12, over: place, from: t + 0.5 * sky.dayLength) }
        XCTAssertEqual((t - first) / 30, sky.dayLength, accuracy: 0.01 * sky.dayLength)
    }

    func testLeaningGivesSeasons() {
        let place = SIMD3<Double>(0, 7071, 7071) // 45 degrees north
        let year = sky.bodies[1].orbit!.period(around: sky.bodies[0].mu)
        var highest: [Double] = []
        for k in 0..<16 {
            let t = sky.time(ofHour: 12, over: place, from: year * Double(k) / 16)
            highest.append(asin((sky.state(at: t, from: place).sun.direction * place).sum() / length(place)) * 180 / .pi)
        }
        XCTAssertEqual(highest.max()! - highest.min()!, 36, accuracy: 2)
    }

    func testTheMoonHasPhasesAndGoesDarkInThePlanetsShadow() {
        let eye = SIMD3<Double>(10_000, 0, 0)
        let month = sky.bodies[2].orbit!.period(around: sky.bodies[1].mu)
        var phases: [Double] = [], shadowed = 0
        for k in 0..<4000 {
            let state = sky.state(at: month * 6 * Double(k) / 4000, from: eye)
            let moon = state.others.first { $0.body == 2 }!
            phases.append(moon.phase)
            if moon.sunlight < 0.5 {
                shadowed += 1
                XCTAssertGreaterThan(moon.phase, 0.9, "only a full moon can be in the planet's shadow")
            }
        }
        XCTAssertLessThan(phases.min()!, 0.05)
        XCTAssertGreaterThan(phases.max()!, 0.95)
        XCTAssertGreaterThan(shadowed, 0)
        XCTAssertLessThan(shadowed, 400)
    }

    func testAnEclipseCoversTheSun() {
        XCTAssertEqual(SkySystem.covered(1, by: 2, apart: 3), 0)
        XCTAssertEqual(SkySystem.covered(1, by: 2, apart: 0.5), 1)
        XCTAssertEqual(SkySystem.covered(2, by: 1, apart: 0.5), 0.25, accuracy: 1e-12)
        XCTAssertEqual(SkySystem.covered(1, by: 1, apart: 1), 0.391, accuracy: 1e-3)
        // A moon put on the line to the sun.
        var s = sky
        s.bodies[2].orbit!.inclination = 0
        let month = s.bodies[2].orbit!.period(around: s.bodies[1].mu)
        let least = (0..<4000).map { k -> Double in
            let t = month * Double(k) / 4000
            let up = s.toSurface(s.positions(at: t)[0] - s.positions(at: t)[1], at: t)
            return s.state(at: t, from: up * 10_000 / length(up)).sunShown
        }.min()!
        XCTAssertEqual(least, 0)
    }

    func testFromAMoonThePlanetHangsStillAndTheSunGoesRound() {
        var s = sky
        XCTAssertTrue(s.settle(node: 7, radius: 1562.5, gravity: 1.62, planets: [1, 7]))
        XCTAssertEqual(s.bodies[2].node, 7)
        XCTAssertNil(s.problem)
        // The side towards home, and what home sees of it.
        let eye = SIMD3<Double>(-1562.5, 0, 0), month = s.bodies[2].orbit!.period(around: s.bodies[1].mu)
        for k in 0..<200 {
            let t = month * 3 * Double(k) / 200
            let there = s.state(at: t, from: eye, on: 2)
            let home = there.others.first { $0.body == 1 }!
            XCTAssertLessThan(home.direction.x, -0.99, "it only sways")
            XCTAssertFalse(there.others.contains { $0.body == 2 })
            // The same distance both ways, and the opposite phase.
            let here = s.state(at: t, from: .zero).others.first { $0.body == 2 }!
            XCTAssertEqual(s.state(at: t, from: .zero, on: 2).others.first { $0.body == 1 }!.distance, here.distance, accuracy: 1e-6)
            XCTAssertEqual(home.phase + here.phase, 1, accuracy: 0.03)
            // The stars are the same stars.
            let star = SIMD3<Double>(0.6, 0.0, 0.8), seen = s.toSurface(star, at: t, on: 2)
            let back = SIMD3((there.toSystem[0] * seen).sum(), (there.toSystem[1] * seen).sum(), (there.toSystem[2] * seen).sum())
            XCTAssertLessThan(length(back - star), 1e-12)
        }
        let day = s.dayLength(on: 2)
        XCTAssertGreaterThan(day, month)
        var t = s.time(ofHour: 12, over: eye, from: 0, on: 2)
        let first = t
        for _ in 0..<20 { t = s.time(ofHour: 12, over: eye, from: t + 0.5 * day, on: 2) }
        XCTAssertEqual((t - first) / 20, day, accuracy: 0.01 * day)
        for hour in [0.0, 6, 18] {
            let t = s.time(ofHour: hour, over: eye, from: 9999, on: 2)
            XCTAssertEqual(remainder(s.hour(at: t, over: eye, on: 2) - hour, 24), 0, accuracy: 0.05)
        }
        // A second moon, then no more; one whose planet is gone is free again.
        XCTAssertTrue(s.settle(node: 8, radius: 1000, gravity: 1, planets: [1, 7, 8]))
        XCTAssertFalse(s.settle(node: 9, radius: 1000, gravity: 1, planets: [1, 7, 8, 9]))
        XCTAssertTrue(s.settle(node: 9, radius: 1000, gravity: 1, planets: [1, 8, 9]))
        XCTAssertEqual(s.bodies[2].node, 9)
    }

    func testAShipKeepsItsCourseWhenItIsCarriedOver() {
        var sky = sky
        for speed in [0.0, 1, 40] {
            sky.speed = speed
            let p = SIMD3<Double>(30_000, 21_000, -44_000), v = SIMD3<Double>(-300, 900, 120), t = 4321.0
            let there = sky.carried(velocity: v, at: p, from: 1, to: 2, at: t)
            // Going on in one world's space or the other's comes to the same.
            let here = sky.carried(p + v * 0.1, from: 1, to: 2, at: t + 0.1 * speed)
            XCTAssertLessThan(length(sky.carried(p, from: 1, to: 2, at: t) + there * 0.1 - here), 0.05 * max(1, speed * speed))
            let back = sky.carried(velocity: there, at: sky.carried(p, from: 1, to: 2, at: t), from: 2, to: 1, at: t)
            XCTAssertLessThan(length(back - v), 0.05 * max(1, speed * speed))
        }
    }

    func testCarriedToAnotherWorldEverythingIsSeenWhereItWas() {
        let eye = SIMD3<Double>(30_000, 21_000, -44_000)
        for t in [0.0, 777, 98_765] {
            let there = sky.carried(eye, from: 1, to: 2, at: t)
            XCTAssertLessThan(length(sky.carried(there, from: 2, to: 1, at: t) - eye), 1e-6)
            let before = sky.state(at: t, from: eye, on: 1), after = sky.state(at: t, from: there, on: 2)
            for body in [3, 4, 5] {
                let a = before.others.first { $0.body == body }!, b = after.others.first { $0.body == body }!
                XCTAssertEqual(a.distance, b.distance, accuracy: 1e-3)
                XCTAssertLessThan(length(sky.turned(a.direction, from: 1, to: 2, at: t) - b.direction), 1e-9)
            }
            XCTAssertLessThan(length(sky.turned(before.sun.direction, from: 1, to: 2, at: t) - after.sun.direction), 1e-9)
            // The moon it now is at was as far, and that way.
            let moon = before.others.first { $0.body == 2 }!
            XCTAssertEqual(length(there), moon.distance, accuracy: 1e-6)
            XCTAssertLessThan(length(sky.turned(moon.direction, from: 1, to: 2, at: t) + there / length(there)), 1e-9)
        }
    }

    func testACameraKeepsItsWorldUntilItJumps() throws {
        var camera = OrbitCamera(target: Vec3(60_000, 0, 0), yaw: 1, pitch: 0.4, distance: 5000)
        let right = camera.right, up = camera.up
        camera.arrive(at: 7, eye: SIMD3(1, 2, 3), right: SIMD3<Double>(right), up: SIMD3<Double>(up))
        XCTAssertLessThan(length(camera.preciseEye - SIMD3(1, 2, 3)), 1e-6)
        XCTAssertLessThan((camera.right - right).length + (camera.up - up).length, 1e-5)
        camera.zoom(-3, maximum: 1e6)
        camera.fly(forward: -1, right: 0, up: 0, speed: 1000, delta: 1)
        XCTAssertEqual(camera.world, 7)
        let saved = try JSONDecoder().decode(SceneDocument.CameraRecord.self, from: JSONEncoder().encode(SceneDocument.CameraRecord(camera)))
        XCTAssertEqual(saved.orbitCamera.world, 7)
        camera.target = .zero
        XCTAssertNil(camera.world)
    }

    func testStarsStandStillWhileThePlanetTurns() {
        let star = SIMD3<Double>(0.6, 0.0, 0.8)
        for t in [0.0, 300, 5000] {
            let here = sky.toSurface(star, at: t)
            let rows = sky.state(at: t, from: SIMD3(10_000, 0, 0)).toSystem
            let back = SIMD3((rows[0] * here).sum(), (rows[1] * here).sum(), (rows[2] * here).sum())
            XCTAssertLessThan(length(back - star), 1e-12)
        }
    }

    func testItIsSavedWithTheSceneAndNonsenseIsRefused() throws {
        var scene = Scene()
        scene.sky = sky
        scene.sky!.time = 1234.5
        let data = try SceneDocument(scene: scene, meshes: MeshLibrary()).encodeJSON()
        let back = try SceneDocument.decodeJSON(data).buildScene { _ in nil }
        XCTAssertEqual(back.sky, scene.sky)
        XCTAssertNil(try SceneDocument(scene: Scene(), meshes: MeshLibrary()).sky)

        var bad = sky
        bad.bodies[2].parent = 4
        XCTAssertNotNil(bad.problem)
        XCTAssertThrowsError(try JSONDecoder().decode(SkySystem.self, from: JSONEncoder().encode(bad)))
        bad = sky
        bad.bodies[1].orbit!.eccentricity = 1
        XCTAssertNotNil(bad.problem)
        XCTAssertNil(sky.problem)
    }
}
