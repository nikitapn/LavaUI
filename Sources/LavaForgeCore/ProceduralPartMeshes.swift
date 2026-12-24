#if canImport(Glibc)
import Glibc
#elseif canImport(Darwin)
import Darwin
#endif

import LavaForgeMath

/// Procedural parametric `MeshData` generators for built-in build-system parts.
///
/// Coordinate convention:
/// - Cell `(0, 0, 0)` is centered at `(0, 0, 0)` and spans `[-cs/2, +cs/2]` on each axis.
/// - Cell `(ix, iy, iz)` is centered at `(ix * cs, iy * cs, iz * cs)`.
/// - Every generated mesh is counter-clockwise outward-wound and passes `MeshData.isValid`.
public enum ProceduralPartMeshes {
    /// Generate a procedural mesh by key (matching `PartMeshSource.procedural(key)`).
    public static func generate(_ key: String, cellSize cs: Float = kDefaultBuildCellSize) -> MeshData? {
        switch key {
        case "pipe.straight.1": return makeStraightPipe(cells: 1, cs: cs)
        case "pipe.straight.2": return makeStraightPipe(cells: 2, cs: cs)
        case "pipe.straight.4": return makeStraightPipe(cells: 4, cs: cs)
        case "pipe.elbow90":    return makeElbow90(cs: cs)
        case "pipe.tee":        return makeTee(cs: cs)
        case "pipe.cross":      return makeCross(cs: cs)
        case "pipe.valve":      return makeValve(cs: cs)
        case "pipe.pump":       return makePump(cs: cs)
        case "pipe.intake":     return makeIntake(cs: cs)
        case "pipe.outlet":     return makeOutlet(cs: cs)
        case "pipe.tank.small": return makeTankSmall(cs: cs)
        case "struct.foundation": return makeFoundation(cs: cs)
        case "struct.cement.1": return makeBoxes([CellBox(.zero, Cell3(3, 3, 3))], cs: cs)
        case "struct.cement.2": return makeBoxes([CellBox(.zero, Cell3(7, 11, 3))], cs: cs)
        case "struct.cement.4": return makeBoxes([CellBox(.zero, Cell3(15, 19, 3))], cs: cs)
        case "struct.gate.sluice": return makeBoxes(PartCatalog.default["struct.gate.sluice"]?.solids ?? [], cs: cs)
        case "struct.gate.sluice.panel": return makeSluicePanel(cs: cs)
        case "logic.plc":       return makePLCCabinet(cs: cs)
        case "logic.plc.led":   return makePLCStatusLed(cs: cs)
        case "logic.hmi":       return makeHMIHousing(cs: cs)
        case "logic.hmi.screen": return makeHMIScreenQuad(cs: cs)
        case "prop.gauge":      return makeGauge(cs: cs)
        case "prop.bracket":    return makeBracket(cs: cs)
        default:                return nil
        }
    }

    // MARK: - Low-Level Mesh Builder

    private struct Builder {
        var positions: [Vec3] = []
        var normals: [Vec3] = []
        var uvs: [SIMD2<Float>] = []
        var indices: [UInt32] = []

        mutating func addBox(min lo: Vec3, max hi: Vec3) {
            let center = (lo + hi) * 0.5
            let half = (hi - lo) * 0.5
            let faces: [(n: Vec3, u: Vec3, v: Vec3, hn: Float, hu: Float, hv: Float)] = [
                (Vec3(0, 0, 1),  Vec3(1, 0, 0),  Vec3(0, 1, 0),  half.z, half.x, half.y),
                (Vec3(0, 0, -1), Vec3(-1, 0, 0), Vec3(0, 1, 0),  half.z, half.x, half.y),
                (Vec3(1, 0, 0),  Vec3(0, 0, -1), Vec3(0, 1, 0),  half.x, half.z, half.y),
                (Vec3(-1, 0, 0), Vec3(0, 0, 1),  Vec3(0, 1, 0),  half.x, half.z, half.y),
                (Vec3(0, 1, 0),  Vec3(1, 0, 0),  Vec3(0, 0, -1), half.y, half.x, half.z),
                (Vec3(0, -1, 0), Vec3(1, 0, 0),  Vec3(0, 0, 1),  half.y, half.x, half.z),
            ]
            for f in faces {
                let base = UInt32(positions.count)
                for (su, sv) in [(Float(-1), Float(-1)), (1, -1), (1, 1), (-1, 1)] {
                    positions.append(center + f.n * f.hn + f.u * (su * f.hu) + f.v * (sv * f.hv))
                    normals.append(f.n)
                    uvs.append(SIMD2((su + 1) * 0.5, (1 - sv) * 0.5))
                }
                indices += [base, base + 1, base + 2, base, base + 2, base + 3]
            }
        }

