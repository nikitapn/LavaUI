import CLavaForgePhysics
import XCTest

/// Loose crates of 0.6 m and 54 kg, at the origin and on the side of a planet.
final class LooseTests: XCTestCase {
    private typealias Place = WalkerTests.Place

    private func places(_ body: (Place) -> Void) {
        for planet in [false, true] {
            let p = Place(planet: planet)
            p.box([-20, -1, -20], [20, 0, 20])
            body(p)
        }
    }

    func testAStackSettlesAndSleepsUntilItsSupportGoes() {
        places { p in
            let stack = (0..<5).map { p.crate(0, 0.31 + 0.62 * Double($0), 0) }
            p.run(4)
            for (i, id) in stack.enumerated() {
                XCTAssertEqual(p.at(id).y, 0.3 + 0.6 * Double(i), accuracy: 0.03)
                XCTAssertEqual(p.state(id).awake, 0, "crate \(i)")
            }
            let rest = stack.map { p.at($0) }
            p.run(5)
            XCTAssertEqual(stack.map { p.at($0) }, rest, "asleep, it does not drift")
            lf_physics_remove(p.physics, p.fixed[0])
            p.run(1)
            XCTAssertLessThan(p.at(stack[0]).y, -3)
            XCTAssertLessThan(p.at(stack[4]).y, 0)
        }
    }

    func testAFastFallDoesNotGoThroughTheGround() {
        places { p in
            let id = p.crate(0, 200, 0)
            p.run(9)
            XCTAssertEqual(p.at(id).y, 0.3, accuracy: 0.05)
        }
    }

    func testAWalkerPushesACrateButNotAHeavyOne() {
        places { p in
            let crate = p.crate(0, 0.3, 1.5), safe = p.crate(4, 0.3, 1.5, density: 4000)
            p.run(1)
            p.stand(0, 0, 0)
            p.walk(0, 1.8, seconds: 4)
            XCTAssertGreaterThan(p.at(crate).z, 3)
            XCTAssertGreaterThan(p.at(crate).z, p.at.z + 0.4, "not walked through")
            XCTAssertEqual(p.at(crate).y, 0.3, accuracy: 0.05, "nor tipped over")
            p.stand(4, 0, 0)
            p.walk(0, 1.8, seconds: 3)
            XCTAssertEqual(p.at(safe).z, 1.5, accuracy: 0.05)
            XCTAssertLessThan(p.at.z, 1)
        }
    }

    func testAWalkerStandsOnACrate() {
        places { p in
            let crate = p.crate(0, 0.3, 0)
            p.run(1)
            p.stand(0, 1, 0)
            p.walk(0, 0, seconds: 3)
            XCTAssertEqual(p.walker.on_ground, 1)
            XCTAssertEqual(p.walker.standing, crate)
            XCTAssertEqual(p.at.y, 0.6, accuracy: 0.03)
            XCTAssertEqual(p.at(crate).y, 0.3, accuracy: 0.03)
        }
    }

    func testWoodFloatsAndDriftsAndStoneSinks() {
        places { p in
            p.water = 3
            let wood = p.crate(0, 1, -10), stone = p.crate(5, 2.5, -10, density: 2400)
            p.run(8)
            // A quarter as heavy as water, a quarter of it is under.
            XCTAssertEqual(p.at(wood).y, 3 + 0.15, accuracy: 0.04)
            XCTAssertEqual(p.at(stone).y, 0.3, accuracy: 0.05)
            p.run(6)
            XCTAssertEqual(p.state(wood).awake, 0, "it sleeps on still water")
            p.current = 1
            lf_loose_wake(p.physics, wood)
            let from = p.at(wood).z
            p.run(5)
            XCTAssertEqual(p.at(wood).z - from, 5, accuracy: 1.2)
        }
    }

    func testARaftCarriesWhoeverStandsOnIt() {
        places { p in
            p.water = 3
            p.current = 0.8
            let raft = p.crate(0, 3, -10, side: 3, tall: 0.5, density: 300)
            p.run(3)
            p.stand(0, p.at(raft).y + 0.3, p.at(raft).z)
            p.walk(0, 0, seconds: 6)
            XCTAssertEqual(p.walker.on_ground, 1)
            XCTAssertEqual(p.walker.standing, raft)
            XCTAssertLessThan(abs(p.at.z - p.at(raft).z), 0.6)
            XCTAssertGreaterThan(p.at.z, -7)
        }
    }

    func testACarriedCrateIsHeldAndLetGo() {
        places { p in
            let crate = p.crate(0, 0.3, 1)
            p.run(1)
            p.held = (crate, p.world(0, 1.2, 0.2))
            p.run(1)
            XCTAssertEqual(p.at(crate).y, 1.2, accuracy: 0.05)
            // The one who carries it is not in its way.
            p.stand(0, 0, 0)
            p.walk(0, 0, seconds: 0.5)
            XCTAssertEqual(p.at.z, 0, accuracy: 0.02)
            var body: UInt64 = 0
            let o = p.world(0, 1.2, -3), ray = p.f(p.along * 6)
            XCTAssertEqual(lf_physics_ray_loose(p.physics, [o.x, o.y, o.z], [ray.0, ray.1, ray.2], &body), 1)
            // But walls are.
            p.box([-2, 0, 2], [2, 3, 2.5])
            p.held?.at = p.world(0, 1.2, 4)
            p.run(1)
            XCTAssertLessThan(p.at(crate).z, 1.75)
            p.held = nil
            p.run(3)
            XCTAssertEqual(p.at(crate).y, 0.3, accuracy: 0.05)
            _ = lf_physics_ray_loose(p.physics, [o.x, o.y, o.z], [ray.0, ray.1, ray.2], &body)
            XCTAssertEqual(p.state(crate).awake, 0)
        }
    }

    func testAShipClimbsHoversAndSetsItselfDown() {
        for planet in [false, true] {
            let p = Place(planet: planet)
            p.box([-20, -1, -20], [20, 0, 20])
            let ship = p.crate(0, 1, 0, side: 4, tall: 2)
            p.run(1)
            p.flown = (ship, 10)
            p.run(4)
            let high = p.at(ship).y
            XCTAssertGreaterThan(high, 25)
            p.flown = (ship, 0)
            p.run(5)
            let still = p.at(ship).y
            p.run(3)
            XCTAssertEqual(p.at(ship).y, still, accuracy: 0.05)
            p.flown = (ship, -4)
            p.run(12)
            XCTAssertEqual(p.at(ship).y, 1, accuracy: 0.1)
            p.flown = nil
            p.run(2)
            XCTAssertEqual(p.state(ship).awake, 0)
        }
    }

    /// What a sleeping crowd costs: nothing to speak of.
    func testSleepersAreFree() {
        let p = Place(planet: true)
        p.box([-20, -1, -20], [20, 0, 20])
        for x in 0..<20 { for z in 0..<20 { p.crate(Double(x) * 1.5 - 14, 0.3, Double(z) * 1.5 - 14) } }
        p.run(2)
        XCTAssertTrue(p.loose.allSatisfy { p.state($0).awake == 0 })
        let clock = ContinuousClock()
        let took = clock.measure { for _ in 0..<600 { lf_physics_step(p.physics, nil, 0, 1 / 60) } }
        print("400 sleeping crates: \(took / 600) a step")
        XCTAssertLessThan(took / 600, .microseconds(200))
    }
}
