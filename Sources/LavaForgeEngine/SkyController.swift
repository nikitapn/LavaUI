import CLavaForgeCMS
import CLavaForgeRender
import Foundation
import LavaForgeAPI
import LavaForgeCore

/// The sun, moons and stars over the scene's planet (SkySystem).
extension Engine {
    /// The planet that is the sky's home: the scene's first that is no moon,
    /// or its first.
    var skyHome: SceneNode? {
        scene.nodes.first { $0.voxel?.isPlanet == true && $0.voxel?.isMoon == false }
            ?? scene.nodes.first { $0.voxel?.isPlanet == true }
    }

    /// Which body of the sky a planet of the scene is, if any.
    func skyBody(of node: Int32) -> Int? {
        guard let sky = scene.sky else { return nil }
        return node == skyHome?.id ? sky.home : sky.bodies.firstIndex { $0.node == node }
    }

    /// The planet the sky is over: the one the camera is at.
    var skyHost: SceneNode? {
        if let id = camera.world, skyBody(of: id) != nil { return scene[id] }
        // After a jump: what it looks at, from however far.
        if let near = nearestPlanet(to: camera.preciseTarget), skyBody(of: near.node.id) != nil { return near.node }
        return skyHome
    }

    /// The planet nearest a place where the scene has them, by its radii.
    /// Also one just made, whose ground is not there yet.
    private func nearestPlanet(to place: SIMD3<Double>? = nil) -> (node: SceneNode, radii: Double)? {
        let eye = place ?? camera.preciseEye
        return zip(scene.nodes, scene.worldMatrices()).compactMap { node, world -> (node: SceneNode, radii: Double)? in
            guard node.voxel?.isPlanet == true, planetRadius(node) > 0 else { return nil }
            let out = eye - SIMD3<Double>(Vec3(world.c3.x, world.c3.y, world.c3.z))
            return (node, (out * out).sum().squareRoot() / (planetRadius(node) * Double(Vec3(world.c0.x, world.c0.y, world.c0.z).length)))
        }.min { $0.radii < $1.radii }
    }

    /// The planet whose sky is shown, nil when none is.
    var skyOver: Int32? { studioLight || scene.sky == nil ? nil : skyHost?.id }

    /// How much nearer than its own another planet has to be for the camera to
    /// be carried over, so that it is not passed to and fro half way.
    private static let nearer = 0.8

    /// Keeps the camera with the planet whose surface is nearest, where they
    /// are in the sky, and carries it over when that is another one. Nothing
    /// jumps in view: both skies are the same one.
    func followCamera() {
        guard let sky = scene.sky, !studioLight else {
            // Without a sky the worlds are where the scene has them. Only close
            // to one, or Studio light on and off would move a camera far out.
            if let near = nearestPlanet(), near.radii < 1.5 { camera.world = near.node.id }
            return
        }
        if camera.world.flatMap(skyBody(of:)) == nil {
            camera.world = nearestPlanet(to: camera.preciseTarget).flatMap { skyBody(of: $0.node.id) == nil ? nil : $0.node.id }
        }
        guard walk == nil, let host = skyHost, let from = skyBody(of: host.id), let world = worldMatrix(of: host.id) else { return }
        let eye = skyPlace(host)
        var nearest = Self.nearer * ((eye * eye).sum().squareRoot() - planetRadius(host))
        var next: (node: SceneNode, body: Int, there: Mat4, place: SIMD3<Double>)?
        for node in scene.nodes where node.id != host.id && node.voxel?.isPlanet == true {
            guard let to = skyBody(of: node.id), let there = worldMatrix(of: node.id), planetRadius(node) > 0 else { continue }
            let place = sky.carried(eye, from: from, to: to, at: skyTime)
            let height = (place * place).sum().squareRoot() - planetRadius(node)
            if height < nearest { (nearest, next) = (height, (node, to, there, place)) }
        }
        if let (node, to, there, place) = next {
            func axes(_ m: Mat4) -> [SIMD3<Double>] { [m.c0, m.c1, m.c2].map { SIMD3<Double>(Vec3($0.x, $0.y, $0.z)) } }
            let a = axes(world), b = axes(there)
            func turned(_ v: Vec3) -> SIMD3<Double> {
                let v = SIMD3<Double>(v)
                let local = sky.turned(SIMD3((a[0] * v).sum(), (a[1] * v).sum(), (a[2] * v).sum()), from: from, to: to, at: skyTime)
                return b[0] * local.x + b[1] * local.y + b[2] * local.z
            }
            let middle = SIMD3<Double>(Vec3(there.c3.x, there.c3.y, there.c3.z))
            camera.arrive(at: node.id, eye: middle + b[0] * place.x + b[1] * place.y + b[2] * place.z,
                          right: turned(camera.right), up: turned(camera.up))
            orbitUp = nil
            dirty = true
        }
    }