        /// Add a capped cylinder from `a` to `b` with radius `r0` at `a` and `r1` at `b`.
        mutating func addCylinder(
            from a: Vec3, to b: Vec3,
            radiusA r0: Float, radiusB r1: Float? = nil,
            sides: Int = 16, capA: Bool = true, capB: Bool = true
        ) {
            let rb = r1 ?? r0
            let axis = b - a
            let len = axis.length
            guard len > 1e-6 else { return }
            let dir = axis / len
            let ref = abs(dir.y) < 0.9 ? Vec3(0, 1, 0) : Vec3(1, 0, 0)
            let u = ref.cross(dir).normalized
            let v = dir.cross(u).normalized

            let base = UInt32(positions.count)
            let slope = (r0 - rb) / len
            for i in 0...sides {
                let t = Float(i) / Float(sides)
                let ang = t * 2.0 * .pi
                let c = cosf(ang), s = sinf(ang)
                let radial = u * c + v * s
                let n = (radial + dir * slope).normalized
                positions.append(a + radial * r0)
                normals.append(n)
                uvs.append(SIMD2(t, 0))
                positions.append(b + radial * rb)
                normals.append(n)
                uvs.append(SIMD2(t, 1))
            }
            for i in 0..<UInt32(sides) {
                let p0 = base + i * 2
                let p1 = p0 + 1
                let p2 = p0 + 2
                let p3 = p0 + 3
                // u × v = dir, so around +dir CCW seen from outside is (p0, p2, p3) & (p0, p3, p1)
                indices += [p0, p2, p3, p0, p3, p1]
            }

            if capA && r0 > 1e-6 {
                let centerIdx = UInt32(positions.count)
                positions.append(a)
                normals.append(-dir)
                uvs.append(SIMD2(0.5, 0.5))
                let ringBase = UInt32(positions.count)
                for i in 0..<sides {
                    let ang = Float(i) / Float(sides) * 2.0 * .pi
                    let radial = u * cosf(ang) + v * sinf(ang)
                    positions.append(a + radial * r0)
                    normals.append(-dir)
                    uvs.append(SIMD2(0.5 + 0.5 * cosf(ang), 0.5 + 0.5 * sinf(ang)))
                }
                for i in 0..<UInt32(sides) {
                    let next = (i + 1) % UInt32(sides)
                    indices += [centerIdx, ringBase + next, ringBase + i]
                }
            }
            if capB && rb > 1e-6 {
                let centerIdx = UInt32(positions.count)
                positions.append(b)
                normals.append(dir)
                uvs.append(SIMD2(0.5, 0.5))
                let ringBase = UInt32(positions.count)
                for i in 0..<sides {
                    let ang = Float(i) / Float(sides) * 2.0 * .pi
                    let radial = u * cosf(ang) + v * sinf(ang)
                    positions.append(b + radial * rb)
                    normals.append(dir)
                    uvs.append(SIMD2(0.5 + 0.5 * cosf(ang), 0.5 + 0.5 * sinf(ang)))
                }
                for i in 0..<UInt32(sides) {
                    let next = (i + 1) % UInt32(sides)
                    indices += [centerIdx, ringBase + i, ringBase + next]
                }
            }
        }

