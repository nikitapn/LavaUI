import CLavaForgeCMS
import CLavaForgePhysics
import Foundation
import LavaForgeCore
import LavaForgeMath

/// A loose node (`SceneNode.loose`) as the physics has it. The node's
/// transform in the playing scene follows it; the authored one is where it
/// was put, and where Reset puts it back.
struct Loose {
    /// What its body was made of.
    struct Make: Equatable {
        var density: Float
        var hulls: [(mesh: Int32, at: Mat4)]
        static func == (a: Self, b: Self) -> Bool {
            a.density == b.density && a.hulls.count == b.hulls.count
                && zip(a.hulls, b.hulls).allSatisfy { $0.mesh == $1.mesh && $0.at == $1.at }
        }
    }

    var make: Make
    /// In doubles, as the node's floats are a millimetre coarse on a planet.
    var at: SIMD3<Double>
    var turn: Quat
    /// What the node was last given.
    var written: Transform
    /// 0 while it sleeps too far off for anything to touch it.
    var body: UInt64 = 0
    var awake = true
    /// Held by the gizmo.
    var dragged = false
    /// It fell out of the world, or is not solid.
    var lost = false
    /// The ship that flies with it (ShipController).
    var aboard: Int32?
    var velocity = Vec3(0, 0, 0)
    /// It did in the last ticks, and its node has not followed yet.
    var moved = false
    /// Where it is drawn, by the time a frame is about.
    var shown = SIMD3<Double>.zero
    var middle: SIMD3<Double>
    var reach: Double
    var mass: Float = 0
    /// How high the water stood over its middle when it was last asked.
    var depth: Float = 0
}

extension Engine {
    /// Loose things sleep without a body beyond this from whoever looks, metres.
    private static let looseSight = 30.0
    /// The most points the flood copies its water for.
    private static let looseWatched = 48

    /// The solid world, made when first asked for.
    func solidWorld() -> SolidWorld {
        if let solid { return solid }
        let made = SolidWorld()
        solid = made
        return made
    }

    /// Everything that moves by itself: the walker, and what is loose. What is
    /// solid round them is seen to once a frame, and what they do at each of
    /// its `ticks`; then the scene and the camera follow.
    func advancePhysics(_ ticks: Range<Int>, frame: Double) {
        let any = scene.nodes.contains { $0.loose != nil }
        guard !players.isEmpty || any else {
            if solid != nil {
                solid = nil
                forgetWatchedWater()
            }
            return
        }
        let solid = solidWorld()
        let volumes = volumeFrames(), worlds = scene.worldMatrices()
        let falling = syncLoose(solid, worlds)
        let anchors = surround(solid, volumes, worlds, falling: falling, waiting: false)
        watchWater(solid, volumes)
        pressWalk()
        for tick in ticks { stepPhysics(solid, volumes, tick, ready: anchors.ready, players: anchors.players) }
        if !paused { showLoose(solid, worlds) }
        for walk in players {
            // With their ship, or as they go.
            let ship = walk.ship.flatMap { solid.loose[$0] }
            walk.shown = walk.position + (ship.map { $0.shown - $0.at } ?? SIMD3<Double>(walk.velocity) * clock.owed)
        }
        if let walk { showWalk(walk, Float(frame)) }
    }

    /// One tick. Paused, only the players go on. `players`: whose ground is there.
    private func stepPhysics(_ solid: SolidWorld, _ volumes: [VolumeFrame], _ tick: Int, ready: Bool, players there: Set<Int32>) {
        doAsked()
        if !paused { flyShips(solid, volumes) }
        let pulls = paused ? nil : looseStep(solid, volumes, tick, ready: ready)
        for walk in players { stepWalk(walk, volumes, ready: there.contains(walk.id)) }
        if let pulls {
            lf_physics_step(solid.physics, pulls, UInt32(pulls.count), Float(SimClock.step))
            settleLoose(solid, volumes)
            followCargo(solid)
        }
        carryPlayers(solid)
    }

