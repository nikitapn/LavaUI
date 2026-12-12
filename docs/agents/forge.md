# LavaForge

LavaForge is a 3D editor that runs in client mode. The app and engine are
separate NPRPC processes with a shared [Forge IDL](../../idl/forge.npidl).

| Area | Start in the code |
|---|---|
| Scene editing and engine connection | [ForgeSession.swift](../../Sources/LavaForgeApp/ForgeSession.swift), [EngineLink.swift](../../Sources/LavaForgeApp/EngineLink.swift) |
| Engine loop and viewports | [Engine.swift](../../Sources/LavaForgeEngine/Engine.swift), [EngineLoop.swift](../../Sources/LavaForgeEngine/EngineLoop.swift) |
| Scene files, glTF and buffer-set state | [SceneFile.swift](../../Sources/LavaForgeCore/SceneFile.swift), [GLTF.swift](../../Sources/LavaForgeCore/GLTF.swift), [BufferSets.swift](../../Sources/LavaForgeCore/BufferSets.swift) |
| Vulkan passes, pipelines and shaders | [frame.cpp](../../Sources/CLavaForgeRender/frame.cpp), [pipelines.cpp](../../Sources/CLavaForgeRender/pipelines.cpp), [shaders](../../Sources/CLavaForgeRender/shaders) |
| Script rebuilds, hot reload and ABI | [ScriptBuilder.swift](../../Sources/LavaForgeApp/ScriptBuilder.swift), [ScriptHost.swift](../../Sources/LavaForgeEngine/ScriptHost.swift), [C ABI](../../ForgeSDK/Sources/CLavaForgeScriptABI/include/lava_forge_script.h) |
| Wax simulation and clips | [Volume renderer](../../Sources/CLavaForgeRender/volumes.cpp), [LavaLamp.swift](../../Sources/LavaForgeCore/LavaLamp.swift), [LampClipEditing.swift](../../Sources/LavaForgeCore/LampClipEditing.swift), [ClipEditor.swift](../../Sources/LavaForgeApp/ClipEditor.swift) |
| Agent control and MCP | [ForgeAgentServer.swift](../../Sources/LavaForgeEngine/ForgeAgentServer.swift), [lava_forge_mcp.py](../../tools/lava_forge_mcp.py) |

## Build and verify

Run from the repo root. Start a compositor with NPRPC for the demo. See
[headless smoke test](../../AGENTS.md#headless-smoke-test) for an isolated session.

```bash
./test-debug.sh --filter LavaForgeCoreTests
./build-debug.sh --product LavaForgeEngine
LAVA_CLIENT=1 ./run-debug.sh LavaForge Examples/ForgeDemo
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
  screen-space refraction. The frame also includes HDR bloom, tonemapping,
  and overlays. Check render-pass compatibility with pipeline creation
  when changing attachment formats or dependencies.
- For GPU and CPU pass profiling, build with `LAVA_TRACY=1` (e.g.
  `LAVA_TRACY=1 ./build-debug.sh --product LavaForgeEngine`). `CLavaForgeRender`
  emits calibrated Vulkan timestamp zones (`TracyVulkan`) for wax compute,
  TLAS build, RT shadows, opaque/wax, glass batches, bloom, and tonemap.
- The project's `Scripts/` package builds as a dynamic library. Each reload
  loads a fresh copy and remakes script instances. Keep persistent values
  on the node. A library that crashed the engine is held back until rebuilt.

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