        /// Add a flanged pipe end ring at `pos` pointing outward along `outDir`.
        mutating func addFlange(at pos: Vec3, outDir: Vec3, pipeRadius: Float, cs: Float) {
            let thickness = cs * 0.09
            let flangeR = min(cs * 0.49, pipeRadius * 1.28)
            addCylinder(
                from: pos - outDir * thickness,
                to: pos,
                radiusA: flangeR,
                sides: 16
            )
        }

        /// Add a 90° quarter-torus elbow connecting `-Z` face to `+X` face inside cell `(0, 0, 0)`.
        mutating func addElbowTorus(pipeRadius: Float, cs: Float, arcSteps: Int = 10, sides: Int = 14) {
            let half = cs * 0.5
            // Center of curvature at (+half, 0, -half), radius R = half.
            // Angle theta goes from 0 (at (0, 0, -half), tangent +Z) to pi/2 (at (+half, 0, 0), tangent +X).
            let center = Vec3(half, 0, -half)
            let R = half
            let base = UInt32(positions.count)
            for s in 0...arcSteps {
                let u = Float(s) / Float(arcSteps)
                let theta = u * (.pi * 0.5)
                let ct = cosf(theta), st = sinf(theta)
                // Point on arc: center + (-cos(theta), 0, sin(theta)) * R
                let radialOut = Vec3(-ct, 0, st) // points from curvature center toward arc point
                let p = center + radialOut * R
                let up = Vec3(0, 1, 0)
                for j in 0...sides {
                    let v = Float(j) / Float(sides)
                    let phi = v * 2.0 * .pi
                    let n = (radialOut * cosf(phi) + up * sinf(phi)).normalized
                    positions.append(p + n * pipeRadius)
                    normals.append(n)
                    uvs.append(SIMD2(u, v))
                }
            }
            let ringStride = UInt32(sides + 1)
            for s in 0..<UInt32(arcSteps) {
                for j in 0..<UInt32(sides) {
                    let a = base + s * ringStride + j
                    let b = a + ringStride
                    indices += [a, a + 1, b + 1, a, b + 1, b]
                }
            }
        }

        func finish() -> MeshData {
            MeshData(positions: positions, normals: normals, uvs: uvs, indices: indices)
        }
    }

    // MARK: - Part Generators

    private static func makeStraightPipe(cells: Int, cs: Float) -> MeshData {
        var b = Builder()
        let half = cs * 0.5
        let r = cs * 0.38 // Ø0.19m outer for 0.25m cell
        let z0 = -half
        let z1 = Float(cells - 1) * cs + half
        b.addCylinder(from: Vec3(0, 0, z0), to: Vec3(0, 0, z1), radiusA: r)
        b.addFlange(at: Vec3(0, 0, z0), outDir: Vec3(0, 0, -1), pipeRadius: r, cs: cs)
        b.addFlange(at: Vec3(0, 0, z1), outDir: Vec3(0, 0, 1), pipeRadius: r, cs: cs)
        return b.finish()
    }

    private static func makeElbow90(cs: Float) -> MeshData {
        var b = Builder()
        let half = cs * 0.5
        let r = cs * 0.38
        b.addElbowTorus(pipeRadius: r, cs: cs)
        b.addFlange(at: Vec3(0, 0, -half), outDir: Vec3(0, 0, -1), pipeRadius: r, cs: cs)
        b.addFlange(at: Vec3(half, 0, 0), outDir: Vec3(1, 0, 0), pipeRadius: r, cs: cs)
        return b.finish()
    }

    private static func makeTee(cs: Float) -> MeshData {
        var b = Builder()
        let half = cs * 0.5
        let r = cs * 0.38
        b.addCylinder(from: Vec3(0, 0, -half), to: Vec3(0, 0, half), radiusA: r)
        b.addCylinder(from: Vec3(0, 0, 0), to: Vec3(half, 0, 0), radiusA: r)
        b.addFlange(at: Vec3(0, 0, -half), outDir: Vec3(0, 0, -1), pipeRadius: r, cs: cs)
        b.addFlange(at: Vec3(0, 0, half), outDir: Vec3(0, 0, 1), pipeRadius: r, cs: cs)
        b.addFlange(at: Vec3(half, 0, 0), outDir: Vec3(1, 0, 0), pipeRadius: r, cs: cs)
        return b.finish()
    }