    /// Makes what the players and the loose things could touch solid. The
    /// players whose ground is there, and whether that of everything that moves is.
    @discardableResult
    func surround(_ solid: SolidWorld, _ volumes: [VolumeFrame], _ worlds: [Mat4], falling: Set<Int32>,
                  waiting: Bool, joining: Walk? = nil) -> (players: Set<Int32>, ready: Bool) {
        let everybody = players + (joining.map { [$0] } ?? [])
        // Who is in a ship that flies is held by it.
        let afoot = everybody.filter { $0.ship == nil }
        var anchors = afoot.map {
            SolidWorld.Anchor(at: $0.position + SIMD3<Double>($0.up * 0.9), terrain: 8, reach: Walk.reach, walker: true)
        }
        var watchers = everybody.map(\.position)
        if walk == nil, joining?.id != Self.me { watchers += [camera.preciseEye, camera.preciseTarget] }
        // What sleeps far from everybody does without a body and ground.
        // Unless something that moves could come to touch it.
        let movers = solid.loose.values.filter { $0.awake && !$0.lost }.map { ($0.middle, $0.reach) }
        var live: [Int32] = []
        for (id, thing) in solid.loose where !thing.lost && thing.aboard == nil {
            if let ship = ships[id], ship.engines, thing.body != 0 {
                // High up there is nothing to touch, and low down it is going on.
                guard ship.height < 120 else { continue }
                live.append(id)
                anchors.append(.init(at: thing.middle + SIMD3<Double>(ship.velocity * 0.15), terrain: thing.reach + 1, reach: thing.reach + 3,
                                     world: ship.world))
                continue
            }
            let seen = watchers.contains { Vec3($0 - thing.middle).length < Float(Self.looseSight + thing.reach) }
                || (!thing.awake && movers.contains { Vec3($0.0 - thing.middle).length < Float($0.1 + thing.reach + 3) })
            if thing.awake || seen {
                live.append(id)
                anchors.append(.init(at: thing.middle, terrain: thing.reach + 0.6, reach: thing.reach + 2))
            } else if thing.body != 0 {
                lf_physics_remove(solid.physics, thing.body)
                solid.loose[id]!.body = 0
            }
        }
        let mine = anchors.map { blocks(round: $0, volumes) }
        var wanted: [(key: SolidWorld.BlockKey, urgent: Bool)] = [], place: [SolidWorld.BlockKey: Int] = [:]
        for (key, urgent) in mine.joined() {
            if let i = place[key] {
                wanted[i].urgent = wanted[i].urgent || urgent
            } else {
                place[key] = wanted.count
                wanted.append((key, urgent))
            }
        }
        let missing = makeTerrain(solid, wanted, volumes, waiting: waiting)
        // Those near the walker are within what is there for him.
        placeParts(solid, anchors.filter { a in
            a.walker || !afoot.contains { Vec3($0.position - a.at).length + Float(a.reach) + 5 < Float(Walk.reach) }
        })
        placeNodes(solid, anchors, worlds, falling: falling)

        func there(_ i: Int) -> Bool { missing.isEmpty || mine[i].allSatisfy { !$0.urgent || !missing.contains($0.key) } }
        var ready = true
        let first = afoot.count
        for (i, id) in live.enumerated() {
            if there(first + i) {
                if solid.loose[id]!.body == 0 { embody(id, in: solid) }
            } else if solid.loose[id]!.awake, !(ships[id].map { $0.engines && $0.height > 12 } ?? false) { ready = false }
        }
        return (Set(afoot.indices.filter(there).map { afoot[$0].id }), ready)
    }

