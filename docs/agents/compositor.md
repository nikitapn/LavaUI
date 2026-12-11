# wlroots compositor

Start with [compositor/src/main.cpp](../../compositor/src/main.cpp),
[control_plane.cpp](../../compositor/src/control_plane.cpp), and [config.cpp](../../compositor/src/config.cpp).
See the [compositor README](../../compositor/README.md) for setup and the
[testing guide](testing.md#nested-and-headless-compositors) for isolated runs.

## Build and capture details

Compositor is **Meson** (`meson setup build && ninja -C build`), separate from
SwiftPM. It links a **patched wlroots 0.19.3 statically** by default, fetched
into `third-party/wlroots` from [`third-party/wlroots.wrap`](../../third-party/wlroots.wrap) on first setup —
`-Dwlroots=system` for the installed one; the patches and why are in
[`third-party/README.md`](../../third-party/README.md). Anything that renders an output offscreen (frost,
`CaptureScreen`) goes through `buildStateWithoutCursor`: `build_state` draws
software cursors into whatever it renders, and an output whose hardware cursor
was refused has one on every frame. Headless fakes a hardware cursor, so it
never shows this — `wlr_output_lock_software_cursors` reproduces it. See [`compositor/scripts/`](../../compositor/scripts) (`dev-run`, `start-lava-compositor`,
and the optional QEMU VM).

## Window and input policy

- **Who draws the title bar.** A client that explicitly asks xdg-decoration for
  client side gets it and no frame (Chromium, Electron: their header *is* their
  tab strip and overriding it just yields two rows of buttons). Server side or
  no preference gets the compositor's frame; clients that never bind the
  protocol (GTK) get none. X11's equivalent is the Motif hint.
- **Input regions are honoured by the scene, not just by us.**
  `point_accepts_input` on each content buffer means a 600px-tall panel that
  only claims a 32px strip stops occluding the windows underneath. Shadows
  accept nothing. Both hit paths (`hitTestPass` and `wlr_scene_node_at`) must
  agree or clicks land where motion did not.
- **Popups** (`xdg_popup`) need three things: a scene subtree under the
  parent's, a configure on `initial_commit`, and unconstraining against the
  work area **in the root toplevel's coordinates** — not the immediate
  parent's, or submenus drift off-screen a level at a time.
- **Clicking the desktop clears focus** (`Server::blurAll`), which is what
  makes the panel fall back to its own menu. Tested on the surface under the
  pointer, not on the toplevel: a popup resolves to no toplevel.

## Drag and drop

- **A drop on a Lava window is the compositor's to deliver.** wlroots cannot do
  it: its drop path needs a `wl_surface` to have taken the drag focus, and a
  client that draws through the control plane has none — as far as Wayland is
  concerned the pointer is over the compositor. So on a release during a
  `wl_data_device` drag, `Server::beginDropRead` pipes `text/uri-list` off the
  source, reads it through the event loop (never synchronously: the source is
  another process, and waiting on one is how a compositor freezes when somebody
  drops a file), and queues the paths per surface for `TakeDroppedPaths`. The
  event and the paths travel separately on purpose — the event says *where*,
  which picks the view; a path list does not fit a fixed-size `InputEvent`, and
  most events are not drops. On the LavaUI side a drop resolves through
  `dropTarget`, which walks the hit chain *outwards*: `hitTestHover` answers
  with the topmost node, which is the picture in LavaView and the text in the
  editor, never the view that registered the handler. Before the drop, the
  compositor sends `DragOver` (with position) to the Lava surface under a drag
  offering `text/uri-list`, and `DragLeave` when it moves off or the drag ends
  anywhere — `any_drag_destroy` hangs off every drag for that. LavaUI resolves
  `DragOver` through the same `dropTarget` and drives
  `.onDrop(targeted:springLoaded:)`: `targeted` on the edge of being aimed at,
  `springLoaded` once the drag has rested `DropRouter.springDelay`, ticked
  every loop turn because a resting drag sends nothing. A windowed app gets
  neither — GLFW has no drag-over.
- **A drag out of a Lava window is the compositor starting one.** The mirror of
  the above: `StartDrag` makes the compositor the `wl_data_device` source
  ([`compositor/src/drag.cpp`](../../compositor/src/drag.cpp)), offering `text/uri-list` as a copy, under a
  stand-in `wlr_seat_client` — `wlr_drag_create` needs one and a Lava app is not
  a Wayland client. The held button is told to the seat first: presses on Lava
  surfaces never reach it, and wlroots' drag grab drops only on the release of
  the button it believes started the drag, so without that every drop on a
  Wayland client is a silent cancel. The chip is not pixels. LavaUI lays the
  `.onFileDrag { … }` views out at their natural size and emits them into a list
  of their own (`DragChipCapture`, `DrawList.emitDetached`); the compositor
  draws that once into a `CanvasSurface` in `dragIcons` and only moves the node
  after. The source frees itself from `dnd_finish`, deferred to idle — wlroots
  destroys a cancelled source only when that callback exists.

## A fullscreen game is scanned out, not composited

Direct scanout hands a client's dmabuf straight to the CRTC. It is what makes
a fullscreen game smooth, and it is also how one paints garbage: the game is
still writing the buffer the display is reading. NVIDIA has never honoured the
implicit `dma_resv` fence, so on that driver "still writing" is not a race
anybody wins.

**`linux-drm-syncobj-v1` is the answer, and it is advertised.** A client
attaches an acquire timeline point to each buffer; wlroots hands it to the
atomic commit as `IN_FENCE_FD` (`backend/drm/atomic.c`), and the CRTC waits for
the client's own GPU work without anyone copying anything. `Output::syncScanoutLock`
therefore composites only what is *not* fenced: it finds the client covering
the output — X11 or Wayland, the question is the same — and holds
`wlr_output_lock_attach_render` while that client's buffer has no acquire
point.

Two things make the fence a trustworthy per-frame signal rather than a flapping
one, and both are worth knowing before "it toggles" is diagnosed again:

- A buffer commit with no acquire point is a **protocol error** once the
  surface has a `wp_linux_drm_syncobj_surface_v1`. A client cannot fence some
  frames and not others.
- A damage-only or frame-callback commit does not clear the fence of the
  buffer that is actually on screen — but only because
  `SurfaceWatch::keepAcquireFence` puts it back. wlroots 0.19 moves the syncobj
  state on *every* commit (fixed upstream in fd870f6d), and the scene then
  drops its wait timeline too, so the next frame read the buffer without
  waiting for the client's GPU. A GPU-bound game at 45 fps on a 75 Hz screen
  showed half-drawn frames in bands, and the composite lock flapped every few
  seconds; a game with headroom finished each frame before the vblank and hid
  it.

Measured with `LAVA_SCANOUT_PROBE=1` against a fullscreen X11 GL client on
Xwayland 24.1 and NVIDIA 610: fenced on **100% of frames** over minutes, in
both software and hardware GL. A covering client that is *not* being
composited is one being scanned out, and that is also the signal the texture
cache stands down on — see `Server::syncImageSpeculation`. The compositor used to composite every covering
X11 client regardless, which cost a full-screen render and a whole-output
damage on every frame of every fullscreen game.

The lock is asymmetric on purpose: an unfenced frame locks immediately, and it
takes `kFencedFramesToUnlock` (30) consecutive fenced frames to release, so a
surface swapped out under an X11 window cannot flip the output for a frame.
While locked the damage ring gets the whole frame — Xwayland commits reused
buffers with tiny damage regions, and the other swapchain image would still be
holding the previous camera angle.

## Source entry points

### Compositor windows / input / workspaces

[`compositor/src/main.cpp`](../../compositor/src/main.cpp)

### Compositor config (`lava.conf`)

`compositor/src/config.*`, [`compositor/README.md`](../../compositor/README.md)

### Window shadows (focused strongest)

`SurfaceRegistry::applyShadow`, `quad.frag` kind 5

### Mouse and touchpad settings (speed, acceleration, natural scrolling, tapping, scroll and click method, smooth scrolling)

`[mouse]` / `[touchpad]` parsed in `compositor/src/pointer_settings.*` (tested), applied per
libinput device in `pointer_config.cpp` as it is plugged in, on SIGHUP and on `SetPointer`;
[`Sources/LavaSettings/PointerPage.swift`](../../Sources/LavaSettings/PointerPage.swift). Headless and nested sessions have no libinput
devices, so the page says none is connected there

### Switching windows with no overlay

`SurfaceRegistry::cycleTarget` + `BindingAction::StackCycle`/`WindowCycle` — Mod+Tab walks the
focused app's own windows, Mod+Left/Right the workspace; the ring is creation order, because
the stacking order moves under the keys pressing it

### Why a frame was late

`compositor/src/frame_probe.*` (`LAVA_FRAME_PROBE=1`)

### When a frame is drawn (pacing)

`SurfaceRegistry::animate`, `Output::on_frame`

### Who draws the title bar

`ToplevelDecoration::apply`, `Server::serverDecorated`

### Window position / maximize restore

`compositor/src/window_memory.*`, `SurfaceRegistry::applyInitialPlacement`

### Popups (a client's own)

`Server::on_new_popup`, `Popup::on_commit`, `Server::popupBounds`

### Always on top / overlay stacking

`ClientSurface::StackRank`, `SurfaceRegistry::setAlwaysOnTop`, `restackRanked`

### Which pixels of a surface take input

`point_accepts_input` hooks, `ClientSurface::acceptsInput`, `SetInputRegion`

### Focus, including clicking the desktop

`Server::focusSurface`, `Server::blurAll`

### Print Screen → clipboard

`Server::requestScreenshot`, `Clipboard::setImagePng`

### Which keys a client hears at all (client mode)

`glfw_key` in [`compositor/src/main.cpp`](../../compositor/src/main.cpp): XKB keysym → GLFW code. Punctuation, shifted or not,
maps to the physical key's code; anything unmapped arrives as key 0

## Environment

| Variable | Effect |
|---|---|
| `LAVA_FRAME_PROBE=1` | Compositor: per-surface frame cost, gaps and stalls |
| `LAVA_SCANOUT_PROBE=1` | Compositor: per output frame, whether a client covers it and whether that client's buffer is fenced — the input to the direct-scanout decision. Plus, every 2 s, what became of the covering client's frames (`lava::GameProbe`): commit rate and gaps, how long after each commit its GPU work signalled, frames replaced before any flip, scanout vs composite, and how many refreshes each frame stayed on screen (exact on DRM, from the vblank counter; headless has no vblanks) |
| `LAVA_TEST_DROP=a:b:c` | Compositor: files that `kill -USR1` delivers as a synthetic file drop. A Wayland drag needs a real pointer press on a real device, which headless has not — see `Server::deliverTestDrop`. `LAVA_TEST_DROP_BUTTON=1` makes it a right-button drop |
| `LAVA_FULL_DAMAGE=1` | Compositor: damage a Lava surface's whole buffer on every frame, as before, instead of only the tiles whose submitted quads changed (`canvas::FrameDamage`). The A/B for stale pixels; pair with `WLR_SCENE_DEBUG_DAMAGE=highlight` to see what each frame recomposites |
| `WLR_LOG=debug` | wlroots + compositor debug logging (popups, scene). silent/error/info/debug; **default info** — debug narrates every scene commit and format probe |
| `LAVA_LOG_FILE` | Where `start-lava-compositor` sends the session log. Default `/tmp/lava-compositor-$(id -u).log` — tmpfs, and outlives the session that crashed |
