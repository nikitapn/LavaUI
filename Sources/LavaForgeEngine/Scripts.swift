import Foundation
import LavaForgeCore

/// A script: Swift code that runs against one node every frame.
///
/// The prototype's scripts are compiled into the engine. The plan is for them
/// to come from the project as a library the engine loads and reloads, and
/// that is why the engine is its own process — a script that crashes takes
/// down the engine, never the editor (the app restarts it).
protocol NodeScript {
    mutating func update(_ node: inout SceneNode, time: Double, delta: Double)
}

/// Turns about `axis` at `speed` radians a second.
struct Spin: NodeScript {
    var axis: Vec3
    var speed: Float

    mutating func update(_ node: inout SceneNode, time: Double, delta: Double) {
        node.transform.rotation += axis * speed * Float(delta)
    }
}

/// Bobs up and down around where it started.
struct Bob: NodeScript {
    var amplitude: Float
    var speed: Float
    private var base: Float?

    init(amplitude: Float, speed: Float) {
        self.amplitude = amplitude
        self.speed = speed
    }

    mutating func update(_ node: inout SceneNode, time: Double, delta: Double) {
        if base == nil { base = node.transform.position.y }
        node.transform.position.y = base! + amplitude * Float(sin(time * Double(speed)))
    }
}

/// Breathes: a uniform scale between two sizes.
struct Pulse: NodeScript {
    var low: Float
    var high: Float
    var speed: Float

    mutating func update(_ node: inout SceneNode, time: Double, delta: Double) {
        let t = Float(0.5 + 0.5 * sin(time * Double(speed)))
        node.transform.scale = Vec3(repeating: low + (high - low) * t)
    }
}

/// The scene the prototype opens with, and the scripts bound to its nodes.
enum DemoScene {
    static func make() -> (Scene, [(node: Int32, script: any NodeScript)]) {
        var scene = Scene()
        var scripts: [(node: Int32, script: any NodeScript)] = []

        scene.add(
            "Ground", transform: Transform(position: Vec3(0, -0.1, 0), scale: Vec3(12, 0.2, 12)),
            color: Vec4(0.42, 0.44, 0.47, 1), checker: 12
        )
        let pillar = scene.add(
            "Pillar", transform: Transform(position: Vec3(0, 0.9, 0), scale: Vec3(0.7, 1.8, 0.7)),
            color: Vec4(0.93, 0.78, 0.36, 1)
        )
        _ = pillar

        let orbit = scene.add("Orbit", shape: .group)
        scripts.append((orbit, Spin(axis: Vec3(0, 1, 0), speed: 0.5)))

        let red = scene.add(
            "Red", parent: orbit,
            transform: Transform(position: Vec3(3, 0.6, 0), scale: Vec3(repeating: 0.9)),
            color: Vec4(0.86, 0.26, 0.24, 1)
        )
        scripts.append((red, Spin(axis: Vec3(1, 0, 0.4), speed: 1.4)))

        let green = scene.add(
            "Green", parent: orbit,
            transform: Transform(position: Vec3(-1.5, 0.6, 2.6), scale: Vec3(repeating: 0.9)),
            color: Vec4(0.30, 0.72, 0.38, 1)
        )
        scripts.append((green, Bob(amplitude: 0.45, speed: 2.2)))

        let blue = scene.add(
            "Blue", parent: orbit,
            transform: Transform(position: Vec3(-1.5, 0.6, -2.6), scale: Vec3(repeating: 0.9)),
            color: Vec4(0.26, 0.48, 0.88, 1)
        )
        scripts.append((blue, Pulse(low: 0.6, high: 1.1, speed: 1.7)))

        let moon = scene.add(
            "Moon", parent: blue,
            transform: Transform(position: Vec3(0, 1.1, 0), scale: Vec3(repeating: 0.35)),
            color: Vec4(0.85, 0.86, 0.9, 1)
        )
        scripts.append((moon, Spin(axis: Vec3(0, 1, 0), speed: 2.5)))

        return (scene, scripts)
    }
}