    private static func makeCross(cs: Float) -> MeshData {
        var b = Builder()
        let half = cs * 0.5
        let r = cs * 0.38
        b.addCylinder(from: Vec3(0, 0, -half), to: Vec3(0, 0, half), radiusA: r)
        b.addCylinder(from: Vec3(-half, 0, 0), to: Vec3(half, 0, 0), radiusA: r)
        b.addFlange(at: Vec3(0, 0, -half), outDir: Vec3(0, 0, -1), pipeRadius: r, cs: cs)
        b.addFlange(at: Vec3(0, 0, half), outDir: Vec3(0, 0, 1), pipeRadius: r, cs: cs)
        b.addFlange(at: Vec3(half, 0, 0), outDir: Vec3(1, 0, 0), pipeRadius: r, cs: cs)
        b.addFlange(at: Vec3(-half, 0, 0), outDir: Vec3(-1, 0, 0), pipeRadius: r, cs: cs)
        return b.finish()
    }

    private static func makeValve(cs: Float) -> MeshData {
        var b = Builder()
        let half = cs * 0.5
        let r = cs * 0.38
        // Pipe body + flanges
        b.addCylinder(from: Vec3(0, 0, -half), to: Vec3(0, 0, half), radiusA: r)
        b.addFlange(at: Vec3(0, 0, -half), outDir: Vec3(0, 0, -1), pipeRadius: r, cs: cs)
        b.addFlange(at: Vec3(0, 0, half), outDir: Vec3(0, 0, 1), pipeRadius: r, cs: cs)
        // Central valve bonnet & stem + handwheel on +Y
        b.addBox(min: Vec3(-cs * 0.28, -cs * 0.28, -cs * 0.22), max: Vec3(cs * 0.28, cs * 0.32, cs * 0.22))
        b.addCylinder(from: Vec3(0, cs * 0.30, 0), to: Vec3(0, cs * 0.48, 0), radiusA: cs * 0.08, sides: 10)
        b.addCylinder(from: Vec3(0, cs * 0.44, 0), to: Vec3(0, cs * 0.50, 0), radiusA: cs * 0.36, sides: 14)
        return b.finish()
    }

    private static func makePump(cs: Float) -> MeshData {
        var b = Builder()
        let half = cs * 0.5
        let r = cs * 0.38
        // Footprint: x in [0, 1], y in [0, 1], z in [0, 2]
        // Base skid plate spanning the 2×3 footprint bottom
        b.addBox(
            min: Vec3(-half + cs * 0.05, -half, -half + cs * 0.05),
            max: Vec3(1.5 * cs - cs * 0.05, -half + cs * 0.22, 2.5 * cs - cs * 0.05)
        )
        // Inlet & outlet pipes at cell (0,0,0) -Z and (0,0,2) +Z
        b.addCylinder(from: Vec3(0, 0, -half), to: Vec3(0, 0, 2.5 * cs), radiusA: r)
        b.addFlange(at: Vec3(0, 0, -half), outDir: Vec3(0, 0, -1), pipeRadius: r, cs: cs)
        b.addFlange(at: Vec3(0, 0, 2.5 * cs), outDir: Vec3(0, 0, 1), pipeRadius: r, cs: cs)
        // Volute pump chamber centered around (0, 0.35*cs, cs)
        b.addCylinder(
            from: Vec3(0, 0.15 * cs, 0.35 * cs),
            to: Vec3(0, 0.15 * cs, 1.65 * cs),
            radiusA: cs * 0.52,
            sides: 18
        )
        // Electric motor housing next to volute in +X/+Y cells
        b.addCylinder(
            from: Vec3(0.95 * cs, 0.55 * cs, 0.15 * cs),
            to: Vec3(0.95 * cs, 0.55 * cs, 1.85 * cs),
            radiusA: cs * 0.48,
            sides: 16
        )
        // Top control junction box
        b.addBox(
            min: Vec3(0.55 * cs, 1.00 * cs, 0.55 * cs),
            max: Vec3(1.30 * cs, 1.42 * cs, 1.45 * cs)
        )
        // Flow-direction arrow on top of volute pointing from -Z (suction) to +Z (discharge)
        b.addCylinder(from: Vec3(0, 0.72 * cs, 0.45 * cs), to: Vec3(0, 0.72 * cs, 1.25 * cs), radiusA: cs * 0.08, sides: 8)
        b.addCylinder(from: Vec3(0, 0.72 * cs, 1.25 * cs), to: Vec3(0, 0.72 * cs, 1.65 * cs), radiusA: cs * 0.22, radiusB: cs * 0.01, sides: 8)
        return b.finish()
    }

