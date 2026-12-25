# LavaForge

LavaForge is a 3D editor that runs in client mode. The app and engine are
separate NPRPC processes with a shared [Forge IDL](../../idl/forge.npidl).

The engine is the C++ one in [forge](../../forge), and the editor is in Swift.
`./run-forge-cpp.sh <project>` builds both and starts them. The editor and the
lock screen's lamp ([LavaBakedScene](../../Sources/LavaBakedScene)) take the
newest of `build-forge` and `build-release`, or `LAVA_FORGE_ENGINE`
([EngineProgram](../../Sources/LavaForgeCore/EngineProgram.swift)). SwiftPM does
not build it: after a change of `forge/` or the IDL, run Ninja.

The Swift engine (`Sources/LavaForgeEngine`) is only started by
`LAVA_FORGE_ENGINE=.build/debug-only/debug/LavaForgeEngine`, and is to be
deleted ([the rewrite](../forge-cpp-rewrite.md)). Paths below that lead there
describe it.

The C++ runtime: `include/forge/model.hpp` (ids,
requests, changes) and `simulation.hpp` (the world), with EnTT, Box3D and
handles kept inside `simulation/`. Its tests need no window or Swift, and
skip what wants a GPU without one:

```bash
ninja -C build forge/forge_simulation_tests && build/forge/forge_simulation_tests
meson setup build-forge -Dforge_only=true   # without canvas and compositor
forge/tests/test_engine.py build/forge/LavaForgeEngine   # the program itself
```

`forge/client` draws a world, `forge/engine` is the program. Alone, driven by
its agent (`tools/lava_forge_mcp.py`, or a line of JSON per command), or under
the app:

```bash
LAVA_FORGE_AGENT_PORT=9897 build/forge/LavaForgeEngine --headless \
  --scene Examples/ForgeRivers/scene.json
LAVA_FORGE_ENGINE=$PWD/build/forge/LavaForgeEngine .build/release/LavaForge <project>
build/forge/forge_player_tests    # `--play`, a scene in another program's window
```

Several play in one world with `forge/server`, a program without a window.
It writes an invitation, a file that says where it is and whom to trust; the
engine's agent joins with it (`connect`, then `steer` and `act` as at home):

```bash
ninja -C build forge/LavaForgeServer forge/forge_net_tests forge/forge_quic_tests
build/forge/LavaForgeServer --scene Examples/ForgeRivers/scene.json \
  --port 4950 --invitation /tmp/rivers.invite      # --host for other machines
build/forge/forge_net_tests                        # latency, loss, reordering
build/forge/forge_quic_tests build/forge/LavaForgeServer
```

`forge/net` holds it: `host.cpp` tells each player what they lack, `remote.cpp`
is the world as a player sees it, `link.hpp` what carries it (memory in tests,
`quic.cpp` otherwise). The peers come from `idl/forge_game.npidl`.

- Whoever has the invitation can join: treat the file as a key.
- The files of a world are not sent, only their hashes. The joining side
  needs the same ones, in `Examples` or in the folders of `connect`'s `content`.
- A player's key is in `~/.local/state/lavaforge/players`, one file for each
  that plays from this machine at once; tests set `XDG_STATE_HOME`. The server
  keeps who was there in `people` beside its save. Neither is for others.
- Every place is in the space of one world (`WorldId`, `Shown::on`); a place
  without its world is a bug waiting for a second one. `--on` says in which the
  server lets people in.
- A guest knows only of things near its player (`forge/net/nearby.hpp`): an id
  that is not there may be of something far off. `forge_net_bench` in a release
  build tells what a change costs with many things and players.
- A ship is a loose thing with a `ShipSpec` (`forge/simulation/ships.cpp`).
  Whoever and whatever is in one that flies has `aboard` set and no body.
  `loose` and `player` still say where it is in its world, but the network has
  its place in the ship: `ship::aboard` and `ship::ashore` turn one into the
  other. How it flies is in `flying.cpp` alone, which a pilot's client runs too.
- What is built is in `World::constructs`; the entities are made from it. `stand`
  and `unbuild` change it, and `putUp` makes the pieces of its grid (`Pieces`)
  again that are stale, under new ids. A part that does something is a `Machine`
  too, by its `PartRef`. Rules about what fits where belong in `building.cpp`.
