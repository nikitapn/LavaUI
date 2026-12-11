# AGENTS.md — LavaUI monorepo

LavaUI is a declarative Swift UI framework with Yoga layout and a C++ Vulkan
renderer. Native engine builds use Linux, Swift 6, and C++ interop. See the
[README](README.md) for project setup and [architecture](docs/architecture.md)
for the module graph.

## Component guides

| Area | Guide | Start in the code |
|---|---|---|
| Views, layout, drawing, text and menus | [LavaUI](docs/agents/lavaui.md) | [LavaUI](Sources/LavaUI), [LavaText](Sources/LavaText), [LavaMenu](Sources/LavaMenu) |
| Vulkan, shaders, image resources and VRAM | [Canvas](docs/agents/canvas.md) | [Renderer](canvas/src/render), [shaders](canvas/src/shaders), [arenas](canvas/src/ipc) |
| Client lifecycle and RPC | [Client and NPRPC](docs/agents/client.md) | [LavaHost](Sources/LavaHost), [LavaClient](Sources/LavaClient), [IDL](idl/lava.npidl) |
| Windows, input, capture and direct scanout | [Compositor](docs/agents/compositor.md) | [Compositor loop](compositor/src/main.cpp), [control plane](compositor/src/control_plane.cpp) |
| Panel, dock, context menu and settings | [Desktop shell](docs/agents/desktop.md) | [LavaPanel](Sources/LavaPanel), [LavaDock](Sources/LavaDock), [LavaSettings](Sources/LavaSettings) |
| Forge editor, engine and game scripts | [Forge](docs/agents/forge.md) | [App](Sources/LavaForgeApp), [engine](Sources/LavaForgeEngine), [renderer](Sources/CLavaForgeRender), [SDK](ForgeSDK) |
| Editor, LSP, git, remote workspaces and agents | [LavaEditor](docs/agents/editor.md) | [Editor](Sources/LavaEditorApp), [remote host](Sources/LavaEditorRemote) |
| WASI portability and extensions | [WASM guests](docs/agents/wasm.md) | [UI guest](Sources/LavaUIGuest), [model guest](Sources/LavaModelGuest), [view runtime](Sources/LavaGuestRuntime) |
| Other desktop apps and demos | [Application index](docs/agents/apps.md) | [Sources](Sources), [targets](Package.swift) |
| Build diagnostics, screenshots and profiling | [Testing](docs/agents/testing.md) | [Swift tests](Tests), [Canvas tests](canvas/tests), [agent CLI](tools/lava_agent_cli.py) |

## Build and test

Run these from the repo root. See [installation](docs/install.md) for
bootstrap, dependencies, Docker, and VMs. Client mode requires NPRPC and a
running [compositor](compositor/README.md).

```bash
./scripts/check-env.sh
./build-debug.sh --product HelloWorld
./test-debug.sh                       # or pass --filter <suite>
./run-debug.sh HelloWorld             # local Vulkan window
LAVA_CLIENT=1 ./run-debug.sh HelloWorld

meson setup build                     # first compositor build
ninja -C build
meson test -C build

./scripts/test-wasm-guest.sh           # portable Swift and WASI guests
./build-release.sh --product LavaBench
./.build/release/LavaBench
```