    /// Whether a planet is only to be seen in the sky, as a body of it: the
    /// camera is at another, and where the scene has it is not where it is.
    func isElsewhere(_ node: Int32, from host: Int32?) -> Bool {
        host != nil && node != host && skyBody(of: node) != nil
    }

    /// The planet the selected thing is, or is on, while that is only seen in
    /// the sky.
    var selectedElsewhere: Int32? {
        guard let host = skyOver, let node = scene[selected] else { return nil }
        var id = node.id
        if node.voxel?.isPlanet != true {
            guard let place = worldMatrix(of: id)?.position, let on = nearestPlanet(to: SIMD3<Double>(place)) else { return nil }
            id = on.node.id
        }
        return isElsewhere(id, from: host) ? id : nil
    }

    /// A ring round that planet where it is in the sky, from the eye.
    func appendSkyMark(into lines: inout [LFOverlayVertex]) {
        guard let id = selectedElsewhere, let sky = scene.sky, let body = skyBody(of: id), let host = skyHost,
              let world = worldMatrix(of: host.id),
              let seen = sky.state(at: skyTime, from: skyPlace(host), on: skyBody(of: host.id)).others.first(where: { $0.body == body })
        else { return }
        let d = seen.direction
        let to = (Vec3(world.c0.x, world.c0.y, world.c0.z) * Float(d.x) + Vec3(world.c1.x, world.c1.y, world.c1.z) * Float(d.y)
            + Vec3(world.c2.x, world.c2.y, world.c2.z) * Float(d.z)).normalized
        // Outside its edge by a tenth and some pixels.
        let pixel = 2 * tanf(camera.fovY / 2) / Float(max(height, 1))
        let wide = tanf(min(Float(seen.angularRadius) * 1.1 + 6 * pixel, 1.4))
        let a = to.cross(abs(to.y) < 0.9 ? Vec3(0, 1, 0) : Vec3(1, 0, 0)).normalized, b = to.cross(a)
        let steps = 64
        func point(_ k: Int) -> LFOverlayVertex {
            let t = 2 * Float.pi * Float(k) / Float(steps)
            let p = (to + (a * cosf(t) + b * sinf(t)) * wide) * 100
            return LFOverlayVertex(position: (p.x, p.y, p.z), color: (1, 0.62, 0.2, 1))
        }
        for k in 0..<steps { lines += [point(k), point(k + 1)] }
    }

    /// The scene's planets that are no body of the sky yet become moons of it.
    func settleMoons(_ sky: inout SkySystem) {
        let home = skyHome?.id
        let planets = scene.nodes.filter { $0.voxel?.isPlanet == true && $0.id != home }
        let ids = Set(planets.map(\.id))
        for node in planets where !sky.bodies.contains(where: { $0.node == node.id }) {
            guard let voxel = node.voxel else { continue }
            _ = sky.settle(node: node.id, radius: planetRadius(node), gravity: Double(voxel.surfaceGravity), planets: ids)
        }
    }

    /// Metres, also before its ground is there.
    func planetRadius(_ node: SceneNode) -> Double {
        let made = cmsVolumes[node.id].map { Double(lf_cms_planet_radius($0.vol)) } ?? 0
        return made > 0 ? made : node.voxel?.seedRadius ?? 0
    }

    /// Keeps the body a planet is as wide and heavy as the planet.
    func matchSkyBody(_ id: Int32) {
        guard var sky = scene.sky, let i = skyBody(of: id), let voxel = scene[id]?.voxel else { return }
        if i != sky.home { sky.bodies[i].radius = voxel.hasExternalSource ? sky.bodies[i].radius : voxel.seedRadius }
        sky.setGravity(Double(voxel.surfaceGravity), of: i, at: skyTime)
        scene.sky = sky
        authored.sky = sky
    }

