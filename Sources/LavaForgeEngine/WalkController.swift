import CLavaForgeCMS
import CLavaForgePhysics
import CLavaForgeRender
import Foundation
import LavaForgeAPI
import LavaForgeCore
import LavaForgeMath

/// Somebody on foot in the scene.
final class Walk {
    /// Solid things nearer than this are kept, metres.
    static let reach = 40.0
    /// What can be lifted, newtons (90 kg on Earth), and from how far off,
    /// metres from the head.
    static let strength: Float = 90 * VoxelConfig.earthGravity, armsReach: Float = 2.8

    let solid: SolidWorld
    var walker = LFWalker()
    var up = Vec3(0, 1, 0)
    /// How hard the ground pulls where they are, m/s².
    var gravity = VoxelConfig.earthGravity
    /// Where they are drawn, by the time a frame is about.
    var shown = SIMD3<Double>.zero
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

    /// A loose thing in the hands: turned so against the way they face.
    struct Hold {
        var node: Int32
        var turn: Quat
        /// How long it has been caught on something, seconds.
        var strained = 0.0
    }
    var hold: Hold?
    /// The ship they fly (ShipController), where they look from it, and from
    /// how far behind; nearer than 4 is from the helm.
    var helm: Int32?
    var helmLook = SIMD2<Float>.zero
    var helmFar: Float = 15
    /// How far the arms are round it, 0...1.
    var holding: Float = 0