    private static func makeIntake(cs: Float) -> MeshData {
        var b = Builder()
        let half = cs * 0.5
        let r = cs * 0.38
        // Footprint: (0,0,0) strainer basket, (0,0,1) pipe to +Z port
        b.addCylinder(from: Vec3(0, 0, 0.2 * cs), to: Vec3(0, 0, 1.5 * cs), radiusA: r)
        b.addFlange(at: Vec3(0, 0, 1.5 * cs), outDir: Vec3(0, 0, 1), pipeRadius: r, cs: cs)
        // Flared intake strainer bell at -Z end
        b.addCylinder(from: Vec3(0, 0, -half), to: Vec3(0, 0, 0.25 * cs), radiusA: cs * 0.48, radiusB: r, sides: 16)
        return b.finish()
    }

    private static func makeOutlet(cs: Float) -> MeshData {
        var b = Builder()
        let half = cs * 0.5
        let r = cs * 0.38
        // Footprint: (0,0,0) -Z port, (0,0,1) tapered discharge nozzle
        b.addCylinder(from: Vec3(0, 0, -half), to: Vec3(0, 0, 0.65 * cs), radiusA: r)
        b.addFlange(at: Vec3(0, 0, -half), outDir: Vec3(0, 0, -1), pipeRadius: r, cs: cs)
        b.addCylinder(from: Vec3(0, 0, 0.65 * cs), to: Vec3(0, 0, 1.5 * cs), radiusA: r, radiusB: cs * 0.26, sides: 16)
        return b.finish()
    }

    private static func makeTankSmall(cs: Float) -> MeshData {
        var b = Builder()
        let half = cs * 0.5
        let r = cs * 0.38
        // Footprint: 4×6×4 => x,z in [-0.5*cs, 3.5*cs] (center 1.5*cs), y in [-0.5*cs, 5.5*cs]
        let cx = 1.5 * cs
        let cz = 1.5 * cs
        // Base platform
        b.addBox(
            min: Vec3(-half + cs * 0.08, -half, -half + cs * 0.08),
            max: Vec3(3.5 * cs - cs * 0.08, -half + cs * 0.28, 3.5 * cs - cs * 0.08)
        )
        // Main vertical cylindrical tank shell
        b.addCylinder(
            from: Vec3(cx, -half + cs * 0.25, cz),
            to: Vec3(cx, 5.25 * cs, cz),
            radiusA: 1.75 * cs,
            sides: 24
        )
        // Top rim collar
        b.addCylinder(
            from: Vec3(cx, 5.15 * cs, cz),
            to: Vec3(cx, 5.38 * cs, cz),
            radiusA: 1.85 * cs,
            sides: 24
        )
        // 4 bottom side port stubs + top vent port stub
        b.addCylinder(from: Vec3(cs, 0, -half), to: Vec3(cs, 0, cz), radiusA: r)
        b.addFlange(at: Vec3(cs, 0, -half), outDir: Vec3(0, 0, -1), pipeRadius: r, cs: cs)

        b.addCylinder(from: Vec3(cs, 0, cz), to: Vec3(cs, 0, 3.5 * cs), radiusA: r)
        b.addFlange(at: Vec3(cs, 0, 3.5 * cs), outDir: Vec3(0, 0, 1), pipeRadius: r, cs: cs)

        b.addCylinder(from: Vec3(-half, 0, cs), to: Vec3(cx, 0, cs), radiusA: r)
        b.addFlange(at: Vec3(-half, 0, cs), outDir: Vec3(-1, 0, 0), pipeRadius: r, cs: cs)

        b.addCylinder(from: Vec3(cx, 0, cs), to: Vec3(3.5 * cs, 0, cs), radiusA: r)
        b.addFlange(at: Vec3(3.5 * cs, 0, cs), outDir: Vec3(1, 0, 0), pipeRadius: r, cs: cs)

        b.addCylinder(from: Vec3(cs, 5.0 * cs, cs), to: Vec3(cs, 5.5 * cs, cs), radiusA: r)
        b.addFlange(at: Vec3(cs, 5.5 * cs, cs), outDir: Vec3(0, 1, 0), pipeRadius: r, cs: cs)

        return b.finish()
    }

