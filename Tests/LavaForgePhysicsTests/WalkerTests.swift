import CLavaForgePhysics
import XCTest

/// A walker on box floors and steps, at the origin and on the side of a
/// planet, where up is a slant and floats alone are a millimetre coarse.
final class WalkerTests: XCTestCase {
    typealias V = SIMD3<Double>

    final class Place {
        let physics = lf_physics_create()!
        var meshes: [OpaquePointer] = []
        let origin: V, up: V, along: V, side: V
        let rotation: [Float]
        var walker = LFWalker()

        init(planet: Bool) {
            if planet {
                // Turned about X by 0.7: up is (0, cos, sin).
                let a = 0.7
                up = V(0, cos(a), sin(a))
                along = V(0, -sin(a), cos(a))
                origin = up * 10_131.7 + V(3000, 0, 0)
                rotation = [Float(sin(a / 2)), 0, 0, Float(cos(a / 2))]
            } else {
                (up, along, origin, rotation) = (V(0, 1, 0), V(0, 0, 1), .zero, [0, 0, 0, 1])
            }
            side = V(1, 0, 0)
        }

        deinit {
            lf_physics_destroy(physics)
            for m in meshes { lf_physics_mesh_destroy(m) }
        }

        func world(_ x: Double, _ y: Double, _ z: Double) -> V { origin + side * x + up * y + along * z }

        /// A box between two corners, in the place's own axes.
        func box(_ lo: SIMD3<Float>, _ hi: SIMD3<Float>) {
            var xyz: [Float] = []
            for i in 0..<8 { xyz += [i & 1 == 0 ? lo.x : hi.x, i & 2 == 0 ? lo.y : hi.y, i & 4 == 0 ? lo.z : hi.z] }
            let quads: [[UInt32]] = [[0, 2, 3, 1], [4, 5, 7, 6], [0, 1, 5, 4], [2, 6, 7, 3], [0, 4, 6, 2], [1, 3, 7, 5]]
            let indices = quads.flatMap { [$0[0], $0[1], $0[2], $0[0], $0[2], $0[3]] }
            let mesh = lf_physics_mesh_create(xyz, 12, 8, indices, UInt32(indices.count))!
            meshes.append(mesh)
            fixed.append(lf_physics_add(physics, mesh, [origin.x, origin.y, origin.z], rotation))
        }

        var fixed: [UInt64] = []
        var loose: [UInt64] = []
        /// Held up by hand, and where.
        var held: (body: UInt64, at: V)?
        /// Flown, and how fast up.
        var flown: (body: UInt64, climb: Double)?

        /// A crate of `side` metres about its middle.
        @discardableResult
        func crate(_ x: Double, _ y: Double, _ z: Double, side a: Float = 0.6, tall: Float? = nil, density: Float = 250) -> UInt64 {
            let h = a / 2, t = (tall ?? a) / 2
            var xyz: [Float] = []
            for i in 0..<8 { xyz += [i & 1 == 0 ? -h : h, i & 2 == 0 ? -t : t, i & 4 == 0 ? -h : h] }
            let p = world(x, y, z)
            loose.append(lf_loose_add(physics, xyz, [8], 1, density, 0.6, [p.x, p.y, p.z], rotation, 1))
            return loose.last!
        }

        func step() {
            let down = f(up * -gravity)
            let pulls = loose.map { id in
                var pull = LFPull()
                pull.body = id
                pull.gravity = down
                if let water {
                    let p = world(0, water, 0)
                    (pull.wet, pull.surface, pull.flow) = (1, (p.x, p.y, p.z), f(along * current))
                }
                if let held, held.body == id {
                    pull.carried = 1
                    pull.hands = (held.at.x, held.at.y, held.at.z)
                    pull.turn = (rotation[0], rotation[1], rotation[2], rotation[3])
                }
                if let flown, flown.body == id {
                    pull.driven = 1
                    pull.velocity = f(up * flown.climb)
                    pull.eager = 1.6
                    pull.turn = (rotation[0], rotation[1], rotation[2], rotation[3])
                }
                return pull
            }
            lf_physics_step(physics, pulls, UInt32(pulls.count), 1 / 60)
        }

        func run(_ seconds: Double) { for _ in 0..<Int(seconds * 60) { step() } }

        func state(_ id: UInt64) -> LFLoose {
            var out = LFLoose()
            XCTAssertEqual(lf_loose_get(physics, id, &out), 1)
            return out
        }

        /// Where a crate's middle is, in the place's own axes.
        func at(_ id: UInt64) -> V {
            let s = state(id), d = V(s.middle.0, s.middle.1, s.middle.2) - origin
            return V((d * side).sum(), (d * up).sum(), (d * along).sum())
        }

