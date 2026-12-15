# ForgeDemo

A LavaForge project: the scripts the built-in demo scene names (`Spin`, `Bob`,
`Pulse`), two that make textures in Swift (`Plasma`, `Marble`), and a lava
lamp in `Assets/lamp.glb` whose wax the `Wax` script moves.

    LAVA_CLIENT=1 ./run-debug.sh LavaForge Examples/ForgeDemo

LavaForge builds `Scripts/` when it opens the project and again whenever a file
under it is saved, and the running engine picks up the new library without
restarting. A build that fails leaves the previous scripts running and shows
the compiler's errors under the viewport. A script that traps takes the engine
down, never the editor; the library stays unloaded until the next build, which
starts the engine again.

A script is a `NodeScript` from `ForgeSDK` (`LavaForgeScript`), listed in the
library's one entry point, `lava_forge_scripts`. Its settings are `@Param`
fields. The editor's Script section draws each as a control: a slider for a
range (logarithmic where the script asks), a toggle for a `Bool`, a colour
for `color: true`, a dropdown for `options:`, a node picker for
`node: true`. Its own fields are lost on
every reload: what has to carry over belongs on the node, and
`node.authored` is where the scene put it.

`frame.engine[id]` reads and writes any node, not only the script's own.
`Ring`, on the `Orbiters` group, turns its children in a circle about the
lamp. `Follow` makes `Firefly` chase `Orbiter A` by its world position.

`frame.engine` reaches further, for prototyping: `Plasma` (the cube beside
the lamp) redraws an animated texture into its node's albedo and emissive
20 times a second, and `Marble` (the sphere) makes veined albedo and
roughness maps once. Both build an `Image` in Swift and hand it to
`frame.engine.setTexture(_:on:slot:)`; `frame.engine.node(named:)` finds
another node to paint. Edit either and save: the textures change in a
second or two, without rebuilding the engine.

Every `.glb` and `.gltf` in `Assets/` is imported into the scene when an
engine starts — a stand-in until scenes are saved in a project. Import Model…
(Ctrl+I) adds any other. `Assets/make_lamp.py` writes the lamp: three meshes
turned on a lathe from profile curves, standard library only. A node's glTF
`extras` can bind a script: `{"script": "Spin", "parameters": "speed = 2"}`.
In the editor, the properties panel's Script section binds the selected
node to any script the library exports, and sets its fields. A refusal shows under the
field, and Save Scene keeps the binding.

The wax is a metaball volume: a node with `extras.volume` (a box, a grid
resolution, a threshold, a colour and how much of it glows), whose children
are blobs — position the centre, half the x scale the radius. The GPU makes
its surface every frame, so blobs that pass near each other merge and part
again by themselves; `Wax` only moves them up and down.

The bottle is glass through the standard glTF material extensions —
`KHR_materials_transmission` makes it glass, `KHR_materials_ior` and
`KHR_materials_volume`'s thickness say how it bends what is behind it, and its
`emissiveFactor` is the liquid's own glow — so a model from any exporter that
writes those draws the same way. The wax is shaded hotter, brighter and
yellower, the nearer it is to the bottom of its volume, where the bulb is.

## Shaders and Vulkan validation

The engine watches `Sources/CLavaForgeRender/shaders/` via inotify and
recompiles edited `.vert`, `.frag`, `.comp`, and `volume_common.glsl` files on
the fly with `glslangValidator`, swapping pipelines without restarting (failed
compiles log to stderr and keep the previous pipelines running). Set
`LAVA_FORGE_SHADERS=<dir>` to watch another folder, or `LAVA_FORGE_SHADERS=0`
to disable watching.

To run with Vulkan validation layers enabled:

    LAVA_FORGE_VK_VALIDATION=1 LAVA_CLIENT=1 ./run-debug.sh LavaForge Examples/ForgeDemo
    LAVA_FORGE_VK_VALIDATION=sync LAVA_CLIENT=1 ./run-debug.sh LavaForge Examples/ForgeDemo

`=1` enables `VK_LAYER_KHRONOS_validation` with a `VK_EXT_debug_utils` stderr
callback; `=sync` (or `=2`) also enables synchronization validation.
