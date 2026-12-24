import CLavaForgeCMS
import CLavaForgePhysics
import Foundation
import LavaForgeCore
import LavaForgeMath

/// What is solid round the walker and round whatever moves by itself: the
/// terrain in blocks made from its finest cells, the build parts and the
/// scene's meshes as they are drawn, and the loose things among them. All of
/// it exists only near somebody or something that could touch it.
final class SolidWorld {
    /// Somewhere things have to be solid.
    struct Anchor {
        var at: SIMD3<Double>
        /// The terrain and the parts nearer than these are kept, metres.
        var terrain: Double
        var reach: Double
        /// The walker, whose ground comes first.
        var walker = false
        /// The only planet whose ground counts, nil for any near.
        var world: Int32?
    }

    let physics: OpaquePointer = lf_physics_create()

    struct BlockKey: Hashable { var volume: Int32, x: Int32, y: Int32, z: Int32 }
    struct Block {
        var vol: OpaquePointer
        var edits: Int
        var mesh: OpaquePointer?
        var body: UInt64
        /// Of its triangles, to leave alone what an edit did not change:
        /// taking ground away wakes what lies on it.
        var hash: Int
    }
    var blocks: [BlockKey: Block] = [:]

    struct PieceKey: Hashable { var part: PartRef, piece: Int }
    /// Where a piece was put, as it was told rather than as it was worked out.
    struct Place: Equatable {
        var part: PlacedPart
        var origin: SIMD3<Double>, orientation: Quat, host: Mat4
        var open: Float
        var mesh: Int32
    }
    var pieces: [PieceKey: (body: UInt64, at: Place)] = [:]
    var pieceMeshes: [Int32: OpaquePointer] = [:]
    var piecesFor: (constructs: [Construct], gates: Engine.GateOpenings, anchors: [Anchor])?

    var nodes: [Int32: (body: UInt64, meshId: Int32, mesh: OpaquePointer, world: Mat4)] = [:]

    /// Loose nodes, by id (LooseController.swift).
    var loose: [Int32: Loose] = [:]
    /// Those that may have lost what they lie on, to be looked at a few at a time.
    var suspects: [Int32] = []
    var suspectsFor: (edits: Int, constructs: [Construct], gates: Engine.GateOpenings)?
    /// Frames waited for terrain under something that moves.
    var held = 0
    /// Time passed that has not been stepped yet, seconds.
    var owed = 0.0
    var frame = 0

    deinit {
        // The meshes must outlive the bodies made of them.
        lf_physics_destroy(physics)
        for block in blocks.values { lf_physics_mesh_destroy(block.mesh) }
        for mesh in pieceMeshes.values { lf_physics_mesh_destroy(mesh) }
        for node in nodes.values { lf_physics_mesh_destroy(node.mesh) }
    }

    /// How far along `ray` something solid is, 0...1.
    func cast(_ origin: SIMD3<Double>, _ ray: Vec3) -> Float {
        lf_physics_ray(physics, [origin.x, origin.y, origin.z], [ray.x, ray.y, ray.z])
    }

    func add(_ mesh: OpaquePointer, at p: SIMD3<Double>, _ q: Quat = .identity) -> UInt64 {
        lf_physics_add(physics, mesh, [p.x, p.y, p.z], [q.x, q.y, q.z, q.w])
    }

    /// `data` through the linear part of `m`, as something solid.
    static func mesh(_ data: MeshData, _ m: Mat4 = .identity) -> OpaquePointer? {
        var xyz: [Float] = []
        xyz.reserveCapacity(data.positions.count * 3)
        for p in data.positions {
            let q = m.transformDirection(p)
            xyz += [q.x, q.y, q.z]
        }
        var indices = data.indices
        let x = Vec3(m.c0.x, m.c0.y, m.c0.z), y = Vec3(m.c1.x, m.c1.y, m.c1.z), z = Vec3(m.c2.x, m.c2.y, m.c2.z)
        if x.cross(y).dot(z) < 0 { // mirrored
            for i in Swift.stride(from: 0, to: indices.count - 2, by: 3) { indices.swapAt(i + 1, i + 2) }
        }
        return lf_physics_mesh_create(xyz, 12, UInt32(data.positions.count), indices, UInt32(indices.count))
    }
}

