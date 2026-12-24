import CLavaForgeCMS
import CLavaForgePhysics
import CLavaForgeRender
import Foundation
import LavaForgeAPI
import LavaForgeCore
import LavaForgeMath

/// A ship: a loose node with the ship's mesh (`ShipModel`). At rest it is a
/// heavy thing like any other. With its engines on it goes where it is told
/// to, and stands still in the air when it is told nothing.
struct Ship {
    /// The planet in whose space it is, as `OrbitCamera.world`: near which it
    /// lies in the scene says nothing once it is on its way to another.
    var world: Int32?
    var engines = false
    /// It puts itself down where it is.
    var landing = false
    /// It fell over, and turns itself up again: nobody could board it.
    var righting = false
    /// The way it is to be turned.
    var turn: Quat
    /// What it is told, m/s, and has.
    var wish = Vec3(0, 0, 0)
    var velocity = Vec3(0, 0, 0)
    /// Air under it, metres, or water.
    var height = 0.0
    /// For how long it has not come further down, seconds.
    var still = 0.0
    /// How hard the engines and the lifters blow, 0...1.
    var push: Float = 0
    var lift: Float = 0
    /// What lies in it, held in its place while it flies.
    var cargo: [(node: Int32, at: Vec3, turn: Quat)] = []
}

private extension Quat {
    func turn(_ v: Vec3) -> Vec3 { matrix.transformDirection(v) }
    static func from(right r: Vec3, up u: Vec3) -> Quat {
        let r = r.normalized, u = u.normalized, b = r.cross(u)
        return Quat(rotationMatrix: Mat4(Vec4(r.x, r.y, r.z, 0), Vec4(u.x, u.y, u.z, 0), Vec4(b.x, b.y, b.z, 0), Vec4(0, 0, 0, 1))).normalized
    }
}

private func length(_ v: SIMD3<Double>) -> Double { (v * v).sum().squareRoot() }

extension Engine {
    /// The fastest it goes, and as many times that with Shift, m/s.
    private static let shipSpeed: Float = 1000, shipBoost: Float = 2.5

    func isShip(_ id: Int32) -> Bool { scene[id].map { $0.mesh == shipMesh && $0.loose != nil } ?? false }

    /// The planets a ship can be near, in whose ground it could be: its own.
    func volumes(of ship: Int32, _ volumes: [VolumeFrame]) -> [VolumeFrame] {
        guard let world = ships[ship]?.world, volumes.contains(where: { $0.id == world }) else { return volumes }
        return volumes.filter { $0.id == world }
    }

    // MARK: Aboard

    /// The ship somebody stands in and faces the helm of.
    func helmable(_ walk: Walk) -> Int32? {
        guard walk.hold == nil, walk.helm == nil, let solid else { return nil }
        return solid.loose.first { id, thing in
            guard thing.body != 0, isShip(id) else { return false }
            let p = thing.turn.conjugate.turn(Vec3(walk.head - thing.at)), box = ShipModel.hold
            return p.x > box.min.x && p.x < box.max.x && p.y > box.min.y && p.y < box.max.y && p.z > box.min.z && p.z < 1.5
                && walk.forward.dot(thing.turn.turn(Vec3(0, 0, -1))) > 0.4
        }?.key
    }

    func takeHelm(_ id: Int32, _ walk: Walk) {
        guard let thing = solid?.loose[id] else { return }
        walk.helm = id
        walk.helmLook = .zero
        var ship = ships[id] ?? Ship(turn: thing.turn)
        ship.world = ship.world ?? shipWorld(at: thing.middle)
        ships[id] = ship
        dirty = true
    }

    private func shipWorld(at p: SIMD3<Double>) -> Int32? { world(at: p, volumeFrames())?.volume.id }

    /// Steps back from the helm of a ship that stands.
    func leaveHelm(_ walk: Walk) {
        guard let id = walk.helm else { return }
        walk.helm = nil
        walk.walker = LFWalker()
        if let thing = solid?.loose[id] {
            walk.position = thing.at + SIMD3<Double>(thing.turn.turn(ShipModel.helm + Vec3(0, 0.05, 0.9)))
            walk.heading = Walk.across(thing.turn.turn(Vec3(0, 0, -1)), up(at: thing.middle, volumeFrames()))
        }
        walk.lastGround = walk.position
        walk.pitch = -0.1
        walk.room = 0.05
        dirty = true
    }