    private static func makeFoundation(cs: Float) -> MeshData {
        var b = Builder()
        let half = cs * 0.5
        // 4×1×4 concrete/steel slab with subtle top edge inset
        b.addBox(
            min: Vec3(-half, -half, -half),
            max: Vec3(3.5 * cs, half * 0.85, 3.5 * cs)
        )
        b.addBox(
            min: Vec3(-half + cs * 0.06, half * 0.85, -half + cs * 0.06),
            max: Vec3(3.5 * cs - cs * 0.06, half, 3.5 * cs - cs * 0.06)
        )
        return b.finish()
    }

    /// A unit of cable: 1 thick in radius and 1 long up +Y, to be scaled.
    public static func cable() -> MeshData? {
        var b = Builder()
        b.addCylinder(from: Vec3(0, 0, 0), to: Vec3(0, 1, 0), radiusA: 1, sides: 6, capA: false, capB: false)
        return b.finish()
    }

    /// Boards with gaps between them, in a frame of beams. About its middle.
    static func crate(side: Float) -> MeshData {
        var b = Builder()
        let h = side / 2, beam = side * 0.13, back = side * 0.035, gap = side * 0.012
        func box(_ axis: Int, _ a: Vec3, _ c: Vec3) {
            // Given with the side's outward way along Z.
            func turn(_ v: Vec3) -> Vec3 { axis == 0 ? v : axis == 1 ? Vec3(v.z, v.x, v.y) : Vec3(v.y, v.z, v.x) }
            let p = turn(a), q = turn(c)
            b.addBox(min: Vec3(min(p.x, q.x), min(p.y, q.y), min(p.z, q.z)), max: Vec3(max(p.x, q.x), max(p.y, q.y), max(p.z, q.z)))
        }
        // Dark inside, seen between the boards.
        let inner = h - back - side * 0.03
        b.addBox(min: Vec3(repeating: -inner), max: Vec3(repeating: inner))
        for axis in 0..<3 {
            for s in [-1, 1] as [Float] {
                for t in [-1, 1] as [Float] {
                    // The beams along each edge, once.
                    box(axis, Vec3(s * h, t * h, -h), Vec3(s * (h - beam), t * (h - beam), h))
                }
                let boards = 4, wide = (side - 2 * beam) / Float(boards)
                for k in 0..<boards {
                    let x = -h + beam + wide * Float(k)
                    box(axis, Vec3(x + gap / 2, -h + beam, s * (h - back)), Vec3(x + wide - gap / 2, h - beam, s * (inner - 0.001)))
                }
            }
        }
        return b.finish()
    }

    /// Boxes of cells, as they are: walls meet without a seam.
    private static func makeBoxes(_ boxes: [CellBox], cs: Float) -> MeshData {
        var b = Builder()
        for box in boxes {
            let (lo, hi) = corners(box, cs: cs)
            b.addBox(min: lo, max: hi)
        }
        return b.finish()
    }