/// A volume and where it stands, worked out once for a frame.
struct VolumeFrame {
    var id: Int32
    var vol: OpaquePointer
    var world: Mat4, inverse: Mat4
    /// Of a planet, 0 for flat ground.
    var radius: Float
    /// At its surface, m/s².
    var gravity: Float
}

extension Engine {
    func volumeFrames() -> [VolumeFrame] {
        guard !cmsVolumes.isEmpty else { return [] }
        return zip(scene.nodes, scene.worldMatrices()).compactMap { node, world -> VolumeFrame? in
            guard let entry = cmsVolumes[node.id], let inverse = world.inverse else { return nil }
            return VolumeFrame(id: node.id, vol: entry.vol, world: world, inverse: inverse,
                               radius: Float(lf_cms_planet_radius(entry.vol)),
                               gravity: node.voxel?.surfaceGravity ?? VoxelConfig.earthGravity)
        }
    }

    /// The planet a place belongs to: of several the one it is fewest of whose
    /// radii from the middle of. They lie in the scene to be apart and not
    /// where they are among each other (SkySystem), so only the near one counts.
    func world(at p: SIMD3<Double>, _ volumes: [VolumeFrame]) -> (volume: VolumeFrame, up: Vec3, radii: Double)? {
        var best: (volume: VolumeFrame, up: Vec3, radii: Double)?
        for volume in volumes where volume.radius > 0 {
            let out = p - SIMD3<Double>(volume.world.transformPoint(.zero)), far = (out * out).sum().squareRoot()
            let radius = Double(volume.radius) * Double(volume.world.transformDirection(Vec3(1, 0, 0)).length)
            if far > 1, far / radius < best?.radii ?? .infinity { best = (volume, Vec3(out / far), far / radius) }
        }
        return best
    }

    /// Which way is up and how hard the ground pulls, m/s²: away from the
    /// middle of the planet there, and only that one, so that water and floors
    /// on it are level. It weakens with height as a
    /// planet's does (and the moons' orbits have it), and is the same all the
    /// way down below the surface. The Y axis on flat ground.
    func pull(at p: SIMD3<Double>, _ volumes: [VolumeFrame]) -> (up: Vec3, gravity: Float) {
        guard let here = world(at: p, volumes) else { return (Vec3(0, 1, 0), VoxelConfig.earthGravity) }
        let near = Float(min(1, 1 / here.radii))
        return (here.up, here.volume.gravity * near * near)
    }

    func up(at p: SIMD3<Double>, _ volumes: [VolumeFrame]) -> Vec3 { pull(at: p, volumes).up }

    /// How far to lift something at `p` out of terrain it is buried in, 0 for
    /// not at all: the triangles are solid from outside only.
    func buried(at p: SIMD3<Double>, up: Vec3, _ volumes: [VolumeFrame]) -> Double {
        for volume in volumes {
            func solid(_ rise: Double) -> Bool {
                let q = volume.inverse.transformPoint(Vec3(p + SIMD3<Double>(up) * rise))
                return lf_cms_solid_at(volume.vol, [q.x, q.y, q.z]) != 0
            }
            guard solid(0) else { continue }
            var rise = 0.5
            while rise < 500, solid(rise) { rise += 0.5 }
            return rise + 0.5
        }
        return 0
    }

    // MARK: Terrain