    /// Gives a loose node its body, with its ground already there.
    private func embody(_ id: Int32, in solid: SolidWorld) {
        guard var thing = solid.loose[id] else { return }
        var xyz: [Float] = [], counts: [UInt32] = []
        for hull in thing.make.hulls {
            guard let data = meshData[hull.mesh] else { continue }
            if hull.mesh == shipMesh {
                for part in ShipModel.hulls {
                    for p in part {
                        let q = hull.at.transformPoint(p)
                        xyz += [q.x, q.y, q.z]
                    }
                    counts.append(UInt32(part.count))
                }
                continue
            }
            for p in data.positions {
                let q = hull.at.transformPoint(p)
                xyz += [q.x, q.y, q.z]
            }
            counts.append(UInt32(data.positions.count))
        }
        thing.body = lf_loose_add(solid.physics, xyz, counts, UInt32(counts.count), thing.make.density,
                                  // A ship's floor holds what is in it when it stands on a slope.
                                  isShip(id) ? 1.6 : 0.6,
                                  [thing.at.x, thing.at.y, thing.at.z],
                                  [thing.turn.x, thing.turn.y, thing.turn.z, thing.turn.w], thing.awake ? 1 : 0)
        var state = LFLoose()
        if thing.body == 0 || lf_loose_get(solid.physics, thing.body, &state) == 0 {
            // A plane, or nothing at all: there is nothing to fall.
            thing.lost = true
        } else {
            thing.middle = SIMD3(state.middle.0, state.middle.1, state.middle.2)
            thing.reach = Double(state.reach)
            thing.mass = state.mass
        }
        solid.loose[id] = thing
    }

    /// Takes in what was edited, moved by hand or a script, reset or undone.
    /// Returns the loose nodes and all that hangs on them.
    @discardableResult
    func syncLoose(_ solid: SolidWorld, _ worlds: [Mat4]) -> Set<Int32> {
        var root: [Int32: Int32] = [:]
        var made: [Int32: (index: Int, make: Loose.Make)] = [:]
        // Each node's place in the space of the loose one it hangs on.
        var local: [Int32: Mat4] = [:]
        for (i, node) in scene.nodes.enumerated() {
            if let on = root[node.parent] {
                root[node.id] = on
                let at = local[node.parent]! * node.transform.matrix
                local[node.id] = at
                if node.mesh >= 0, node.volume == nil, node.voxel == nil { made[on]!.make.hulls.append((node.mesh, at)) }
            } else if let loose = node.loose, node.voxel == nil {
                root[node.id] = node.id
                let own = node.parent < 0 ? node.transform.scale : worlds[i].scales
                let at = Mat4.scale(own)
                local[node.id] = at
                made[node.id] = (i, .init(density: loose.density, hulls: node.mesh >= 0 ? [(node.mesh, at)] : []))
            }
        }
        for id in solid.loose.keys where made[id] == nil {
            lf_physics_remove(solid.physics, solid.loose.removeValue(forKey: id)!.body)
        }
        for (id, (i, make)) in made {
            let node = scene.nodes[i], dragged = activeDrag?.nodeID == id
            if var known = solid.loose[id] {
                if known.make == make, known.written == node.transform, known.dragged == dragged { continue }
                let moved = known.written != node.transform
                if moved, ships[id] != nil { ground(id, solid) }
                if moved { (known.at, known.turn, known.written) = (worlds[i].position, worlds[i].turn, node.transform) }
                known.middle += known.at - (solid.loose[id]!.at)
                known.shown = known.at
                known.velocity = .zero
                known.awake = true
                known.lost = false
                known.dragged = dragged
                if known.make != make {
                    lf_physics_remove(solid.physics, known.body)
                    (known.body, known.make) = (0, make)
                } else if known.body != 0, moved || dragged {
                    lf_loose_place(solid.physics, known.body, [known.at.x, known.at.y, known.at.z],
                                   [known.turn.x, known.turn.y, known.turn.z, known.turn.w])
                } else if known.body != 0 {
                    lf_loose_wake(solid.physics, known.body)
                }
                solid.loose[id] = known
            } else {
                var box: Box?
                for hull in make.hulls {
                    guard let bounds = meshes.bounds(of: hull.mesh) else { continue }
                    let corners = (0..<8).map { k in
                        hull.at.transformPoint(Vec3(k & 1 == 0 ? bounds.min.x : bounds.max.x, k & 2 == 0 ? bounds.min.y : bounds.max.y,
                                                    k & 4 == 0 ? bounds.min.z : bounds.max.z))
                    }
                    box = Box(around: corners + (box.map { [$0.min, $0.max] } ?? []))
                }
                let at = worlds[i].position, turn = worlds[i].turn
                let middle = box.map { turn.matrix.transformDirection(($0.min + $0.max) * 0.5) } ?? .zero
                // It lies where it was put or saved: it wakes when the ground
                // there is ready.
                solid.loose[id] = Loose(make: make, at: at, turn: turn, written: node.transform, dragged: dragged, lost: box == nil,
                                        shown: at, middle: at + SIMD3<Double>(middle), reach: box.map { Double(($0.max - $0.min).length) / 2 } ?? 0)
            }
        }
        return Set(root.keys)
    }

