# Build diagnostics and visual verification

See the root [build and test commands](../../AGENTS.md#build-and-test)
and [headless smoke test](../../AGENTS.md#headless-smoke-test). See [installation](../install.md)
for NPRPC, system packages, Docker, and VM setup.

## SwiftPM diagnostics and stale outputs

Separate Debug and Release scratch directories avoid recompiling WasmKit
when switching configurations. The wrappers pin diagnostic coloring and hide
SwiftPM's repeated `-pthread`-only warnings for the `canvas` and `helloworld`
packages. Other diagnostics remain visible. Set `LAVA_SWIFT_RAW_DIAGNOSTICS=1`
to see the original stderr. Each wrapper passes
its arguments through, e.g. `./build-release.sh --product LavaEditor` or
`./test-debug.sh --filter EmbeddedWindowTests`.

**`swift build --target X` does not relink.** It compiles `X`, reports `Build
of target … complete`, and leaves the executable exactly as it was — so every
launch after it runs the *previous* build:

```bash
./build-debug.sh --target LavaEditorApp   # [8/8] Compiling … complete!
ls -l .build/debug-only/debug/LavaEditor        # timestamp unchanged
./build-debug.sh                     # [2/3] Linking LavaEditor
```

The symptom is a fix that "does not work": a debug print that never appears, a
setting that reads the wrong value, behaviour that does not change however
obviously correct the diff is. Check the binary's mtime before re-reading the
code. `./build-debug.sh` links; `--target` alone does not.

**A changed struct layout does not rebuild the modules that read it.** Adding a
stored property to `TextEditingState` (in `LavaText`) left `LavaUI` compiled
against the old layout, so `LeafNode` went on reading `editing`'s fields at the
old offsets. That is memory corruption, and it presents as anything but:

- `EditorPositionTests` died with SIGSEGV inside *XCTest's own teardown*, in
  `swift_beginAccess`, with no frame of this repo on the stack;
- an `Array` printed as `[]` while `.isEmpty` evaluated `false`, in the same
  expression;
- the symptoms tracked the *size* of the added fields — eight bytes looked
  fine, twenty-four crashed — which supports a confident and entirely wrong
  theory about the struct having a size limit. Half an hour went into
  bisecting that, down to "three inert `Int`s reproduce it", before anyone
  tried a full rebuild.

After any change to a type's stored properties that another module can see:

```bash
find Sources Tests -name '*.swift' -exec touch {} + && ./build-debug.sh
```

Do that before believing a test result. The failure mode is a plausible,
reproducible, completely fictional bug.

## Headless C++ tests

`meson test -C build` includes the C++ tests in [`canvas/tests/`](../../canvas/tests). They cover the
parts that can be tested without a GPU or a screen — the draw arena's handoff
and growth protocol, whose consumer once unmapped a generation a frame was
still being drawn out of; the font digest memo; and the EXIF reader, which
walks offsets a stranger wrote and is therefore run against every truncation of
every file it is given. A test there is compiled from the sources it exercises
rather than linked against `libcanvas`, so it stays runnable anywhere.

## Nested and headless compositors

Sharing a runtime directory with a running session is supported, which is what
makes a **nested** compositor — one started from a terminal inside the live
one, on the `wayland` backend — a usable way to develop this:

```bash
WLR_BACKENDS=wayland WLR_RENDERER=vulkan ./build/compositor/compositor &
```

Each compositor publishes its control plane under the name of its own Wayland
socket, `$XDG_RUNTIME_DIR/lava-compositor-<session>.ior`, and every client
resolves that name from the `WAYLAND_DISPLAY` it inherited — so a client
started from a terminal inside the nested session reaches the nested
compositor, and one started outside reaches the outer one, with nothing to
configure either way. The window an app opens follows from where it was
launched, which is the same rule Wayland clients already obey.

Overriding by hand, in order of precedence:

| Variable | Effect |
|---|---|
| `LAVA_COMPOSITOR_IOR` | Full path to a reference file — reach a compositor whose environment you did not inherit |
| `WAYLAND_DISPLAY` | Names the session, and therefore the reference file |
| neither | The one session running, if exactly one; otherwise the client says which are and stops |

Draw arenas carry the session in their name too (`lava-arena-<app>-<session>-<pid>`),
which is a labelling convenience rather than routing: `/dev/shm` is one
namespace for the whole machine, but an arena id travels over the client's own
connection to the compositor that then opens it, so no arena is ever ambiguous
about who it is for.

`SIGTERM` and `SIGINT` are an orderly shutdown — the reference is unlinked, the
shell components are stopped, clients see a display that closed. Killing a
nested compositor with `kill` therefore leaves nothing behind; `kill -9` leaves
a stale `.ior`, which the next compositor on that socket name overwrites.

Then drive it over the agent port (JSON lines, one request per connection):
`settle`, `screenshot`, `find`, `hit_test`, `click`, `move`, `scroll`,
`type_text`, `key`, `layout_tree`, `fb_size`, `profile`. Screenshots come back
as base64 PNG, which is the fastest way to check a layout claim.

**Before killing anything**, confirm it is yours:

```bash
tr '\0' '\n' < "/proc/$PID/environ" | rg -Fx "XDG_RUNTIME_DIR=$LAVA_TEST_RUNTIME"
```

The user's session compositor and their browser look just like test processes
in `pgrep` output. `pkill -f` on a pattern that matches your own shell command
will also kill the shell.

### What headless cannot do

| Cannot | Why | Do instead |
|---|---|---|
| Move the real cursor / click the desktop, drag a window edge, right-click for a popup | headless wlroots has no input devices, and there is no virtual-pointer protocol | drive the app's own agent port — or, when the bug is in the compositor's own routing, a throwaway signal hook (below) |
| See overlay content from the agent | `find`/`layout_tree` walk the main tree; a presented overlay's subtree is detached | click by coordinate |
| Reach the compositor's scene scroll from a client's agent | agent input is injected into that client's engine | test scene-level behaviour in **windowed** mode, where the app owns the renderer |

### Driving compositor input with a throwaway signal hook

The agent port injects into a client's *own* engine, so it never crosses the
compositor. That is the right tool for a layout claim and the wrong one for
anything whose bug lives in the compositor's routing — a keybinding, an input
region, a `PointerLeave`, panel hover. Those need a real event through
`route_pointer` / `on_key`, and nothing in the tree can produce one.

What works is a hook compiled in for the length of one investigation and taken
back out before committing. `wl_event_loop_add_signal` delivers on the loop
thread, so the handler may call anything the compositor itself calls:

```cpp
// TEMPORARY PROBE — remove. Also add the signal to the mask in `main`,
// beside SIGHUP: wl_event_loop_add_signal reads a signalfd, and a signalfd
// only sees signals that are blocked.
wl_event_loop_add_signal(
    wl_display_get_event_loop(server.display), SIGUSR1,
    [](int, void *data) {
      auto *server = static_cast<Server *>(data);
      server->toggleShowDesktop();          // whatever the binding calls
      return 0;
    },
    &server);
```

For the pointer, warp and then re-run the routing the way real motion does —
this exercises input-region hit testing and the leave/enter edges, which is
where such bugs actually are. Signals carry no payload, so read the
coordinates from a file:

```cpp
wlr_cursor_warp_closest(server->cursor, nullptr, x, y);
server->update_pointer_focus(0);
```

Pair it with a `wlr_log` on whatever the change is about — `SetInputRegion`
arriving, a window minimizing — and the log becomes the assertion. A flicker
reads as a burst of alternating states from one warp; fixed, the same sweep
produces two transitions for the whole pass.

Reproduce the issue with the same probe and inputs on a baseline build from
a separate checkout. Keep the baseline logs outside the test runtime directory.

### Seeing what the compositor drew

A client's agent screenshot shows that client's own surface. Everything the
*compositor* draws — shadows, frost, decorations, the wallpaper behind a
window, where a window actually landed — needs an output capture, and headless
has two. Both work with no pointer and no screen:

```bash
# 1. screencopy, if WAYLAND_DISPLAY points at the session under test
XDG_RUNTIME_DIR="$LAVA_TEST_RUNTIME" WAYLAND_DISPLAY=wayland-0 grim shot.png

# 2. the screenshot portal, over D-Bus, which needs neither
busctl --user call org.freedesktop.impl.portal.desktop.lava.test \
  /org/freedesktop/portal/desktop org.freedesktop.impl.portal.Screenshot \
  Screenshot 'ossa{sv}' /org/freedesktop/portal/desktop/request/probe "probe" "" 0
# → uri "file:///tmp/lava-shot-XXXXXX.png"
```

Compositors without a logind/libseat session use the `.test` bus name.
When multiple test compositors share a session bus, use screencopy with the
intended Wayland socket to target a specific instance.

`CaptureSurface` is the third and narrowest: one window, a foreign one from the
buffer it last committed. The 3D switcher's cards are that.

Print Screen puts the same output capture on the clipboard, and is the one that
needs a key.

Windowed mode under a nested compositor is fragile in one known way: if the
compositor clamps the window to a size the app did not request, the swapchain
can hit `VK_ERROR_OUT_OF_DATE_KHR` on acquire and the engine treats it as
fatal. Open at the size the output will actually grant to avoid it.

## Profiling

### Perf scenarios

[`Sources/LavaBench/`](../../Sources/LavaBench), [`docs/performance.md`](../performance.md)

### Tracy zones, frames, plots

Swift: `Trace` in [`Sources/LavaUI/Trace.swift`](../../Sources/LavaUI/Trace.swift) over the C shim [`canvas/trace/`](../../canvas/trace) (CTracy, the
process's one client). C++: Tracy.hpp macros; GPU zones `CANVAS_GPU_ZONE` from
[`canvas/src/render/gpu_trace.hpp`](../../canvas/src/render/gpu_trace.hpp), one Vulkan context per `RenderWindow`. Engine and compositor
include `util/tracy.hpp`, never Tracy's headers directly, so a build without the submodule
still compiles

## Environment

| Variable | Effect |
|---|---|
| `LAVA_AGENT_PORT=9876` | Local agent TCP server (layout / input / screenshots) |
| `LAVA_TRACY=1` / `=full` (at **build** time) | `swift build` compiles in the Tracy client (submodule [`canvas/third-party/tracy`](../../canvas/third-party/tracy), v0.15.0, `127.0.0.1:8086`): `1` records while a profiler is connected, `full` from launch. Unset, nothing of Tracy is linked. Meson's is `-Dtracy=on/full`. See [`docs/performance.md`](../performance.md) → Tracy |
| `LAVA_TRACY_TIMER=tsc`/`fallback` (build time) | Overrides the clock choice, which otherwise follows the kernel's clocksource: anything but `tsc` means the cores' counters disagree, and Tracy's `rdtsc` timestamps would jump by the warp |
| `WLR_BACKENDS=headless` `WLR_RENDERER=vulkan` | Compositor with no screen (see below) |
| `LAVA_BOOT_TRACE=1` | Where the time before a client's first frame went |
