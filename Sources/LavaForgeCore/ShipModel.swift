import LavaForgeMath

/// The small ship: a cabin open at the back over a ramp, a helm behind a
/// window, an engine on each side. Its nose is towards -Z and up is +Y; the
/// origin is in the middle of the cabin.
public enum ShipModel {
    /// Where the pilot stands, between the feet, and the cabin's inside, whose
    /// things fly along.
    public static let helm = Vec3(0, floor, -1.75)
    public static let floor: Float = -1.0
    public static let hold = Box(min: Vec3(-1.5, floor - 0.1, -3.25), max: Vec3(1.5, 1.35, 3.2))
    /// What it stands on, under the origin.
    public static let ground: Float = -1.6
    /// The engines, and which way they blow.
    public static let engines = [Vec3(-2.25, -0.2, 3.3), Vec3(2.25, -0.2, 3.3)]
    public static let lifters = [Vec3(-2.25, -0.62, -0.2), Vec3(2.25, -0.62, -0.2), Vec3(-2.25, -0.62, 2.4), Vec3(2.25, -0.62, 2.4)]

    /// What it is to touch: convex, eight or so points each.
    public static let hulls: [[Vec3]] = [
        box(Vec3(-1.65, -1.2, -3.4), Vec3(1.65, floor, 3)),
        box(Vec3(-1.65, floor, -3.4), Vec3(-1.5, 1.3, 3)),
        box(Vec3(1.5, floor, -3.4), Vec3(1.65, 1.3, 3)),
        box(Vec3(-1.65, 1.3, -3.4), Vec3(1.65, 1.5, 3)),
        // Under the window, and the window.
        box(Vec3(-1.5, floor, -3.4), Vec3(1.5, -0.1, -3.25)),
        box(Vec3(-1.5, -0.1, -3.36), Vec3(1.5, 1.3, -3.29)),
        nose, ramp,
        box(Vec3(-0.55, floor, -2.7), Vec3(0.55, -0.05, -2.4)),
        box(Vec3(-2.75, -0.62, -1.2), Vec3(-1.75, 0.3, 3.2)), box(Vec3(1.75, -0.62, -1.2), Vec3(2.75, 0.3, 3.2)),
        box(Vec3(-2.4, ground, -2.6), Vec3(-2.1, -1.45, 2.8)), box(Vec3(2.1, ground, -2.6), Vec3(2.4, -1.45, 2.8)),
    ]

    private static let nose = corners(Vec3(-1.65, -1.2, -3.4), Vec3(1.65, -0.1, -3.4), Vec3(-0.75, -1.0, -4.9), Vec3(0.75, -0.55, -4.9))
    private static let ramp = corners(Vec3(-1.3, -1.2, 2.95), Vec3(1.3, floor, 2.95), Vec3(-1.3, ground, 4.7), Vec3(1.3, ground + 0.04, 4.7))

    private static func box(_ lo: Vec3, _ hi: Vec3) -> [Vec3] { corners(lo, Vec3(hi.x, hi.y, lo.z), Vec3(lo.x, lo.y, hi.z), hi) }
    /// Between two upright rectangles.
    private static func corners(_ a: Vec3, _ b: Vec3, _ c: Vec3, _ d: Vec3) -> [Vec3] {
        [a, Vec3(b.x, a.y, a.z), b, Vec3(a.x, b.y, a.z), c, Vec3(d.x, c.y, c.z), d, Vec3(c.x, d.y, c.z)]
    }

    /// What is drawn besides the painted hull, which is the node's own mesh.
    public enum Piece: CaseIterable, Sendable { case dark, glass, glow, flame }

