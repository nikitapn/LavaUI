import CLavaForgeCMS
import CLavaForgePhysics
import CLavaForgeRender
import Foundation
import LavaForgeAPI
import LavaForgeCore
import LavaForgeMath

/// Somebody on foot in the scene, and what is solid round them. The solid
/// things exist only near the walker: the terrain in blocks made from its
/// finest cells, the build parts and the scene's meshes as they are drawn.
final class Walk {
    /// Solid things nearer than this are kept, metres.
    static let reach = 40.0

    let physics: OpaquePointer = lf_physics_create()
    var walker = LFWalker()
    var up = Vec3(0, 1, 0)
    /// Where the camera looks: along the ground, and up from it, radians.
    var heading: Vec3
    var pitch: Float = -0.2
    /// What the wheel asks for, and what there is room for.
    var distance: Float = 4
    var room: Float = 4
    /// Where the figure faces, and its stride: how far through, how wide.
    var facing: Vec3
    var phase: Float = 0
    var stride: Float = 0
    var jump = false
    /// The water's surface over the feet, 0 or less for none, and its current.
    var depth: Float = 0
    var flow = Vec3(0, 0, 0)
    /// How much of a swimmer the figure is, 0...1, how far it leans over, and
    /// how much it strokes rather than treads water.
    var swim: Float = 0
    var lean: Float = 0
    var stroke: Float = 0
    /// To come back to after falling out of the world.
    var lastGround = SIMD3<Double>.zero
    var falling = 0.0
    /// The app holds the pointer: the middle of the view aims (WalkAim).
    var aiming = false
    /// The touchscreen being worked, and where its cursor is. The walker
    /// stands still meanwhile.
    var panel: (ref: PartRef, at: SIMD2<Float>)?
    var aimed: Engine.WalkAimState?
    /// Since it was put there, seconds.
    var age = 0.0

    struct BlockKey: Hashable { var volume: Int32, x: Int32, y: Int32, z: Int32 }
    struct Block {
        var vol: OpaquePointer
        var edits: Int
        var mesh: OpaquePointer?
        var body: UInt64
    }
    var blocks: [BlockKey: Block] = [:]

    struct PieceKey: Hashable { var part: PartRef, piece: Int }
    var pieces: [PieceKey: (body: UInt64, mesh: Int32, at: Mat4)] = [:]
    var pieceMeshes: [Int32: OpaquePointer] = [:]
    var piecesFor: (constructs: [Construct], gates: Engine.GateOpenings, at: SIMD3<Double>)?

    var nodes: [Int32: (body: UInt64, meshId: Int32, mesh: OpaquePointer, world: Mat4)] = [:]

    init(looking forward: Vec3) {
        heading = forward
        facing = forward
    }

    deinit {
        // The meshes must outlive the bodies made of them.
        lf_physics_destroy(physics)
        for block in blocks.values { lf_physics_mesh_destroy(block.mesh) }
        for mesh in pieceMeshes.values { lf_physics_mesh_destroy(mesh) }
        for node in nodes.values { lf_physics_mesh_destroy(node.mesh) }
    }

    var position: SIMD3<Double> {
        get { SIMD3(walker.position.0, walker.position.1, walker.position.2) }
        set { walker.position = (newValue.x, newValue.y, newValue.z) }
    }

    var velocity: Vec3 { Vec3(walker.velocity.0, walker.velocity.1, walker.velocity.2) }
    /// What the camera looks past: the head, and a swimmer's from higher up,
    /// clear of the water.
    var headHeight: Float { 1.62 + 0.55 * swim }
    var head: SIMD3<Double> { position + SIMD3<Double>(up * headHeight) }
    var swimming: Bool { walker.swimming != 0 }
    var forward: Vec3 { (heading * cosf(pitch) + up * sinf(pitch)).normalized }

    /// How far along `ray` something solid is, 0...1.
    func cast(_ origin: SIMD3<Double>, _ ray: Vec3) -> Float {
        lf_physics_ray(physics, [origin.x, origin.y, origin.z], [ray.x, ray.y, ray.z])
    }

    func add(_ mesh: OpaquePointer, at p: SIMD3<Double>, _ q: Quat = .identity) -> UInt64 {
        lf_physics_add(physics, mesh, [p.x, p.y, p.z], [q.x, q.y, q.z, q.w])
    }