    /// The mouse at the helm: turns a ship that flies, looks about in one that stands.
    func steer(_ walk: Walk, dx: Float, dy: Float) {
        guard let id = walk.helm, var ship = ships[id] else { return }
        let k: Float = 0.0022
        if ship.engines, !ship.landing {
            ship.turn = (ship.turn * Quat.axisAngle(Vec3(0, 1, 0), -dx * k) * Quat.axisAngle(Vec3(1, 0, 0), -dy * k)).normalized
            ships[id] = ship
        } else {
            walk.helmLook.x -= dx * k
            walk.helmLook.y = min(max(walk.helmLook.y - dy * k, -1.2), 1.0)
        }
        dirty = true
    }

    /// Left: has it land, or steps back from the helm once it stands.
    func helmButton(_ walk: Walk) {
        guard let id = walk.helm else { return }
        if ships[id]?.engines == true {
            ships[id]!.landing.toggle()
        } else {
            leaveHelm(walk)
        }
        dirty = true
    }

    /// Everybody and everything aboard, where the ship has gone. The view is
    /// from behind it, or from the helm.
    func followHelm(_ walk: Walk) {
        guard let id = walk.helm else { return }
        guard let thing = solid?.loose[id], !thing.lost, isShip(id), let ship = ships[id] else {
            walk.helm = nil
            return
        }
        let forward = thing.turn.turn(Vec3(0, 0, -1)), up = thing.turn.turn(Vec3(0, 1, 0))
        let helm = SIMD3<Double>(thing.turn.turn(ShipModel.helm))
        (walk.position, walk.shown) = (thing.at + helm, thing.shown + helm)
        (walk.up, walk.heading, walk.facing) = (up, forward, forward)
        walk.walker.velocity = (ship.velocity.x, ship.velocity.y, ship.velocity.z)
        (walk.stride, walk.swim, walk.lean, walk.depth, walk.holding) = (0, 0, 0, 0, 0.7)
        if ship.engines, !ship.landing { walk.helmLook *= 0.9 }
        let look = Quat.axisAngle(Vec3(0, 1, 0), walk.helmLook.x)
        let inside = walk.helmFar < 4
        // Outside, the way it is told to turn, which it follows.
        let turn = ((inside || !ship.engines ? thing.turn : ship.turn) * look
            * Quat.axisAngle(Vec3(1, 0, 0), walk.helmLook.y - (inside ? 0.04 : 0.13))).normalized
        let target = thing.shown + SIMD3<Double>(thing.turn.turn(inside ? Vec3(0, 0.62, -1.95) : Vec3(0, 1.6, 0)))
        var far = inside ? 0.05 : walk.helmFar
        if !inside {
            let volumes = volumes(of: id, volumeFrames())
            for _ in 0..<8 where solidAt(target - SIMD3<Double>(turn.turn(Vec3(0, 0, -1)) * (far + 0.5)), volumes) { far *= 0.75 }
        }
        walk.room = far
        camera.follow(target, forward: turn.turn(Vec3(0, 0, -1)), up: turn.turn(Vec3(0, 1, 0)), distance: far)
        camera.world = ship.world
        dirty = true
    }

    // MARK: Flying

    private func solidAt(_ p: SIMD3<Double>, _ volumes: [VolumeFrame]) -> Bool {
        volumes.contains {
            let q = $0.inverse.transformPoint(Vec3(p))
            return lf_cms_solid_at($0.vol, [q.x, q.y, q.z]) != 0
        }
    }

    /// How far it is from `p` to the ground or the sea along `way`, roughly, or
    /// `most`. Nil while the terrain cannot say.
    private func clearance(_ p: SIMD3<Double>, _ way: Vec3, _ volumes: [VolumeFrame], most: Double) -> Double? {
        for volume in volumes where volume.radius > 0 {
            // It is busy when not even its inside is solid.
            let deep = Vec3(0, volume.radius * 0.9, 0)
            if lf_cms_solid_at(volume.vol, [deep.x, deep.y, deep.z]) == 0 { return nil }
        }
        let seas = volumes.compactMap { v -> (VolumeFrame, Float)? in
            guard v.radius > 0, let sea = scene[v.id]?.voxel?.seaLevel else { return nil }
            return (v, v.radius + sea)
        }
        var far = 0.5
        while far < most {
            let q = p + SIMD3<Double>(way) * far
            if solidAt(q, volumes) || seas.contains(where: { $0.0.inverse.transformPoint(Vec3(q)).length < $0.1 }) { return far }
            far = far * 1.12 + 0.3
        }
        return most
    }