    public static let paint: MeshData = {
        var m = Shape()
        for s in [-1, 1] as [Float] {
            // The walls lean in to the roof outside, and are upright inside.
            m.solid([Vec3(1.5 * s, -1.2, -3.4), Vec3(1.72 * s, -1.05, -3.4), Vec3(1.72 * s, 1.0, -3.4), Vec3(1.5 * s, 1.3, -3.4),
                     Vec3(1.5 * s, -1.2, 3), Vec3(1.72 * s, -1.05, 3), Vec3(1.72 * s, 1.0, 3), Vec3(1.5 * s, 1.3, 3)])
            m.solid([Vec3(1.5 * s, 1.3, -3.4), Vec3(1.5 * s, 1.31, -3.4), Vec3(1.35 * s, 1.52, -3.4), Vec3(1.35 * s, 1.3, -3.4),
                     Vec3(1.5 * s, 1.3, 3), Vec3(1.5 * s, 1.31, 3), Vec3(1.35 * s, 1.52, 3), Vec3(1.35 * s, 1.3, 3)])
            // An arm to each engine, and the fin on it.
            m.solid(box(Vec3(min(1.7 * s, 2 * s), -0.35, 0.2), Vec3(max(1.7 * s, 2 * s), 0.0, 2.2)))
            m.solid([Vec3(2.2 * s, 0.25, 1.6), Vec3(2.3 * s, 0.25, 1.6), Vec3(2.62 * s, 1.35, 2.75), Vec3(2.54 * s, 1.35, 2.75),
                     Vec3(2.2 * s, 0.25, 3.0), Vec3(2.3 * s, 0.25, 3.0), Vec3(2.62 * s, 1.35, 3.25), Vec3(2.54 * s, 1.35, 3.25)])
            let x = 2.25 * s, y: Float = -0.16
            m.tube(Vec3(x, y, -1.35), 0.24, Vec3(x, y, -0.7), 0.47)
            m.tube(Vec3(x, y, -0.7), 0.47, Vec3(x, y, 2.5), 0.47)
            m.tube(Vec3(x, y, 2.5), 0.47, Vec3(x, y, 3.0), 0.36)
        }
        m.solid(box(Vec3(-1.35, 1.3, -3.4), Vec3(1.35, 1.52, 3)))
        m.solid(nose)
        // Over the window, and what holds it.
        m.solid([Vec3(-1.5, 1.12, -3.4), Vec3(1.5, 1.12, -3.4), Vec3(1.35, 1.52, -3.4), Vec3(-1.35, 1.52, -3.4),
                 Vec3(-1.45, 1.12, -3.75), Vec3(1.45, 1.12, -3.75), Vec3(1.25, 1.36, -3.75), Vec3(-1.25, 1.36, -3.75)])
        m.solid(box(Vec3(-1.5, floor, -3.4), Vec3(1.5, -0.1, -3.25)))
        return m.mesh
    }()

    public static func mesh(_ piece: Piece) -> MeshData {
        var m = Shape()
        switch piece {
        case .dark:
            m.solid(box(Vec3(-1.5, -1.2, -3.35), Vec3(1.5, floor, 2.97)))
            m.solid(ramp)
            for k in 0..<5 { // treads
                let z = 3.2 + 0.3 * Float(k), y = floor - 0.04 - (z - 2.95) * 0.32
                m.solid(box(Vec3(-1.2, y, z), Vec3(1.2, y + 0.035, z + 0.05)))
            }
            // The helm: a stand, its desk leaning to the pilot, a yoke.
            m.solid(box(Vec3(-0.35, floor, -2.66), Vec3(0.35, -0.2, -2.45)))
            m.solid([Vec3(-0.55, -0.2, -2.72), Vec3(0.55, -0.2, -2.72), Vec3(0.55, 0.02, -2.72), Vec3(-0.55, 0.02, -2.72),
                     Vec3(-0.55, -0.24, -2.36), Vec3(0.55, -0.24, -2.36), Vec3(0.55, -0.14, -2.36), Vec3(-0.55, -0.14, -2.36)])
            m.tube(Vec3(0, -0.08, -2.5), 0.03, Vec3(0, 0.1, -2.3), 0.03)
            m.tube(Vec3(-0.22, 0.1, -2.3), 0.025, Vec3(0.22, 0.1, -2.3), 0.025)
            for s in [-1, 1] as [Float] {
                m.solid(box(Vec3(2.25 * s - 0.15, ground, -2.6), Vec3(2.25 * s + 0.15, -1.45, 2.8)))
                for z in [-1.0, 2.1] as [Float] { m.tube(Vec3(2.25 * s, -1.47, z), 0.06, Vec3(2.25 * s, -0.5, z), 0.08) }
                m.tube(Vec3(2.25 * s, -1.47, -1.6), 0.05, Vec3(1.65 * s, -1.0, -1.6), 0.05)
                // Nozzles, open to the back.
                m.tube(Vec3(2.25 * s, -0.16, 2.98), 0.33, Vec3(2.25 * s, -0.16, 3.3), 0.40, open: true)
                m.tube(Vec3(2.25 * s, -0.16, -1.42), 0.16, Vec3(2.25 * s, -0.16, -1.33), 0.23)
                // The window's side posts.
                m.solid(box(Vec3(min(1.5 * s, 1.42 * s), -0.1, -3.4), Vec3(max(1.5 * s, 1.42 * s), 1.3, -3.25)))
            }
            for at in lifters { m.tube(at + Vec3(0, 0.06, 0), 0.2, at - Vec3(0, 0.08, 0), 0.24, open: true) }
        case .glass:
            m.solid(box(Vec3(-1.42, -0.1, -3.345), Vec3(1.42, 1.3, -3.325)))
        case .glow:
            m.solid(box(Vec3(-0.12, 1.27, -2.2), Vec3(0.12, 1.3, 2.4)))
            m.solid([Vec3(-0.45, -0.005, -2.69), Vec3(0.45, -0.005, -2.69), Vec3(0.45, 0.025, -2.69), Vec3(-0.45, 0.025, -2.69),
                     Vec3(-0.45, -0.115, -2.45), Vec3(0.45, -0.115, -2.45), Vec3(0.45, -0.10, -2.45), Vec3(-0.45, -0.10, -2.45)])
            for s in [-1, 1] as [Float] { m.solid(box(Vec3(0.6 * s - 0.09, -0.86, -4.93), Vec3(0.6 * s + 0.09, -0.74, -4.88))) }
        case .flame:
            // One metre along +Z, for each engine to stretch.
            m.tube(Vec3(0, 0, 0), 0.30, Vec3(0, 0, 0.18), 0.34)
            m.tube(Vec3(0, 0, 0.18), 0.34, Vec3(0, 0, 1), 0.02)
        }
        return m.mesh
    }