    /// Keeps headings on the ground as it curves away under the walker.
    static func across(_ v: Vec3, _ up: Vec3) -> Vec3 {
        let flat = v - up * v.dot(up)
        if flat.length > 1e-3 { return flat.normalized }
        return up.cross(abs(up.x) < 0.9 ? Vec3(1, 0, 0) : Vec3(0, 0, 1)).normalized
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

/// The walking figure's model: limbs hang from their joints and turn there.
struct WalkFigure {
    var nodes: [(name: String, parent: Int, local: Mat4, mesh: Int32?, color: Vec4, roughness: Float)] = []
}

extension Engine {
    static let walkSpeed: Float = 1.8, runSpeed: Float = 5.5
    static let swimSpeed: Float = 1.2, crawlSpeed: Float = 2.2

    // MARK: Coming and going

    func setWalking(_ active: Bool) throws {
        guard active != (walk != nil) else { return }
        if active { try startWalking() } else { return stopWalking() }
        dirty = true
        sendScene()
    }

    func stopWalking() {
        guard walk != nil else { return }
        walk = nil
        forgetAim()
        forgetWatchedWater()
        dirty = true
        sendScene()
    }

    /// Stands somebody on what the camera looks at.
    private func startWalking() throws {
        let eye = camera.preciseEye, look = camera.forward
        var aim = camera.preciseTarget
        var best = Double.infinity
        for (id, entry) in cmsVolumes {
            guard let world = worldMatrix(of: id), let inverse = world.inverse else { continue }
            let o = inverse.transformPoint(Vec3(eye)), d = inverse.transformDirection(look).normalized
            var hit = [Float](repeating: 0, count: 3)
            guard lf_cms_raycast(entry.vol, o.x, o.y, o.z, d.x, d.y, d.z,
                                 max(2048, o.length + 2 * entry.config.extent), &hit) != 0 else { continue }
            let p = SIMD3<Double>(world.transformPoint(Vec3(hit[0], hit[1], hit[2])))
            let far = Double((Vec3(p - eye)).length)
            if far < best { (best, aim) = (far, p) }
        }
        let up = walkUp(at: aim)
        let next = Walk(looking: Walk.across(look, up))
        next.up = up
        next.position = aim
        surround(next, waiting: true)
        // Whatever is built there is in front of the terrain behind it.
        let from = aim - SIMD3<Double>(look) * min(Double(Vec3(aim - eye).length), Walk.reach * 0.75)
        let sight = Vec3(aim - from) + look
        let seen = from + SIMD3<Double>(sight * next.cast(from, sight)) - SIMD3<Double>(look * 0.4)
        let above = seen + SIMD3<Double>(up * 0.6)
        let fall = next.cast(above, up * -Float(Walk.reach))
        guard fall < 1 else {
            throw EngineFailure(message: "There is no ground to stand on where the camera looks")
        }
        next.position = above - SIMD3<Double>(up * (fall * Float(Walk.reach)))
        next.lastGround = next.position
        walk = next
        moveWalkCamera(next, 0)
    }

    /// Away from the middle of a planet; the Y axis on flat ground.
    private func walkUp(at p: SIMD3<Double>) -> Vec3 {
        var up = Vec3(0, 1, 0), nearest = Double.infinity
        for (id, entry) in cmsVolumes {
            guard lf_cms_planet_radius(entry.vol) > 0, let world = worldMatrix(of: id) else { continue }
            let out = p - SIMD3<Double>(world.transformPoint(.zero)), far = (out * out).sum().squareRoot()
            if far > 1, far < nearest { (nearest, up) = (far, Vec3(out / far)) }
        }
        return up
    }

    // MARK: A frame

    func advanceWalk(_ delta: Double) {
        guard let walk else { return }
        defer { aimWalk(walk) }
        let flyKeys = walk.panel == nil ? self.flyKeys : []
        if walk.panel != nil { walk.jump = false }
        let up = walkUp(at: walk.position)
        walk.up = up
        walk.heading = Walk.across(walk.heading, up)
        walk.facing = Walk.across(walk.facing, up)
        // Held still rather than dropped through terrain not made yet.
        guard surround(walk, waiting: false) else {
            moveWalkCamera(walk, Float(delta))
            return
        }
        unbury(walk)
        let right = walk.heading.cross(up)
        let along: Float = (flyKeys.contains(.forward) ? 1 : 0) - (flyKeys.contains(.backward) ? 1 : 0)
        let aside: Float = (flyKeys.contains(.right) ? 1 : 0) - (flyKeys.contains(.left) ? 1 : 0)
        let span = min(delta, 0.1), steps = max(1, Int((span * 60).rounded(.up)))
        let water = water(at: walk.position)
        let depth = water?.depth ?? 0
        // The solver's surface moves twenty times a second, in steps.
        walk.depth = abs(depth - walk.depth) > 0.6 || depth <= 0 ? depth : walk.depth + (depth - walk.depth) * (1 - expf(-10 * Float(span)))
        walk.flow = water?.flow ?? Vec3(0, 0, 0)
        // Put on the bed of something deep, it starts from the top. The flood
        // takes some steps to say how deep it is.
        walk.age += span
        if walk.age < 1, walk.depth > 2.5, walk.cast(walk.head, up * (walk.depth - 1)) == 1 {
            walk.position += SIMD3<Double>(up * (walk.depth - LF_WALKER_FLOAT))
            walk.depth = LF_WALKER_FLOAT
            walk.age = 1
            surround(walk, waiting: true)
        }
        // Under water, or looking well down to dive, it swims where it looks.
        let dives = walk.swimming && (walk.depth > 1.9 || walk.pitch < -0.7)
        var wish = (dives ? walk.forward : walk.heading) * along + right * aside
        if wish.length > 0 {
            let fast = flyKeys.contains(.boost)
            wish = wish.normalized * (walk.swimming ? (fast ? Self.crawlSpeed : Self.swimSpeed) : (fast ? Self.runSpeed : Self.walkSpeed))
        }

        let start = walk.position, surface = walk.depth, flow = walk.flow
        for _ in 0..<steps {
            let risen = Vec3(walk.position - start).dot(up)
            var input = LFWalkerInput(up: (up.x, up.y, up.z), wish: (wish.x, wish.y, wish.z), jump: walk.jump ? 1 : 0,
                                      depth: surface > 0 ? surface - risen : 0, flow: (flow.x, flow.y, flow.z),
                                      rise: flyKeys.contains(.up) ? 1 : 0, sink: flyKeys.contains(.down) ? 1 : 0)
            lf_walker_step(walk.physics, &walk.walker, &input, Float(span) / Float(steps))
            walk.jump = false
        }
        if surface > 0 { walk.depth = surface - Vec3(walk.position - start).dot(up) }
        if walk.walker.on_ground != 0 || walk.swimming {
            walk.lastGround = walk.position
            walk.falling = 0
        } else {
            walk.falling += span
            if walk.falling > 8 {
                walk.walker = LFWalker()
                walk.position = walk.lastGround + SIMD3<Double>(up * 0.5)
                walk.falling = 0
            }
        }

        // A swimmer moves its limbs against the water, not the banks.
        let through = walk.swimming ? walk.velocity - flow : walk.velocity
        let v = through - up * through.dot(up), speed = v.length
        if speed > 0.3 {
            let turn = 1 - expf(-10 * Float(span))
            walk.facing = Walk.across(walk.facing + (v / speed - walk.facing) * turn, up)
        }
        // A full swing of both legs is 1.5 m walking, 2.9 m running.
        walk.phase += walk.swimming ? Float(span) * (3 + 2.6 * through.length)
            : speed * Float(span) * 2 * .pi / (1.5 + 0.38 * max(0, speed - Self.walkSpeed))
        walk.phase.formTruncatingRemainder(dividingBy: 2 * .pi)
        let wide = walk.walker.on_ground != 0 ? min(speed / Self.walkSpeed, 1) + max(0, speed - Self.walkSpeed) * 0.22 : 0.6
        walk.stride += (wide - walk.stride) * (1 - expf(-9 * Float(span)))
        let ease = 1 - expf(-4 * Float(span))
        let strokes = walk.swimming && wish.length > 0 && through.length > 0.2
        walk.swim += ((walk.swimming ? 1 : 0) - walk.swim) * ease
        walk.stroke += ((strokes ? 1 : 0) - walk.stroke) * ease
        let lean = strokes ? acosf(min(max(through.normalized.dot(up), -1), 1)) * 0.93 : walk.swimming ? 0.15 : 0
        walk.lean += (lean - walk.lean) * ease
        moveWalkCamera(walk, Float(delta))
        dirty = true
    }

    /// The terrain's triangles are solid from outside only: whoever ground
    /// is heaped on comes out on top of it.
    private func unbury(_ walk: Walk) {
        for (id, entry) in cmsVolumes {
            guard let world = worldMatrix(of: id), let inverse = world.inverse else { continue }
            func buried(_ rise: Double) -> Bool {
                let p = inverse.transformPoint(Vec3(walk.position + SIMD3<Double>(walk.up) * (rise + 0.9)))
                return lf_cms_solid_at(entry.vol, [p.x, p.y, p.z]) != 0
            }
            guard buried(0) else { continue }
            var rise = 0.5
            while rise < 500, buried(rise) { rise += 0.5 }
            walk.position += SIMD3<Double>(walk.up) * (rise + 0.5)
            walk.walker.velocity = (0, 0, 0)
            surround(walk, waiting: true)
        }
    }

    func turnWalk(dx: Float, dy: Float) {
        guard let walk else { return }
        if walk.panel != nil { return moveWalkCursor(walk, dx: dx, dy: dy) }
        // Slower than a drag, which has only the width of the view.
        let turn: Float = walk.aiming ? 0.003 : 0.0055
        let q = Quat.axisAngle(walk.up, -dx * turn)
        walk.heading = Walk.across(q.matrix.transformDirection(walk.heading), walk.up)
        walk.pitch = min(max(walk.pitch - dy * turn, -1.4), 1.3)
        dirty = true
    }

    func zoomWalk(_ notches: Float) {
        guard let walk else { return }
        // Nearer than this there is no room behind the head: look from it.
        let next = walk.distance * powf(0.88, notches)
        walk.distance = min(notches > 0 && next < 1 ? 0.05 : max(next, notches < 0 ? 1 : 0.05), 20)
        dirty = true
    }

    /// Behind the head, nearer when something is in the way: at once, or the
    /// wall would be looked through, and slowly back out.
    private func moveWalkCamera(_ walk: Walk, _ delta: Float) {
        let forward = walk.forward, gap: Float = 0.25
        // Past the shoulder rather than the head, which would stand before
        // whatever the middle of the view is on. From the eyes there is none.
        let right = forward.cross(walk.up).normalized
        let aside = 0.5 * min(walk.room / 1.5, 1)
        let clear = max(0, walk.cast(walk.head, right * (aside + gap)) * (aside + gap) - gap)
        let past = walk.head + SIMD3<Double>(right * clear)
        let free = walk.cast(past, forward * -(walk.distance + gap)) * (walk.distance + gap) - gap
        var most = walk.distance
        // It stays on the side of the surface that the head is on.
        let over = walk.headHeight - walk.depth, slope = forward.dot(walk.up) * (over > 0 ? 1 : -1)
        if walk.depth > 0, slope > 0 { most = min(most, max((abs(over) - 0.1) / slope, 1.2)) }
        let room = max(0.05, min(free, most))
        walk.room = room < walk.room ? room : walk.room + (room - walk.room) * (1 - expf(-6 * delta))
        camera.follow(past, forward: forward, up: walk.up, distance: walk.room)
    }

    // MARK: What is solid

    /// Returns whether the terrain the walker is in is there to stand on.
    @discardableResult
    private func surround(_ walk: Walk, waiting: Bool) -> Bool {
        let ready = surroundTerrain(walk, waiting: waiting)
        surroundParts(walk)
        surroundNodes(walk)
        return ready
    }

    private func surroundTerrain(_ walk: Walk, waiting: Bool) -> Bool {
        var ready = true
        var budget = 2
        for (key, block) in walk.blocks where cmsVolumes[key.volume]?.vol != block.vol { drop(key, of: walk) }
        for (id, entry) in cmsVolumes {
            guard let world = worldMatrix(of: id), let inverse = world.inverse else { continue }
            let size = lf_cms_collision_block_size(entry.vol)
            guard size > 0 else { continue }
            let p = inverse.transformPoint(Vec3(walk.position + SIMD3<Double>(walk.up * 0.9)))
            let scale = max(world.transformDirection(Vec3(1, 0, 0)).length, 1e-6)
            var here = [Int32](repeating: 0, count: 3)
            lf_cms_collision_block_at(entry.vol, [p.x, p.y, p.z], &here)
            // Eight metres round, or three blocks of a finely cut volume.
            let around = Int32(min(max((8 / (size * scale)).rounded(.up), 1), 3))
            for (key, _) in walk.blocks where key.volume == id
                && max(abs(key.x - here[0]), abs(key.y - here[1]), abs(key.z - here[2])) > around + 1 { drop(key, of: walk) }
            var wanted: [(key: Walk.BlockKey, far: Int32)] = []
            for x in -around...around {
                for y in -around...around {
                    for z in -around...around {
                        let key = Walk.BlockKey(volume: id, x: here[0] + x, y: here[1] + y, z: here[2] + z)
                        if let known = walk.blocks[key], known.edits == terrainEdits { continue }
                        wanted.append((key, x * x + y * y + z * z))
                    }
                }
            }
            for (key, far) in wanted.sorted(by: { $0.far < $1.far }) {
                // Of the blocks touching the walker's own none may be missing.
                let touching = far <= 3 && walk.blocks[key] == nil
                guard waiting || touching || budget > 0 else { break }
                if !touching { budget -= 1 }
                let block = [key.x, key.y, key.z]
                var made: OpaquePointer?
                guard lf_cms_collision_block(entry.vol, block, waiting ? 1 : 0, &made) != 0 else {
                    // The volume's worker has the field; it is soon done.
                    if touching { ready = false }
                    break
                }
                drop(key, of: walk)
                var corner = [Float](repeating: 0, count: 3)
                lf_cms_collision_block_corner(entry.vol, block, &corner)
                let mesh = made.flatMap { solid($0, world) }
                let at = world.relative(to: .zero, localOrigin: .zero)
                let c = Vec3(corner[0], corner[1], corner[2])
                // In doubles: the corner is kilometres from the volume's middle.
                let place = SIMD3<Double>(Double(at.c3.x), Double(at.c3.y), Double(at.c3.z))
                    + SIMD3<Double>(Double(at.c0.x), Double(at.c0.y), Double(at.c0.z)) * Double(c.x)
                    + SIMD3<Double>(Double(at.c1.x), Double(at.c1.y), Double(at.c1.z)) * Double(c.y)
                    + SIMD3<Double>(Double(at.c2.x), Double(at.c2.y), Double(at.c2.z)) * Double(c.z)
                walk.blocks[key] = Walk.Block(vol: entry.vol, edits: terrainEdits, mesh: mesh,
                                              body: mesh.map { walk.add($0, at: place) } ?? 0)
            }
        }
        return ready
    }

    /// Takes a block's triangles, and gives them the volume's scale and turn.
    private func solid(_ made: OpaquePointer, _ world: Mat4) -> OpaquePointer? {
        defer { lf_cms_collision_mesh_destroy(made) }
        var xyz: UnsafePointer<Float>?, indices: UnsafePointer<UInt32>?
        var vertices: UInt32 = 0, count: UInt32 = 0
        lf_cms_collision_mesh_data(made, &xyz, &vertices, &indices, &count)
        guard let xyz, let indices else { return nil }
        let positions = (0..<Int(vertices)).map { Vec3(xyz[$0 * 3], xyz[$0 * 3 + 1], xyz[$0 * 3 + 2]) }
        return Walk.mesh(MeshData(positions: positions, normals: [], uvs: [],
                                  indices: Array(UnsafeBufferPointer(start: indices, count: Int(count)))), world)
    }

    private func drop(_ key: Walk.BlockKey, of walk: Walk) {
        guard let block = walk.blocks.removeValue(forKey: key) else { return }
        if block.body != 0 { lf_physics_remove(walk.physics, block.body) }
        lf_physics_mesh_destroy(block.mesh)
    }

    private func surroundParts(_ walk: Walk) {
        if let known = walk.piecesFor, known.constructs == scene.constructs, known.gates == gatesAt,
           Vec3(known.at - walk.position).length < 5 { return }
        let anchor = walk.position
        walk.piecesFor = (scene.constructs, gatesAt, anchor)
        var gone = Set(walk.pieces.keys)
        let reach = Vec3(repeating: Float(Walk.reach)), here = Vec3(anchor)
        let near = Dictionary(grouping: finder.touching(Box(min: here - reach, max: here + reach)), by: \.construct)
        for construct in scene.constructs {
            for (_, part) in near[construct.id] ?? [] {
                guard let def = buildCatalog[part.partId] else { continue }
                let base = partMatrix(part, in: construct, relativeTo: anchor)
                guard Double(Vec3(base.c3.x, base.c3.y, base.c3.z).length) < Walk.reach else { continue }
                let ref = PartRef(construct: construct.id, part: part.id)
                for (i, piece) in partPieces(def).enumerated() where piece.motion != .rotor {
                    var m = base
                    if case .panel(let travel) = piece.motion {
                        let open = gatesAt[construct.id]?[part.id] ?? construct.gateOpening(of: part, catalog: buildCatalog) ?? 0
                        m = m * Mat4.translation(Vec3(0, open * travel, 0))
                    }
                    let key = Walk.PieceKey(part: ref, piece: i)
                    gone.remove(key)
                    // Compared where it is in the world, not from the walker.
                    let world = m.relative(to: -anchor)
                    if let known = walk.pieces[key] {
                        if known.mesh == piece.mesh, known.at == world { continue }
                        lf_physics_remove(walk.physics, known.body)
                    }
                    if walk.pieceMeshes[piece.mesh] == nil, let data = meshData[piece.mesh] {
                        // A model's own turn and scale go into its mesh.
                        walk.pieceMeshes[piece.mesh] = Walk.mesh(data, piece.local)
                    }
                    guard let mesh = walk.pieceMeshes[piece.mesh] else {
                        walk.pieces[key] = nil
                        continue
                    }
                    let at = m.transformPoint(piece.local.transformPoint(.zero))
                    let body = walk.add(mesh, at: anchor + SIMD3<Double>(at), Quat(rotationMatrix: m))
                    walk.pieces[key] = (body, piece.mesh, world)
                }
            }
        }
        for key in gone { lf_physics_remove(walk.physics, walk.pieces.removeValue(forKey: key)!.body) }
    }

    /// The scene's own meshes. Scripts move them, so they are looked at anew
    /// every frame.
    private func surroundNodes(_ walk: Walk) {
        var gone = Set(walk.nodes.keys)
        for (node, world) in zip(scene.nodes, scene.worldMatrices()) {
            let meshId = node.mesh
            guard node.volume == nil, node.voxel == nil, let data = meshData[meshId],
                  let bounds = meshes.bounds(of: meshId) else { continue }
            let scale = max(world.transformDirection(Vec3(1, 0, 0)).length, world.transformDirection(Vec3(0, 1, 0)).length,
                            world.transformDirection(Vec3(0, 0, 1)).length)
            let center = world.transformPoint((bounds.min + bounds.max) * 0.5)
            let radius = (bounds.max - bounds.min).length * 0.5 * scale
            guard Vec3(SIMD3<Double>(center) - walk.position).length - radius < Float(Walk.reach) else { continue }
            gone.remove(node.id)
            let at = SIMD3<Double>(Double(world.c3.x), Double(world.c3.y), Double(world.c3.z))
            if let known = walk.nodes[node.id] {
                if known.world == world, known.meshId == meshId { continue }
                if known.meshId == meshId, known.world.c0 == world.c0, known.world.c1 == world.c1, known.world.c2 == world.c2 {
                    lf_physics_move(walk.physics, known.body, [at.x, at.y, at.z], [0, 0, 0, 1])
                    walk.nodes[node.id]!.world = world
                    continue
                }
                remove(node.id, of: walk)
            }
            guard let mesh = Walk.mesh(data, world) else { continue }
            walk.nodes[node.id] = (walk.add(mesh, at: at), meshId, mesh, world)
        }
        for id in gone { remove(id, of: walk) }
    }

    private func remove(_ id: Int32, of walk: Walk) {
        guard let node = walk.nodes.removeValue(forKey: id) else { return }
        lf_physics_remove(walk.physics, node.body)
        lf_physics_mesh_destroy(node.mesh)
    }

    // MARK: The figure

    private func figure() -> WalkFigure {
        if let known = walkFigure { return known }
        var figure = WalkFigure()
        do {
            guard let url = Bundle.module.url(forResource: "person.glb", withExtension: nil, subdirectory: "Parts") else {
                throw EngineFailure(message: "no person.glb")
            }
            let model = try GLTFModel.load(contentsOf: url)
            for node in model.nodes {
                let mesh = node.mesh.map { model.meshes[$0] }
                figure.nodes.append((node.name, node.parent, node.transform.matrix,
                                     try mesh.flatMap { try addMesh("walk:\(node.name)", $0.data) },
                                     mesh?.color ?? Vec4(1, 1, 1, 1), mesh?.roughness ?? 0.8))
            }
        } catch { log("walk: \(error)") }
        walkFigure = figure
        return figure
    }

    func appendWalker(eye: SIMD3<Double>, into instances: inout [LFInstance]) {
        // From inside the head there is only its back to see.
        guard let walk, walk.room > 0.6 else { return }
        let up = walk.up, z = walk.facing, x = up.cross(z).normalized
        let at = Vec3(walk.position - eye)
        let swing = min(walk.stride, 1.8), run = max(0, swing - 1), phase = walk.phase
        // Hips drop as the legs part.
        let bob = -0.03 * swing * abs(sinf(phase))
        let swim = walk.swim, stroke = walk.stroke, chest: Float = 1.3
        let place = Mat4(Vec4(x.x, x.y, x.z, 0), Vec4(up.x, up.y, up.z, 0), Vec4(z.x, z.y, z.z, 0),
                         Vec4(at.x, at.y, at.z, 1)) * .translation(Vec3(0, bob * (1 - swim) + chest, 0))
            * .rotationX(0.12 * run * (1 - swim) + walk.lean) * .translation(Vec3(0, -chest, 0))
        /// Turns a limb about its joint: forward is negative.
        func turn(_ name: String) -> Float {
            let side: Float = name.hasSuffix("l") ? 0 : .pi
            let s = sinf(phase + side), c = cosf(phase + side)
            let joint = name.dropLast()
            if swim > 0.01 {
                // Treading water, and a crawl: the arms go right round.
                let (tread, crawl): (Float, Float) = switch joint {
                case "leg": (-0.55 + 0.3 * s, 0.2 * sinf(3 * phase + side))
                case "shin": (0.95 + 0.35 * c, 0.15 + 0.12 * cosf(3 * phase + side))
                case "arm": (-0.75 + 0.25 * s, atan2f(s, c))
                case "fore": (-0.8 + 0.3 * c, -0.25 - 0.45 * max(0, s))
                default: (0, 0)
                }
                return walking(joint, s, c) * (1 - swim) + (tread + (crawl - tread) * stroke) * swim
            }
            return walking(joint, s, c)
        }
        func walking(_ joint: Substring, _ s: Float, _ c: Float) -> Float {
            switch joint {
            case "leg": return -0.42 * swing * s - 0.12 * run
            // It bends while the leg comes forward.
            case "shin": return 0.08 * swing + (0.75 * swing + 0.5 * run) * max(0, c)
            case "arm": return 0.38 * swing * s
            case "fore": return -0.12 - 0.2 * swing - 1.0 * run
            default: return 0
            }
        }
        var worlds: [Mat4] = []
        for node in figure().nodes {
            let world = (node.parent >= 0 ? worlds[node.parent] : place) * node.local * .rotationX(turn(node.name))
            worlds.append(world)
            guard let mesh = node.mesh, let handle = meshHandles[mesh] else { continue }
            var inst = LFInstance()
            setModel(&inst, world)
            inst.mesh = handle
            inst.color = (node.color.x, node.color.y, node.color.z, 1)
            inst.roughness = node.roughness
            instances.append(inst)
        }
    }
}