    /// Wakes what sleeps within `far` of `p`.
    func stir(_ solid: SolidWorld, near p: SIMD3<Double>, _ far: Double) {
        for (id, thing) in solid.loose where !thing.awake && !thing.lost
            && Double(Vec3(thing.middle - p).length) < far + thing.reach { rouse(id, solid) }
    }

    private func rouse(_ id: Int32, _ solid: SolidWorld) {
        guard let thing = solid.loose[id], !thing.awake, !thing.lost else { return }
        solid.loose[id]!.awake = true
        if thing.body != 0 { lf_loose_wake(solid.physics, thing.body) }
    }

    /// What acts on each thing that is awake. Nil to wait a tick for the
    /// ground under one of them.
    private func looseStep(_ solid: SolidWorld, _ volumes: [VolumeFrame], _ tick: Int, ready: Bool) -> [LFPull]? {
        // Those without a body do not feel their ground go: after an edit
        // they are woken in turn, and lie down again if nothing is amiss.
        if solid.suspectsFor?.edits != terrainEdits || solid.suspectsFor?.gates != gatesAt || solid.suspectsFor?.constructs != scene.constructs {
            let first = solid.suspectsFor == nil
            solid.suspectsFor = (terrainEdits, scene.constructs, gatesAt)
            if !first {
                let queued = Set(solid.suspects)
                solid.suspects += solid.loose.filter { !$0.value.awake && $0.value.body == 0 && !queued.contains($0.key) }.keys
            }
        }
        if !solid.suspects.isEmpty, solid.loose.values.reduce(0, { $0 + ($1.awake ? 1 : 0) }) < 64 {
            for id in solid.suspects.prefix(8) { rouse(id, solid) }
            solid.suspects.removeFirst(min(8, solid.suspects.count))
        }
        if !ready, solid.held < 20 {
            solid.held += 1
            return nil
        }
        solid.held = 0
        // Held still it would fall asleep, and stay behind.
        var held: [Int32: Walk] = [:]
        for walk in players {
            guard let hold = walk.hold else { continue }
            held[hold.node] = walk
            rouse(hold.node, solid)
        }
        var pulls: [LFPull] = []
        for (id, thing) in solid.loose where thing.body != 0 && !thing.dragged {
            // A sleeper is asked now and then whether the water has come.
            guard thing.awake || (Int(id) + tick) % 16 == 0 else { continue }
            let volumes = ships[id] == nil ? volumes : self.volumes(of: id, volumes)
            let (up, gravity) = pull(at: thing.middle, volumes)
            // From its lowest: over the surface there is no water to be found.
            // Something large may reach through shallow water into its bed, where
            // there is none either.
            var low = thing.reach + 0.1
            var found = water(at: thing.middle - SIMD3<Double>(up) * low, volumes)
            while found == nil, low > 0.8 {
                low -= max(0.7, thing.reach / 5)
                found = water(at: thing.middle - SIMD3<Double>(up) * low, volumes)
            }
            let depth = found.map { $0.depth - Float(low) } ?? -.infinity
            if !thing.awake {
                let wet = max(depth, -Float(thing.reach)), was = max(thing.depth, -Float(thing.reach))
                if abs(wet - was) > 0.04 { rouse(id, solid) } else { continue }
            }
            solid.loose[id]!.depth = depth
            let lift = buried(at: thing.middle, up: up, volumes)
            if lift > 0 {
                let to = thing.at + SIMD3<Double>(up) * lift
                lf_loose_place(solid.physics, thing.body, [to.x, to.y, to.z], [thing.turn.x, thing.turn.y, thing.turn.z, thing.turn.w])
            }
            var pull = LFPull()
            pull.body = thing.body
            pull.gravity = (up.x * -gravity, up.y * -gravity, up.z * -gravity)
            if let found {
                let surface = thing.middle + SIMD3<Double>(up) * Double(depth)
                pull.wet = 1
                pull.surface = (surface.x, surface.y, surface.z)
                pull.flow = (found.flow.x, found.flow.y, found.flow.z)
            }
            if let walk = held[id], let hold = walk.hold { carry(hold, walk, &pull) }
            if let ship = ships[id], ship.engines {
                pull.driven = 1
                pull.velocity = (ship.wish.x, ship.wish.y, ship.wish.z)
                pull.eager = 1.6
                pull.turn = (ship.turn.x, ship.turn.y, ship.turn.z, ship.turn.w)
            }
            pulls.append(pull)
        }
        return pulls
    }