    /// The camera, in that planet's own space; its radius on +x until there
    /// is a camera near it.
    func skyPlace(_ host: SceneNode) -> SIMD3<Double> {
        guard let world = worldMatrix(of: host.id) else { return SIMD3(1, 0, 0) }
        let to = camera.preciseEye - SIMD3<Double>(Vec3(world.c3.x, world.c3.y, world.c3.z))
        func along(_ c: Vec4) -> Double {
            let axis = SIMD3<Double>(Vec3(c.x, c.y, c.z))
            return (axis * to).sum() / max((axis * axis).sum(), 1e-12)
        }
        let p = SIMD3(along(world.c0), along(world.c1), along(world.c2))
        return (p * p).sum() > 1 ? p : SIMD3(1, 0, 0)
    }

    func advanceSky(_ delta: Double) {
        guard let sky = scene.sky else { return }
        skyTime += delta * sky.speed
    }

    /// The hour by the sun where the camera is, or nil without a sky.
    var skyHour: Double? {
        guard let sky = scene.sky, let host = skyHost else { return nil }
        return sky.hour(at: skyTime, over: skyPlace(host), on: skyBody(of: host.id))
    }

    /// What is in the sky from the camera, in the planet's axes, for the agent.
    var skyBodies: [[String: Any]] {
        guard let sky = scene.sky, let host = skyHost else { return [] }
        let state = sky.state(at: skyTime, from: skyPlace(host), on: skyBody(of: host.id))
        return ([state.sun] + state.others).map {
            ["name": sky.bodies[$0.body].name, "direction": [$0.direction.x, $0.direction.y, $0.direction.z],
             "degrees_wide": $0.angularRadius * 360 / .pi, "phase": $0.phase, "sunlight": $0.sunlight]
        }
    }

    /// Gives the scene a sky, changes it, or takes it away. The hour stays
    /// what it is when the length of the day changes.
    func setSky(enabled: Bool, dayMinutes: Float, tiltDegrees: Float, speed: Float) throws {
        guard enabled else {
            guard authored.sky != nil else { return }
            edit("Remove Sky", key: nil) {
                scene.sky = nil
                authored.sky = nil
            }
            studioLight = true // or it would be all but dark
            dirty = true
            return sendScene()
        }
        guard let host = skyHost, let home = skyHome, let voxel = home.voxel else { throw EngineFailure(message: "Only a planet has a sky") }
        guard dayMinutes.isFinite, tiltDegrees.isFinite, speed.isFinite else { throw EngineFailure(message: "Not a number") }
        let place = skyPlace(host)
        let fresh = authored.sky == nil
        var sky = authored.sky ?? SkySystem(homeRadius: planetRadius(home),
                                              gravity: Double(voxel.surfaceGravity))
        if fresh { settleMoons(&sky) }
        let body = host.id == home.id ? sky.home : sky.bodies.firstIndex { $0.node == host.id }
        let hour = fresh ? 9 : sky.hour(at: skyTime, over: place, on: body)
        let sameDay = !fresh && abs(sky.dayLength - Double(dayMinutes) * 60) < 0.5
        sky.dayLength = min(max(Double(dayMinutes) * 60, SkySystem.dayRange.lowerBound), SkySystem.dayRange.upperBound)
        sky.tilt = Double(min(max(tiltDegrees, 0), 90)) * .pi / 180
        sky.speed = min(max(Double(speed), SkySystem.speedRange.lowerBound), SkySystem.speedRange.upperBound)
        edit(fresh ? "Add Sky" : "Sky", key: "sky") {
            scene.sky = sky
            authored.sky = sky
        }
        if fresh { skyTime = 0 }
        if !sameDay { skyTime = sky.time(ofHour: hour, over: place, from: skyTime, on: body) }
        // Studio light is instead of the sky, not with it.
        if fresh { studioLight = false }
        dirty = true
        sendScene()
    }

    /// Goes to the nearest time it is `hour` where the camera is.
    func setSkyHour(_ hour: Float) {
        guard let sky = scene.sky, let host = skyHost, hour.isFinite else { return }
        let body = skyBody(of: host.id) ?? sky.home
        skyTime = sky.time(ofHour: Double(min(max(hour, 0), 24)), over: skyPlace(host),
                           from: skyTime - 0.5 * sky.dayLength(on: body), on: body)
        dirty = true
    }

    /// The sky where the camera is. Nil when there is none to draw.
    func skyLook(renderWorlds: [Mat4]) -> SkyLook? {
        guard !studioLight, let host = skyHost, let i = scene.index(of: host.id) else { return nil }
        return skyLook(over: host, world: renderWorlds[i], from: skyPlace(host))
    }

