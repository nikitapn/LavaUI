import Foundation
import LavaForgeMath

/// Quantized material identity for greedy block merging.
/// Adjacent faces only merge when they share the exact same `BlockMaterialKey`.
public struct BlockMaterialKey: Hashable, Equatable, Sendable {
    public var materialId: UInt8
    public var r: UInt8
    public var g: UInt8
    public var b: UInt8
    public var a: UInt8
    public var metallic: UInt8
    public var roughness: UInt8

    public init(materialId: UInt8 = 0, color: [Float], metallic: Float, roughness: Float) {
        func q(_ v: Float) -> UInt8 { UInt8(max(0, min(255, Int((v * 255.0).rounded())))) }
        self.materialId = materialId
        self.r = q(color.count > 0 ? color[0] : 0.65)
        self.g = q(color.count > 1 ? color[1] : 0.65)
        self.b = q(color.count > 2 ? color[2] : 0.65)
        self.a = q(color.count > 3 ? color[3] : 1.0)
        self.metallic = q(metallic)
        self.roughness = q(roughness)
    }

    public var colorTuple: (Float, Float, Float, Float) {
        (Float(r) / 255.0, Float(g) / 255.0, Float(b) / 255.0, Float(a) / 255.0)
    }

    public var metallicFloat: Float { Float(metallic) / 255.0 }
    public var roughnessFloat: Float { Float(roughness) / 255.0 }
}

/// One merged mesh for a single material within a construct cluster.
public struct GreedyBlockBatch: Equatable, Sendable {
    public var material: BlockMaterialKey
    public var mesh: MeshData

    public init(material: BlockMaterialKey, mesh: MeshData) {
        self.material = material
        self.mesh = mesh
    }
}

/// Chunked greedy mesher for opaque box-solid structural blocks (`PartDef.isGreedyMeshable`).
///
/// - Culls all hidden interior faces between adjacent solid blocks (including
///   across cluster boundaries via a 1-cell neighbor halo).
/// - Merges coplanar faces of the same `BlockMaterialKey` into maximal quads.
/// - Emits vertex positions in construct-local meters relative to `originCell`
///   and planar UVs in construct-space meters so tiled textures stay seamless
///   across blocks of different sizes and across chunk boundaries.
public enum GreedyBlockMesher {
    /// Material key for a placed part (honoring per-instance `state.material` and `state.color`).
    public static func materialKey(of part: PlacedPart, def: PartDef) -> BlockMaterialKey {
        let mat = part.state?.material.flatMap(BuildMaterial.init(rawValue:)) ?? .concrete
        let color: [Float]
        if let custom = part.state?.color, custom.count == 4 {
            color = custom
        } else if part.state?.material != nil {
            color = mat.baseColor
        } else {
            color = def.defaultColor
        }
        let metallic = part.state?.material != nil ? mat.metallic : def.metallic
        let roughness = part.state?.material != nil ? mat.roughness : def.roughness
        return BlockMaterialKey(materialId: mat.rawValue, color: color, metallic: metallic, roughness: roughness)
    }