    /// Where their bodies are after a tick.
    private func settleLoose(_ solid: SolidWorld, _ volumes: [VolumeFrame]) {
        for (id, was) in solid.loose where was.body != 0 && !was.dragged {
            var state = LFLoose()
            guard lf_loose_get(solid.physics, was.body, &state) != 0 else { continue }
            // One that was asleep may have been run into.
            guard was.awake || state.awake != 0 else { continue }
            var thing = was
            thing.awake = state.awake != 0
            thing.at = SIMD3(state.position.0, state.position.1, state.position.2)
            thing.turn = Quat(x: state.rotation.0, y: state.rotation.1, z: state.rotation.2, w: state.rotation.3)
            thing.middle = SIMD3(state.middle.0, state.middle.1, state.middle.2)
            thing.velocity = thing.awake ? Vec3(state.velocity.0, state.velocity.1, state.velocity.2) : .zero
            thing.moved = true
            if fellOut(thing.middle, self.volumes(of: id, volumes)) {
                thing.lost = true
                thing.awake = false
                thing.body = 0
                lf_physics_remove(solid.physics, was.body)
            }
            solid.loose[id] = thing
        }
    }

    /// The scene's nodes go where their bodies went.
    private func showLoose(_ solid: SolidWorld, _ worlds: [Mat4]) {
        for (i, node) in scene.nodes.enumerated() where node.loose != nil {
            guard var thing = solid.loose[node.id], !thing.dragged, thing.moved || (thing.awake && thing.body != 0) else { continue }
            thing.moved = false
            // Where it will be by the time this frame is about.
            let shown = thing.at + SIMD3<Double>(thing.velocity) * clock.owed
            thing.shown = shown
            var next = node.transform
            let parent = node.parent
            if parent >= 0, let world = worldMatrix(of: parent), let inverse = world.inverse {
                next.position = Vec3(inverse.transform(shown))
                next.rotation = (world.turn.conjugate * thing.turn).normalized
            } else {
                next.position = Vec3(shown)
                next.rotation = thing.turn
            }
            scene.update(at: i) { $0.transform = next }
            thing.written = next
            solid.loose[node.id] = thing
            dirty = true
        }
        showCargo(solid)
    }

    private func fellOut(_ p: SIMD3<Double>, _ volumes: [VolumeFrame]) -> Bool {
        let planets = volumes.filter { $0.radius > 0 }
        guard !planets.isEmpty else { return p.y < -500 }
        return planets.allSatisfy { volume in
            let q = volume.inverse.transformPoint(Vec3(p))
            return q.length < volume.radius * 0.5
        }
    }