    /// The blocks within `anchor.terrain` of it, nearest first, and how many
    /// of them it cannot do without.
    func blocks(round anchor: SolidWorld.Anchor, _ volumes: [VolumeFrame]) -> [(key: SolidWorld.BlockKey, urgent: Bool)] {
        var wanted: [(key: SolidWorld.BlockKey, far: Int32)] = []
        for volume in volumes where anchor.world == nil || anchor.world == volume.id {
            let size = lf_cms_collision_block_size(volume.vol)
            guard size > 0 else { continue }
            let p = volume.inverse.transformPoint(Vec3(anchor.at))
            let scale = max(volume.world.transformDirection(Vec3(1, 0, 0)).length, 1e-6)
            func block(_ q: Vec3) -> [Int32] {
                var out = [Int32](repeating: 0, count: 3)
                lf_cms_collision_block_at(volume.vol, [q.x, q.y, q.z], &out)
                return out
            }
            let here = block(p)
            var lo = here, hi = here
            if anchor.walker {
                // Eight metres round, or three blocks of a finely cut volume.
                let around = Int32(min(max((anchor.terrain / Double(size * scale)).rounded(.up), 1), 3))
                lo = here.map { $0 - around }
                hi = here.map { $0 + around }
            } else {
                let r = Vec3(repeating: Float(anchor.terrain) / scale)
                (lo, hi) = (block(p - r), block(p + r))
            }
            for x in lo[0]...hi[0] {
                for y in lo[1]...hi[1] {
                    for z in lo[2]...hi[2] {
                        let d = (x - here[0], y - here[1], z - here[2])
                        wanted.append((.init(volume: volume.id, x: x, y: y, z: z), d.0 * d.0 + d.1 * d.1 + d.2 * d.2))
                    }
                }
            }
        }
        return wanted.sorted { $0.far < $1.far }.map { ($0.key, !anchor.walker || $0.far <= 3) }
    }

    /// Brings the solid terrain up to date with `wanted`. Returns the blocks
    /// something needs at once that are not there.
    func makeTerrain(_ solid: SolidWorld, _ wanted: [(key: SolidWorld.BlockKey, urgent: Bool)],
                     _ volumes: [VolumeFrame], waiting: Bool) -> Set<SolidWorld.BlockKey> {
        let frames = Dictionary(uniqueKeysWithValues: volumes.map { ($0.id, $0) })
        let keys = Set(wanted.map(\.key))
        for (key, block) in solid.blocks where !keys.contains(key) || frames[key.volume]?.vol != block.vol {
            // Kept a while: whoever paces up and down has it again.
            if frames[key.volume]?.vol == block.vol, solid.blocks.count < 400 + keys.count { continue }
            drop(key, of: solid)
        }
        var missing: Set<SolidWorld.BlockKey> = [], busy: Set<Int32> = []
        var budget = 2
        for (key, urgent) in wanted {
            let known = solid.blocks[key]
            if let known, known.edits == terrainEdits { continue }
            guard let volume = frames[key.volume] else { continue }
            let needed = urgent && known == nil
            if needed { missing.insert(key) }
            guard !busy.contains(key.volume), waiting || needed || budget > 0 else { continue }
            if !needed { budget -= 1 }
            var made: OpaquePointer?
            guard lf_cms_collision_block(volume.vol, [key.x, key.y, key.z], waiting ? 1 : 0, &made) != 0 else {
                // The volume's worker has the field; it is soon done.
                busy.insert(key.volume)
                continue
            }
            missing.remove(key)
            put(made, key, volume, into: solid)
        }
        return missing
    }