- How a part looks is in `client/part_models.cpp`, by name from parts.json, and is
  no business of the simulation. A new `ModelPiece::Moves` is drawn in
  `View::work` every frame; all else goes into the group of its piece. Upload
  many meshes in one batch, as each waits for the GPU otherwise.
- `Controller` knows nothing of the world but `Hardware`. Its number for a
  machine is `construct * 100000 + part`. Tests need `stc`; `LAVA_STC_PATH`
  says where it is, if not in `third-party/llvm-opt-prebuilt`.
- What is read from the network is checked in `wire.hpp` (`needs`): Box3D stops
  the program for numbers no world has.
- A guest's lakes have levels and no volumes: only the server works them out.
- The packed form is in `messages.hpp`: change both ends together.

- Set `LAVA_FORGE_AGENT_PORT`: 9877 is the engine of whoever has the editor open.
- It takes a GPU no desktop runs on when there is one; `--gpu` names another.
  A cut of the ground that is too fine loses the device, and the session of
  whoever shares it: `kFinest` in `ground_view.cpp` is there for that.
- `LAVA_FORGE_VK_VALIDATION=1` checks what is asked of Vulkan.
- `set_paused` and then `tick` makes a run that does not depend on the clock.

The [in-game UI spec](../forge-game-ui.md) covers embedded LavaUI,
input capture, HUD composition and interactive surfaces in the C++ client.

| Area | Start in the code |
|---|---|
| Scene editing and engine connection | [ForgeSession.swift](../../Sources/LavaForgeApp/ForgeSession.swift), [EngineLink.swift](../../Sources/LavaForgeApp/EngineLink.swift) |
| Engine loop and viewports | [Engine.swift](../../Sources/LavaForgeEngine/Engine.swift), [EngineLoop.swift](../../Sources/LavaForgeEngine/EngineLoop.swift) |
| Scene files, glTF and buffer-set state | [SceneFile.swift](../../Sources/LavaForgeCore/SceneFile.swift), [GLTF.swift](../../Sources/LavaForgeCore/GLTF.swift), [BufferSets.swift](../../Sources/LavaForgeCore/BufferSets.swift) |
| Vulkan passes, pipelines and shaders | [frame.cpp](../../Sources/CLavaForgeRender/frame.cpp), [pipelines.cpp](../../Sources/CLavaForgeRender/pipelines.cpp), [shaders](../../Sources/CLavaForgeRender/shaders) |
| Script rebuilds, hot reload and ABI | [ScriptBuilder.swift](../../Sources/LavaForgeApp/ScriptBuilder.swift), [ScriptHost.swift](../../Sources/LavaForgeEngine/ScriptHost.swift), [C ABI](../../ForgeSDK/Sources/CLavaForgeScriptABI/include/lava_forge_script.h) |
| Wax simulation and clips | [Volume renderer](../../Sources/CLavaForgeRender/volumes.cpp), [LavaLamp.swift](../../Sources/LavaForgeCore/LavaLamp.swift), [LampClipEditing.swift](../../Sources/LavaForgeCore/LampClipEditing.swift), [ClipEditor.swift](../../Sources/LavaForgeApp/ClipEditor.swift) |
| CMS voxels and CSG | [C API](../../Sources/CLavaForgeCMS/include/lava_forge_cms.h), [CMS core](../../Sources/CLavaForgeCMS/voxel/cms), [CMS shaders](../../Sources/CLavaForgeCMS/shaders), [CMS tests](../../Sources/CLavaForgeCMS/tests) |
| Agent control and MCP | [agent.cpp](../../forge/engine/agent.cpp), [lava_forge_mcp.py](../../tools/lava_forge_mcp.py) |

## Build and verify