- The debug wrappers share `.build/debug-only`. Release binaries live in
  `.build/release`. Use `--product` to relink an executable. `--target` only
  compiles the target. After changing a stored layout across modules, rebuild
  dependents before trusting failures. See [stale outputs](docs/agents/testing.md#swiftpm-diagnostics-and-stale-outputs).
- After changing an IDL, run [scripts/gen_stubs.sh](scripts/gen_stubs.sh) and
  rebuild both peers. Set `NPIDL=/path/to/npidl` if autodetection fails.
- Regenerate checked-in SPIR-V after shader edits. Use the
  [Canvas compiler](canvas/scripts/compile_shaders.sh) or
  [Forge compiler](Sources/CLavaForgeRender/shaders/compile.sh) for the matching tree.
- For frame-cost changes, run the relevant release benchmark and compare work
  counts as well as timings. See [performance and baselines](docs/performance.md).

## Headless smoke test

Build the compositor and HelloWorld first. This starts a test compositor in
a short, private runtime directory.

```bash
LAVA_TEST_RUNTIME=$(mktemp -d /tmp/lava-test.XXXXXX)
LAVA_TEST_IOR="$LAVA_TEST_RUNTIME/lava-compositor-wayland-0.ior"
XDG_RUNTIME_DIR="$LAVA_TEST_RUNTIME" LAVA_COMPOSITOR_IOR="$LAVA_TEST_IOR" \
  WLR_BACKENDS=headless WLR_RENDERER=vulkan LAVA_NO_SHELL=1 LAVA_NO_AUTOSTART=1 \
  ./build/compositor/compositor &
LAVA_TEST_COMPOSITOR_PID=$!
```

Once the IOR file appears, launch the app in that session.

```bash
XDG_RUNTIME_DIR="$LAVA_TEST_RUNTIME" LAVA_COMPOSITOR_IOR="$LAVA_TEST_IOR" \
  WAYLAND_DISPLAY=wayland-0 LAVA_CLIENT=1 LAVA_AGENT_PORT=9876 \
  ./.build/debug-only/debug/HelloWorld &
LAVA_TEST_APP_PID=$!
```

Once the app is ready, use the [agent CLI](docs/agent.md) for scripted input,
hit tests, and screenshots.

```bash
python3 tools/lava_agent_cli.py settle
python3 tools/lava_agent_cli.py screenshot -o "$LAVA_TEST_RUNTIME/app.png"
```

Inspect rendered pixels for visual changes. Compositor chrome
and placement require an [output capture](docs/agents/testing.md#seeing-what-the-compositor-drew).
Real pointer routing, shell shortcuts, and DRM scanout need the appropriate
compositor or hardware test. Stop the two processes by their recorded PIDs
and report any verification gaps.

## Quirks worth keeping in mind

- **Two render paths.** Windowed apps own Vulkan and GLFW. Client-mode apps
  lay out and emit draw lists into a shared arena. The compositor owns Vulkan,
  resource IDs and surfaces. Send small control messages over NPRPC. Use
  arenas, file paths or dma-bufs for bulk data.
- **Invalidation is staged.** The frame runs body → Yoga layout → emit →
  present. Use `FrameScheduler.requestRedraw(in:)` when a deadline must draw
  a frame. `requestWake(in:)` only wakes the loop. An equal `Equatable` view
  skips body, so its equality must cover every stored input.
- **Scroll and hover belong to the renderer.** Adopt renderer offsets in
  client mode and keep `.nodeHover` from triggering client repaint.
  A clip inside a scrolling node moves with it unless marked window-fixed.
- **Layout can change painting and hit targets.** Explicit width on a
  `VStack` can paint `theme.panel`. Put padding before a width frame when
  styling a clickable label. Use `Text(align:)` to align it within its hit target.
  Client release coordinates are in content space, accounting for title bars.
- **Surface creation is deferred until run.** Queue calls that need a surface
  ID during setup. `Present` is fire-and-forget and carries the input serial
  used for layout. Serve expensive image work off the compositor loop.
- **Canvas colours are sRGB bytes.** Keep colour conversion and alpha changes
  consistent with [the blending contract](docs/colour-and-blending.md).
- **Keep portable code portable.** Keep NPRPC out of `LavaUI` and engine
  dependencies out of `LavaText`, `LavaMenu` and pure app cores. Keep
  Foundation out of `LavaText`, `LavaMenu` and LavaUI core. Check with the WASI
  test script, and use UTF-8 byte offsets in hot text paths.
- In comments, explain why a rule exists, especially around ownership and
  process boundaries.