    /// Works out what each ship is to do this tick, and takes one to another
    /// planet's space that has come nearer to it.
    func flyShips(_ solid: SolidWorld, _ volumes: [VolumeFrame]) {
        for id in ships.keys where !isShip(id) || solid.loose[id] == nil { ground(id, solid) }
        let span = Float(SimClock.step)
        for (id, thing) in solid.loose where thing.body != 0 && !thing.lost && isShip(id) {
            let piloted = walk?.helm == id
            let own = self.volumes(of: id, volumes), (up, _) = pull(at: thing.middle, own)
            let tipped = thing.turn.turn(Vec3(0, 1, 0)).dot(up) < 0.6
            guard thing.awake || tipped || piloted || ships[id]?.engines == true else { continue }
            if thing.dragged {
                ground(id, solid)
                continue
            }
            var ship = ships[id] ?? Ship(turn: thing.turn)
            var state = LFLoose()
            _ = lf_loose_get(solid.physics, thing.body, &state)
            ship.velocity = Vec3(state.velocity.0, state.velocity.1, state.velocity.2)
            let climb = ship.velocity.dot(up)
            if let down = clearance(thing.at, -up, own, most: 3000) {
                ship.height = max(0, down + Double(ShipModel.ground))
            } else {
                ship.height = max(0, ship.height + Double(climb * span))
            }
            if ship.height > 2000, let planet = own.first(where: { $0.radius > 0 }) {
                ship.height = max(ship.height, Double(planet.inverse.transformPoint(Vec3(thing.at)).length - planet.radius) - 1000)
            }
            let keys = piloted ? flyKeys : []
            if !ship.engines {
                // Nobody falls out of the sky in it. From a wall it was set
                // down on the edge of it does: caught at once it would be put
                // back there, for ever.
                let falls = ship.height > 6 && climb < -12
                ship.still = tipped && ship.velocity.length < 0.5 ? ship.still + Double(span) : 0
                if falls || ship.still > 1 || keys.contains(.up) {
                    ship.righting = ship.still > 1
                    ship.engines = true
                    ship.landing = falls && !keys.contains(.up)
                    ship.turn = thing.turn
                    ship.still = 0
                    ship.world = ship.world ?? shipWorld(at: thing.middle)
                    stow(id, thing, &ship, solid)
                }
            }
            if ship.engines { command(&ship, thing, keys: keys, piloted: piloted, up: up, own, span) }
            ships[id] = ship
            if ship.engines {
                solid.loose[id]!.awake = true
                crossOver(id, solid)
            }
        }
    }