    private static func corners(_ box: CellBox, cs: Float) -> (Vec3, Vec3) {
        (Vec3(Float(box.lo.x) - 0.5, Float(box.lo.y) - 0.5, Float(box.lo.z) - 0.5) * cs,
         Vec3(Float(box.hi.x) + 0.5, Float(box.hi.y) + 0.5, Float(box.hi.z) + 0.5) * cs)
    }

    /// A steel plate with ribs across both faces, inside its cells.
    private static func makeSluicePanel(cs: Float) -> MeshData {
        var b = Builder()
        guard let panel = PartCatalog.default["struct.gate.sluice"]?.panel else { return b.finish() }
        let (lo, hi) = corners(panel.cells, cs: cs)
        let rib = cs * 0.45
        b.addBox(min: Vec3(lo.x, lo.y, lo.z + rib), max: Vec3(hi.x, hi.y, hi.z - rib))
        let ribs = 4
        for k in 0..<ribs {
            let y = lo.y + (hi.y - lo.y - rib) * Float(k) / Float(ribs - 1)
            b.addBox(min: Vec3(lo.x, y, lo.z), max: Vec3(hi.x, y + rib, lo.z + rib))
            b.addBox(min: Vec3(lo.x, y, hi.z - rib), max: Vec3(hi.x, y + rib, hi.z))
        }
        return b.finish()
    }

    private static func makePLCCabinet(cs: Float) -> MeshData {
        var b = Builder()
        let half = cs * 0.5
        // Main steel cabinet spanning 2x2x1 cells: X in [-0.5, 1.5], Y in [-0.5, 1.5], Z in [-0.5, 0.5]
        b.addBox(
            min: Vec3(-half + cs * 0.06, -half + cs * 0.04, -half + cs * 0.06),
            max: Vec3(1.5 * cs - cs * 0.06, 1.5 * cs - cs * 0.06, half - cs * 0.10)
        )
        // Front control faceplate / display bezel (+Z face)
        b.addBox(
            min: Vec3(-half + cs * 0.18, cs * 0.25, half - cs * 0.10),
            max: Vec3(1.5 * cs - cs * 0.18, 1.5 * cs - cs * 0.20, half - cs * 0.02)
        )
        // Lower I/O terminal strip (+Z face)
        b.addBox(
            min: Vec3(-half + cs * 0.16, -half + cs * 0.16, half - cs * 0.10),
            max: Vec3(1.5 * cs - cs * 0.16, cs * 0.12, half - cs * 0.03)
        )
        // Top DIN rail / antenna stub
        b.addCylinder(
            from: Vec3(1.15 * cs, 1.5 * cs - cs * 0.06, 0),
            to: Vec3(1.15 * cs, 1.5 * cs + cs * 0.35, 0),
            radiusA: cs * 0.04,
            sides: 8
        )
        return b.finish()
    }

    /// Emissive status LED bar mounted on the upper front bezel of `logic.plc`.
    private static func makePLCStatusLed(cs: Float) -> MeshData {
        var b = Builder()
        let half = cs * 0.5
        b.addBox(
            min: Vec3(-half + cs * 0.24, 1.5 * cs - cs * 0.36, half - cs * 0.02),
            max: Vec3(1.5 * cs - cs * 0.24, 1.5 * cs - cs * 0.24, half + cs * 0.04)
        )
        return b.finish()
    }

    /// Screen quad bounds in `logic.hmi` local space (shared by mesh generation & 3D UV ray-cast).
    public static func hmiScreenRect(cellSize cs: Float = kDefaultBuildCellSize) -> (
        minX: Float, maxX: Float, minY: Float, maxY: Float, z: Float
    ) {
        let half = cs * 0.5
        let inset = cs * 0.22
        return (
            minX: -half + inset,
            maxX: 3.5 * cs - inset,
            minY: -half + inset,
            maxY: 2.5 * cs - inset,
            z: half - cs * 0.04
        )
    }