    /// Has the floods keep a copy of the water round everybody who may be in it.
    private func watchWater(_ solid: SolidWorld, _ volumes: [VolumeFrame]) {
        guard !floods.isEmpty else { return }
        var points = players.map(\.position)
        let live = solid.loose.values.filter { $0.body != 0 }
        // Those that move first.
        points += (live.filter(\.awake) + live.filter { !$0.awake }).prefix(Self.looseWatched).map(\.middle)
        for volume in volumes {
            guard let flood = floods[volume.id], flood.vol == volume.vol else { continue }
            let xyz = points.flatMap { p -> [Float] in
                let q = volume.inverse.transformPoint(Vec3(p))
                return [q.x, q.y, q.z]
            }
            if lf_cms_flood_watch(flood.handle, xyz, UInt32(points.count)) == 1, flood.sleeping || paused, !flood.failed,
               !flood.waitingForLakes {
                let eye = volume.inverse.transformPoint(camera.eye)
                _ = lf_cms_flood_step(flood.handle, 0, eye.x, eye.y, eye.z)
            }
        }
    }

    // MARK: Edits

    /// `density` in kg/m3; 0 for fixed.
    func setLoose(node id: Int32, density: Float) {
        guard let node = scene[id], node.voxel == nil, node.volume == nil, node.camera == nil, node.light == nil, density.isFinite else { return }
        let loose = density > 0 ? LooseBody(density: min(max(density, LooseBody.densities.lowerBound), LooseBody.densities.upperBound)) : nil
        let label = node.loose == nil ? "Make Loose" : loose == nil ? "Fix in Place" : "Density"
        edit(label, key: loose != nil && node.loose != nil ? "density \(id)" : nil) {
            // Fixed where it has got to.
            if loose == nil { authored.update(id) { $0.transform = node.transform } }
            scene.update(id) { $0.loose = loose }
            authored.update(id) { $0.loose = loose }
        }
        dirty = true
        if id == selected { sendScene() }
    }

    /// Where something `tall` metres high goes when it is added: in front of
    /// the walker, or on what the middle of the view is on.
    func dropPlace(tall: Float) -> Transform {
        let volumes = volumeFrames()
        if let walk {
            // Something large, clear of them.
            let at = walk.head + SIMD3<Double>(walk.heading * (tall > 1 ? 9 : 1.3) + walk.up * (tall > 1 ? 0.8 : 0))
            return Transform(position: Vec3(at), rotation: Construct.planetOrientation(up: walk.up))
        }
        var far = Double(camera.distance)
        let eye = camera.preciseEye, look = SIMD3<Double>(camera.forward)
        if let ray = buildWorldRay(x: 0.5, y: 0.5), let hit = buildPartHit(ray) { far = min(far, Double(hit.distance)) }
        var ground = Double.infinity
        for volume in volumes {
            if let hit = raycastVoxel(nodeID: volume.id, x: 0.5, y: 0.5) {
                ground = min(ground, Double((hit.world - camera.eye).length))
            }
        }
        if ground.isFinite { far = buildWorldRay(x: 0.5, y: 0.5).flatMap { buildPartHit($0) }.map { min(ground, Double($0.distance)) } ?? ground }
        let at = eye + look * far
        let up = up(at: at, volumes)
        // Dropped a little, and towards the eye, clear of a wall that is looked at.
        return Transform(position: Vec3(at + SIMD3<Double>(up) * Double(tall * 0.5 + 0.1) - look * Double(tall * 0.5)),
                         rotation: Construct.planetOrientation(up: up))
    }

    // MARK: Carrying