    /// Takes a block's triangles, and gives them the volume's scale and turn.
    private func put(_ made: OpaquePointer?, _ key: SolidWorld.BlockKey, _ volume: VolumeFrame, into solid: SolidWorld) {
        defer { if let made { lf_cms_collision_mesh_destroy(made) } }
        var data: MeshData?
        var hasher = Hasher()
        if let made {
            var xyz: UnsafePointer<Float>?, indices: UnsafePointer<UInt32>?
            var vertices: UInt32 = 0, count: UInt32 = 0
            lf_cms_collision_mesh_data(made, &xyz, &vertices, &indices, &count)
            if let xyz, let indices {
                hasher.combine(bytes: UnsafeRawBufferPointer(start: xyz, count: Int(vertices) * 12))
                hasher.combine(bytes: UnsafeRawBufferPointer(start: indices, count: Int(count) * 4))
                data = MeshData(positions: (0..<Int(vertices)).map { Vec3(xyz[$0 * 3], xyz[$0 * 3 + 1], xyz[$0 * 3 + 2]) },
                                normals: [], uvs: [], indices: Array(UnsafeBufferPointer(start: indices, count: Int(count))))
            }
        }
        let hash = hasher.finalize()
        if let known = solid.blocks[key], known.hash == hash {
            solid.blocks[key]!.edits = terrainEdits
            return
        }
        drop(key, of: solid)
        var corner = [Float](repeating: 0, count: 3)
        lf_cms_collision_block_corner(volume.vol, [key.x, key.y, key.z], &corner)
        let mesh = data.flatMap { SolidWorld.mesh($0, volume.world) }
        // In doubles: the corner is kilometres from the volume's middle.
        let place = volume.world.transform(SIMD3(Double(corner[0]), Double(corner[1]), Double(corner[2])))
        solid.blocks[key] = .init(vol: volume.vol, edits: terrainEdits, mesh: mesh,
                                  body: mesh.map { solid.add($0, at: place) } ?? 0, hash: hash)
    }

    private func drop(_ key: SolidWorld.BlockKey, of solid: SolidWorld) {
        guard let block = solid.blocks.removeValue(forKey: key) else { return }
        if block.body != 0 { lf_physics_remove(solid.physics, block.body) }
        lf_physics_mesh_destroy(block.mesh)
    }

    // MARK: Parts

    func placeParts(_ solid: SolidWorld, _ anchors: [SolidWorld.Anchor]) {
        // Within a slack of where they were asked for last, nothing is new.
        if let known = solid.piecesFor, known.constructs == scene.constructs, known.gates == gatesAt,
           known.anchors.count == anchors.count,
           zip(known.anchors, anchors).allSatisfy({ $0.reach == $1.reach && Vec3($0.at - $1.at).length < Float(min(5, $0.reach * 0.3)) }) {
            return
        }
        solid.piecesFor = (scene.constructs, gatesAt, anchors)
        var near: [UInt32: [UInt32: PlacedPart]] = [:]
        for anchor in anchors {
            let reach = Vec3(repeating: Float(anchor.reach)), here = Vec3(anchor.at)
            for (construct, part) in finder.touching(Box(min: here - reach, max: here + reach)) {
                near[construct, default: [:]][part.id] = part
            }
        }
        var gone = Set(solid.pieces.keys)
        for construct in scene.constructs {
            guard let parts = near[construct.id] else { continue }
            let host = construct.hostNodeId >= 0 ? (worldMatrix(of: construct.hostNodeId) ?? .identity) : .identity
            for part in parts.values {
                guard let def = buildCatalog[part.partId] else { continue }
                let ref = PartRef(construct: construct.id, part: part.id)
                var base: (at: SIMD3<Double>, m: Mat4)?
                for (i, piece) in partPieces(def).enumerated() where piece.motion != .rotor {
                    var open: Float = 0, travel: Float = 0
                    if case .panel(let way) = piece.motion {
                        travel = way
                        open = gatesAt[construct.id]?[part.id] ?? construct.gateOpening(of: part, catalog: buildCatalog) ?? 0
                    }
                    let key = SolidWorld.PieceKey(part: ref, piece: i)
                    let place = SolidWorld.Place(part: part, origin: construct.originVec, orientation: construct.orientationQuat,
                                                 host: host, open: open, mesh: piece.mesh)
                    gone.remove(key)
                    if let known = solid.pieces[key] {
                        if known.at == place { continue }
                        lf_physics_remove(solid.physics, known.body)
                        solid.pieces[key] = nil
                    }
                    if solid.pieceMeshes[piece.mesh] == nil, let data = meshData[piece.mesh] {
                        // A model's own turn and scale go into its mesh.
                        solid.pieceMeshes[piece.mesh] = SolidWorld.mesh(data, piece.local)
                    }
                    guard let mesh = solid.pieceMeshes[piece.mesh] else { continue }
                    // From the part itself, so that floats are as fine as can be.
                    if base == nil {
                        let at = host.transform(construct.cellCenterInHost(part.cell))
                        base = (at, partMatrix(part, in: construct, relativeTo: at))
                    }
                    let m = base!.m * Mat4.translation(Vec3(0, open * travel, 0))
                    let at = base!.at + SIMD3<Double>(m.transformPoint(piece.local.transformPoint(.zero)))
                    solid.pieces[key] = (solid.add(mesh, at: at, Quat(rotationMatrix: m)), place)
                }
            }
        }
        for key in gone { lf_physics_remove(solid.physics, solid.pieces.removeValue(forKey: key)!.body) }
    }