    /// Industrial 4×3×1 HMI touchscreen bezel & enclosure.
    private static func makeHMIHousing(cs: Float) -> MeshData {
        var b = Builder()
        let half = cs * 0.5
        // Main rear chassis
        b.addBox(
            min: Vec3(-half + cs * 0.04, -half + cs * 0.04, -half + cs * 0.08),
            max: Vec3(3.5 * cs - cs * 0.04, 2.5 * cs - cs * 0.04, half - cs * 0.08)
        )
        // Raised front bezel frame around screen
        let s = hmiScreenRect(cellSize: cs)
        let fz0 = half - cs * 0.08
        let fz1 = half - cs * 0.02
        b.addBox(min: Vec3(-half + cs * 0.04, s.maxY, fz0), max: Vec3(3.5 * cs - cs * 0.04, 2.5 * cs - cs * 0.04, fz1))
        b.addBox(min: Vec3(-half + cs * 0.04, -half + cs * 0.04, fz0), max: Vec3(3.5 * cs - cs * 0.04, s.minY, fz1))
        b.addBox(min: Vec3(-half + cs * 0.04, s.minY, fz0), max: Vec3(s.minX, s.maxY, fz1))
        b.addBox(min: Vec3(s.maxX, s.minY, fz0), max: Vec3(3.5 * cs - cs * 0.04, s.maxY, fz1))
        // Top power conduit / terminal post
        b.addCylinder(
            from: Vec3(1.5 * cs, 2.5 * cs - cs * 0.04, 0),
            to: Vec3(1.5 * cs, 2.5 * cs + cs * 0.14, 0),
            radiusA: cs * 0.08,
            sides: 10
        )
        return b.finish()
    }

    /// Flat +Z screen quad with top-left UV (0, 0) matching Canvas pixel coordinates.
    private static func makeHMIScreenQuad(cs: Float) -> MeshData {
        let s = hmiScreenRect(cellSize: cs)
        let n = Vec3(0, 0, 1)
        let positions: [Vec3] = [
            Vec3(s.minX, s.minY, s.z),
            Vec3(s.maxX, s.minY, s.z),
            Vec3(s.maxX, s.maxY, s.z),
            Vec3(s.minX, s.maxY, s.z),
        ]
        let normals = [n, n, n, n]
        let uvs: [SIMD2<Float>] = [
            SIMD2(0, 1), // bottom-left -> v = 1
            SIMD2(1, 1), // bottom-right -> v = 1
            SIMD2(1, 0), // top-right -> v = 0
            SIMD2(0, 0), // top-left -> v = 0
        ]
        let indices: [UInt32] = [0, 1, 2, 0, 2, 3]
        return MeshData(positions: positions, normals: normals, uvs: uvs, indices: indices)
    }

    private static func makeGauge(cs: Float) -> MeshData {
        var b = Builder()
        let half = cs * 0.5
        // Pedestal + circular dial facing +Z
        b.addCylinder(from: Vec3(0, -half, 0), to: Vec3(0, -cs * 0.05, 0), radiusA: cs * 0.10, sides: 10)
        b.addCylinder(from: Vec3(0, cs * 0.14, -cs * 0.12), to: Vec3(0, cs * 0.14, cs * 0.12), radiusA: cs * 0.34, sides: 16)
        return b.finish()
    }

    private static func makeBracket(cs: Float) -> MeshData {
        var b = Builder()
        let half = cs * 0.5
        // Base plate + vertical stanchion + saddle cradle
        b.addBox(min: Vec3(-cs * 0.38, -half, -cs * 0.30), max: Vec3(cs * 0.38, -half + cs * 0.14, cs * 0.30))
        b.addBox(min: Vec3(-cs * 0.12, -half + cs * 0.14, -cs * 0.12), max: Vec3(cs * 0.12, cs * 0.18, cs * 0.12))
        b.addBox(min: Vec3(-cs * 0.42, cs * 0.10, -cs * 0.18), max: Vec3(cs * 0.42, cs * 0.24, cs * 0.18))
        return b.finish()
    }
}
