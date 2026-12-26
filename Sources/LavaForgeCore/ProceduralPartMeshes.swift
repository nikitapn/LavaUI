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
        case "drill.core":      return makeCoreDrill(cs: cs)
        case "nav.vor":         return makeRadioBeacon(cs: cs)
        case "seismic.thumper": return makeThumper(cs: cs)
        case "well.head":       return makeWellhead(cs: cs)
        case "well.preventer":  return makePreventer(cs: cs)
        case "drill.mud":       return makeMudTank(cs: cs)
        case "oil.separator":   return makeSeparator(cs: cs)
        case "pipe.tank.large": return makeTankLarge(cs: cs)
        case "power.generator": return makeGenerator(cs: cs)
        case "power.battery":   return makeBattery(cs: cs)
        case "power.solar":     return makeSolarPanel(cs: cs)
        case "logic.float":     return makeFloat(cs: cs)
        case "prop.map_board":  return makeMapBoard(cs: cs)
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
                    indices += [a, b + 1, a + 1, a, b, b + 1]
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

    /// For the catalogue: a mast on four legs, and what stands and hangs in it.
    private static func makeCoreDrill(cs: Float) -> MeshData {
        var b = Builder()
        let middle: Float = 9.5, top: Float = 57
        func tube(_ from: Vec3, _ to: Vec3, _ a: Float, _ c: Float? = nil, _ sides: Int = 8) {
            b.addCylinder(from: from * cs, to: to * cs, radiusA: a * cs, radiusB: (c ?? a) * cs, sides: sides)
        }
        func box(_ lo: Vec3, _ hi: Vec3) { b.addBox(min: lo * cs, max: hi * cs) }
        func leg(_ corner: Int, _ y: Float) -> Vec3 {
            let wide = 9.0 - 7.2 * y / top
            return Vec3(middle + (corner == 0 || corner == 3 ? -wide : wide), y, middle + (corner < 2 ? -wide : wide))
        }
        for c in 0..<4 {
            let next = (c + 1) % 4
            tube(leg(c, 3), leg(c, top), 0.42, 0.3)
            for k in 0..<6 {
                let low = 12 + 7.5 * Float(k), high = low + 7.5
                tube(leg(c, low), leg(next, low), 0.2, nil, 6)
                tube(leg(c, low), leg(next, high), 0.14, nil, 6)
                tube(leg(next, low), leg(c, high), 0.14, nil, 6)
            }
        }
        box(Vec3(middle - 2.3, top - 0.4, middle - 2.3), Vec3(middle + 2.3, top + 0.4, middle + 2.3))
        tube(Vec3(middle, 3, middle), Vec3(middle, 7, middle), 2.4, nil, 20)
        tube(Vec3(middle, 7, middle), Vec3(middle, top, middle), 0.36)
        tube(Vec3(middle, 38, middle), Vec3(middle, 42, middle), 1.5, nil, 16)
        box(Vec3(2.5, 3, 1.5), Vec3(16.5, 9, 5.5))
        box(Vec3(2.5, 3, 14), Vec3(16.5, 7, 17.5))
        return b.finish()
    }

    /// Valves one on the other over the hole, and an arm to each side.
    private static func makeWellhead(cs: Float) -> MeshData {
        var b = Builder()
        let m: Float = 5
        func tube(_ from: Vec3, _ to: Vec3, _ a: Float, _ sides: Int = 20) {
            b.addCylinder(from: from * cs, to: to * cs, radiusA: a * cs, sides: sides)
        }
        for (lo, hi, wide) in [(0, 2.5, 4.6), (2.5, 3, 2.9), (2.6, 5, 1.3), (5, 5.5, 1.9), (8, 8.5, 1.9), (8.5, 9.4, 1.1), (9.4, 12, 0.8), (12, 12.4, 1.3), (12.4, 13.4, 0.9)] as [(Float, Float, Float)] {
            tube(Vec3(m, lo, m), Vec3(m, hi, m), wide)
        }
        b.addBox(min: Vec3(m - 1.7, 5.5, m - 1.5) * cs, max: Vec3(m + 1.7, 8, m + 1.5) * cs)
        for way: Float in [-1, 1] {
            tube(Vec3(m + way * 1.6, 7, m), Vec3(m + way * 5.4, 7, m), 0.5)
            tube(Vec3(m + way * 5.35, 7, m), Vec3(m + way * 5.5, 7, m), 0.55)
        }
        for (height, out, wide) in [(7, 3, 1.7), (10.6, 2, 1.2)] as [(Float, Float, Float)] {
            let middle = Vec3(m, height, m + out)
            tube(Vec3(m, height, m), middle, 0.28, 10)
            func at(_ i: Int) -> Vec3 { middle + Vec3(cos(Float(i) * .pi / 8), sin(Float(i) * .pi / 8), 0) * wide }
            for i in 0..<16 { tube(at(i), at(i + 1), 0.16, 8) }
            for i in 0..<4 { tube(middle, at(i * 4), 0.12, 6) }
        }
        return b.finish()
    }

    /// Bottles that hold the pressure to shut it with, and the lever.
    private static func makePreventer(cs: Float) -> MeshData {
        var b = Builder()
        func tube(_ from: Vec3, _ to: Vec3, _ a: Float, _ c: Float? = nil, _ sides: Int = 18) {
            b.addCylinder(from: from * cs, to: to * cs, radiusA: a * cs, radiusB: (c ?? a) * cs, sides: sides)
        }
        b.addBox(min: Vec3(-0.4, 0, -0.4) * cs, max: Vec3(7.4, 1.2, 4.4) * cs)
        b.addBox(min: Vec3(-0.3, 1.2, 3.6) * cs, max: Vec3(7.3, 6.2, 4.2) * cs)
        for i in 0..<4 {
            let x = 0.8 + 1.75 * Float(i)
            tube(Vec3(x, 1.2, 1.6), Vec3(x, 6, 1.6), 0.78)
            tube(Vec3(x, 6, 1.6), Vec3(x, 6.7, 1.6), 0.78, 0.25)
            tube(Vec3(x, 6.7, 1.6), Vec3(x, 7.2, 1.6), 0.2, nil, 8)
        }
        tube(Vec3(0.8, 7, 1.6), Vec3(6.05, 7, 1.6), 0.16, nil, 8)
        tube(Vec3(3.5, 4.5, 4.4), Vec3(3.5, 7.4, 5.2), 0.16, nil, 8)
        return b.finish()
    }

    /// Shapes that are all tubes and boxes, given in cells.
    private struct Shape {
        var b = Builder()
        let cs: Float
        mutating func tube(_ ax: Float, _ ay: Float, _ az: Float, _ bx: Float, _ by: Float, _ bz: Float, _ wide: Float, _ there: Float? = nil, _ sides: Int = 20) {
            b.addCylinder(from: Vec3(ax, ay, az) * cs, to: Vec3(bx, by, bz) * cs, radiusA: wide * cs, radiusB: (there ?? wide) * cs, sides: sides)
        }
        mutating func box(_ ax: Float, _ ay: Float, _ az: Float, _ bx: Float, _ by: Float, _ bz: Float) {
            b.addBox(min: Vec3(ax, ay, az) * cs, max: Vec3(bx, by, bz) * cs)
        }
    }

    private static func makeSeparator(cs: Float) -> MeshData {
        var s = Shape(cs: cs)
        s.box(-0.4, 0, -0.4, 17.5, 1.1, 6.4)
        s.box(3.8, 1.1, 1, 5.2, 3.6, 5)
        s.box(12.8, 1.1, 1, 14.2, 3.6, 5)
        s.tube(3, 5, 3, 15, 5, 3, 2.5, nil, 32)
        s.tube(1.9, 5, 3, 3, 5, 3, 1.5, 2.5, 32)
        s.tube(15, 5, 3, 16.1, 5, 3, 2.5, 1.5, 32)
        s.tube(-0.5, 5, 3, 2, 5, 3, 0.38)
        s.tube(14, 2, 3, 19.5, 2, 3, 0.38)
        s.tube(9, 2, 3, 9, 2, 6.5, 0.38)
        s.tube(5, 7, 3, 5, 8.4, 3, 0.8)
        s.tube(5, 8.4, 3, 5, 40, 3, 0.36)
        s.tube(5, 40, 3, 5, 41, 3, 0.4, 0.75)
        return s.b.finish()
    }

    private static func makeMudTank(cs: Float) -> MeshData {
        var s = Shape(cs: cs)
        s.box(-0.8, 0, 0.2, 21, 1, 7.8)
        s.box(-0.4, 1, -0.4, 20.4, 7.4, 0)
        s.box(-0.4, 1, 8, 20.4, 7.4, 8.4)
        for x: Float in [-0.4, 9.8, 20] { s.box(x, 1, -0.4, x + 0.4, 7.4, 8.4) }
        s.box(0, 1, 0, 20, 5.5, 8)
        s.box(14, 9.4, 0.8, 20, 10.4, 7.2)
        for z: Float in [2.6, 4, 5.4] { s.tube(18, 7.8, z, 31, 11.6, z, 0.5, nil, 8) }
        for z: Float in [2.6, 5.4] { s.tube(26, 10, z, 23, 0, z, 0.3, nil, 8) }
        s.tube(2, 8.4, 1.6, 2, 8.4, 6.4, 1, nil, 18)
        return s.b.finish()
    }

    /// A board on two legs.
    private static func makeMapBoard(cs: Float) -> MeshData {
        var s = Shape(cs: cs)
        for x: Float in [0.3, 6.7] {
            s.box(x - 0.2, -0.5, -0.2, x + 0.2, 8.2, 0.2)
            s.box(x - 0.25, -0.5, -0.5, x + 0.25, -0.2, 0.5)
        }
        s.box(-0.4, 2, 0.1, 7.4, 7.9, 0.42)
        s.box(-0.5, 7.8, 0.1, 7.5, 8.1, 0.5)
        s.box(-0.5, 1.8, 0.1, 7.5, 2.1, 0.5)
        s.box(-0.5, 2.1, 0.1, -0.3, 7.8, 0.5)
        s.box(7.3, 2.1, 0.1, 7.5, 7.8, 0.5)
        return s.b.finish()
    }

    /// A mast of three posts with a ring of aerials at the top.
    private static func makeRadioBeacon(cs: Float) -> MeshData {
        var s = Shape(cs: cs)
        let m: Float = 4
        s.box(-0.4, 0, -0.4, 8.4, 3.6, 8.4)
        s.box(1.4, 3.6, 5.9, 6.6, 7.4, 8)
        func post(_ i: Int) -> (Float, Float) {
            let a = Float(i % 3) * 2.0944
            return (m + 1.25 * cos(a), m + 1.25 * sin(a))
        }
        for i in 0..<3 {
            let a = post(i), b = post(i + 1)
            s.tube(a.0, 3.6, a.1, a.0, 45.6, a.1, 0.24, nil, 8)
            for k in 0..<14 {
                let y = 3.6 + 3 * Float(k)
                s.tube(a.0, y, a.1, b.0, y + 3, b.1, 0.12, nil, 6)
            }
        }
        s.tube(m, 45.4, m, m, 46, m, 4.4, nil, 40)
        s.tube(m, 46, m, m, 51.6, m, 1.3, 0.35, 24)
        for i in 0..<12 {
            let a = Float(i) * Float.pi / 6
            s.tube(m + 3.8 * cos(a), 46, m + 3.8 * sin(a), m + 3.8 * cos(a), 48, m + 3.8 * sin(a), 0.28, nil, 8)
        }
        return s.b.finish()
    }

    /// Four posts, and a weight that hangs between them.
    private static func makeThumper(cs: Float) -> MeshData {
        var s = Shape(cs: cs)
        let ends: [Float] = [1.6, 17.4]
        for x in ends {
            for z in ends { s.tube(x, 0, z, x, 40, z, 0.95) }
            for y: Float in [14, 27, 39] {
                s.tube(1.6, y, x, 17.4, y, x, 0.45, nil, 10)
                s.tube(x, y, 1.6, x, y, 17.4, 0.45, nil, 10)
            }
            for y: Float in [14.5, 27.5] {
                s.tube(x, y, 1.6, x, y + 11, 17.4, 0.28, nil, 8)
                s.tube(x, y, 17.4, x, y + 11, 1.6, 0.28, nil, 8)
            }
        }
        s.box(0.4, 39.6, 7.5, 18.6, 41.4, 11.5)
        s.box(7.5, 39.6, 0.4, 11.5, 41.4, 18.6)
        s.tube(9.5, 42.4, 8.8, 9.5, 42.4, 10.2, 1.9, nil, 28)
        s.tube(9.5, 32, 9.5, 9.5, 41, 9.5, 0.2, nil, 6)
        s.tube(9.5, 25.5, 9.5, 9.5, 32.7, 9.5, 4.3, nil, 36)
        s.box(4, 4, -0.2, 15, 9, 3.4)
        return s.b.finish()
    }

    private static func makeTankLarge(cs: Float) -> MeshData {
        var s = Shape(cs: cs)
        s.tube(9.5, -0.5, 9.5, 9.5, 0.1, 9.5, 9.8, nil, 48)
        s.tube(9.5, 0.1, 9.5, 9.5, 17.5, 9.5, 9.4, nil, 48)
        s.tube(9.5, 17.5, 9.5, 9.5, 19.2, 9.5, 9.4, 0.9, 48)
        for y: Float in [5.8, 11.6, 17.3] { s.tube(9.5, y, 9.5, 9.5, y + 0.25, 9.5, 9.52, nil, 48) }
        s.tube(9, 1, 2, 9, 1, -0.5, 0.38)
        s.tube(9, 1, 17, 9, 1, 19.5, 0.38)
        s.tube(2, 1, 9, -0.5, 1, 9, 0.38)
        s.tube(17, 1, 9, 19.5, 1, 9, 0.38)
        return s.b.finish()
    }

    private static func makeGenerator(cs: Float) -> MeshData {
        var s = Shape(cs: cs)
        s.box(-0.3, 0.1, 0.2, 17.3, 1.2, 6.8)
        s.tube(1.8, 4, 3.5, 6.4, 4, 3.5, 2.3, nil, 28)
        s.box(2.6, 1.2, 1.8, 6, 2.4, 5.2)
        s.box(7, 1.2, 1.9, 14, 6, 5.1)
        s.box(7.3, 6, 2.5, 13.7, 7, 4.5)
        s.box(15, 1.2, 0.7, 16.2, 7.6, 6.3)
        s.box(2.8, 6.1, 2.4, 5.8, 8.6, 4.6)
        s.tube(10, 7, 3.5, 10, 9.6, 3.5, 0.75)
        s.tube(10, 9.6, 3.5, 10, 10.4, 3.5, 0.38)
        s.tube(-0.5, 2, 3, 2.2, 2, 3, 0.38)
        return s.b.finish()
    }

    /// A cabinet with a terminal at each end of its top.
    private static func makeBattery(cs: Float) -> MeshData {
        var s = Shape(cs: cs)
        s.box(-0.45, 0, -0.4, 3.45, 0.9, 1.4)
        s.box(-0.35, 0.9, -0.3, 3.35, 4.4, 1.3)
        s.tube(0.3, 4.4, 0.5, 0.3, 5.1, 0.5, 0.22, nil, 14)
        s.tube(2.7, 4.4, 0.5, 2.7, 5.1, 0.5, 0.22, nil, 14)
        return s.b.finish()
    }

    /// Flat, as it lies at night.
    private static func makeSolarPanel(cs: Float) -> MeshData {
        var s = Shape(cs: cs)
        s.box(5.6, 0, 5.6, 12.4, 2.1, 12.4)
        s.tube(9, 2.1, 9, 9, 9, 9, 0.75, 0.55, 20)
        s.box(1, 10.4, 4, 17, 10.75, 14)
        return s.b.finish()
    }

    /// A rod with a ring that swims on it.
    private static func makeFloat(cs: Float) -> MeshData {
        var b = Builder()
        for (lo, hi, radius, sides) in [(0.5, 0.7, 0.42, 16), (0.5, 6.2, 0.07, 10), (3.1, 3.7, 0.36, 16), (5.9, 6.45, 0.2, 12)] as [(Float, Float, Float, Int)] {
            b.addCylinder(from: Vec3(0, lo * cs, 0), to: Vec3(0, hi * cs, 0), radiusA: radius * cs, sides: sides)
        }
        return b.finish()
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