    // MARK: The scene's own meshes

    /// Those that stay put, or are moved by scripts: looked at anew every
    /// frame. `falling` are the loose ones and what hangs on them.
    func placeNodes(_ solid: SolidWorld, _ anchors: [SolidWorld.Anchor], _ worlds: [Mat4], falling: Set<Int32>) {
        var gone = Set(solid.nodes.keys)
        for (node, world) in zip(scene.nodes, worlds) {
            let meshId = node.mesh
            guard meshId >= 0, !falling.contains(node.id), node.volume == nil, node.voxel == nil, let data = meshData[meshId],
                  let bounds = meshes.bounds(of: meshId) else { continue }
            let scale = max(world.transformDirection(Vec3(1, 0, 0)).length, world.transformDirection(Vec3(0, 1, 0)).length,
                            world.transformDirection(Vec3(0, 0, 1)).length)
            let center = SIMD3<Double>(world.transformPoint((bounds.min + bounds.max) * 0.5))
            let radius = (bounds.max - bounds.min).length * 0.5 * scale
            guard anchors.contains(where: { Vec3(center - $0.at).length - radius < Float($0.reach) }) else { continue }
            gone.remove(node.id)
            let at = SIMD3<Double>(Vec3(world.c3.x, world.c3.y, world.c3.z))
            if let known = solid.nodes[node.id] {
                if known.world == world, known.meshId == meshId { continue }
                stir(solid, near: center, Double(radius) + 1)
                if known.meshId == meshId, known.world.c0 == world.c0, known.world.c1 == world.c1, known.world.c2 == world.c2 {
                    lf_physics_move(solid.physics, known.body, [at.x, at.y, at.z], [0, 0, 0, 1])
                    solid.nodes[node.id]!.world = world
                    continue
                }
                remove(node.id, of: solid)
            }
            guard let mesh = SolidWorld.mesh(data, world) else { continue }
            solid.nodes[node.id] = (solid.add(mesh, at: at), meshId, mesh, world)
        }
        for id in gone { remove(id, of: solid) }
    }

    private func remove(_ id: Int32, of solid: SolidWorld) {
        guard let node = solid.nodes.removeValue(forKey: id) else { return }
        lf_physics_remove(solid.physics, node.body)
        lf_physics_mesh_destroy(node.mesh)
    }
}

extension Mat4 {
    /// A point far from the origin, in doubles.
    func transform(_ p: SIMD3<Double>) -> SIMD3<Double> {
        func column(_ c: Vec4) -> SIMD3<Double> { SIMD3(Double(c.x), Double(c.y), Double(c.z)) }
        return column(c0) * p.x + column(c1) * p.y + column(c2) * p.z + column(c3)
    }
}