    private func command(_ ship: inout Ship, _ thing: Loose, keys: FlyKeys, piloted: Bool, up: Vec3, _ own: [VolumeFrame], _ span: Float) {
        func axis(_ a: FlyKeys, _ b: FlyKeys) -> Float { (keys.contains(a) ? 1 : 0) - (keys.contains(b) ? 1 : 0) }
        let ahead = axis(.forward, .backward), aside = axis(.right, .left), rise = axis(.up, .down)
        let roll = axis(.rollLeft, .rollRight)
        if !piloted { ship.landing = true } else if ahead != 0 || aside != 0 || rise > 0 || roll != 0 { ship.landing = false }
        let height = Float(ship.height), low = height < 10

        ship.turn = (ship.turn * Quat.axisAngle(Vec3(0, 0, 1), roll * 1.2 * span)).normalized
        let nose = ship.turn.turn(Vec3(0, 0, -1)), top = ship.turn.turn(Vec3(0, 1, 0)), right = ship.turn.turn(Vec3(1, 0, 0))
        if ship.landing || low {
            // Level, to stand on its feet.
            let tilt = top.cross(up), angle = atan2f(tilt.length, top.dot(up))
            if angle > 1e-3 {
                let about = tilt.length > 1e-4 ? tilt.normalized : right
                ship.turn = (Quat.axisAngle(about, angle * (1 - expf(-2.5 * span))) * ship.turn).normalized
            }
        } else if roll == 0, height < 4000 {
            // The horizon comes level by itself where there is one.
            let flat = nose.cross(up)
            if flat.length > 0.25 {
                let want = flat.normalized, angle = atan2f(right.cross(want).dot(nose), right.dot(want))
                ship.turn = (Quat.axisAngle(nose, angle * (1 - expf(-0.9 * span))) * ship.turn).normalized
            }
        }

        // Up and down are the planet's near it, and the ship's own far out.
        var way = nose * ahead + right * aside + (height < 4000 ? up : top) * rise
        if ship.landing { way = -up }
        if ship.righting {
            (way, ship.landing) = (up, true)
            ship.righting = thing.turn.turn(Vec3(0, 1, 0)).dot(up) < 0.97
        }
        if way.length > 1e-3 {
            way = way.normalized
            // Slower the nearer the ground is, and what is ahead.
            let most = Self.shipSpeed * (keys.contains(.boost) ? Self.shipBoost : 1)
            var speed = ship.righting ? 3 : min(8 + 0.7 * height, most) * (keys.contains(.boost) ? 1.6 : 1)
            let sinks = -way.dot(up)
            if sinks > 0.1 { speed = min(speed, (1.2 + 0.45 * height) / sinks) }
            if height < 3000, let free = clearance(thing.middle, way, own, most: 3000) {
                speed = min(speed, 1.2 + 0.6 * max(0, Float(free - thing.reach)) + (sinks > 0.5 ? 0.45 * height : 0))
            }
            ship.wish = way * min(speed, most)
        } else {
            ship.wish = .zero
        }
        let ease = 1 - expf(-6 * span)
        ship.push += ((ship.landing ? 0.12 : ahead > 0 ? (keys.contains(.boost) ? 1 : 0.75) : 0.18) - ship.push) * ease
        ship.lift += ((rise > 0 ? 1 : height < 4000 ? 0.5 : 0) - ship.lift) * ease

        // Down when it is told to go down and does not.
        let stands = !ship.righting && ship.landing || (rise < 0 && ahead == 0 && aside == 0)
        // On the ground, or on something built.
        let touches = (height < 3 && ship.velocity.dot(up) > -0.3) || ship.velocity.length < 0.3
        ship.still = stands && touches ? ship.still + Double(span) : 0
        if ship.still > 0.5 || (stands && thing.depth > -1) {
            ship.engines = false
            ship.landing = false
            ship.still = 0
            (ship.push, ship.lift) = (0, 0)
            ship.wish = .zero
            if let solid { unstow(&ship, solid) }
        }
    }

    // MARK: Cargo

    /// What is in the cabin when it takes off stays where it lies in there:
    /// nothing in it is thrown about by engines that no crate would survive.
    private func stow(_ id: Int32, _ thing: Loose, _ ship: inout Ship, _ solid: SolidWorld) {
        for (other, crate) in solid.loose where other != id && !crate.lost && !crate.dragged && crate.aboard == nil && !isShip(other) {
            guard scene[other]?.parent ?? 0 < 0 else { continue }
            let p = thing.turn.conjugate.turn(Vec3(crate.middle - thing.at)), box = ShipModel.hold
            guard p.x > box.min.x, p.x < box.max.x, p.y > box.min.y, p.y < box.max.y, p.z > box.min.z, p.z < box.max.z else { continue }
            if walk?.hold?.node == other { walk?.hold = nil }
            ship.cargo.append((other, thing.turn.conjugate.turn(Vec3(crate.at - thing.at)), (thing.turn.conjugate * crate.turn).normalized))
            lf_physics_remove(solid.physics, crate.body)
            solid.loose[other]!.body = 0
            solid.loose[other]!.awake = false
            solid.loose[other]!.aboard = id
        }
    }

    private func unstow(_ ship: inout Ship, _ solid: SolidWorld) {
        for item in ship.cargo where solid.loose[item.node]?.aboard != nil {
            solid.loose[item.node]!.aboard = nil
            solid.loose[item.node]!.awake = true
        }
        ship.cargo = []
    }

    /// Forgets that it flies: it was moved by hand, reset or deleted.
    func ground(_ id: Int32, _ solid: SolidWorld) {
        guard var ship = ships.removeValue(forKey: id) else { return }
        unstow(&ship, solid)
    }