    /// Build greedy-merged per-material meshes for `parts` (typically one spatial
    /// cluster of `construct`).
    ///
    /// - Parameters:
    ///   - parts: Greedy-meshable parts to emit geometry for.
    ///   - construct: Owning construct (used to cull faces touching neighbor
    ///     greedy-meshable parts in adjacent clusters).
    ///   - excluding: Part instance IDs drawn separately (e.g. delete-hovered
    ///     parts), which must not occlude neighbor faces.
    ///   - originCell: Construct cell used as local `(0, 0, 0)` for emitted
    ///     vertex positions (matches `Construct.cellCenterInHost(originCell)`).
    ///   - catalog: Part catalog.
    public static func mesh(
        parts: [PlacedPart],
        in construct: Construct,
        excluding: Set<UInt32> = [],
        originCell: Cell3,
        catalog: PartCatalog
    ) -> [GreedyBlockBatch] {
        guard !parts.isEmpty else { return [] }

        // 1. Collect solid boxes of the cluster's parts and compute tight cell AABB.
        struct SolidEntry {
            var lo: Cell3
            var hi: Cell3
            var matIndex: UInt16
        }

        var materials: [BlockMaterialKey] = []
        var matToIndex: [BlockMaterialKey: UInt16] = [:]
        var entries: [SolidEntry] = []
        entries.reserveCapacity(parts.count)

        var minX = Int32.max, minY = Int32.max, minZ = Int32.max
        var maxX = Int32.min, maxY = Int32.min, maxZ = Int32.min

        for part in parts {
            guard !excluding.contains(part.id),
                  let def = catalog[part.partId],
                  def.isGreedyMeshable,
                  let solids = def.solids
            else { continue }
            let key = materialKey(of: part, def: def)
            guard key.a == 255 else { continue }
            let idx: UInt16
            if let existing = matToIndex[key] {
                idx = existing
            } else {
                // Index 0 = empty, 1 = neighbor halo only, 2+ = cluster materials.
                idx = UInt16(materials.count + 2)
                materials.append(key)
                matToIndex[key] = idx
            }
            for box in solids {
                let a = part.cell + part.rot.rotate(box.lo)
                let b = part.cell + part.rot.rotate(box.hi)
                let lo = Cell3(min(a.x, b.x), min(a.y, b.y), min(a.z, b.z))
                let hi = Cell3(max(a.x, b.x), max(a.y, b.y), max(a.z, b.z))
                entries.append(SolidEntry(lo: lo, hi: hi, matIndex: idx))
                if lo.x < minX { minX = lo.x }
                if lo.y < minY { minY = lo.y }
                if lo.z < minZ { minZ = lo.z }
                if hi.x > maxX { maxX = hi.x }
                if hi.y > maxY { maxY = hi.y }
                if hi.z > maxZ { maxZ = hi.z }
            }
        }

        guard !entries.isEmpty else { return [] }

        // Pad by 1 cell on every side for cross-cluster neighbor culling.
        let gx0 = minX - 1, gy0 = minY - 1, gz0 = minZ - 1
        let sx = Int(maxX - minX + 3)
        let sy = Int(maxY - minY + 3)
        let sz = Int(maxZ - minZ + 3)
        let strideY = sx * sz

        // 0 = empty, 1 = solid neighbor outside this cluster, >= 2 = material index in `materials`.
        var grid = [UInt16](repeating: 0, count: sx * sy * sz)

        // 2. Fill 1-cell neighbor halo from other greedy-meshable parts in `construct`.
        let clusterIds = Set(parts.map(\.id))
        let haloLo = Cell3(gx0, gy0, gz0)
        let haloHi = Cell3(maxX + 1, maxY + 1, maxZ + 1)
        for other in construct.parts {
            if clusterIds.contains(other.id) || excluding.contains(other.id) { continue }
            guard let def = catalog[other.partId],
                  def.isGreedyMeshable,
                  let solids = def.solids
            else { continue }
            let key = materialKey(of: other, def: def)
            guard key.a == 255 else { continue }
            for box in solids {
                let a = other.cell + other.rot.rotate(box.lo)
                let b = other.cell + other.rot.rotate(box.hi)
                let x0 = max(haloLo.x, min(a.x, b.x)), x1 = min(haloHi.x, max(a.x, b.x))
                if x0 > x1 { continue }
                let y0 = max(haloLo.y, min(a.y, b.y)), y1 = min(haloHi.y, max(a.y, b.y))
                if y0 > y1 { continue }
                let z0 = max(haloLo.z, min(a.z, b.z)), z1 = min(haloHi.z, max(a.z, b.z))
                if z0 > z1 { continue }
                for y in y0...y1 {
                    let yOff = Int(y - gy0) * strideY
                    for z in z0...z1 {
                        let zOff = yOff + Int(z - gz0) * sx
                        for x in x0...x1 {
                            grid[zOff + Int(x - gx0)] = 1
                        }
                    }
                }
            }
        }

        // 3. Fill cluster cells (overwrites halo if any overlap).
        for entry in entries {
            for y in entry.lo.y...entry.hi.y {
                let yOff = Int(y - gy0) * strideY
                for z in entry.lo.z...entry.hi.z {
                    let zOff = yOff + Int(z - gz0) * sx
                    for x in entry.lo.x...entry.hi.x {
                        grid[zOff + Int(x - gx0)] = entry.matIndex
                    }
                }
            }
        }

        // 4. Per-material mesh builders.
        struct MeshBuilder {
            var positions: [Vec3] = []
            var normals: [Vec3] = []
            var uvs: [SIMD2<Float>] = []
            var indices: [UInt32] = []
        }
        var builders = [MeshBuilder](repeating: MeshBuilder(), count: materials.count)
        let cs = construct.cellSize
        let ox = Float(originCell.x) + 0.5
        let oy = Float(originCell.y) + 0.5
        let oz = Float(originCell.z) + 0.5

        @inline(__always)
        func cellAt(_ x: Int, _ y: Int, _ z: Int) -> UInt16 {
            grid[y * strideY + z * sx + x]
        }

        @inline(__always)
        func emitQuad(
            matIdx: UInt16,
            p0: Vec3, p1: Vec3, p2: Vec3, p3: Vec3,
            normal: Vec3,
            uv0: SIMD2<Float>, uv1: SIMD2<Float>, uv2: SIMD2<Float>, uv3: SIMD2<Float>
        ) {
            let bi = Int(matIdx) - 2
            let base = UInt32(builders[bi].positions.count)
            builders[bi].positions.append(p0)
            builders[bi].positions.append(p1)
            builders[bi].positions.append(p2)
            builders[bi].positions.append(p3)
            builders[bi].normals.append(normal)
            builders[bi].normals.append(normal)
            builders[bi].normals.append(normal)
            builders[bi].normals.append(normal)
            builders[bi].uvs.append(uv0)
            builders[bi].uvs.append(uv1)
            builders[bi].uvs.append(uv2)
            builders[bi].uvs.append(uv3)
            builders[bi].indices.append(base)
            builders[bi].indices.append(base + 1)
            builders[bi].indices.append(base + 2)
            builders[bi].indices.append(base)
            builders[bi].indices.append(base + 2)
            builders[bi].indices.append(base + 3)
        }

        // 5. Run 2D greedy rectangle merging across all 6 cardinal face directions.
        // Interior cluster range in grid indices is 1...(s - 2).
        let nx = sx - 2, ny = sy - 2, nz = sz - 2

        func greedySlice(
            uCount: Int, vCount: Int,
            mask: inout [UInt16],
            emit: (UInt16, Int, Int, Int, Int) -> Void
        ) {
            for v in 0..<vCount {
                var u = 0
                while u < uCount {
                    let m = mask[v * uCount + u]
                    if m == 0 {
                        u += 1
                        continue
                    }
                    var w = 1
                    while u + w < uCount && mask[v * uCount + (u + w)] == m {
                        w += 1
                    }
                    var h = 1
                    outer: while v + h < vCount {
                        let row = (v + h) * uCount + u
                        for k in 0..<w {
                            if mask[row + k] != m { break outer }
                        }
                        h += 1
                    }
                    emit(m, u, v, w, h)
                    for dv in 0..<h {
                        let row = (v + dv) * uCount + u
                        for du in 0..<w {
                            mask[row + du] = 0
                        }
                    }
                    u += w
                }
            }
        }

        // +Z and -Z faces (slice along z, mask in u = x, v = y).
        var maskXY = [UInt16](repeating: 0, count: nx * ny)
        for z in 1...nz {
            let cz = Float(Int32(z) + gz0)
            // +Z face at z + 1
            for y in 0..<ny {
                for x in 0..<nx {
                    let m = cellAt(x + 1, y + 1, z)
                    maskXY[y * nx + x] = (m >= 2 && cellAt(x + 1, y + 1, z + 1) == 0) ? m : 0
                }
            }
            greedySlice(uCount: nx, vCount: ny, mask: &maskXY) { m, u, v, w, h in
                let x0 = Float(Int32(u + 1) + gx0), x1 = x0 + Float(w)
                let y0 = Float(Int32(v + 1) + gy0), y1 = y0 + Float(h)
                let zf = (cz + 1 - oz) * cs
                emitQuad(
                    matIdx: m,
                    p0: Vec3((x0 - ox) * cs, (y0 - oy) * cs, zf),
                    p1: Vec3((x1 - ox) * cs, (y0 - oy) * cs, zf),
                    p2: Vec3((x1 - ox) * cs, (y1 - oy) * cs, zf),
                    p3: Vec3((x0 - ox) * cs, (y1 - oy) * cs, zf),
                    normal: Vec3(0, 0, 1),
                    uv0: SIMD2(x0 * cs, y0 * cs), uv1: SIMD2(x1 * cs, y0 * cs),
                    uv2: SIMD2(x1 * cs, y1 * cs), uv3: SIMD2(x0 * cs, y1 * cs)
                )
            }

            // -Z face at z
            for y in 0..<ny {
                for x in 0..<nx {
                    let m = cellAt(x + 1, y + 1, z)
                    maskXY[y * nx + x] = (m >= 2 && cellAt(x + 1, y + 1, z - 1) == 0) ? m : 0
                }
            }
            greedySlice(uCount: nx, vCount: ny, mask: &maskXY) { m, u, v, w, h in
                let x0 = Float(Int32(u + 1) + gx0), x1 = x0 + Float(w)
                let y0 = Float(Int32(v + 1) + gy0), y1 = y0 + Float(h)
                let zf = (cz - oz) * cs
                emitQuad(
                    matIdx: m,
                    p0: Vec3((x1 - ox) * cs, (y0 - oy) * cs, zf),
                    p1: Vec3((x0 - ox) * cs, (y0 - oy) * cs, zf),
                    p2: Vec3((x0 - ox) * cs, (y1 - oy) * cs, zf),
                    p3: Vec3((x1 - ox) * cs, (y1 - oy) * cs, zf),
                    normal: Vec3(0, 0, -1),
                    uv0: SIMD2(x1 * cs, y0 * cs), uv1: SIMD2(x0 * cs, y0 * cs),
                    uv2: SIMD2(x0 * cs, y1 * cs), uv3: SIMD2(x1 * cs, y1 * cs)
                )
            }
        }

        // +X and -X faces (slice along x, mask in u = z, v = y).
        var maskZY = [UInt16](repeating: 0, count: nz * ny)
        for x in 1...nx {
            let cx = Float(Int32(x) + gx0)
            // +X face at x + 1
            for y in 0..<ny {
                for z in 0..<nz {
                    let m = cellAt(x, y + 1, z + 1)
                    maskZY[y * nz + z] = (m >= 2 && cellAt(x + 1, y + 1, z + 1) == 0) ? m : 0
                }
            }
            greedySlice(uCount: nz, vCount: ny, mask: &maskZY) { m, u, v, w, h in
                let z0 = Float(Int32(u + 1) + gz0), z1 = z0 + Float(w)
                let y0 = Float(Int32(v + 1) + gy0), y1 = y0 + Float(h)
                let xf = (cx + 1 - ox) * cs
                emitQuad(
                    matIdx: m,
                    p0: Vec3(xf, (y0 - oy) * cs, (z1 - oz) * cs),
                    p1: Vec3(xf, (y0 - oy) * cs, (z0 - oz) * cs),
                    p2: Vec3(xf, (y1 - oy) * cs, (z0 - oz) * cs),
                    p3: Vec3(xf, (y1 - oy) * cs, (z1 - oz) * cs),
                    normal: Vec3(1, 0, 0),
                    uv0: SIMD2(z1 * cs, y0 * cs), uv1: SIMD2(z0 * cs, y0 * cs),
                    uv2: SIMD2(z0 * cs, y1 * cs), uv3: SIMD2(z1 * cs, y1 * cs)
                )
            }

            // -X face at x
            for y in 0..<ny {
                for z in 0..<nz {
                    let m = cellAt(x, y + 1, z + 1)
                    maskZY[y * nz + z] = (m >= 2 && cellAt(x - 1, y + 1, z + 1) == 0) ? m : 0
                }
            }
            greedySlice(uCount: nz, vCount: ny, mask: &maskZY) { m, u, v, w, h in
                let z0 = Float(Int32(u + 1) + gz0), z1 = z0 + Float(w)
                let y0 = Float(Int32(v + 1) + gy0), y1 = y0 + Float(h)
                let xf = (cx - ox) * cs
                emitQuad(
                    matIdx: m,
                    p0: Vec3(xf, (y0 - oy) * cs, (z0 - oz) * cs),
                    p1: Vec3(xf, (y0 - oy) * cs, (z1 - oz) * cs),
                    p2: Vec3(xf, (y1 - oy) * cs, (z1 - oz) * cs),
                    p3: Vec3(xf, (y1 - oy) * cs, (z0 - oz) * cs),
                    normal: Vec3(-1, 0, 0),
                    uv0: SIMD2(z0 * cs, y0 * cs), uv1: SIMD2(z1 * cs, y0 * cs),
                    uv2: SIMD2(z1 * cs, y1 * cs), uv3: SIMD2(z0 * cs, y1 * cs)
                )
            }
        }

        // +Y and -Y faces (slice along y, mask in u = x, v = z).
        var maskXZ = [UInt16](repeating: 0, count: nx * nz)
        for y in 1...ny {
            let cy = Float(Int32(y) + gy0)
            // +Y face at y + 1
            for z in 0..<nz {
                for x in 0..<nx {
                    let m = cellAt(x + 1, y, z + 1)
                    maskXZ[z * nx + x] = (m >= 2 && cellAt(x + 1, y + 1, z + 1) == 0) ? m : 0
                }
            }
            greedySlice(uCount: nx, vCount: nz, mask: &maskXZ) { m, u, v, w, h in
                let x0 = Float(Int32(u + 1) + gx0), x1 = x0 + Float(w)
                let z0 = Float(Int32(v + 1) + gz0), z1 = z0 + Float(h)
                let yf = (cy + 1 - oy) * cs
                emitQuad(
                    matIdx: m,
                    p0: Vec3((x0 - ox) * cs, yf, (z1 - oz) * cs),
                    p1: Vec3((x1 - ox) * cs, yf, (z1 - oz) * cs),
                    p2: Vec3((x1 - ox) * cs, yf, (z0 - oz) * cs),
                    p3: Vec3((x0 - ox) * cs, yf, (z0 - oz) * cs),
                    normal: Vec3(0, 1, 0),
                    uv0: SIMD2(x0 * cs, z1 * cs), uv1: SIMD2(x1 * cs, z1 * cs),
                    uv2: SIMD2(x1 * cs, z0 * cs), uv3: SIMD2(x0 * cs, z0 * cs)
                )
            }

            // -Y face at y
            for z in 0..<nz {
                for x in 0..<nx {
                    let m = cellAt(x + 1, y, z + 1)
                    maskXZ[z * nx + x] = (m >= 2 && cellAt(x + 1, y - 1, z + 1) == 0) ? m : 0
                }
            }
            greedySlice(uCount: nx, vCount: nz, mask: &maskXZ) { m, u, v, w, h in
                let x0 = Float(Int32(u + 1) + gx0), x1 = x0 + Float(w)
                let z0 = Float(Int32(v + 1) + gz0), z1 = z0 + Float(h)
                let yf = (cy - oy) * cs
                emitQuad(
                    matIdx: m,
                    p0: Vec3((x0 - ox) * cs, yf, (z0 - oz) * cs),
                    p1: Vec3((x1 - ox) * cs, yf, (z0 - oz) * cs),
                    p2: Vec3((x1 - ox) * cs, yf, (z1 - oz) * cs),
                    p3: Vec3((x0 - ox) * cs, yf, (z1 - oz) * cs),
                    normal: Vec3(0, -1, 0),
                    uv0: SIMD2(x0 * cs, z0 * cs), uv1: SIMD2(x1 * cs, z0 * cs),
                    uv2: SIMD2(x1 * cs, z1 * cs), uv3: SIMD2(x0 * cs, z1 * cs)
                )
            }
        }

        var result: [GreedyBlockBatch] = []
        result.reserveCapacity(materials.count)
        for i in 0..<materials.count {
            let b = builders[i]
            guard !b.indices.isEmpty else { continue }
            result.append(GreedyBlockBatch(
                material: materials[i],
                mesh: MeshData(positions: b.positions, normals: b.normals, uvs: b.uvs, indices: b.indices)
            ))
        }
        return result
    }
}