    /// Flat faces and round tubes.
    private struct Shape {
        var mesh = MeshData(positions: [], normals: [], uvs: [], indices: [])

        mutating func face(_ p: [Vec3], _ n: [Vec3]) {
            let base = UInt32(mesh.positions.count)
            mesh.positions += p
            mesh.normals += n
            mesh.uvs += [SIMD2(0, 0), SIMD2(1, 0), SIMD2(1, 1), SIMD2(0, 1)].prefix(p.count)
            for k in 1..<UInt32(p.count - 1) { mesh.indices += [base, base + k, base + k + 1] }
        }

        /// Eight points: a face's four in turn, then the opposite's.
        mutating func solid(_ p: [Vec3]) {
            let middle = p.reduce(Vec3.zero, +) * (1 / Float(p.count))
            for f in [[0, 1, 2, 3], [4, 5, 6, 7], [0, 1, 5, 4], [1, 2, 6, 5], [2, 3, 7, 6], [3, 0, 4, 7]] {
                var q = f.map { p[$0] }
                var n = (q[2] - q[0]).cross(q[3] - q[1])
                guard n.length > 1e-6 else { continue }
                if n.dot((q[0] + q[2]) * 0.5 - middle) < 0 {
                    q.reverse()
                    n = -n
                }
                face(q, [Vec3](repeating: n.normalized, count: 4))
            }
        }

        /// From `a` to `b`, with its ends closed; `open` is a mouth at `b` to look into.
        mutating func tube(_ a: Vec3, _ ra: Float, _ b: Vec3, _ rb: Float, open: Bool = false) {
            let sides = 20, way = (b - a).normalized
            let u = way.cross(abs(way.y) < 0.9 ? Vec3(0, 1, 0) : Vec3(1, 0, 0)).normalized, v = way.cross(u)
            let slope = (ra - rb) / max((b - a).length, 1e-4)
            func out(_ k: Int) -> Vec3 {
                let t = 2 * Float.pi * Float(k) / Float(sides)
                return u * cosf(t) + v * sinf(t)
            }
            for k in 0..<sides {
                let p = out(k), q = out(k + 1)
                let np = (p + way * slope).normalized, nq = (q + way * slope).normalized
                face([a + p * ra, a + q * ra, b + q * rb, b + p * rb], [np, nq, nq, np])
                face([a, a + q * ra, a + p * ra], [-way, -way, -way])
                if open {
                    // Its inside, down to a floor.
                    let inner = rb * 0.86, deep = b - way * ((b - a).length * 0.7)
                    face([b + p * rb, b + q * rb, b + q * inner, b + p * inner], [way, way, way, way])
                    face([b + p * inner, b + q * inner, deep + q * inner, deep + p * inner], [-p, -q, -q, -p])
                    face([deep, deep + p * inner, deep + q * inner], [way, way, way])
                } else {
                    face([b, b + p * rb, b + q * rb], [way, way, way])
                }
            }
        }
    }
}

#if canImport(Glibc)
import Glibc
#elseif canImport(Darwin)
import Darwin
#endif