    /// The loose thing in the middle of the walker's view, near enough to lift
    /// and not too heavy, and how far off along the view.
    func liftable(_ walk: Walk) -> (node: Int32, far: Double)? {
        guard walk.hold == nil, let ray = buildWorldRay(x: 0.5, y: 0.5), let solid else { return nil }
        func thing(_ from: SIMD3<Double>, _ dir: SIMD3<Double>, _ reach: Double) -> (node: Int32, far: Double)? {
            let way = Vec3(dir * reach)
            var body: UInt64 = 0
            let hit = Double(lf_physics_ray_loose(solid.physics, [from.x, from.y, from.z], [way.x, way.y, way.z], &body)) * reach
            guard body != 0, let (id, thing) = solid.loose.first(where: { $0.value.body == body }), canLift(id, thing, walk),
                  Vec3(from + dir * hit - walk.head).length < Walk.armsReach else { return nil }
            return (id, hit)
        }
        // The camera looks past the shoulder: close by, what the figure
        // itself looks at counts too.
        return thing(ray.origin, ray.dir, 14)
            ?? thing(walk.head, SIMD3<Double>(walk.forward), Double(Walk.armsReach)).map { ($0.node, .infinity) }
    }

    func canLift(_ id: Int32, _ thing: Loose, _ walk: Walk) -> Bool {
        walk.hold == nil && walk.ship == nil && thing.body != 0 && !thing.lost && !thing.dragged && holder(of: id) == nil
            && thing.mass * walk.gravity <= Walk.strength
    }

    func pickUp(_ id: Int32, _ walk: Walk) {
        guard let thing = solid?.loose[id] else { return }
        walk.hold = .init(node: id, turn: (walk.bearing.conjugate * thing.turn).normalized)
        solid?.loose[id]?.awake = true
        dirty = true
    }

    /// Lets go of what is carried, or throws it.
    func letGo(_ walk: Walk, throwing: Bool) {
        guard let hold = walk.hold else { return }
        walk.hold = nil
        dirty = true
        guard let solid, let thing = solid.loose[hold.node], thing.body != 0 else { return }
        // A push of so much, but nothing is thrown like a stone.
        let speed: Float = throwing ? min(250 / max(thing.mass, 1), 9) : 0
        let v = walk.velocity + (walk.forward + walk.up * 0.25).normalized * speed
        lf_loose_set_velocity(solid.physics, thing.body, [v.x, v.y, v.z])
    }

    private func carry(_ hold: Walk.Hold, _ walk: Walk, _ pull: inout LFPull) {
        guard let thing = solid?.loose[hold.node] else { return }
        let hands = hands(walk, thing)
        let turn = (walk.bearing * hold.turn).normalized
        pull.carried = 1
        pull.hands = (hands.x, hands.y, hands.z)
        pull.turn = (turn.x, turn.y, turn.z, turn.w)
    }

    private func hands(_ walk: Walk, _ thing: Loose) -> SIMD3<Double> {
        // Before the chest, higher as they look up, but never underfoot.
        let look = min(max(walk.pitch, -0.7), 0.9), far = Float(thing.reach) + 0.75
        return walk.position + SIMD3<Double>(walk.up * (1.25 + far * sinf(look)) + walk.heading * (far * cosf(look)))
    }

    /// Whatever is caught on something slips out of the hands.
    func checkHold(_ walk: Walk) {
        guard let hold = walk.hold else { return }
        guard let thing = solid?.loose[hold.node], !thing.lost, !thing.dragged else {
            walk.hold = nil
            return
        }
        walk.hold!.strained = Vec3(hands(walk, thing) - thing.middle).length > 1.2 ? hold.strained + SimClock.step : 0
        if walk.hold!.strained > 0.6 { letGo(walk, throwing: false) }
    }
}

extension Mat4 {
    var position: SIMD3<Double> { SIMD3(Double(c3.x), Double(c3.y), Double(c3.z)) }
    var scales: Vec3 { Vec3(Vec3(c0.x, c0.y, c0.z).length, Vec3(c1.x, c1.y, c1.z).length, Vec3(c2.x, c2.y, c2.z).length) }
    /// Its rotation, whatever its scale.
    var turn: Quat {
        func unit(_ c: Vec4) -> Vec4 {
            let v = Vec3(c.x, c.y, c.z).normalized
            return Vec4(v.x, v.y, v.z, 0)
        }
        return Quat(rotationMatrix: Mat4(unit(c0), unit(c1), unit(c2), Vec4(0, 0, 0, 1))).normalized
    }
}