    /// Takes the cargo along.
    func followCargo(_ solid: SolidWorld) {
        for (id, ship) in ships where !ship.cargo.isEmpty {
            guard let thing = solid.loose[id] else { continue }
            for item in ship.cargo {
                guard var crate = solid.loose[item.node], crate.aboard == id else { continue }
                let middle = crate.turn.conjugate.turn(Vec3(crate.middle - crate.at))
                crate.at = thing.at + SIMD3<Double>(thing.turn.turn(item.at))
                crate.turn = (thing.turn * item.turn).normalized
                crate.middle = crate.at + SIMD3<Double>(crate.turn.turn(middle))
                solid.loose[item.node] = crate
            }
        }
    }

    /// Its nodes, where the ship is drawn.
    func showCargo(_ solid: SolidWorld) {
        for (id, ship) in ships where !ship.cargo.isEmpty {
            guard let thing = solid.loose[id] else { continue }
            for item in ship.cargo {
                guard var crate = solid.loose[item.node], crate.aboard == id, let i = scene.index(of: item.node) else { continue }
                crate.shown = crate.at + (thing.shown - thing.at)
                var next = scene.nodes[i].transform
                (next.position, next.rotation) = (Vec3(crate.shown), crate.turn)
                scene.update(at: i) { $0.transform = next }
                crate.written = next
                solid.loose[item.node] = crate
            }
        }
    }

    // MARK: Between worlds

    /// Gives it over to another planet whose surface has come nearer in the sky
    /// (as `followCamera`): the same place, way and speed, in that one's space.
    private func crossOver(_ id: Int32, _ solid: SolidWorld) {
        guard let sky = scene.sky, !studioLight, let ship = ships[id], let host = ship.world, let from = skyBody(of: host),
              let here = worldMatrix(of: host), let home = scene[host], var thing = solid.loose[id] else { return }
        func axes(_ m: Mat4) -> [SIMD3<Double>] { [m.c0, m.c1, m.c2].map { SIMD3<Double>(Vec3($0.x, $0.y, $0.z).normalized) } }
        let a = axes(here)
        func local(_ v: SIMD3<Double>) -> SIMD3<Double> { SIMD3((a[0] * v).sum(), (a[1] * v).sum(), (a[2] * v).sum()) }
        let place = local(thing.at - here.position)
        var nearest = Self.nearer * (length(place) - planetRadius(home))
        var next: (id: Int32, body: Int, world: Mat4)?
        for node in scene.nodes where node.id != host && node.voxel?.isPlanet == true {
            guard let to = skyBody(of: node.id), let there = worldMatrix(of: node.id), planetRadius(node) > 0 else { continue }
            let height = length(sky.carried(place, from: from, to: to, at: skyTime)) - planetRadius(node)
            if height < nearest { (nearest, next) = (height, (node.id, to, there)) }
        }
        guard let next else { return }
        let b = axes(next.world)
        func turned(_ v: Vec3) -> Vec3 {
            let q = sky.turned(local(SIMD3<Double>(v)), from: from, to: next.body, at: skyTime)
            return Vec3(b[0] * q.x + b[1] * q.y + b[2] * q.z)
        }
        func turned(_ q: Quat) -> Quat { .from(right: turned(q.turn(Vec3(1, 0, 0))), up: turned(q.turn(Vec3(0, 1, 0)))) }
        func put(_ q: SIMD3<Double>) -> SIMD3<Double> { b[0] * q.x + b[1] * q.y + b[2] * q.z }
        let p = sky.carried(place, from: from, to: next.body, at: skyTime)
        let v = Vec3(put(sky.carried(velocity: local(SIMD3<Double>(ship.velocity)), at: place, from: from, to: next.body, at: skyTime)))

        var state = LFLoose()
        _ = lf_loose_get(solid.physics, thing.body, &state)
        let spin = turned(Vec3(state.spin.0, state.spin.1, state.spin.2)), turn = turned(thing.turn)
        let middle = thing.turn.conjugate.turn(Vec3(thing.middle - thing.at))
        thing.at = next.world.position + put(p)
        thing.turn = turn
        thing.middle = thing.at + SIMD3<Double>(turn.turn(middle))
        solid.loose[id] = thing
        lf_loose_place(solid.physics, thing.body, [thing.at.x, thing.at.y, thing.at.z], [turn.x, turn.y, turn.z, turn.w])
        lf_loose_set_velocity(solid.physics, thing.body, [v.x, v.y, v.z])
        lf_loose_set_spin(solid.physics, thing.body, [spin.x, spin.y, spin.z])
        ships[id]!.world = next.id
        ships[id]!.turn = turned(ship.turn)
        ships[id]!.wish = turned(ship.wish)
        ships[id]!.velocity = v
        ships[id]!.height = nearest
    }