        func stand(_ x: Double, _ y: Double, _ z: Double) {
            let p = world(x, y, z)
            walker = LFWalker()
            walker.position = (p.x, p.y, p.z)
        }

        /// The water's surface in the place's own axes, and how it runs along Z.
        var water: Double?
        var current = 0.0
        var gravity = 9.81

        func walk(_ x: Double, _ z: Double, seconds: Double, jump: Bool = false, y: Double = 0,
                  rise: Bool = false, sink: Bool = false) {
            let wish = side * x + along * z + up * y
            for k in 0..<Int(seconds * 60) {
                var input = LFWalkerInput(up: f(up), wish: f(wish), jump: jump && k == 0 ? 1 : 0,
                                          depth: Float((water ?? -1e6) - at.y), flow: f(along * current),
                                          rise: rise ? 1 : 0, sink: sink ? 1 : 0, gravity: Float(gravity), ghost: 0)
                lf_walker_step(physics, &walker, &input, 1 / 60)
                if !loose.isEmpty { step() }
            }
        }

        func f(_ v: V) -> (Float, Float, Float) { (Float(v.x), Float(v.y), Float(v.z)) }

        /// Where it is, in the place's own axes.
        var at: V {
            let d = V(walker.position.0, walker.position.1, walker.position.2) - origin
            return V((d * side).sum(), (d * up).sum(), (d * along).sum())
        }
    }

    func testWalksStandsAndStopsAtWalls() {
        for planet in [false, true] {
            let p = Place(planet: planet)
            p.box([-20, -1, -20], [20, 0, 20])
            p.box([-20, 0, 6], [20, 3, 7])
            p.stand(0, 1, 0)
            p.walk(0, 0, seconds: 1.5)
            XCTAssertEqual(p.walker.on_ground, 1)
            XCTAssertEqual(p.at.y, 0, accuracy: 0.01)
            let still = p.at
            p.walk(0, 0, seconds: 2)
            XCTAssertEqual(p.at.y, still.y, accuracy: 1e-3, "it does not tremble")
            XCTAssertEqual(p.at.x, still.x, accuracy: 1e-3)

            p.walk(0, 2.5, seconds: 1)
            XCTAssertEqual(p.at.z, 2.5, accuracy: 0.15)
            // Into the wall at a slant: along it, not through it.
            p.walk(2, 4, seconds: 3)
            XCTAssertEqual(p.at.z, 6 - Double(LF_WALKER_RADIUS), accuracy: 0.03)
            XCTAssertGreaterThan(p.at.x, 4)
            XCTAssertEqual(p.at.y, 0, accuracy: 0.02)
        }
    }

    func testClimbsStepsButNotAWall() {
        for planet in [false, true] {
            let p = Place(planet: planet)
            p.box([-20, -1, -20], [20, 0, 20])
            // A cell of the build grid each, 0.25 m.
            for k in 1...8 { p.box([-2, 0, Float(k)], [2, Float(k) * 0.25, 20]) }
            p.box([4, 0, 2], [8, 0.75, 20])
            p.stand(0, 0.2, 0)
            p.walk(0, 3, seconds: 4)
            XCTAssertEqual(p.at.y, 2, accuracy: 0.03)
            // Down again, on its feet.
            p.walk(0, -3, seconds: 4)
            XCTAssertEqual(p.at.y, 0, accuracy: 0.03)
            XCTAssertEqual(p.walker.on_ground, 1)

            p.stand(6, 0.2, 0)
            p.walk(0, 3, seconds: 3)
            XCTAssertEqual(p.at.y, 0, accuracy: 0.05, "too tall to step on")
            // Not to jump on.
            p.walk(0, 3, seconds: 2, jump: true)
            XCTAssertEqual(p.at.y, 0.75, accuracy: 0.05)
        }
    }

    func testJumpsAMetreAndSlidesOffTheSteep() {
        let p = Place(planet: true)
        p.box([-20, -1, -20], [20, 0, 20])
        p.stand(0, 0.1, 0)
        p.walk(0, 0, seconds: 1)
        var top = 0.0
        p.walk(0, 0, seconds: 1 / 60, jump: true)
        for _ in 0..<90 {
            p.walk(0, 0, seconds: 1 / 60)
            top = max(top, p.at.y)
        }
        XCTAssertEqual(top, 0.95, accuracy: 0.1)
        XCTAssertEqual(p.at.y, 0, accuracy: 0.01)
        // The camera's ray sees the floor.
        let from = p.world(0, 2, 0), down = p.up * -4
        XCTAssertEqual(lf_physics_ray(p.physics, [from.x, from.y, from.z], [Float(down.x), Float(down.y), Float(down.z)]), 0.5, accuracy: 1e-3)
    }