Run from the repo root. Start a compositor with NPRPC for the demo. See
[headless smoke test](../../AGENTS.md#headless-smoke-test) for an isolated session.

```bash
./test-debug.sh --filter LavaForgeCoreTests
meson test -C build cms_tests
LAVA_CLIENT=1 ./run-forge-cpp.sh Examples/ForgeDemo
```

- After editing the Forge IDL, run [scripts/gen_stubs.sh](../../scripts/gen_stubs.sh)
  and rebuild the app and engine. The generated Swift stubs live under
  `Sources/LavaForgeAPI/Generated`.
- After editing GLSL, run [the Forge shader compiler](../../Sources/CLavaForgeRender/shaders/compile.sh)
  to refresh [checked-in SPIR-V](../../Sources/CLavaForgeRender/spv).
  The engine also watches the source shaders for hot reload.
  `LAVA_FORGE_SHADERS=<dir>` overrides the watched directory and `=0` disables it.
- For Vulkan validation, set `LAVA_FORGE_VK_VALIDATION=1`, or `=sync` to include
  synchronization validation. For pixel comparisons, use
  `LAVA_FORGE_START_PAUSED=1`, `LAVA_FORGE_SHADERS=0`, a fresh `XDG_STATE_HOME`
  and `LAVA_FORGE_ENGINE=<binary>` to select the build under test.
  See the [ForgeDemo project](../../Examples/ForgeDemo/README.md).
- For direct 3D scene manipulation and clean viewport screenshots without
  driving the editor UI, use [lava_forge_mcp.py](../../tools/lava_forge_mcp.py).
  `LavaForgeEngine` listens on `127.0.0.1:9877` by default
  (`LAVA_FORGE_AGENT_PORT` overrides it, `=0` disables it). Commands run on
  `EngineLoop`, update an attached editor live, and `screenshot` reads back the
  Vulkan target directly as PNG.
  `get_settings` and `set_ray_tracing` cover the Engine menu's settings.
  Every command has a tool of its name with the same arguments, which
  `test_engine.py` checks. `arrange` changes nodes (its action `list` names
  them), `build`, `pipe` and `tie` parts, `program` a controller. Only the
  Swift engine knew `add_node`, `set_transform`, `place_part` and the like.
  The engine reports `rayTracing` in `ForgeScene`, so the editor adopts a
  switch an agent made as its saved setting. GPU choice stays the editor's,
  because it restarts the engine. `arrange` with action `preview` chooses the
  camera of `screenshot` with `preview`. Unknown things are refused, not ignored. Positive
  `set_orbit_camera` pitch looks down from above.

## Ownership and rendering

- The engine renders into dma-bufs on the compositor's GPU and sends the
  buffers and a per-frame sync_file to the app. The app owns the compositor
  attachments, so an engine crash leaves no engine-owned registrations.
  Rotate the buffers. Reusing the buffer just shown forces the compositor
  to replace its texture every frame. See the
  [dma-buf and fence handoff](client.md#image-and-video-transfer).
- Meshes are uploaded once and named by ID. The opaque path groups instances
  by mesh for indexed indirect draws. Wax volume compute passes write the
  vertex and index data and the indirect index count on the GPU.
- The opaque scene supplies the image that the glass pass samples for
  screen-space refraction. When a 6-face cubemap skybox is loaded
  (`lf_renderer_set_skybox_cubemap`, Vulkan order `[+X, -X, +Y, -Y, +Z, -Z]`,
  bound at set 2 binding 1 `skyboxCube`), it draws at `z = 1.0` at the end of
  Pass 1 so glass refracts and reflects it naturally; transparent targets
  (`clear.a <= 0.5`, e.g. `LavaLock`) skip the skybox. `TextureCache.setEnvironment`
  accepts either a 6-face cubemap directory or an equirectangular `.hdr`, and
  `LavaForgeApp` supports drag-and-drop for `.glb`/`.gltf`, `.hdr`, and cubemap
  folders.
- The frame also includes HDR bloom, tonemapping, and overlays. Check
  dynamic-rendering attachment formats and barriers when changing passes.
- For GPU and CPU pass profiling, build the engine with Tracy
  (`meson setup build-tracy -Dtracy=on -Dbuildtype=release`, then `ninja -C
  build-tracy forge/LavaForgeEngine`, run with `LAVA_FORGE_ENGINE=`). `CLavaForgeRender`
  emits calibrated Vulkan timestamp zones (`TracyVulkan`) for wax compute,
  TLAS build, RT shadows, opaque/wax, glass batches, bloom, and tonemap.
  CPU zones cover the voxel LOD path end to end: `Frame`, `Tick`,
  `View: changes` and `View: draw` (`forge/trace.hpp`),
  `CMS refresh view`, `CMS prepare chunks` (worker),
  `BrickCut recut`, `Brick CMS remesh`, `CMS sync chunks`
  (value: chunks changed), and mesh add/remove/batch in the renderer. Read a capture
  with `tracy-capture` + `tracy-csvexport`.
- Creating meshes in a loop: wrap it in `lf_renderer_begin_mesh_batch` /
  `lf_renderer_end_mesh_batch` (one submit and one wait for every upload and
  BLAS build). Streaming voxel uploads pair `lf_renderer_try_begin_mesh_upload`
  with `lf_renderer_submit_mesh_batch` and retry on a later tick when all
  three batches are busy. Fences protect staging and removed meshes.
  Use the queue helpers on `Gpu` for submissions and idle waits because
  the CMS compute worker shares this queue.
- The project's `Scripts/` package builds as a dynamic library. Each reload
  loads a fresh copy and remakes script instances. Keep persistent values
  on the node. A library that crashed the engine is held back until rebuilt.
- A script's settings are `@Param` fields (script ABI 4), for example
  `@Param(1...10_000, logarithmic: true) var intensity: Float = 100`. The
  library describes them as JSON (`LFScriptLibrary.fields`, decoded by
  `ScriptField`), and the editor's Script section draws a control for each:
  a slider (logarithmic on request), a number, a vector, a colour, a
  toggle, a choice or a node picker. Values stay the binding's
  `name = value; …` text (`ScriptParameters`). Fields at their default are
  left out of it, so a script's new default reaches every node. Changes to
  one node's parameters that come close together are one undo step.
  Textures a script stops writing after a rebind are dropped after its next
  update.
- Scripts reach the engine through `LFScriptEngine` (script ABI 4), lent to
  each `update` as `frame.engine`. They can find a node by name, read or
  write any node's transform and colour (`frame.engine[id]`), walk parents
  and children, read a world matrix, and write or clear
  RGBA8 textures in a node's albedo, normal, metallic-roughness or emissive
  slot. [ScriptTextures](../../Sources/LavaForgeEngine/ScriptTextures.swift)
  owns them by (node, slot), so a reload rewrites the same texture in place
  (`lf_renderer_update_texture_rgba8`), and keeps the pixels on the CPU for
  device replacement. One lasts while the node whose script wrote it has a
  script. `TextureCache.materialHandle` merges them over the mesh's own
  maps. Uploads wait for the GPU; scripts should write on change, not
  every frame. For the frame, `ScriptHost.run` moves the scene into
  `working`, so callbacks can reach nodes the engine's `inout` holds.
  Writes are visible at once and are not authored: Reset puts them back.

- Built parts are drawn from groups the renderer keeps, and found through a
  tree of boxes ([Many parts](../forge-build-system.md#53-many-parts-drawing-and-finding-them)).
  Do not loop over all parts per frame or per mouse move. Never read back
  from a mapped `Allocation`: it is write-combined memory, and a row took 3 µs.
  `prepare` leaves its rows in `frameRows` for that.
  Their meshes have simpler versions for far away (`simplify.cpp`); compare
  pictures of a pylon after changing how those are made.
- A ray tracing switch makes a new Vulkan device. Whatever holds buffers on
  the old one must move over in `Engine.setRayTracing` before it goes, or VMA
  aborts (flood water: `HybridWater::moveTo`). On the new device mark all of
  it for upload: seams left out hung the GPU (Xid 109 in `journalctl -k`).
- Physics is Box3D behind `Sources/CLavaForgePhysics`. Never include a Box3D
  header anywhere else: it is built for large worlds and its structs change
  size with that define. Walking is in `WalkController.swift`, what is solid in
  `SolidWorld.swift`, what falls and floats in `LooseController.swift` and
  ships in `ShipController.swift`
  ([Walking](../forge-build-system.md#9-walking)). Everything that
  moves by itself goes by the whole 1/60 s ticks of `Engine.clock`
  (`SimClock`), never by the frame's time: walking, ships and the physics in
  `stepPhysics`, power and PLC scans every sixth tick. What is only seen
  (the camera, `shown`) goes by the frame, in `showLoose` and `showWalk`.
  `LAVA_FORGE_FPS=30` or `144` on the app runs the engine at that rate: what
  things do must not change. The engine's agent command `walk` starts it,
  holds keys and says where the walker is, and at which tick.
- There can be several players (`Players.swift`). `Engine.players` is everybody,
  in order of id; `Engine.walk` is only the one at this screen, with what the
  screen needs in `walkView`. Nothing about the world may go by `walk`, `camera`
  or `flyKeys`: a player has `keys`, `steering`, `hold`, `helm` and `ride`.
  Whatever else a player does is a `PlayerAction`: `ask` for it, and `perform`
  checks it and does it at the next tick, the first who asked first. The
  agent's `walk` with `player: 2` (and `active`, `at`, `keys`, `look`, `do`)
  is a second player for testing.
- The [orbits and local physics proposal](../forge-orbits.md) covers moving
  planets, moons and asteroids, surface-local collision worlds, sleep,
  and transfers between frames.
- The [multiplayer proposal](../forge-multiplayer.md) covers server ownership,
  shared physics, water replication and a reproducible bandwidth experiment.
  The [dedicated server plan](../forge-dedicated-server.md) describes headless
  Vulkan water, tick scheduling, persistence and the first two-player test.

## Wax and lamp authoring

- `extras.volume` selects a volume. The surface uses surface nets in three
  compute passes for the field, vertices in crossed cells, and quads on
  crossed edges.
- The `fluid` model is GPU FLIP with a position-based density constraint and
  surface tension. The `lamp` model steps the pool, plumes, and blobs on the
  CPU and sends points and tapered rods to the GPU. [BoneRig](../../Sources/LavaForgeCore/Bones.swift)
  interpolates them by stable IDs. The demo and lock screen use `lamp` for
  reliable pinch-off at real-time grid sizes.
- [Lamp clips](../../Sources/LavaForgeCore/LampClip.swift) keyframe bones and
  can release them to physics. The app sends edits via `SetLampClips`, holds
  the playhead via `AuditionClip`, and gets playback position via
  `ClipPlayback`. Save Scene persists the clips.

## CMS voxels and CSG

- [CLavaForgeCMS](../../Sources/CLavaForgeCMS) implements Cubical Marching
  Squares over an octree of compact `8³` Hermite voxel bricks (`BrickField`),
  with both an incremental CPU mesher (`BrickMesher`) and a Vulkan 1.4 GPU
  compute mesher (`GpuBrickMesher`). Both keep one mesh per block of the LOD
  cut and remesh only blocks an edit reached or whose (neighbour's) level
  changed (`BrickCut::staleAround`); the GPU tags each triangle with its job
  and reads back only the new ones. Its C API ([lava_forge_cms.h](../../Sources/CLavaForgeCMS/include/lava_forge_cms.h))
  emits 32-byte `LFCmsVertex` buffers matching `LFVertex` byte-for-byte.
- Forge polls async CMS jobs every tick. Read the published snapshot with
  `lf_cms_chunk_ids` and `lf_cms_chunk_origin`. IDs are sparse and recyclable.
  Apply the origin to both the instance transform and `voxel_origin` for
  continuous triplanar shading. A dirty ID with no vertices removes a chunk.
  Acknowledge dirty IDs only after the entire new cut has been submitted.
  The next worker can already be running during upload. Poll again only
  after acknowledgement, and read field stats before starting that worker.
- Generated volumes store sparse edits at brush-selected depths. Built-in
  scenes save [indexed v4 pages](../forge-voxel-paging.md) with libzstd.
  Baked v1/v2 and generated v3 files remain readable. Use
  `lf_cms_set_cache_budget` and `lf_cms_cache_stats` for generated CPU brick
  residency. Each volume defaults to 64 MiB plus any excess pins. The
  separate edit budget defaults to 128 MiB. Set it with
  `lf_cms_set_edit_cache_budget` and use `BrickField::loadFile` for
  disk-backed v4 tests. See
  [forge-adaptive-voxels.md](../forge-adaptive-voxels.md). For changes to
  the on-disk formats, follow the [planet asset design](../forge-planet-assets.md)
  and its plan to retire the legacy readers.
- [ForgeTerrain](../../Examples/ForgeTerrain/scene.json) combines a
  [streamed planet](../forge-planet-assets.md#streamed-terrain) and a
  cave recipe. Build the synthetic baker with
  `ninja -C build Sources/CLavaForgeCMS/planet_bake`. Its `--erode` flag
  runs [level 1 erosion](../forge-planet-assets.md#level-1-implementation)
  first. A level-4 bake takes minutes, so try level 2 or 3 while iterating.
- [ForgeProcedural](../../Examples/ForgeProcedural/scene.json) loads a
  [versioned recipe](../forge-planet-assets.md#procedural-recipes) with
  Glaze. Initialise the headers with `git submodule update --init third-party/glaze`.
  Recipe edits save like any other, bound to the recipe's content ID.
- Use [ForgePlanet](../../Examples/ForgePlanet/scene.json) for orbit and
  ground tests. Seed 9 always needs a view cut in the editor. Its default
  depth 13 is too large for a full bake. Keep instance translations,
  lights and overlays in the same camera-relative frame, and preserve
  volume-local shading coordinates.
- After editing CMS compute shaders under
  [Sources/CLavaForgeCMS/shaders](../../Sources/CLavaForgeCMS/shaders), run
  [compile.sh](../../Sources/CLavaForgeCMS/shaders/compile.sh) to refresh the
  embedded SPIR-V headers in `Sources/CLavaForgeCMS/spv/`.
- Stamp brushes ([stamp.hpp](../../Sources/CLavaForgeCMS/voxel/cms/stamp.hpp)) bake a
  triangle mesh into a signed distance grid (`lf_cms_stamp_bake`) and apply it
  as a CSG or paint stroke (`lf_cms_apply_stamp`). Inside/outside is a vote of
  six axis rays, so meshes with small holes still bake; keep stamp scaling
  uniform, or the grid stops being a true distance. Crossing normals come
  from the mesh's faces, not the grid's gradient, which blends faces at
  sharp edges.
- In the editor, the sculpt toolbar's shape button cycles Sphere, Box and
  Stamp. Stamp's Load… bakes a `.glb`/`.gltf` (`LoadSculptStamp`) off the
  render loop and reports back with `SculptStampLoaded`. The model's origin
  is the pivot that lands on the clicked surface, and the size control sets
  half its longest side. A stamp applies once per click. Features thinner
  than a field cell, such as a floating base lip or a knife-edge rim, come
  out toothed, so bury a model's base below its origin.
- The engine agent drives sculpting with `brush` (its `path` loads a stamp)
  and `pointer` (a click at a 0…1 viewport point); `brush_undo` takes back the
  last stroke, `undo` is the scene's. Mode `spring` places a
  [spring](../forge-water-v2.md#34-springs) of `flow` m³/s; `things` of kind
  `spring` lists them and `remove` takes one away.
  `LAVA_FILE_CHOOSER=<script>` can answer the Load… dialog headlessly by
  writing a path to the file named by `--output=`.
- Run the C++ and Vulkan compute unit tests with `meson test -C build cms_tests`
  (configured in [Sources/CLavaForgeCMS/meson.build](../../Sources/CLavaForgeCMS/meson.build)
  with `optimization=2` so the 128³/256³ LOD cases stay fast in debug builds).
- In `LavaForge`, Voxel nodes (`Shape.voxel`, `VoxelConfig`) always generate from
  their seed or external sources in `Engine.swift`, attach an optional v5 `.cms`
  edit overlay bound to those sources (checked at scene load with
  `lf_cms_check_edits`), and render via `LF_SHADING_VOXEL`
  (`voxel.frag` / `voxel_rt.frag`). Sculpt mode (`SetSculptBrush`, `SculptUndo`,
  `SetVoxelConfig`, `SetVoxelLod`, `SetVoxelDebug`) raycasts the brick field in
  node-local space, draws a 3D wireframe brush preview, applies incremental
  sphere/box CSG & material-paint strokes, reports `VoxelStats`, and writes
  `.cms` files beside `scene.json` on Save Scene, appending only changed pages
  to a file the volume already reads (`BrickField::commit`).
