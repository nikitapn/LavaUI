import CLavaForgeCMS
import CLavaForgeRender
import Foundation
import LavaForgeAPI
import LavaForgeCore

/// The sun, moons and stars over the scene's planet (SkySystem).
extension Engine {
    /// The planet the sky is over: the scene's first.
    var skyHost: SceneNode? { scene.nodes.first { $0.voxel?.isPlanet == true } }

    /// The camera, in that planet's own space; its radius on +x until there
    /// is a camera near it.
    private func skyPlace(_ host: SceneNode) -> SIMD3<Double> {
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
        return sky.hour(at: skyTime, over: skyPlace(host))
    }

    /// What is in the sky from the camera, in the planet's axes, for the agent.
    var skyBodies: [[String: Any]] {
        guard let sky = scene.sky, let host = skyHost else { return [] }
        let state = sky.state(at: skyTime, from: skyPlace(host))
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
        guard let host = skyHost, let voxel = host.voxel else { throw EngineFailure(message: "Only a planet has a sky") }
        guard dayMinutes.isFinite, tiltDegrees.isFinite, speed.isFinite else { throw EngineFailure(message: "Not a number") }
        let place = skyPlace(host)
        let fresh = authored.sky == nil
        let radius = cmsVolumes[host.id].map { Double(lf_cms_planet_radius($0.vol)) } ?? 0
        var sky = authored.sky ?? SkySystem(homeRadius: radius > 0 ? radius : Double(voxel.extent) * 0.6,
                                              gravity: Double(voxel.surfaceGravity))
        let hour = fresh ? 9 : sky.hour(at: skyTime, over: place)
        let sameDay = !fresh && abs(sky.dayLength - Double(dayMinutes) * 60) < 0.5
        sky.dayLength = min(max(Double(dayMinutes) * 60, SkySystem.dayRange.lowerBound), SkySystem.dayRange.upperBound)
        sky.tilt = Double(min(max(tiltDegrees, 0), 90)) * .pi / 180
        sky.speed = min(max(Double(speed), SkySystem.speedRange.lowerBound), SkySystem.speedRange.upperBound)
        edit(fresh ? "Add Sky" : "Sky", key: "sky") {
            scene.sky = sky
            authored.sky = sky
        }
        if fresh { skyTime = 0 }
        if !sameDay { skyTime = sky.time(ofHour: hour, over: place, from: skyTime) }
        // Studio light is instead of the sky, not with it.
        if fresh { studioLight = false }
        dirty = true
        sendScene()
    }

    /// Goes to the nearest time it is `hour` where the camera is.
    func setSkyHour(_ hour: Float) {
        guard let sky = scene.sky, let host = skyHost, hour.isFinite else { return }
        skyTime = sky.time(ofHour: Double(min(max(hour, 0), 24)), over: skyPlace(host),
                           from: skyTime - 0.5 * sky.dayLength)
        dirty = true
    }

    /// Tells the renderer what is in the sky, and returns the lights of it: the
    /// sun, then the moon that shines most. Nil when there is no sky to draw.
    func drawnSky(renderWorlds: [Mat4]) -> [LFLight]? {
        guard !studioLight, let sky = scene.sky, let host = skyHost, let i = scene.index(of: host.id) else { return nil }
        let radius = cmsVolumes[host.id].map { Float(lf_cms_planet_radius($0.vol)) } ?? 0
        guard radius > 0 else { return nil }
        let state = sky.state(at: skyTime, from: skyPlace(host))
        let w = renderWorlds[i]
        let scale = Vec3(w.c0.x, w.c0.y, w.c0.z).length
        let axes = [w.c0, w.c1, w.c2].map { SIMD3<Double>(Vec3($0.x, $0.y, $0.z).normalized) }
        func toWorld(_ v: SIMD3<Double>) -> [Float] {
            let p = axes[0] * v.x + axes[1] * v.y + axes[2] * v.z
            return [Float(p.x), Float(p.y), Float(p.z)]
        }

        var out = LFSky()
        copy([w.c3.x, w.c3.y, w.c3.z], into: &out.center)
        out.radius = radius * scale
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
                copy(toWorld(s.towardsSun), into: &b.towards_sun)
                bodies[k] = b
            }
        }
        lf_renderer_set_sky(renderer, &out)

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
        var lights = [light(from: state.sun.direction, color: sky.bodies[0].color,
                            intensity: lf_sky_sun_strength() * Float(state.sunShown), radius: 0.02)]
        // Moonlight, far stronger than it is, as nights here are to be played in.
        let moon = state.others.map { s -> (SkySystem.Seen, Float) in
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
        return lights
    }
}