    // MARK: Seen

    /// What is on a ship besides its painted hull, and its flames.
    func appendShips(_ worlds: [Mat4], eye: Vec3, into instances: inout [LFInstance]) {
        for (node, world) in zip(scene.nodes, worlds) where node.mesh == shipMesh {
            let ship = ships[node.id]
            func add(_ piece: ShipModel.Piece, _ model: Mat4, _ dress: (inout LFInstance) -> Void) {
                guard let mesh = shipPiece(piece), let handle = meshHandles[mesh] else { return }
                var inst = LFInstance()
                setModel(&inst, model)
                inst.mesh = handle
                dress(&inst)
                instances.append(inst)
            }
            add(.dark, world) { ($0.color, $0.roughness, $0.metallic) = ((0.16, 0.17, 0.19, 1), 0.6, 0.35) }
            add(.glow, world) { ($0.color, $0.emissive, $0.roughness) = ((1.0, 0.86, 0.62, 1), 1.6, 0.5) }
            // Only from ahead: from the cabin it would mirror the lamp in there.
            if (world.inverse?.transformPoint(eye).z ?? 0) < -3.4 { add(.glass, world) { ($0.color, $0.glass, $0.ior, $0.thickness) = ((0.93, 0.97, 1.0, 1), 1, 1.02, 0.02) } }
            guard let ship, ship.engines else { continue }
            let flicker = 1 + 0.08 * sinf(Float(time * 47).truncatingRemainder(dividingBy: 2 * .pi)) + 0.05 * sinf(Float(time * 83).truncatingRemainder(dividingBy: 2 * .pi))
            func flame(_ at: Vec3, _ turn: Mat4, wide: Float, long: Float) {
                add(.flame, world * .translation(at) * turn * .scale(Vec3(wide, wide, max(long, 0.02)))) {
                    ($0.color, $0.emissive, $0.roughness) = ((0.45, 0.72, 1.0, 1), 5, 1)
                }
            }
            for at in ShipModel.engines { flame(at - Vec3(0, -0.04, 0.12), .identity, wide: 0.9, long: 2.6 * ship.push * flicker) }
            if ship.lift > 0.03 {
                for at in ShipModel.lifters { flame(at, .rotationX(.pi / 2), wide: 0.55, long: 0.9 * ship.lift * flicker) }
            }
        }
    }

    private func shipPiece(_ piece: ShipModel.Piece) -> Int32? {
        if let known = shipPieces[piece] { return known }
        let made = try? addMesh("ship:\(piece)", ShipModel.mesh(piece))
        shipPieces[piece] = made ?? nil
        return made ?? nil
    }

    /// The lamp in the cabin of each near enough to look into.
    func appendShipLights(_ worlds: [Mat4], eye: Vec3, into lights: inout [LFLight]) {
        for (node, world) in zip(scene.nodes, worlds) where node.mesh == shipMesh && lights.count < 60 {
            let at = world.transformPoint(Vec3(0, 1.0, 0.2))
            guard (at - eye).length < 80 else { continue }
            var light = LFLight()
            light.kind = LF_LIGHT_POINT
            light.position = (at.x, at.y, at.z)
            light.direction = (0, -1, 0)
            light.range = 6
            light.color = (1.0, 0.86, 0.66)
            light.intensity = 2.2
            light.radius = 0.2
            lights.append(light)
        }
    }

    /// Tells the app how the flight goes, some times a second.
    func reportShip(_ walk: Walk) {
        guard let id = walk.helm, let ship = ships[id] else { return }
        let now = ProcessInfo.processInfo.systemUptime
        guard now - shipToldAt > 0.12 else { return }
        shipToldAt = now
        let name = ship.world.flatMap { scene[$0]?.name } ?? ""
        let speed = ship.velocity.length, height = Float(ship.height)
        outbox?.sendUnreliable { $0.shipStatus(speed: speed, height: height, world: name) }
    }
}