    func testJumpsAndFallsAsThePlanetPulls() {
        // As fast off the ground, so 1/g as high and as long in the air.
        for (gravity, high) in [(1.62, 5.97), (9.81, 0.95), (25.0, 0.37)] {
            let p = Place(planet: true)
            p.gravity = gravity
            p.box([-20, -1, -20], [20, 0, 20])
            p.stand(0, 0.1, 0)
            p.walk(0, 0, seconds: 1)
            XCTAssertEqual(p.at.y, 0, accuracy: 0.03, "stands as high, whatever it weighs")
            var top = 0.0, frames = 0
            p.walk(0, 0, seconds: 1 / 60, jump: true)
            repeat {
                p.walk(0, 0, seconds: 1 / 60)
                top = max(top, p.at.y)
                frames += 1
            } while p.walker.on_ground == 0 && frames < 900
            XCTAssertEqual(top, high, accuracy: 0.04 + 0.02 * high)
            XCTAssertEqual(Double(frames) / 60, 2 * 4.4 / gravity, accuracy: 0.1)
        }
    }

    func testFloatsDivesAndIsCarried() {
        for planet in [false, true] {
            let p = Place(planet: planet)
            p.box([-30, -11, -30], [30, -10, 30])
            p.water = 0
            p.stand(0, 6, 0)
            p.walk(0, 0, seconds: 1.4)
            XCTAssertLessThan(p.at.y, -2, "it goes under")
            p.walk(0, 0, seconds: 12)
            XCTAssertEqual(p.walker.swimming, 1)
            XCTAssertEqual(p.at.y, -Double(LF_WALKER_FLOAT), accuracy: 0.05, "and comes up")
            // Space alone does not throw it out of the water.
            p.walk(0, 0, seconds: 2, rise: true)
            XCTAssertEqual(p.at.y, -Double(LF_WALKER_FLOAT), accuracy: 0.05)

            p.walk(0, 1.2, seconds: 3)
            XCTAssertEqual(p.at.z, 3.6, accuracy: 0.5)
            p.walk(0, 0.8, seconds: 3, y: -0.9)
            XCTAssertLessThan(p.at.y, -3, "head first")
            p.walk(0, 0, seconds: 8, sink: true)
            XCTAssertGreaterThan(p.at.y, -10.6, "not through the bottom")
            p.walk(0, 0, seconds: 10, rise: true)
            XCTAssertEqual(p.at.y, -Double(LF_WALKER_FLOAT), accuracy: 0.05)

            let z = p.at.z
            p.current = 2
            p.walk(0, -1.2, seconds: 4)
            XCTAssertEqual(p.at.z - z, 0.8 * 4, accuracy: 0.8, "a river wins")
        }
    }

    func testWaterPushesFromTheKneesUp() {
        let p = Place(planet: true)
        p.box([-3, -1, -30], [3, 0, 30])
        p.current = 2
        p.water = 0.3
        p.stand(0, 0, 0)
        p.walk(0, 0, seconds: 3)
        XCTAssertEqual(p.at.z, 0, accuracy: 0.02)
        p.water = 1.2
        p.walk(0, 0, seconds: 3)
        XCTAssertEqual(p.walker.swimming, 0)
        XCTAssertGreaterThan(p.at.z, 1)
    }

    func testWadesInAndOutAndClimbsOverAnEdge() {
        let p = Place(planet: true)
        // Steps under water down to 3 m, and a quay 0.4 m over it.
        for k in 0..<12 { p.box([-3, -4, Float(k)], [3, -0.25 * Float(k), k == 11 ? 30 : Float(k + 1)]) }
        p.box([-3, -4, 20], [3, 0.4, 30])
        p.box([-3, -4, -60], [3, 0.25, 0])
        p.water = 0
        p.stand(0, 0.4, -2)
        p.walk(0, 0, seconds: 1)
        p.walk(0, 1.8, seconds: 2.5)
        XCTAssertEqual(p.walker.swimming, 0)
        XCTAssertLessThan(p.at.z, 2.45, "slower than on land")
        p.walk(0, 1.8, seconds: 14)
        XCTAssertEqual(p.walker.swimming, 1)
        XCTAssertEqual(p.at.z, 20 - Double(LF_WALKER_RADIUS), accuracy: 0.05, "the quay is in the way")
        p.walk(0, 1.2, seconds: 3, rise: true)
        XCTAssertEqual(p.at.y, 0.4, accuracy: 0.05, "out")
        XCTAssertEqual(p.walker.on_ground, 1)
        p.walk(0, -1.8, seconds: 25)
        XCTAssertEqual(p.at.y, 0.25, accuracy: 0.05, "back up the steps")
        XCTAssertEqual(p.walker.swimming, 0)
    }
}
