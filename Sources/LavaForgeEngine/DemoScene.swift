import LavaForgeCore

/// The scene the prototype opens with until scenes are saved in a project.
///
/// Its scripts are named, not compiled in: Examples/ForgeDemo's library has
/// them. Without a project the scene stands still and says which are missing.
enum DemoScene {
    static func make() -> Scene {
        var scene = Scene()

        scene.add(
            "Ground", transform: Transform(position: Vec3(0, -0.1, 0), scale: Vec3(12, 0.2, 12)),
            color: Vec4(0.42, 0.44, 0.47, 1), checker: 12
        )
        scene.add(
            "Pillar", transform: Transform(position: Vec3(0, 0.9, 0), scale: Vec3(0.7, 1.8, 0.7)),
            color: Vec4(0.93, 0.78, 0.36, 1)
        )

        let orbit = scene.add("Orbit", shape: .group, script: ScriptBinding("Spin", "axis = 0 1 0; speed = 0.5"))

        scene.add(
            "Red", parent: orbit,
            transform: Transform(position: Vec3(3, 0.6, 0), scale: Vec3(repeating: 0.9)),
            color: Vec4(0.86, 0.26, 0.24, 1),
            script: ScriptBinding("Spin", "axis = 1 0 0.4; speed = 1.4")
        )
        scene.add(
            "Green", parent: orbit,
            transform: Transform(position: Vec3(-1.5, 0.6, 2.6), scale: Vec3(repeating: 0.9)),
            color: Vec4(0.30, 0.72, 0.38, 1),
            script: ScriptBinding("Bob", "amplitude = 0.45; speed = 2.2")
        )
        let blue = scene.add(
            "Blue", parent: orbit,
            transform: Transform(position: Vec3(-1.5, 0.6, -2.6), scale: Vec3(repeating: 0.9)),
            color: Vec4(0.26, 0.48, 0.88, 1),
            script: ScriptBinding("Pulse", "low = 0.6; high = 1.1; speed = 1.7")
        )
        scene.add(
            "Moon", parent: blue,
            transform: Transform(position: Vec3(0, 1.1, 0), scale: Vec3(repeating: 0.35)),
            color: Vec4(0.85, 0.86, 0.9, 1),
            script: ScriptBinding("Spin", "speed = 2.5")
        )
        return scene
    }
}