    /// The sky over a planet that is at `world` from the eye, itself at `place`
    /// in the planet's own space, and the lights of it: the sun, then the moon
    /// that shines most.
    func skyLook(over host: SceneNode, world w: Mat4, from place: SIMD3<Double>) -> SkyLook? {
        guard let sky = scene.sky else { return nil }
        let radius = cmsVolumes[host.id].map { Float(lf_cms_planet_radius($0.vol)) } ?? 0
        guard radius > 0 else { return nil }
        let state = sky.state(at: skyTime, from: place, on: skyBody(of: host.id))
        // What shines on the planet is what does at its ground, also when that
        // is seen from halfway to its moon.
        let away = (place * place).sum().squareRoot(), low = 1.1 * Double(radius)
        let there = away > low ? sky.state(at: skyTime, from: place * (low / away), on: skyBody(of: host.id)) : state
        let scale = Vec3(w.c0.x, w.c0.y, w.c0.z).length
        let axes = [w.c0, w.c1, w.c2].map { SIMD3<Double>(Vec3($0.x, $0.y, $0.z).normalized) }
        func toWorld(_ v: SIMD3<Double>) -> [Float] {
            let p = axes[0] * v.x + axes[1] * v.y + axes[2] * v.z
            return [Float(p.x), Float(p.y), Float(p.z)]
        }

        var out = LFSky()
        copy([w.c3.x, w.c3.y, w.c3.z], into: &out.center)
        // Without air it only stands in for ground too far off to be drawn,
        // and must not show over the lowest there is.
        let bare = host.voxel?.isMoon == true
        out.radius = radius * scale * (bare ? 0.965 : 1)
        out.airless = bare ? 1 : 0
        copy(toWorld(state.sun.direction), into: &out.sun_direction)
        out.sun_angular_radius = Float(state.sun.angularRadius)
        copy(sky.bodies[0].color, into: &out.sun_color)
        out.sun_shown = Float(state.sunShown)
        // A row's product with a world direction: the row seen from the world.
        copy(state.toSystem.flatMap(toWorld), into: &out.to_system)
        let seen = state.others.suffix(Int(LF_MAX_SKY_BODIES))
        out.body_count = UInt32(seen.count)
        withUnsafeMutableBytes(of: &out.bodies) { raw in
            let bodies = raw.bindMemory(to: LFSkyBody.self)
            for (k, s) in seen.enumerated() {
                var b = LFSkyBody()
                copy(toWorld(s.direction), into: &b.direction)
                b.angular_radius = Float(s.angularRadius)
                copy(sky.bodies[s.body].color, into: &b.color)
                b.sunlight = Float(s.sunlight)
                b.living = s.body == sky.home && skyHome?.voxel?.isMoon == false ? 1 : 0
                copy(toWorld(s.towardsSun), into: &b.towards_sun)
                bodies[k] = b
            }
        }

        func light(from direction: SIMD3<Double>, color: [Float], intensity: Float, radius: Float) -> LFLight {
            var l = LFLight()
            l.kind = LF_LIGHT_DIRECTIONAL
            l.position = (1, 0, 0) // of the sky: it sets
            let d = toWorld(direction)
            l.direction = (-d[0], -d[1], -d[2])
            // Lights take sRGB.
            func srgb(_ c: Float) -> Float { c <= 0.0031308 ? c * 12.92 : 1.055 * pow(c, 1 / 2.4) - 0.055 }
            l.color = (srgb(color[0]), srgb(color[1]), srgb(color[2]))
            l.intensity = intensity
            l.radius = radius
            return l
        }
        var lights = [light(from: there.sun.direction, color: sky.bodies[0].color,
                            intensity: lf_sky_sun_strength() * Float(there.sunShown), radius: 0.02)]
        // Moonlight, far stronger than it is, as nights here are to be played in.
        let moon = there.others.map { s -> (SkySystem.Seen, Float) in
            let c = sky.bodies[s.body].color
            let size = min(s.angularRadius / 0.019, 2)
            let shines = pow(s.phase, 1.5) * s.sunlight * size * size
            return (s, 0.5 * Float(shines) * (c[0] + c[1] + c[2]) / 1.2)
        }.max { $0.1 < $1.1 }
        if let (s, strength) = moon, strength > 0.001 {
            let c = sky.bodies[s.body].color, most = max(c.max() ?? 1, 0.01)
            lights.append(light(from: s.direction, color: [0.8 * c[0] / most, 0.9 * c[1] / most, 1.1 * c[2] / most],
                                intensity: strength, radius: 0.03))
        }
        return SkyLook(sky: out, lights: lights, sunShown: Float(there.sunShown), bodies: seen.map(\.body))
    }
}
