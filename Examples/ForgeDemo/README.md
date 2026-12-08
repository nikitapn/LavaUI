# ForgeDemo

A LavaForge project: the scripts the built-in demo scene names (`Spin`, `Bob`,
`Pulse`), and a lava lamp in `Assets/lamp.glb` whose wax the `Wax` script
moves.

    LAVA_CLIENT=1 ./run-debug.sh LavaForge Examples/ForgeDemo

LavaForge builds `Scripts/` when it opens the project and again whenever a file
under it is saved, and the running engine picks up the new library without
restarting. A build that fails leaves the previous scripts running and shows
the compiler's errors under the viewport. A script that traps takes the engine
down, never the editor; the library stays unloaded until the next build, which
starts the engine again.

A script is a `NodeScript` from `ForgeSDK` (`LavaForgeScript`), listed in the
library's one entry point, `lava_forge_scripts`. Its own fields are lost on
every reload: what has to carry over belongs on the node, and
`node.authored` is where the scene put it.

Every `.glb` and `.gltf` in `Assets/` is imported into the scene when an
engine starts — a stand-in until scenes are saved in a project. Import Model…
(Ctrl+I) adds any other. `Assets/make_lamp.py` writes the lamp: three meshes
turned on a lathe from profile curves, standard library only. A node's glTF
`extras` can bind a script: `{"script": "Spin", "parameters": "speed = 2"}`.

The wax is a metaball volume: a node with `extras.volume` (a box, a grid
resolution, a threshold, a colour and how much of it glows), whose children
are blobs — position the centre, half the x scale the radius. The GPU makes
its surface every frame, so blobs that pass near each other merge and part
again by themselves; `Wax` only moves them up and down.