    init(looking forward: Vec3, in solid: SolidWorld) {
        self.solid = solid
        heading = forward
        facing = forward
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
    var shownHead: SIMD3<Double> { shown + SIMD3<Double>(up * headHeight) }
    var swimming: Bool { walker.swimming != 0 }
    var forward: Vec3 { (heading * cosf(pitch) + up * sinf(pitch)).normalized }

    /// How far along `ray` something solid is, 0...1.
    func cast(_ origin: SIMD3<Double>, _ ray: Vec3) -> Float { solid.cast(origin, ray) }

    /// The way they face, standing up.
    var bearing: Quat {
        let right = up.cross(heading).normalized
        return Quat(rotationMatrix: Mat4(Vec4(right.x, right.y, right.z, 0), Vec4(up.x, up.y, up.z, 0),
                                         Vec4(heading.x, heading.y, heading.z, 0), Vec4(0, 0, 0, 1)))
    }

    /// Keeps headings on the ground as it curves away under the walker.
    static func across(_ v: Vec3, _ up: Vec3) -> Vec3 {
        let flat = v - up * v.dot(up)
        if flat.length > 1e-3 { return flat.normalized }
        return up.cross(abs(up.x) < 0.9 ? Vec3(1, 0, 0) : Vec3(0, 0, 1)).normalized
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
        guard let walk else { return }
        letGo(walk, throwing: false)
        self.walk = nil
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
        for (id, entry) in cmsVolumes where !isElsewhere(id, from: skyOver) {
            guard let world = worldMatrix(of: id), let inverse = world.inverse else { continue }
            let o = inverse.transformPoint(Vec3(eye)), d = inverse.transformDirection(look).normalized
            var hit = [Float](repeating: 0, count: 3)
            guard lf_cms_raycast(entry.vol, o.x, o.y, o.z, d.x, d.y, d.z,
                                 max(2048, o.length + 2 * entry.config.extent), &hit) != 0 else { continue }
            let p = SIMD3<Double>(world.transformPoint(Vec3(hit[0], hit[1], hit[2])))
            let far = Double((Vec3(p - eye)).length)
            if far < best { (best, aim) = (far, p) }
        }
        let solid = solidWorld(), volumes = volumeFrames(), worlds = scene.worldMatrices()
        let up = up(at: aim, volumes)
        let next = Walk(looking: Walk.across(look, up), in: solid)
        next.up = up
        next.position = aim
        surround(solid, volumes, worlds, falling: syncLoose(solid, worlds), waiting: true, walker: next)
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
        next.shown = next.position
        walk = next
        moveWalkCamera(next, 0)
    }

    // MARK: A tick and a frame

    /// The camera, and what it is on, where the last tick left them.
    func showWalk(_ walk: Walk, _ frame: Float) {
        if walk.helm != nil {
            followHelm(walk)
            reportShip(walk)
        }
        if walk.helm == nil {
            walk.shown = walk.position + SIMD3<Double>(walk.velocity) * clock.owed
            moveWalkCamera(walk, frame)
        }
        aimWalk(walk)
        dirty = true
    }

    /// One tick of theirs. `ready`: the ground they stand on is there.
    func stepWalk(_ walk: Walk, _ volumes: [VolumeFrame], ready: Bool) {
        guard walk.helm == nil else {
            walk.jump = false
            return
        }
        let flyKeys = walk.panel == nil ? self.flyKeys : []
        if walk.panel != nil { walk.jump = false }
        let (up, gravity) = pull(at: walk.position, volumes)
        walk.up = up
        walk.gravity = gravity
        walk.heading = Walk.across(walk.heading, up)
        walk.facing = Walk.across(walk.facing, up)
        // Held still rather than dropped through terrain not made yet.
        guard ready else { return }
        // Whoever ground is heaped on comes out on top of it.
        let lift = buried(at: walk.position + SIMD3<Double>(up) * 0.9, up: up, volumes)
        if lift > 0 {
            walk.position += SIMD3<Double>(up) * lift
            walk.walker.velocity = (0, 0, 0)
        }
        checkHold(walk)
        let right = walk.heading.cross(up)
        let along: Float = (flyKeys.contains(.forward) ? 1 : 0) - (flyKeys.contains(.backward) ? 1 : 0)
        let aside: Float = (flyKeys.contains(.right) ? 1 : 0) - (flyKeys.contains(.left) ? 1 : 0)
        let span = SimClock.step
        let water = water(at: walk.position, volumes)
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
        }
        // Under water, or looking well down to dive, it swims where it looks.
        let dives = walk.swimming && (walk.depth > 1.9 || walk.pitch < -0.7)
        var wish = (dives ? walk.forward : walk.heading) * along + right * aside
        if wish.length > 0 {
            let fast = flyKeys.contains(.boost)
            wish = wish.normalized * (walk.swimming ? (fast ? Self.crawlSpeed : Self.swimSpeed) : (fast ? Self.runSpeed : Self.walkSpeed))
        }

        let start = walk.position, surface = walk.depth, flow = walk.flow
        var input = LFWalkerInput(up: (up.x, up.y, up.z), wish: (wish.x, wish.y, wish.z), jump: walk.jump ? 1 : 0,
                                  depth: max(surface, 0), flow: (flow.x, flow.y, flow.z),
                                  rise: flyKeys.contains(.up) ? 1 : 0, sink: flyKeys.contains(.down) ? 1 : 0, gravity: gravity)
        lf_walker_step(walk.solid.physics, &walk.walker, &input, Float(span))
        walk.jump = false
        if surface > 0 { walk.depth = surface - Vec3(walk.position - start).dot(up) }
        if walk.walker.on_ground != 0 || walk.swimming {
            walk.lastGround = walk.position
            walk.falling = 0
        } else {
            walk.falling += span
            // Some 300 m, however hard it pulls.
            if walk.falling > 8 * Double((VoxelConfig.earthGravity / gravity).squareRoot()) {
                walk.walker = LFWalker()
                walk.position = walk.lastGround + SIMD3<Double>(up * 0.5)
                walk.falling = 0
            }
        }

        // A swimmer moves its limbs against the water, not the banks.
        let through = walk.swimming ? walk.velocity - flow : walk.velocity
        let v = through - up * through.dot(up), speed = v.length
        if walk.hold != nil {
            // They face what they carry, and walk backwards or aside with it.
            walk.facing = Walk.across(walk.facing + (walk.heading - walk.facing) * (1 - expf(-14 * Float(span))), up)
        } else if speed > 0.3 {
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
        walk.holding += ((walk.hold != nil ? 1 : 0) - walk.holding) * (1 - expf(-12 * Float(span)))
        walk.swim += ((walk.swimming ? 1 : 0) - walk.swim) * ease
        walk.stroke += ((strokes ? 1 : 0) - walk.stroke) * ease
        let lean = strokes ? acosf(min(max(through.normalized.dot(up), -1), 1)) * 0.93 : walk.swimming ? 0.15 : 0
        walk.lean += (lean - walk.lean) * ease
    }

    func turnWalk(dx: Float, dy: Float) {
        guard let walk else { return }
        if walk.helm != nil { return steer(walk, dx: dx, dy: dy) }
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
        if walk.helm != nil {
            let next = walk.helmFar * powf(0.88, notches)
            walk.helmFar = walk.helmFar < 4 ? (notches < 0 ? 9 : 1) : next < 8.5 ? 1 : min(next, 60)
            dirty = true
            return
        }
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
        let clear = max(0, walk.cast(walk.shownHead, right * (aside + gap)) * (aside + gap) - gap)
        let past = walk.shownHead + SIMD3<Double>(right * clear)
        let free = walk.cast(past, forward * -(walk.distance + gap)) * (walk.distance + gap) - gap
        var most = walk.distance
        // It stays on the side of the surface that the head is on.
        let over = walk.headHeight - walk.depth, slope = forward.dot(walk.up) * (over > 0 ? 1 : -1)
        if walk.depth > 0, slope > 0 { most = min(most, max((abs(over) - 0.1) / slope, 1.2)) }
        let room = max(0.05, min(free, most))
        walk.room = room < walk.room ? room : walk.room + (room - walk.room) * (1 - expf(-6 * delta))
        camera.follow(past, forward: forward, up: walk.up, distance: walk.room)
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
        let at = Vec3(walk.shown - eye)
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
            case "arm": return (1 - walk.holding) * 0.38 * swing * s - walk.holding * (0.95 + min(max(walk.pitch, -0.7), 0.9))
            case "fore": return (1 - walk.holding) * (-0.12 - 0.2 * swing - 1.0 * run) - walk.holding * 0.45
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
