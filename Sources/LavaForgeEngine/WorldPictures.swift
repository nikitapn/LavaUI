import CLavaForgeCMS
import CLavaForgeRender
import Foundation
import LavaForgeAPI
import LavaForgeCore

/// Another world of the sky as the camera sees it: where the camera is in that
/// one's own place in the scene, and which way it looks to have it ahead.
struct WorldView {
    var node: SceneNode
    /// Of the sky's.
    var body: Int
    /// The camera in the scene, were it at that world, and in the planet's space.
    var eye: SIMD3<Double>
    var place: SIMD3<Double>
    /// The picture's right in the axes of the scene where the camera is, and
    /// the tangent of half its field of view.
    var right: SIMD3<Double>
    var half: Double
    /// Towards it, in those axes.
    var ahead: SIMD3<Double>
    /// Eye-relative, in the scene's axes at that world.
    var projection: Mat4

    /// Pixels wide the picture has to be, a power of two, when one is `pixel`
    /// radians. Only halved with room to spare, as another size costs a wait.
    func pictureSize(was: UInt32, pixel: Double) -> UInt32 {
        let shown = 2 * half / max(pixel, 1e-6)
        // Small ones larger, to be averaged (sky.glsl's skyPictured).
        let need = shown * min(max(512 / shown, 1), 6)
        var size: UInt32 = 64
        while Double(size) < need, size < 2048 { size *= 2 }
        return size * 2 == was && need > 0.8 * Double(size) ? was : size
    }

    func isSeen(by camera: OrbitCamera, aspect: Float) -> Bool {
        let across = tan(0.5 * Double(camera.fovY)) * (1 + Double(aspect * aspect)).squareRoot()
        let angle = acos(min(max((ahead * SIMD3<Double>(camera.forward)).sum(), -1), 1))
        return angle < atan(across) + atan(half * 2.0.squareRoot())
    }
}

/// How the sky finds one (LFSkyBody).
struct WorldPicture {
    var texture: UInt32
    var right: SIMD3<Double>
    var half: Double
}

/// What the renderer is told of a sky, and the lights of it.
struct SkyLook {
    var sky: LFSky
    var lights: [LFLight]
    /// How much of the sun shows at the planet, which is not what does at the eye.
    var sunShown: Float
    /// The body each of `sky.bodies` is.
    var bodies: [Int]

    mutating func show(_ picture: WorldPicture, of body: Int) {
        guard let k = bodies.firstIndex(of: body) else { return }
        withUnsafeMutableBytes(of: &sky.bodies) { raw in
            let all = raw.bindMemory(to: LFSkyBody.self)
            all[k].picture = picture.texture
            all[k].right = (Float(picture.right.x), Float(picture.right.y), Float(picture.right.z))
            all[k].picture_half = Float(picture.half)
        }
    }
}

private func cross(_ a: SIMD3<Double>, _ b: SIMD3<Double>) -> SIMD3<Double> {
    SIMD3(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x)
}

extension Engine {
    /// A pixel in the middle of the viewport, in radians.
    var pixelAngle: Double { 2 * tan(0.5 * Double(camera.fovY)) / Double(max(height, 1)) }

    /// The scene's other worlds as the camera sees them in its sky, by node.
    func worldViews(worlds: [Mat4]) -> [Int32: WorldView] {
        guard let sky = scene.sky, let host = skyHost, let from = skyBody(of: host.id), let at = scene.index(of: host.id) else { return [:] }
        func axes(_ m: Mat4) -> [SIMD3<Double>] {
            [m.c0, m.c1, m.c2].map { SIMD3<Double>(Vec3($0.x, $0.y, $0.z).normalized) }
        }
        let a = axes(worlds[at]), eye = skyPlace(host)
        var out: [Int32: WorldView] = [:]
        for (i, node) in scene.nodes.enumerated() where node.id != host.id && node.voxel?.isPlanet == true {
            let radius = planetRadius(node)
            guard let to = skyBody(of: node.id), radius > 0 else { continue }
            let place = sky.carried(eye, from: from, to: to, at: skyTime)
            let away = (place * place).sum().squareRoot()
            guard away > 1.05 * radius else { continue }
            let b = axes(worlds[i]), c = worlds[i].c3
            // Between the planet's own axes and the scene's, there and here.
            func scene(_ v: SIMD3<Double>, _ m: [SIMD3<Double>]) -> SIMD3<Double> { m[0] * v.x + m[1] * v.y + m[2] * v.z }
            let ahead = place / -away
            let side = cross(ahead, abs(ahead.y) < 0.9 ? SIMD3(0, 1, 0) : SIMD3(1, 0, 0))
            let right = side / (side * side).sum().squareRoot(), up = cross(right, ahead)
            // Past its edge as far as there is air to see, or hills to stand out.
            let wide = radius * (node.voxel?.isMoon == true ? 1.06 : 1.24)
            let half = tan(asin(min(wide / away, 0.95)))
            let r = Vec3(scene(right, b)), u = Vec3(scene(up, b)), f = Vec3(scene(ahead, b))
            let turn = Mat4(Vec4(r.x, u.x, -f.x, 0), Vec4(r.y, u.y, -f.y, 0), Vec4(r.z, u.z, -f.z, 0), Vec4(0, 0, 0, 1))
            // Nothing is nearer, and depth is worth more so.
            let near = max(0.5 * (away - 1.1 * radius), 0.1)
            out[node.id] = WorldView(
                node: node, body: to,
                eye: SIMD3<Double>(Vec3(c.x, c.y, c.z)) + scene(place, b), place: place,
                right: scene(sky.turned(right, from: to, to: from, at: skyTime), a), half: half,
                ahead: scene(sky.turned(ahead, from: to, to: from, at: skyTime), a),
                projection: Mat4.perspective(fovY: 2 * atanf(Float(half)), aspect: 1, near: Float(near), far: Float(away + 2 * radius)) * turn
            )
        }
        return out
    }

    /// Where another world's detail is chosen for: the camera, kept until it has
    /// moved for good. Worlds never stand still in each other's sky, and would
    /// be meshed anew all the time.
    func detailEye(for node: Int32, at view: WorldView) -> Vec3 {
        let height = (view.place * view.place).sum().squareRoot() - planetRadius(view.node)
        if let last = detailEyes[node] {
            let moved = view.place - last
            if (moved * moved).sum().squareRoot() < 0.1 * height { return Vec3(last) }
        }
        detailEyes[node] = view.place
        return Vec3(view.place)
    }
}
