# AGENTS.md — LavaUI monorepo

Guide for coding agents working in this repository. Prefer this over guessing
layout from filenames alone. Human-oriented product docs stay in `README.md`
and `docs/`.

## What this is

**LavaUI** is a declarative UI framework in Swift that draws with **Vulkan**.
Views look SwiftUI-shaped (`body`, `@State`, stacks, modifiers) but the stack
under them is owned here: Yoga layout, FreeType/HarfBuzz text, an
immediate-mode `DrawList`, and a C++ engine (`canvas/`) that rasterizes and
presents.

There is also a **wlroots compositor** (`compositor/`) that can host LavaUI
apps as GPU-less clients: the app lays out and emits draw lists into a shared
memory **draw arena**; the compositor owns Vulkan, fonts atlases, and windows.
Control-plane RPC (fonts, images, surfaces, present, input) goes over **NPRPC**
shared memory (`idl/lava.npidl`). Pixels do **not** go through RPC.

Linux + Swift 6 + C++ interop only for anything that links the engine.

## Architecture (two run modes)

```
┌──────────────────────────── windowed ─────────────────────────────┐
│  LavaUI app  →  CxxCanvas (local Vulkan)  →  GLFW window          │
└───────────────────────────────────────────────────────────────────┘

┌────────────────────── LAVA_CLIENT=1 (client) ─────────────────────┐
│  LavaUI app (no GPU)                                              │
│    · body / layout / emit → DrawArena (SHM)                       │
│    · RegisterFont / RegisterImage / CreateSurface / Present       │
│         ↕ NPRPC shm (~µs RTT)                                     │
│  compositor (wlroots + canvas)  →  scene / decorations / input    │
└───────────────────────────────────────────────────────────────────┘
```

| Concern | Where it lives |
|---|---|
| View DSL, state, invalidation | `Sources/LavaUI` |
| Text editing (no GPU) | `Sources/LavaText` |
| Menu IR (no GPU) | `Sources/LavaMenu` |
| Vulkan, fonts, images, arenas | `canvas/` → product `CxxCanvas` |
| Compositor + control plane servant | `compositor/` |
| RPC IDL (one source of truth) | `idl/lava.npidl` |
| Generated Swift stubs | `Sources/LavaIDL` (gitignored; `scripts/gen_stubs.sh`) |
| Generated C++ stubs | `compositor/src/gen` (gitignored; `scripts/gen_stubs.sh`) |
| Client connect / Present / input | `Sources/LavaClient` |

### Frame pipeline (always the same mentally)

1. **body** — rebuild retained tree when state requires it
2. **layout** — Yoga (`CYoga`)
3. **emit** — walk tree → `DrawList`
4. **present** — engine presents, or client publishes arena + `Present` RPC

Invalidation levels: `.none` / `.redraw` / `.layout` / `.body`. A pure redraw
skips body and layout. `LAVAUI_DEBUG=1` prints per-frame stage timings.

**A wake is not a frame.** The loop parks in `pumpEvents`, and `present` emits
nothing while the window is clean — so `FrameScheduler.requestWake(in:)` on its
own buys an iteration that does no work. That is correct for anything that
dirties the window from its own tick (`AnimationDriver`, the caret blink).
Anything whose *deadline is the event* — a hover delay, a fade a `Canvas`
drives itself, a timed dismiss — wants `FrameScheduler.requestRedraw(in:)`,
which also marks the frame due. The difference is invisible while the pointer
is moving and freezes the instant it stops.

**An `Equatable` view handed an equal value runs no body**, and nothing below
it is reconciled (`CompositeNode.update`). Most `.body` passes rebuild from the
root, so a list row or a tab that is not opted in pays for its whole subtree
on every keystroke anywhere in the window. In LavaExplorer with 80 tabs, that
was most of a 13 ms body pass and 62% of layout (`FileRow`, `TabItem`).
Opting in is a promise: `==` covers every stored input, and everything else
`body` reads is either observed or a global that announces its own changes
(`Theme.current` → `ViewInvalidation.markGlobalsChanged`). A skipped
subtree's own observed changes still land; a coarse pass re-runs whatever it
did not reach (`BodyRecomputable.bodyIsStale`). Nothing is skipped unless the
type conforms.

### The shared renderer (scene tree) — read this before touching scroll or hover

The compositor's canvas is not a dumb blitter. A draw list carries **scene
nodes** (`BeginNode` / `EndNode` in `draw_command.hpp`), which are named
subtrees the renderer owns *between* client frames:

| Flag | Meaning |
|---|---|
| `kSceneNodeClip` | scissor children to the node rect — extended downward by bits 16–23 when set (`ScrollView(clipOutsetBottom:)`), the rect itself unchanged |
| `kSceneNodeScrollY` / `ScrollX` | renderer may translate this subtree |
| `kSceneNodeHitTest` | renderer resolves hover/press here |
| `kSceneNodeAbsoluteCoordinates` | commands inside are window-space already |
| `kSceneNodeWheel` | the widget handles the wheel itself; do not scroll its container |

Consequences that surprise people:

- **Scrolling is renderer-side.** The compositor eases `scrollX/scrollY` and
  reports the result back as a `.nodeScroll` input event; the client *adopts*
  the offset for hit-testing and lazy mounting (`ScrollNode.adoptRendererOffset`)
  rather than driving it. A stopped client still scrolls — as far as the
  overscan it last emitted (`ScrollView.paintedSpan`).
- **A clip inside a node moves with it**, like everything else there. One
  that must not — scrolled content cut at a fixed edge — is
  `pushClip(…, fixedToWindow: true)` (`pushClip.param` bit 0). LavaExplorer's
  current tab uses both: it runs down into its card past the strip's clip, and
  its fill stops at the card's edge however far the strip has scrolled.
- **Hover tints are renderer-side** too, which is why a hover costs no round
  trip and why `.nodeHover` must not force a client repaint.
- One wheel detent is `kPixelsPerNotch` (72) in `render_window.cpp`. Both input
  paths normalise a detent to one notch first — GLFW's Wayland backend scales
  the protocol's 15 units by 1/10, the compositor divides by 15 or prefers
  `delta_discrete / 120`.
- A wheel has only a Y axis, so over a container that scrolls **only** in X the
  renderer maps the vertical wheel onto X (`RenderWindow::scrollScene`).

### Renderer facts worth knowing before debugging pixels

- **Colours are sRGB end to end** (picker / hex / `Color(r:)`). Nothing in
  the 2D pipeline applies a transfer function: every attachment is `*_UNORM`,
  vertex colours pass through, and `Color(r: 0.5)` is `#808080` on screen.
  Do not pre-linearise in `Color.rgba8` — the colour would arrive dark.
- **Blending happens in sRGB, so alpha means what CSS means by it.** What
  shows through at alpha `a` is `1 - a` of the background, same as a browser.
  This changed on 2026-08-19; before that every attachment was `*_SRGB` and
  blending was linear, which made the useful range of a window wash 0.98–1.0.
  **Do not retune an alpha by arithmetic.** `1 - a` is what the *blend unit*
  does, not what reaches the eye: a frosted window has a second tint under the
  wash and the blur composite has an alpha of its own, and the old linear leak
  scaled with the brightness behind each pixel rather than being a flat
  percentage — so no constant reproduces an old look. `TerminalPalette
  .windowAlpha` was moved 0.99 → 0.93 on that reasoning and came out far too
  transparent; it is back at 0.99. Tune by eye against a real wallpaper.
  The reason for the change is the buffer handover, not taste: Wayland's
  premultiplied contract is on the stored bytes (`rgb <= a`), and
  premultiplying in linear light then encoding stores `encode(L*a)`, which is
  strictly greater than `encode(L)*a`. wlroots added the excess over the
  desktop — a white rim on every antialiased edge that crossed onto the
  transparent part of a surface. **Read `docs/colour-and-blending.md` before
  picking any alpha value** — it has the numbers, what the change cost (blur
  and mipmaps now average encoded values) and what it did not (`Scene3D`
  lighting converts explicitly on the CPU and is unaffected).
- **Textures are bindless: a slot per distinct texture per frame, not a
  descriptor set per texture change.** Each frame in flight has one table of
  `kDesiredBindlessTextures` (4096) combined image samplers, or fewer if the
  device's `maxPerStageDescriptorSampledImages` says so, with the last slot
  kept for blur (`QuadRenderer::setupDescriptors`). The index rides on the
  vertex and the instance, so switching texture no longer ends a batch, and
  a grid of icons and labels costs nothing extra for alternating them. A frame
  that wants more distinct textures than the table holds draws the white
  placeholder for the rest of them (`textureSlot`): warned once per process,
  counted per frame under `LAVA_RENDER_STATS` (`textureSlotOverflows`), and
  over as soon as a frame needs fewer. Atlasing is now about memory and
  descriptor writes, not batching — one `VkImage` per page instead of per
  entry, one write per frame instead of per visible entry; `ImageAtlas` takes
  nothing wider than its 256px cell, and its header says when an image belongs
  in it at all. A reader's tiles, 512px and a few dozen a frame, deliberately
  do not.
- **The decoder applies the file's EXIF orientation** and the caller never
  sees the untouched pixels (`render/exif.cpp`, from `Engine::decodeImage`,
  `Engine::decodeImageData` and `TextureManager::loadTexture`). A photograph
  off a phone is stored the way the sensor read it out and carries which way up
  it belongs as a tag, so a decode that skipped this would return a picture on
  its side — the width and height too, which is what the atlas and every
  `1:1` readout are computed from. All eight orientations, mirrors included.
  It costs one 128 KiB read of the file's head per decode, and nothing for the
  overwhelming majority of files, which declare nothing. A caller can ask for
  a quarter turn of its own on top (`ImageTurn`, on `Engine::decodeImage`,
  `GPUResourceHost.registerImage` and `RegisterImage` in the IDL) — and should,
  rather than turning pixels itself: a client has no codec, so a picture it
  turned would have to be encoded, sent through shared memory and decoded
  again. The turn is part of a texture's identity, like `maxPixelSize`.
- **The texture cache has two budgets and they are not symmetric**
  (`TextureManager`). A released texture goes *dormant* rather than being
  freed — pixels stay on the GPU and `reviveTexture` brings it back with no
  decode and no upload — and the dormant set is capped by
  `LAVA_IMAGE_CACHE_MB` (256 MB). What is still referenced cannot be capped at
  all: it is a texture id a client is drawing with, and there is no protocol
  for asking for one back. So `LAVA_IMAGE_BUDGET_MB` (512 MB) governs the
  total by squeezing the dormant allowance to whatever is left under it, which
  hits zero before the total does, and says so on stderr once past that.
  Reclaiming now runs on *growth* as well as on release, which is when it
  matters. Atlased entries are outside both, bounded by slot pressure instead.
  A client's own `ImageStore.budgetBytes` is not a VRAM cap: releasing only
  makes an entry dormant on the far side.
- **The speculative half stands down for a fullscreen client.** A bet that a
  key comes back is worthless while the desktop is not being drawn, and the
  client that took the screen is usually what wants the memory — so
  `Server::syncImageSpeculation` turns `TextureManager`'s dormant allowance to
  zero while every enabled output is being scanned out, and back on when one
  is composited again. A second screen still showing a desktop keeps it on:
  that screen is still drawing from the cache. Measured: 16.5 MiB in three
  dormant entries goes to zero on the transition, in-use bytes are untouched
  (they cannot be reclaimed at all), and the only cost is re-decoding whatever
  is shown next. Reach for this rather than a smaller `LAVA_IMAGE_CACHE_MB`,
  which taxes the desktop all the time to buy VRAM back for the minutes a game
  is on screen. `LAVA_IMAGE_SPECULATION=0`/`=1` pins the state, which is the
  only way to reach it without a real game on a real DRM output.
- **A registration is leased to the connection that made it.** The compositor
  counts a user per `RegisterImage`, and it used to be that nothing on the
  wire tied that user to a client — so an app that exited with a full cache
  left every image it had ever opened resident for the life of the *desktop*,
  measured at 2 GiB from a photograph viewer that was no longer running. Two
  things close that now, and the second is the one that fires. `ImageStore`
  releases what it holds on the way out of `LavaApp.run`, which means **an
  image an app registers outside `ImageStore` is never released politely at
  all**: put it in the cache, with `turn:` if it needs one, rather than
  calling `registerImage` directly and keeping the handle. And the compositor
  hands back everything a session still holds when its **last input
  subscription ends** — see `finish`. That covers a client that crashed, was
  killed, or simply forgot, and in client mode it covers nearly everything,
  because a closed surface makes `LavaClientApp` `exit(0)` from its watchdog
  thread before the orderly teardown gets there. Two clients drawing the same
  picture share one texture and one dies: only its own share goes back.
  Identity is the address of the connection's `SessionContext`
  (`nprpc::get_context()`, valid only during dispatch — read it in the
  synchronous prologue of `SubscribeInput`, above the first `co_await`), since
  nprpc has no session id and no disconnect callback.
- **A picture crosses the control plane as a path, never as bytes.** A
  shared-memory reply is capped at 512 KiB (`NPRPC_DEFAULT_SHM_MAX_MESSAGE_SIZE`);
  a screenful of PNG is 1.1 MB at 1280x720 and several times that at 4K. So
  `CaptureScreen` writes the file and answers with its name, and
  `SetClipboardImageFile` takes one — `lava::writeTempPng` is the shared half.
  This is not a workaround: both processes are on the same filesystem, the file
  *is* the transfer, and the path goes straight back into `RegisterImage`, so
  the compositor decodes its own file and the pixels never move at all. The
  file belongs to whoever receives the path, and nothing else deletes it. A
  call that returns bytes and *sometimes* fits is the shape to avoid — it works
  in testing and breaks on somebody's 4K monitor.
- **Pixels a client rasterised itself go through a pixel arena**
  (`canvas/src/ipc/pixel_arena.*`, `Images.AttachPixelArena` /
  `UploadPixels`, `GPUResourceHost.uploadPixels`). Still not bytes on RPC:
  the client writes into a `/lava-pixels-*` shm object, unlinks the name once
  the compositor has attached, and the call names a region. Three things are
  load-bearing. The compositor `pread`s rather than maps, so a client that
  truncates the object gets an error, not a SIGBUS in the compositor. The
  reply *is* the "done reading" signal, so a client must not reuse the region
  before it. And an upload is never content-addressed: its key is
  `pixels:<n>`, and release *discards* it instead of parking it dormant. No
  in-place update exists here; video does not come this way (next point).
- **Video frames are dma-bufs the client renders on the compositor's GPU**
  (`Images.GetVideoTarget` / `AttachVideoBuffer` / `ShowVideoBuffer`, the
  first IDL calls to carry an `fd`). libmpv has no Vulkan render API — only
  OpenGL and software — so `Sources/CLavaVideo` runs mpv's GL renderer on a
  windowless EGL context opened on the render node the compositor names,
  into three GBM buffers allocated with a modifier the compositor said it
  can import. Each is handed over once; per frame the client `glFinish`es and
  names one, and the compositor blits it into a texture it keeps per buffer
  (`TextureManager::refreshFromImported`), overwriting in place unless a frame
  in flight still samples it. Three things are load-bearing. **The acquire
  fence is explicit or it is the client's own wait** — NVIDIA does not honour
  implicit ones. mpv's GL path `glFinish`es and calls `ShowVideoBuffer`; a
  producer with a sync_file (LavaForge's engine) sends it with
  `ShowFencedVideoBuffer`, and the compositor waits for it on the RPC pool
  thread serving the call — never on the loop, which draws every window —
  then copies on the loop as before. **The reply is the release**, as with
  `UploadPixels`. And a client draw list's
  textures are stamped with the frame's submission index
  (`TextureManager::noteWindowSampled`): before that, a texture only the
  compositor's own frost ever refreshed was "never sampled" from a client's
  point of view, and would have been overwritten under the frame drawing it.
  Measured headless at 1100×600: 0.77 ms a round trip, the copy included, and
  in 600 frames not one texture replaced rather than overwritten. When one
  *is* replaced, the old texture is kept under its id while any window's
  current draw list still names it (`TextureManager::supersedeLocked`), and
  freed once none does: erased at once, a redraw of the list the window
  already had drew the picture blank. A producer that reused the buffer just
  shown replaced a texture every frame and blanked 14 of 40 captures; it
  blanks none now. A resize
  is a new set of buffers, and **the old set is kept until the app has
  presented a frame from the new one** (`lava_video_shown`): detaching
  discards the textures the window's last draw list still names, and freed
  first the video area went black for a frame or two on every resize. Where the
  path will not come up — windowed, no EGL extension, a refused import — the
  bridge falls back to mpv's software renderer and `uploadPixels`. The rest —
  seeking, the fullscreen bar, subtitles and track buttons — is in
  `docs/lavaplayer.md`.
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
  (`compositor/src/drag.cpp`), offering `text/uri-list` as a copy, under a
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
- **In-window gestures resolve through the hit chain, not the click walk.**
  `.onDragGesture`, `.onAnyPress`, `.onDrop` and `.onFileDrag` all walk
  `hitTestScrollChain` *outwards* from the press, so a view keeps its own
  handler and still gets dragged, and a container hears presses its rows take
  (`Sources/LavaUI/DragGesture.swift`). A press something inside captured — a
  slider — never becomes a gesture. `.onFrame` reports a box's window-space
  rect from layout (store it; do not mutate the tree from there). `.underlay`
  and `.overlayLayer` pin an inert layer to a box's edges; inert means
  `ignoresInput`, which every hit walk skips — without it a layer over a pane
  hides the pane from all four of the lookups above. `AnyView` is for
  recursion (a split tree); a change of underlying type remounts the subtree.
  `.scrollIntoView(when:)` asks the nearest `ScrollView` for a view on the
  edge of its condition turning true, resolved by a layout pass that runs only
  while a request is pending — an edge, so the container can still be scrolled
  away from it. While a drag gesture runs or a scrollbar thumb is held, the
  draw list leaves every hover tint out (`endNode`), so nothing lights up
  under a pointer that is carrying something. `ScrollView(position:)` takes a `ScrollPosition`, a reference the app keeps
  that follows the renderer's offset without an observed write per frame, and
  `scroll(to:)` jumps there after the next layout — against the new content's
  length, and before a lazy list picks its rows. A lazy list whose elements
  are `Identifiable` reconciles a visible cell that still shows the same `id`
  when the data changes, instead of rebuilding it — without that, a field in
  a row lost focus and caret to a fresh copy of itself on every keystroke.
  A `ScrollView` fills its parent by default; one that should be
  as wide as its content until it overflows (a tab strip) needs
  `.flexGrow(0).flexShrink(1)`.
- **A camera raw is opened by finding the picture inside it, not by developing
  it.** A CR2 is a TIFF whose directories hold, among other things, the JPEG the
  camera's own processor produced — already white-balanced and tone-mapped, and
  for a viewer the *right* image rather than a fallback. `readRawPreview`
  (`canvas/src/render/raw_preview.cpp`) walks the directory chain and takes the
  largest displayable JPEG; `loadImageFile` is the one entry point both decode
  sites go through, so the engine and the texture cache can never disagree
  about what a format is. Two traps are load-bearing: the *biggest* JPEG in a
  CR2 is the sensor data, four times the preview and reached through the same
  tags, so the frame header is checked and `SOF3` (lossless) refused — and the
  second-biggest can be an uncompressed block with no SOI at all. Measured on a
  13.7 MB file: 0.7 ms to find and read the preview, 14 ms to decode it, versus
  seconds for a real development. The camera decides the preview's size, which
  is a real ceiling — 2256x1504 out of 4272x2848 on the body this was written
  against.
- **`ImageStore.imageIfLoaded` answers nil to two different questions** — the
  decode is still running, and the decode came back with nothing — and starts
  the work over each time it is asked. `ImageStore.isLoading` separates them,
  asked *before* the call that would make the answer yes either way. Nothing
  reports a load failure on its own, so an app that must eventually say "this
  file will not open" has to notice the difference itself. Count empty answers
  rather than believing the first: the cache also evicts under
  `budgetBytes`, and an image that decoded and was then evicted is
  indistinguishable from one that never decoded. That budget is sized for many
  small images (256 MB is hundreds of icons, or two 24-megapixel photographs);
  an app that holds a few large ones raises it — `LavaView` does.
- **Backdrop blur captures this surface's own framebuffer**
  (`RenderDevice::resolveImage`), never the desktop. A client cannot frost what
  is behind its window; that would need a compositor-side effect.
- Blur scopes do **not** nest — the outermost wins (`DrawList.withBlurScope`).

### Layout traps (LavaUI)

- **A column stack that states its own width gets `theme.panel` for free.**
  `StackNode.apply` does this so a sidebar looks like a sidebar
  (`case (.column, .point), (.column, .percent)`). Write
  `VStack(width: .pct(100))` in a full-width container and you paint the whole
  window `panel`, burying everything under it. Let columns stretch instead, or
  use `.frame(width:)`, which goes through the modifier and does not trigger it.
- A modifier that paints lands on the content's own node when that node can
  show it (`LeafNode` / `StackNode` / `StyleBoxNode`) and otherwise wraps in a
  `StyleBoxNode`. Order still matters: `.background()` *after* a modifier that
  wraps applies to the wrapper.
- **`.padding()` before `.frame(width:)`, not after.** After means "a box of
  that width, and then padding outside it", which one node cannot be, so a
  wrapper appears — and then the same split as the trap below: the hover fill
  lands on the wrapper at the outer size while a clickable `Text` keeps its
  own automatic `hoverFill` (`Text.init` gives one to anything with an
  `onClick`) at the width of its glyphs. Two rounded rectangles, one inside
  the other, and only the inner one clickable. Padding first is one node.
  `LavaView`'s zoom readout had it both ways round and the pair is worth
  reading side by side.
- **Stating `alignment:` on `.frame` moves the click target and nothing says
  so.** It forces a wrapper (`forceWrapper: alignment != nil`), so the width,
  `background`, `hoverBackground` and `cursor` all land on that wrapper — but
  a `Text(_:onClick:)` keeps its click on the inner leaf, at the glyphs' own
  size. Measured on LavaView's mode buttons: 44×39 to look at and hover, 27×27
  to click, with `hit_test` returning a different node four pixels inside the
  edge. Use `Text(align:)` instead — same `Alignment`, both axes, moves the pen
  inside the existing node and adds none; `.frame(alignment:)` stays right for
  centring something that is not a text. Neither `layout_tree` nor a screenshot
  shows this — only clicking near the edge does.

### Client mode rules of thumb

- `LAVA_CLIENT=1` → `LavaClient.open` / `LavaClient.run` (not a separate app).
- Fonts/images are registered with the **compositor**; ids stamped into draw
  commands must be ones the compositor understands. Fonts are
  **content-addressed** (`FontKey`: hash of bytes, face index, 26.6 size, …),
  and that hash is a pass over the whole file — 19 MiB for a CJK collection —
  so it is memoized per file (`fontFileDigest`) and a **fallback chain is
  named, not loaded**: `UIFont.useFallbacks` takes `[FontFallback]` and each
  face is read the first time a character misses everything ahead of it.
- Draw lists: shared **DrawArena**. Control plane: small RPCs only.
- **Global menu**: `LavaPanel` owns the AppMenu registrar and draws the
  focused window's menu (`canvas/src/menu/menu_import.*` imports it,
  `SubscribeActiveWindow` says whose, `SetPanelThickness` makes room for the
  dropdown). A client registers under its **surface id**, not an X11 id — so
  client-mode apps no longer fall back to an in-window menubar. See
  `docs/native-menus.md`.
- **Workspaces have names** (`[workspaces]` in `lava.conf`, `2 = Work`, or
  Settings → Workspaces through `SetWorkspaceNames`), for apps that keep
  profiles: `LavaHost.workspace()` before `open` says
  which workspace the window will open on and what it is called, and
  LavaExplorer opens the profile of that name. `LavaClient.open` reuses a
  connection `connectControlPlane` already made — NPRPC refuses a second
  runtime in one process, and the window never opened. Two processes of one
  app share `settings.json`, which `AppSettings` re-reads under a `flock`
  before every write; a key both change wants `AppSettings.update`.
- A window can be a **dialog** of another surface, any client's:
  `CreateDialogSurface` (`LavaClient.open(dialogParent:)`, `LavaHost.open`
  the same). The compositor marks it transient, so it neither reads nor
  writes its app's remembered frame, and centres it over the parent. The
  file picker is the user: `FileDialog` passes the calling window's surface
  as `--parent` to `LavaExplorer --choose`.
- Window frame is the **client's** choice at `CreateSurface`:
  `LavaClient.open(frame: .client)` gets no compositor title bar, and the app
  places `WindowControls()` / `.windowDrag()` itself (`Sources/LavaUI/
  WindowControls.swift`). `BeginMove` / `ToggleMaximize` / `Minimize` are how
  it asks; close is just the app ending.
- `Present` and `ScrollUnclaimed` are IDL **`[unreliable]`** — fire-and-forget,
  no reply. Never wait for a response on those (Swift uses
  `sendUnreliable`).
- **`Present` carries the newest input serial the frame was laid out with**
  (`InputChannel.consumedSerial`), and a new window stays off screen until one
  arrives at or past the opening `Resize`. An `InputAck` cannot stand in for
  it: a client acks on *reading* an event and lays out afterwards, so the frame
  published just before an ack is one drawn without it. A client that always
  sends 0 gets windows that appear on the hold's 250 ms deadline instead.
- **Images are decoded off the compositor's loop.** Every `Compositor` call
  is dispatched on the Wayland loop (the POA's executor), and a decode is the
  one call that is not microseconds — a 24-megapixel JPEG held the loop for
  609 ms, with no window drawing. So `Compositor.GetImages` hands out an
  `Images` object living on a second POA with no executor: its
  `RegisterImage` / `RegisterImageData` / `UploadPixels` run on the RPC pool
  and visit the loop only to look up and to file the result (`ImagesImpl`,
  `LoopQueue::call`). The upload is on the worker too now
  (`TextureManager::prepareTexture`, adopted by the `uploadTexture` that
  follows on the loop): it was the 30–65 ms of a 12-megapixel photo and the
  300 ms of a large SVG that every window waited behind, and a viewer reading
  its neighbours ahead queued two more behind each picture. The loop's share
  is now under 0.1 ms. Atlas-sized images still upload on the loop — a copy
  into an existing page. Leases, ids and `ReleaseImage` are shared with `Compositor`.
  `CompositorResources` uses it, and falls back to `Compositor` against a
  compositor too old to have it. A new call that does real work belongs on
  that POA, not on `Compositor`.
- NPRPC object timeout defaults to **1s**. Long work (surface create, image
  decode, capture) must raise the proxy timeout, not only a local semaphore.
- Servants hop to the **Wayland event loop** before touching wlroots/Vulkan.
- **`LavaClient.open` returns before the surface exists.** It hands back an
  `Editor`; `createSurface` happens on the way into `run`, so `surfaceID` is
  still 0 during app setup. Anything that needs an id (`SetMinSize`,
  `SetInputRegion`) must either be called later or, better, store the request
  and flush it when the id arrives — see `LavaClient.setMinimumSize`. A guard
  that silently returns here looks exactly like a broken compositor.
- Adding a call: edit `idl/lava.npidl`, run `scripts/gen_stubs.sh`, implement
  the servant in `compositor/src/control_plane.cpp`, add the virtual to
  `CompositorHost` (`control_plane.hpp`) and the body on `SurfaceRegistry`.
  Method indices are positional — regenerating both stubs together is what
  keeps client and server agreeing.

### Compositor policy decisions already made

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

Sibling checkout often expected:

```text
…/projects/HelloWorld/     # this repo
…/projects/nprpc/          # NPRPC (optional path dep via Package.swift)
```

`scripts/fetch-nprpc.sh` will also clone (or symlink) it at
`third-party/nprpc`. Meson and Package.swift look in both places.
Without nprpc, the package still builds; control-plane products
(`LavaClient`, full client mode) are gated on detecting `nprpc_swift`.

## Repo map

```text
scripts/           bootstrap, install-deps, nprpc fetch/build, Docker, VM
docker/            Debian 13 + Arch images that run meson test + swift test
vm/                cloud-init for the QEMU install-test guest
packaging/deps/    Debian/Arch package lists (source of truth for install-deps)
Sources/
  LavaUI/          Framework (views, layout host, draw list, fonts, input)
  LavaText/        Editing logic — no C++, no Vulkan (unit-tested hard)
  LavaMenu/        Menu DSL / IR — no drawing
  LavaArchive/     libarchive: list / extract / create, blocking, no engine
  LavaClient/      Compositor client library
  LavaHost/        Runtime window/compositor selection for app entry points
  LavaIDL/         Generated NPRPC Swift stubs (do not hand-edit long-term)
  LavaBench/       Perf suite vs committed baseline
  LavaSurface/     Client: wallpaper / desktop surface
  LavaPanel/       Client: panel (global menu)
  LavaDock/        Client: dock — open windows on this workspace
  LavaSwitcher/    Client: 3D Ctrl+Tab / Alt+Tab app switcher
  LavaContextMenu/ Client: the right-click menu. The compositor says what is
                   on it; this draws it and reports what was clicked
  LavaDebug/       Client: where the compositor's VRAM went (`--once` for text)
  HelloWorld/      Demo playground + FBD bits
  LavaTerm*/       Terminal emulator (core headless + app). The session and
                   the grid view are the `LavaTerminal` library, which
                   LavaEditor's terminal panel uses too; the PTY is in
                   `LavaTermCore`, so the remote host can run shells
  Spotify*/        LavaSpotify (core headless + app)
  TraceLoom*/      Log / trace viewer + Ollama assistant
                   (`TraceLoom a.log b.log` opens a tab each;
                    `TraceLoom x.traceloom` reopens a saved workspace)
  Weather*/        LavaWeather (core headless + app; Open-Meteo, no API key)
  LavaView*/       LavaView — image viewer (core headless + app). Fit / 1:1,
                   wheel zoom at the cursor, the folder as a cycle, two
                   rotate buttons that can write the turn back to the file,
                   and an EXIF panel (`I`; `PhotoInfoReader`, pure Swift)
  LavaPDF*/        PDF reader (core headless + app). Poppler through
                   CLavaPDF's C API, so no C++ interop above it; tiles at the
                   exact zoom, rendered a window per page on two workers and
                   uploaded with `uploadPixels`; select, copy, find; the
                   outline and links through poppler-glib (poppler-cpp has
                   neither), web links only for http/https/mailto
  LavaPlayer*/     Video player on libmpv (core headless + app). mpv renders
                   into dma-bufs on the compositor's GPU through CLavaVideo's
                   EGL bridge; software frames when it cannot. Subtitle and
                   audio tracks from CC / language buttons (right click lists)
  LavaForge*/      3D engine editor, prototype (core headless + app + engine).
                   The engine is its own process (`LavaForgeEngine`, Vulkan
                   via `CLavaForgeRender`) rendering into dma-bufs on the
                   compositor's GPU; it hands them, and a sync_file per frame,
                   to the app over NPRPC (`idl/forge.npidl`, both sides host an
                   object). Only the app attaches them, so a crashed engine
                   leaks nothing. The engine must take its buffers in turn:
                   reusing the one just shown makes the compositor replace its
                   texture every frame (it no longer flickers, but each frame
                   is then a new texture rather than a copy into one).
                   Scripts are the project's (`LavaForge <project>`, e.g.
                   Examples/ForgeDemo): its `Scripts/` package is a dynamic
                   library the app rebuilds on every save and the engine
                   loads by `LoadScripts`, from a fresh copy each time and
                   never unloaded (Swift images cannot be). One C table
                   crosses (`ForgeSDK/.../lava_forge_script.h`); instances are
                   remade on reload, so script state lives on the node. A
                   library that crashed the engine is held back until rebuilt.
                   Meshes are glTF (`GLTFModel` in LavaForgeCore, static
                   geometry and base colours) uploaded once and named by id;
                   the renderer draws each mesh's instances with one indexed
                   indirect draw from a per-frame instance table, the shape
                   a GPU-generated mesh will need — and wax volumes are one: a
                   node with `extras.volume`, its surface meshed every frame by
                   three compute passes (naive surface nets: field, a vertex
                   per crossed cell, a quad per crossed edge with an atomic
                   index count) and drawn from the count the GPU wrote. A
                   volume's wax has one of two models (`"model"` in a scene
                   file): `fluid`, the GPU simulation (FLIP on a grid, with a
                   position-based density constraint and particle surface
                   tension, shaders/fluid_*), and `lamp`, `LavaLampModel` in
                   LavaForgeCore — a pool, plumes that pinch off on a thinning
                   stem, and blobs with their own heat, stepped on the CPU and
                   handed over as bones — points and tapered rods, each with
                   a field (`LFVolume.blobs`, shaders/volume_blobs.comp). A
                   model names where its bones should be, by stable id, and
                   `BoneRig` (LavaForgeCore/Bones.swift) eases the drawn ones
                   there, growing new ids from nothing and shrinking dropped
                   ones: a change of stage cannot make the surface jump.
                   What a plume does on its way out of the pool can be
                   authored: `"clips"` on the volume (LampClip.swift) are
                   keyframed bones in the plume's frame, in the bottle's
                   half-width, with releases that hand a bone to the physics
                   as a free blob; the lamp picks one by weight when the pool
                   is ready. No clips, and it plays its built-in plume.
                   The app edits them (Clips in the toolbar on a lamp
                   volume, `Sources/LavaForgeApp/ClipEditor.swift`; the
                   editing itself is `LampClipEditing.swift`, tested): every
                   change goes to the engine as JSON (`SetLampClips`, which
                   swaps clips without starting the lamp over) while the clip
                   is held at the playhead (`AuditionClip`), and Play/Loop
                   hand it to the physics, the engine sending the playhead
                   back (`ClipPlayback`). Save Scene writes them. The fluid cannot pinch a lamp's
                   neck off at a grid that runs in real time (40x72x40;
                   80x144x80 is about 1 fps), which is why the demo and the
                   lock screen use `lamp`. A frame is two render passes:
                   everything opaque into an image of the renderer's own, then that
                   copied into the compositor's buffer with glass over it
                   (glTF KHR_materials_transmission/ior/volume; screen-space
                   refraction from that image, Schlick Fresnel) and blended
                   surfaces last. The two passes must stay compatible — same
                   formats and the same dependencies, word for word — since
                   every pipeline is built against the first. Client mode
                   only; needs nprpc
ForgeSDK/          LavaForge's script SDK, a package of its own so a project's
                   scripts build without the root package's graph
  LavaShot*/       Screenshot tool (core headless + app): freezes the screen
                   with `CaptureScreen`, select and annotate, copy or save.
                   Client mode only
  LavaExplorer*/   File manager (core headless + app). Split panes and tabs,
                   copy by drop, rename, the freedesktop Trash; FTP, FTPS and
                   SFTP servers through LavaRemote (curl, libssh2, libsecret)
  FBDModel/        Function-block diagram model
canvas/            C++ Vulkan engine + Yoga (SwiftPM C++ targets)
compositor/        wlroots compositor + canvas surfaces + control plane
idl/lava.npidl     Control-plane IDL
docs/              Design notes, API, performance, gaps
tools/             Agent CLI / MCP over LAVA_AGENT_PORT
Tests/             Headless Swift tests (no GPU required for most)
```

**Dependency hygiene (enforced by Package.swift):**

- `LavaText` / `LavaMenu` / `*Core` targets have **no** engine dependency.
- `LavaUI` must stay free of NPRPC **unsafeFlags** so it can be a GitHub
  package. Control plane sits in `LavaClient` / `LavaIDL` above the framework.
- **LavaText, LavaMenu, and LavaUI's core files (everything outside
  `Sources/LavaUI/Native/`) use no Foundation.** A native build cannot catch a
  slip: Foundation is in the SDK and an import in any file of the module leaks
  its members into the rest. Reach for `Sources/LavaUI/Portable.swift`
  (`StandardError`, `ProcessEnvironment`, `NumberFormat`, `FilePath`, `Lock`),
  guard what is the editor's alone with `#if !os(WASI)`, and run
  `./scripts/test-wasm-guest.sh` to check — it went from 55.7 MB to ~9 MB on
  this.

## Build and test

Use the root wrappers for native SwiftPM development. Debug builds, runs and
tests share `.build/debug-only` (executables in `.build/debug-only/debug`).
Release keeps the standard `.build/release` executable path. Swift 6.4.3
shares generated module maps between configurations in a single scratch
directory, so alternating plain Debug and Release builds can recompile
WasmKit for several minutes. The wrappers pin diagnostic coloring and hide
SwiftPM's repeated `-pthread`-only warnings for the `canvas` and `helloworld`
packages. Other diagnostics remain visible. Set `LAVA_SWIFT_RAW_DIAGNOSTICS=1`
to see the original stderr. Each wrapper passes
its arguments through, e.g. `./build-release.sh --product LavaEditor` or
`./test-debug.sh --filter EmbeddedWindowTests`.

```bash
# Clean Debian/Arch machine (packages, wlroots 0.19, nprpc, release builds)
./scripts/bootstrap.sh --yes          # see docs/install.md
./scripts/check-env.sh

# App + engine (SwiftPM builds C++ canvas)
./build-debug.sh
./test-debug.sh
./run-debug.sh HelloWorld

# Perf (release; fails on baseline regression)
./build-release.sh && ./.build/release/LavaBench

# Client of compositor (needs nprpc + running compositor)
# compositor: meson build under build/ (see compositor/README.md)
LAVA_CLIENT=1 ./run-debug.sh LavaSurface
LAVA_CLIENT=1 ./run-debug.sh HelloWorld

# Regenerate RPC stubs after editing idl/lava.npidl
NPIDL=…/nprpc/.build_relwith_debinfo/npidl/npidl scripts/gen_stubs.sh
```

System needs: Vulkan ICD, GLFW, FreeType, HarfBuzz; for global menus
GLib + libdbusmenu-glib. SPIR-V is checked in; after GLSL edits run
`canvas/scripts/compile_shaders.sh`.

Compositor is **Meson** (`meson setup build && ninja -C build`), separate from
SwiftPM. It links a **patched wlroots 0.19.3 statically** by default, fetched
into `third-party/wlroots` from `third-party/wlroots.wrap` on first setup —
`-Dwlroots=system` for the installed one; the patches and why are in
`third-party/README.md`. Anything that renders an output offscreen (frost,
`CaptureScreen`) goes through `buildStateWithoutCursor`: `build_state` draws
software cursors into whatever it renders, and an output whose hardware cursor
was refused has one on every frame. Headless fakes a hardware cursor, so it
never shows this — `wlr_output_lock_software_cursors` reproduces it. Scripts under `compositor/scripts/` (`dev-run`, `start-lava-compositor`,
optional QEMU VM).

`meson test -C build` runs the C++ tests under `canvas/tests/`. They cover the
parts that can be tested without a GPU or a screen — the draw arena's handoff
and growth protocol, whose consumer once unmapped a generation a frame was
still being drawn out of; the font digest memo; and the EXIF reader, which
walks offsets a stranger wrote and is therefore run against every truncation of
every file it is given. A test there is compiled from the sources it exercises
rather than linked against `libcanvas`, so it stays runnable anywhere.

### WasmKit is prebuilt in release, for debug builds too

Extension guests run in WasmKit, an interpreter, and at `-Onone` it is about
fifty times slower: the parity demo's frames took 135–385 ms in a debug build
against 2–10 ms in release, and SwiftTestRunner's view, with 1,855 tests, was
stopped at its deadline. SwiftPM cannot optimise one dependency inside a debug
build — an `-O` unsafe flag on WasmKit's targets halves it at best, and the
rest needs whole-module optimisation, which a debug build's per-file outputs
refuse. So `scripts/prebuild-wasmkit.sh` builds WasmKit once, in release, as
one static archive (`third-party/wasmkit-prebuilt`, the version `Package.swift`
pins), with its Swift modules and `_CWasmKit`'s headers beside it in `out/`.

`Package.swift` uses that build in both configurations when `out/` holds the
pinned version (`wasmKitPrebuilt`), and WasmKit's sources otherwise — a fresh
clone, CI, Docker, `LAVA_WASMKIT=source`. Static, so binaries need nothing
beside them, including `lava-editor-host` copied to a remote over ssh. Every
target gets `-I` for the modules (a module importing one that imports WasmKit
must find WasmKit too), and the two runtimes link the archive. Re-run the
script after a toolchain upgrade (another compiler's modules will not import)
or a WasmKit bump. The main package picked up the switch on an incremental
build; a package that reaches WasmKit through a path dependency did not
relink until its binary was deleted — if a guest still runs slowly in debug,
`nm` the binary for WasmKit's `-Onone` generics before suspecting anything
else. It also ends the minutes of recompiling WasmKit that alternating debug
and release builds used to cost. `.dockerignore` keeps `out/` from reaching an
image, whose compiler may differ.

### Two ways the incremental build will lie to you

Neither looks like a build problem, and both cost real time every time they are
rediscovered.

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

### Useful environment

| Variable | Effect |
|---|---|
| `LAVA_CLIENT=1` | App as compositor client |
| `LAVA_PLAYER_MPV="a=b c=d"` | LavaPlayer: extra mpv options, as `mpv --a=b` would take them (`ao=null` for a silent test run) |
| `LAVA_FRAME=server` | HelloWorld: compositor title bar instead of its own chrome |
| `LAVA_AGENT_PORT=9876` | Local agent TCP server (layout / input / screenshots) |
| `LAVAUI_DEBUG=1` | Per-frame body/layout/emit/present timings |
| `LAVAUI_PROFILE=1` | Per-widget paint profiling via agent `profile` |
| `LAVA_TRACY=1` / `=full` (at **build** time) | `swift build` compiles in the Tracy client (submodule `canvas/third-party/tracy`, v0.15.0, `127.0.0.1:8086`): `1` records while a profiler is connected, `full` from launch. Unset, nothing of Tracy is linked. Meson's is `-Dtracy=on/full`. See `docs/performance.md` → Tracy |
| `LAVA_TRACY_TIMER=tsc`/`fallback` (build time) | Overrides the clock choice, which otherwise follows the kernel's clocksource: anything but `tsc` means the cores' counters disagree, and Tracy's `rdtsc` timestamps would jump by the warp |
| `LAVA_EDITOR_PROBE=1` | Editor hot paths (hit test, caret, selection, emit) with the buffer offset each was working at — see `EditorProbe` |
| `LAVA_FRAME_PROBE=1` | Compositor: per-surface frame cost, gaps and stalls |
| `LAVA_SCANOUT_PROBE=1` | Compositor: per output frame, whether a client covers it and whether that client's buffer is fenced — the input to the direct-scanout decision. Plus, every 2 s, what became of the covering client's frames (`lava::GameProbe`): commit rate and gaps, how long after each commit its GPU work signalled, frames replaced before any flip, scanout vs composite, and how many refreshes each frame stayed on screen (exact on DRM, from the vblank counter; headless has no vblanks) |
| `LAVA_VRAM_STATS=1` | Compositor: GPU memory report to stderr, every 10s (`=N` for N seconds, `=verbose` for every allocation). Rides the output frame, so an idle desktop stops reporting — `kill -USR2` dumps one on demand |
| `LAVA_IMAGE_BUDGET_MB=N` | Any canvas process: ceiling for standalone image textures, in use and dormant together (default 512) |
| `LAVA_IMAGE_CACHE_MB=N` | The dormant half of that — the most held on spec when there is room (default 256) |
| `LAVA_IMAGE_SPECULATION=0`/`1` | Pins the dormant half off/on instead of following the screens. A test lever — see `Server::syncImageSpeculation` |
| `LAVA_TEST_DROP=a:b:c` | Compositor: files that `kill -USR1` delivers as a synthetic file drop. A Wayland drag needs a real pointer press on a real device, which headless has not — see `Server::deliverTestDrop`. `LAVA_TEST_DROP_BUTTON=1` makes it a right-button drop |
| `LAVA_MSAA=N` | Any canvas process: the sample count of a **3D scene's own pass** (1/2/4/8; 4 by default) — the main pass is single-sampled regardless. Overrides `[render] msaa` |
| `LAVA_SCROLL_EASING=N` | Any canvas process: how long a wheel scroll takes to settle, in ms (`off`/0: each notch lands in one frame). Overrides `[render] scroll-easing` (default 75) |
| `LAVA_PARTIAL_REDRAW=0` | Any canvas process: draw every frame whole, as before, instead of only the tiles `FrameDamage` found changed (`RenderWindow::recordPartialRedraw`). The A/B, and the escape hatch for a stale region — a texture whose pixels changed under the same image view is the one case the tile hashes cannot see |
| `LAVA_FULL_DAMAGE=1` | Compositor: damage a Lava surface's whole buffer on every frame, as before, instead of only the tiles whose submitted quads changed (`canvas::FrameDamage`). The A/B for stale pixels; pair with `WLR_SCENE_DEBUG_DAMAGE=highlight` to see what each frame recomposites |
| `LAVA_SHARED_DEPTH=0` | Compositor: one depth attachment per window again, for comparing against the shared one |
| `LAVA_EXPORT_BLIT=1` | Compositor: blit each frame into the exported dma-buf instead of resolving into it, as it did before — the A/B for that change, and the escape hatch where a driver dislikes it |
| `LAVA_BLUR_SHIFT=N` | Any canvas process: octaves below the window the blur pyramid starts at (0/1/2). 0 captures at window size, as it did before |
| `LAVA_NO_SHELL=1` | Compositor: do not start panel/dock/wallpaper |
| `LAVA_NO_AUTOSTART=1` | Compositor: do not run the user's autostart script |
| `LAVA_AUTOSTART` | Path to that script, overriding `~/.config/lava/autostart` |
| `LAVA_COMPOSITOR_IOR` | Client: the compositor reference to use, overriding the one named by `WAYLAND_DISPLAY` |
| `WLR_BACKENDS=headless` `WLR_RENDERER=vulkan` | Compositor with no screen (see below) |
| `WLR_LOG=debug` | wlroots + compositor debug logging (popups, scene). silent/error/info/debug; **default info** — debug narrates every scene commit and format probe |
| `LAVA_LOG_FILE` | Where `start-lava-compositor` sends the session log. Default `/tmp/lava-compositor-$(id -u).log` — tmpfs, and outlives the session that crashed |
| `LAVA_BOOT_TRACE=1` | Where the time before a client's first frame went |
| `CANVAS_VK_VALIDATION=1` | Vulkan validation layers |
| `LAVA_FORGE_VK_VALIDATION=1` / `=sync` | LavaForgeEngine: enable `VK_LAYER_KHRONOS_validation` + `VK_EXT_debug_utils` stderr logging (`sync` or `2` also enables synchronization validation) |
| `LAVA_FORGE_START_PAUSED=1` | LavaForgeEngine: start paused, the lamp at its seeded first state — the same frame from any two builds, for a pixel-for-pixel A/B (pair with `LAVA_FORGE_ENGINE=<binary>`, `LAVA_FORGE_SHADERS=0` and a fresh `XDG_STATE_HOME`) |
| `LAVA_FORGE_SHADERS` | LavaForgeEngine: directory to watch with inotify for live GLSL hot reload (`0` or empty disables; defaults to `Sources/CLavaForgeRender/shaders` when present) |
| `NPRPC_SWIFT_PATH` | Override path to `nprpc_swift` package |
| `NPRPC_ROOT` / `NPRPC_BUILD_DIR` | In-tree nprpc link for Swift bridge |

Runtime agent protocol (MCP/CLI, stable `sid`s, hit-testing): **`docs/agent.md`**.

## Verifying a change without a screen

Most of this repo can be exercised headlessly, and the recipe is worth copying
rather than rediscovering.

```bash
# A compositor of your own. A separate XDG_RUNTIME_DIR is still the tidiest
# way — nothing of the live session is then reachable by accident at all.
export RT=/tmp/lvt          # keep it SHORT: the wayland socket path has a
mkdir -p $RT && chmod 700 $RT   # 108-byte limit and long paths fail to bind
XDG_RUNTIME_DIR=$RT WLR_BACKENDS=headless WLR_RENDERER=vulkan \
  LAVA_NO_SHELL=1 ./build/compositor/compositor &

# A client of it, with the agent server on for scripted input + screenshots
XDG_RUNTIME_DIR=$RT WAYLAND_DISPLAY=wayland-0 LAVA_CLIENT=1 \
  LAVA_AGENT_PORT=9876 ./.build/debug-only/debug/LavaTerm &
```

### Two compositors at once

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
grep -qa "$RT" /proc/$PID/environ && echo mine || echo "leave alone"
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

**Reproduce on the old build first.** `git show HEAD:compositor/src/main.cpp >
compositor/src/main.cpp`, apply the same hook, run the same script, and keep
the output. Without that half you have only shown that the new code does
something; you have not shown it was the bug the user reported. Keep the clean
copy somewhere the test cleanup will not delete — **not** under the
`XDG_RUNTIME_DIR` you are about to `rm -rf`.

### Seeing what the compositor drew

A client's agent screenshot shows that client's own surface. Everything the
*compositor* draws — shadows, frost, decorations, the wallpaper behind a
window, where a window actually landed — needs an output capture, and headless
has two. Both work with no pointer and no screen:

```bash
# 1. screencopy, if WAYLAND_DISPLAY points at the session under test
XDG_RUNTIME_DIR=$RT WAYLAND_DISPLAY=wayland-0 grim shot.png

# 2. the screenshot portal, over D-Bus, which needs neither
busctl --user call org.freedesktop.impl.portal.desktop.lava.test \
  /org/freedesktop/portal/desktop org.freedesktop.impl.portal.Screenshot \
  Screenshot 'ossa{sv}' /org/freedesktop/portal/desktop/request/probe "probe" "" 0
# → uri "file:///tmp/lava-shot-XXXXXX.png"
```

The portal's bus name is the `.test` one for a nested or headless compositor —
`nested` is true whenever `WAYLAND_DISPLAY` or `DISPLAY` was set when it
started — so a run inside your own session cannot answer for the desktop. That
is what makes calling it from an agent session safe.

`CaptureSurface` is the third and narrowest: one window, a foreign one from the
buffer it last committed. The 3D switcher's cards are that.

Print Screen puts the same output capture on the clipboard, and is the one that
needs a key.

Windowed mode under a nested compositor is fragile in one known way: if the
compositor clamps the window to a size the app did not request, the swapchain
can hit `VK_ERROR_OUT_OF_DATE_KHR` on acquire and the engine treats it as
fatal. Open at the size the output will actually grant to avoid it.

## Where the VRAM went

The compositor renders every LavaUI surface on the desktop on **one** Vulkan
device, so its VRAM is the desktop's, and no client can see any of it. Three
things answer for it, sharing one implementation:

| Route | What it is |
|---|---|
| `LAVA_VRAM_STATS` / `kill -USR2` | The report on the compositor's stderr |
| `GetGpuReport` (IDL) | The same report over the control plane |
| `./run-debug.sh LavaDebug` | A window that polls it; `--once` prints text |

`canvas::GpuLedger` is the source: every VMA allocation in the engine goes
through `RenderDevice::createImage`/`createBuffer`, so tagging those two makes
the inventory *complete* rather than a sample, and the exported/imported
dma-bufs — the two things allocated outside VMA — register by hand.
Imported client buffers are counted separately and never added to this
process's own bytes.

Three totals that disagree, on purpose: what the driver attributes to the
process, what the allocator holds, and what the ledger can name an owner for.
The gaps are the information — allocator minus ledger is slack VMA is keeping,
driver minus allocator is the swapchain and the driver's own working set.

Two things to know before reading a report:

- **One window on screen is up to three canvas windows** — contents, title bar,
  backdrop frost — and they are wildly different sizes (frost is
  output-sized). The compositor names them in the report (`GpuWindow.title`);
  a bare canvas window id would send you looking for a client that owns none
  of it.
- **`DumpAtlasImages` writes the atlas pages as PNGs** rather than returning
  bytes, and `LavaDebug` then displays them by path. It idles the device to
  read each page back, so it is a button, never a timer.

### What the first report changed

Two things it found, both fixed, and the numbers are worth keeping because they
are what any similar decision should be argued with. Measured headless at
1920×1080 with one blurred terminal (its contents surface plus its frost
surface):

| Sample count | Accounted for | Per surface pair |
|---|---|---|
| 8 (was: device maximum) | 338 MiB | 310 MiB |
| **4 (`kDefaultSampleCap`)** | **211 MiB** | **183 MiB** |
| 2 | 151 MiB | 123 MiB |

MSAA buys very little here and it is worth knowing why before raising it again:
SDF shapes (rounded rectangles, the window buttons) are anti-aliased
analytically in `quad.frag`, text is coverage-blended from the glyph atlas, and
everything else in a UI is an axis-aligned rectangle. A full-screen capture at
8× against the same frame at 2× differs in **244 pixels of 2,073,600 (0.012%),
max channel delta 13** — all of it around two circles. Where it *would* show is
a real triangle edge: `Scene3D` in the switcher, `Mesh`/`Polyline` charts, FBD
diagrams. Set `[render] msaa` (or `LAVA_MSAA`) and look at one of those before
concluding 2 is free.

**Since 2026-11-23 the main pass is not multisampled at all.** It is one
single-sampled attachment, the frame itself (the resolve image or the exported
dma-buf), with no depth. Of the triangle edges above, `Mesh` already had an
analytic fringe (`pushMesh`) and `Polyline` is now a run of the same
antialiased capsules `line` draws; a `Scene3D` is drawn in a pass of its own
(`RenderDevice::spatialRenderPass`): each run of depth-tested triangles
becomes a segment between `Spatial3DBegin`/`End` boundaries, drawn into a
window-sized multisampled colour and depth pair at `[render] msaa`, resolved,
and composited back where it stood in the list — the targets made on the first
frame that draws 3D, so a window that never does owns none. Measured: an editor
surface's accounted VRAM **30.4 MiB → 4.1 MiB** (the 10.2 MiB multisampled
colour and 15.0 MiB depth gone); HelloWorld windowed differs from the MSAA
build in 584 of 921,600 pixels, LavaEditor in 402, none of it visible at 4×
zoom.

**Depth is one image for the whole device, not one per window.** (Historical
since the main pass lost its depth — see above. `setSharedDepth` is still
called and still works, but nothing asks for the shared view any more; a 3D
scene's depth is its window's own.) It is
per-frame scratch — cleared at pass start, `DONT_CARE` at the end, and only
`Scene3D`'s pipeline even tests it — so 34 windows meant 34 copies of a
scratchpad, 28% of the session's VRAM. `RenderDevice::setSharedDepth` gives them
one, sized to the largest window (rounded up in steps of 256 so a drag does not
reallocate per pixel) and grown from `sharedDepthView`, which waits for frames
in flight and rebuilds every window's framebuffer before returning. Eight canvas
windows: 80 MiB → 12 MiB, and it stays 12 however many windows open.

**It is only legal because the compositor renders serially** — one
`renderFrame` at a time from its event loop. Nothing records on more than one
thread today; whatever brings that back must leave this off (see "Recording
windows in parallel" in `docs/performance.md`). The switch is set in
`initExported`, the compositor path. Two windows each drawing
depth-tested 3D render *byte-identically* with it on and off, which is the test
that proves nothing leaks between them.

**The readback buffer is allocated on demand.** A full frame of host-visible
memory — 7.9 MiB at 1080p — was allocated and mapped for every window at
creation, and an exported window never touches it: its frame goes to a dma-buf. Now `ensureStagingBuffer` runs from the paths that actually read pixels
back (`captureFrame`, and the per-frame copy a window with no other destination
does), so a screenshot pays for it and nothing else does.

**The frame is resolved into the exported dma-buf, not blitted into it.** Every
exported window owned a single-sample resolve image the size of its frame, drew
into it, and then blitted the whole thing into the shared buffer — a second copy
of every surface on the desktop, and a full-screen blit per window per frame.
The dma-buf is now the render pass's resolve attachment, so the window owns no
resolve image at all and the frame ends with a queue-ownership release instead
of a copy. One window at 1280×720 (contents + shadow): 108.5 → 100.1 MiB, and
the `window resolve` category disappears from the report.

Two things had to line up, both negotiated rather than assumed, and either
answer works:

- **The format.** A framebuffer attachment must match the format its render
  pass was built with, and an image view may not swizzle one byte order into
  another — so `R8G8B8A8_SRGB`/`ABGR8888` can be rendered into and
  `B8G8R8A8_SRGB`/`ARGB8888` cannot. `DmabufImage::exportFormats()` names both,
  best first; the compositor answers with the modifiers it can import for each,
  and canvas picks a renderable pair if one exists.
- **The modifier.** Its tiling has to support `COLOR_ATTACHMENT` as well as
  being exportable. If nothing does, the buffer is still a fine blit
  destination and everything falls back to what it did before.

`DmabufImage::renderable()` is the one place that answer lives; `LAVA_EXPORT_BLIT=1`
forces the old path, which is how the two were compared. A full LavaUI frame —
3D shelf, image atlas, blurred backdrop, gradients, text — comes out **identical
in all 921,600 pixels** either way, and so does a growth to 2560×1440, which
exports a new buffer and rebuilds the framebuffers around it mid-session.

A window that is read back (`captureFrame`, so any screenshot) now acquires the
buffer from the consumer first: the only acquire whose *contents* matter, and
the reason `recordAcquireForRead` is not the discarding one the frame path uses.

**A frame that blurs does not go straight into the buffer, and that is not an
optimisation.** Every blur interrupts the main pass, and ending a pass resolves
it — so a blurred frame resolving into the shared image lands there *twice*:
once with everything drawn so far and nothing after it, and again at the end.
The consumer is told to wait for the submit, and nothing at all stops it
sampling between those two writes; what it draws then is the window with
everything below the blur missing. It looked like elements blinking in and out
while a list scrolled, and it is why exported buffers must be blit
*destinations* as well as attachments — `directToExport()` decides per frame,
from a pre-scan of the draw list, and a frame that blurs takes the old path
into this window's own resolve image and a copy at the end. Only blurred
windows carry a `window resolve` line in the report; a plain one still resolves
straight into its buffer.

That leaves the narrow race the old path always had — the consumer has a fence
saying *when the frame is written* and canvas has nothing saying *when the
consumer is done reading*, so a client that redraws while a composite is still
in flight can still overwrite the buffer under it. One buffer per window is
what makes that possible; the fix, if it ever matters, is a release timeline
back from the compositor, not a second buffer.

**A drop shadow is nine scene nodes onto one shared image.** Every focused
window used to get a canvas surface the size of itself plus the blur's reach —
a multisampled attachment, an exported dma-buf and a render on every move — and
a desktop of eleven windows had eleven pictures of the same thing at different
sizes. It *is* the same thing: the falloff of a rounded rectangle depends only
on the distance to it, so the picture is constant along each edge and one
colour in the middle. That nine-slices exactly.

`SurfaceRegistry::ShadowTile` draws it once at `2·(blur + radius) + band`
square — 104×104 for the default 33 px blur and 14 px radius — and every
window's shadow becomes nine `wlr_scene_buffer`s with source boxes into it.
One terminal: **64.0 → 45.0 MiB**, its 14.0 MiB shadow surface replaced by a
1.2 MiB tile that the next window will not pay for again.

Nine-slicing is usually an approximation and here it is not, which is worth
checking rather than believing: composing the slices on the CPU and comparing
against the same shadow rendered at full size is **identical in every pixel**
at 600×400, 1920×1080, 200×120, at radius 0 (foreign windows, whose corners
nothing can round) and at another blur. A full-desktop capture through the
screenshot portal, old build against new, differs in **3 pixels of 921,600, by
1/255** — floating-point noise in the SDF, not a seam.

Two things the geometry needs and would be silently wrong without: the source
box for a stretched slice is inset two pixels into the band, because a linear
sample at the end of a stretched run reaches past the box it was given; and the
vertical offset is applied by *placing* the tree, not by drawing it into the
tile, because an offset is a translation of the whole picture. The one
approximation left is a window narrower than two corners, where the corner
slices are squeezed rather than the shadow refused.

**Blur happens at half resolution.** The Kawase pyramid's first level and the
capture target were both window-sized, and they are the two largest things a
blurred surface owns — 8.8 of a 1280×720 window's 100 MiB, with both blur kinds
live. Starting the pyramid an octave down costs a quarter of the pixels for
each: **8.8 → 2.3 MiB**, and the compositor's own frost surfaces drop the same
way (LavaTerm's went 5.8 → 1.8 MiB).

It is free in the way downsampling usually is not, because what is being
downsampled is *about to be blurred*: the result is upsampled by a linear
sampler onto a picture with no sharp detail left to lose. Measured against the
same frame at full resolution — the demo's `.blur(radius: 5)` shelf reflections
and its `.backdropBlur(radius: 10)` glass panel — **mean channel delta 1.0–2.3
with a maximum of 23**, and nothing outside the blurred regions moves at all.

The reach of one Kawase iteration doubles in window pixels when the pyramid
moves down an octave, so `iterationsFor`'s ladder starts at 16 px rather than 8:
a given radius asks for one *fewer* pass than it used to and lands at the same
width. Content blur is drawn into the capture target at that scale too —
`QuadRenderer::setSceneTargetScale` shrinks the viewport and the scissors while
the vertex shader still divides by the window size, so the geometry needs no
adjusting. `LAVA_BLUR_SHIFT=0` puts it all back.

**Backdrop frost snapshots are discarded, not cached.** Each refresh uploads a
full-screen texture under `frost:<surface>:<n>`, and `n` only goes up — so the
dormant set was holding every dead one until the 256 MiB byte budget noticed.
Thirteen refreshes now leave one entry and twelve evictions rather than ~95 MiB
of snapshots nothing could ever name again. That is what
`TextureManager::discardTexture` is for; reach for it for any key with a
generation counter in it, and *not* for paths or content hashes, where the
dormant set is a good bet.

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

## The dock hides only when something is in the way

`SubscribePanelArea` tells a panel whether a window on the current workspace
overlaps its own strip; the dock stays out while nothing does and falls back to
pointer-driven auto-hide when something does. The compositor recomputes on
window moves and resizes as well as on list changes — geometry the window list
deliberately does not carry — and sends only when the answer flips, so dragging
a window across the bottom edge is two messages, not one per motion event.

It is a `bidi_stream` like the other subscriptions, and the IDL says why at
length: a `server_stream` servant in NPRPC is a generator the stream manager
pulls from, and this data is pushed by the compositor's loop. Read that note
before adding another state stream.

## The context menu is the compositor's, drawn by a client

Right-click the desktop or a window's title bar and `LavaContextMenu` draws a
menu. The split is the interesting part, and it is the opposite of what people
expect: **the compositor decides what is on the menu, and the client only draws
it.**

Every item acts on something only the compositor owns — the stacking order, the
work area, a foreign client's `close` request — and every item's *state* is
something only it can answer: whether this window is already maximized, whether
it is already on top. A menu process that built its own list would be guessing
at both, and the checkmark beside "Always on top" would be a guess rendered as
a fact. So `Server::openContextMenu` builds a `vector<MenuEntry>`, the client
gets ids it never interprets, and `applyMenuChoice` does the work. Adding an
item is a change to `main.cpp` alone.

The flow, once per menu:

```text
BTN_RIGHT on the desktop / a title bar   →  Server::openContextMenu
  MenuRequest  (serial, x, y, target, items)  ──→  LavaContextMenu
                                                    lay out, measure the plate
  ShowMenu     (serial, width, height)        ←──  it is W×H
  place, unconstrain, grab, reveal
  MenuReply    (serial, chosen)               ←──  the user clicked a row
  Server::applyMenuChoice
```

Four things are worth knowing before changing any of it.

**The menu surface is its own kind** (`CreateMenuSurface`), not a window and
not a panel. It lives in `Workspaces::menus`, a scene tree above `panels`, so a
menu opened at the top of the screen is not drawn under the panel. It is
hidden between menus — a resident menu process costs an idle desktop nothing,
and nothing stands in the way of a fullscreen client's direct scanout. It is
not in the window list, has no title bar, and takes the keyboard the way the
switcher does: `setFocusedSurface` without becoming the *active window*, so the
window the menu is about keeps its title-bar highlight and its place on the
panel's global menu.

**The pointer grab is the compositor's**, at the top of `on_cursor_button`. A
press outside the menu dismisses it and is swallowed rather than landing in
whatever was underneath. It has to be there rather than in the client because
"outside" is mostly foreign windows, which a client cannot hit-test.

**Drawing on top and being on top are two separate pieces of code**, and this
is the third time that has cost something here (input regions and the grown
panel were the first two). `SurfaceRegistry::hitTest` walks
`HitLayer::Menu` → `Panel` → `Window`, in that order, because the scene stacks
those three trees in that order and `raise` reorders none of them — so
`surfaces_` says nothing about where any of them sits. The symptom when they
disagree reads as a *stacking* bug and is not one: the menu drew over a foreign
window and hovered nothing, while the same menu over bare desktop worked,
because over the desktop nothing else claimed the point. `visible()` has the
matching half — a menu is on screen exactly while its scene node is enabled,
and it belongs to no workspace — without which a *hidden* menu goes on
answering for the rectangle the last one stood in, at the top of the walk.
Adding a fourth tree means adding a fourth pass.

**Only a layout pass knows how big a menu is.** The first version of
`LavaContextMenu` added up font metrics and paddings, which is a second
implementation of Yoga that agrees with the first until a face changes: it got
a three-item menu 30 px too short and the rows drew inside a plate with a
scrollbar down the side. It now lays out in the arena, reads the plate's
committed frame (`LavaApp.mainLayoutHost` → `agentFrame(sid:)`), resizes to it,
lays out again, and only then calls `ShowMenu`. Three frames, all invisible —
the compositor does not reveal the surface until `ShowMenu` — and each is a
handful of nodes. **Reset the surface to the arena size before measuring**: the
plate is laid out inside whatever the surface currently is, which is still the
*last* menu's size, so without it every menu bigger than the one before it is
measured against that smaller rectangle and shown at the size of its own
clipping.

**A reply is another process's input.** `applyMenuChoice` re-resolves the target
after closing (a window can close while its menu is up), drops a reply whose
serial is not the open menu's, and guards the window actions against a null
surface — a reply naming "Maximize" on the *desktop* menu is otherwise a null
dereference in the compositor.

`MenuRequest` with serial 0 and no items is a **close**: the compositor sends
one whenever it dismisses a menu itself, because taking the surface off the
screen says nothing to the process still drawing into it.

**A menu takes the keyboard focus and has to give it back — all of it.**
`showMenu` points `Server::focusedSurface_` at the menu so it can receive
Escape without becoming the active window, and `closeContextMenu` restores
what it displaced. The case that was missing is the common one: a right-click
on bare desktop runs `blurAll` first, so there is *nothing* to restore, and the
menu's id was simply left in place. A surface that is not on screen then
answers "who is focused" for the rest of the session, and the next workspace
switch re-applies that answer through `surfaces->setFocused(focusedSurface())`
— which draws focus chrome for the menu, including a shadow. `applyShadow`
created it in a workspace tree, `placeShadow` stacked it against the menu's own
node in the menus tree, and `wlr_scene_node_place_below` asserts on exactly
that pair. Open a desktop menu, close it, press Mod+2: SIGABRT.

Both halves are fixed, and the second one is the general rule: **anything
stacked against a surface's own node must be created in that node's parent**,
which is what `contentNodeOf` is for. Naming a tree instead — `workspaces_
->tree[surface.workspace]`, or `panel ? panels : workspace` — needs a new case
for every surface that lives outside the workspaces, and silently grows a
crash when somebody forgets one.

**The menu surface is furniture, and every "act on a window" path has to be
told so.** It sits in `surfaces_` alongside real windows, so anything that
sweeps the list reaches it: `hideDesktop` (Mod+D) minimized it, `minimized`
stuck for the rest of the session, and `placeMenu` goes on enabling the node
without consulting it — so every context menu after that one keypress was
*drawn* and invisible to the pointer, which reads as "the menu stopped
working after a while". `setMinimized`, `hideable`, `moveToWorkspace`,
`setFullscreen`, `toggleMaximize` and `fullyOccluded` now refuse it the way
they already refused panels. The one to copy when adding a path is
`fullyOccluded`: menus and panels are drawn from trees above every workspace,
so nothing on a workspace occludes them however much of the output it covers.

### Always on top, and what outranks it

Stacking's exceptions to "the last thing clicked is in front", and the reason
the context menu was worth building. `ClientSurface::StackRank` is an *ordered*
three-way — `Normal`, `Pinned`, `Overlay` — enforced by `restackRanked`, which
runs at the end of every `raise` and re-applies the ranks lowest first, so each
ends up above the one before. A rank rather than a scene tree per layer:
a workspace is one tree and windows move between workspaces, so that would be
eighteen trees to keep two bits of ordering.

`Pinned` is the user's choice, from the window's own context menu. `Overlay` is
the desktop's own momentary full-screen components — `LavaLauncher` and
`LavaSwitcher` — which have to be above pinned windows: a launcher you cannot
see is one you are typing into blind, and Alt+Tab behind a pinned window is
Alt+Tab you cannot use. It is set in `createSurface` from `isTransientApp`, the
compositor's own list of what those are, and is deliberately **not** something
a client can ask for — a client that could outrank "always on top" would make
the setting a suggestion. `setAlwaysOnTop` refuses an overlay for the same
reason.

Unpinning moves nothing: the window is simply no longer put back, which leaves
it where the user can still see it.

A client *can* ask to start pinned — `LavaClient.open(options: [.alwaysOnTop])`,
`WindowTraits` on `CreateWindow` — because that is only the rank the user
could give it anyway, and the user can take it back. The same call carries
`.singleInstance` (a second launch raises `AlreadyRunning` and the first
window is brought here, checked on the loop so two racing launches get one
window) and `.fixedFrame` (`ClientSurface::fixedFrame`: every move, resize,
maximize and fullscreen gesture refuses it, and it has no remembered frame).
The launcher asks for all three.

A Lava app that draws its own chrome has no title bar to right-click, so the
panel adds a **Window menu** to every focused window's global menu — Always on
Top, Center on Screen, Close — through `SetAlwaysOnTop`, `CenterWindow` and
`CloseWindow` (also `lavactl pin|center|close`). It goes before Help, or into
the app's own Window menu if it has one (`MenuModel.adding(shellMenu:)`), and
its checkmark is `ActiveWindow.alwaysOnTop`, which `setAlwaysOnTop` re-posts
for the focused window whichever menu made the change.

## Notifications

The panel is the session's notification daemon: canvas's `NotificationHost`
owns `org.freedesktop.Notifications`, `Notifications` in LavaUI is the
view-model, and `ToastStack` in LavaPanel draws the cards at the top right of
the panel's own surface — no second process, no new surface kind, because the
panel already has a full-width one that reaches `MenuSession.openHeight` down
the screen for dropdowns.

Supported: body text, `app_icon` and the `image-data`/`image-path` hints,
urgency (critical is red and never expires), actions as buttons with `default`
on the card body, `replaces_id`, hover to pause the countdown. Capabilities are
reported honestly as `body`, `icon-static`, `actions`, `persistence` — no
markup, so nothing prints `<b>` at the user.

If another daemon already owns the name — dunst, or a desktop this is nested
inside — the panel says so once and shows nothing rather than fighting for it.

Both of the edges this used to have were the same edge, and they are gone.
`SetInputRegion` takes a **list** of rectangles, so the panel claims its strip
and the cards and nothing between them — one rectangle could only describe
their union, which is the whole top of the display, so a toast made every click
along that edge land on the panel and the desktop under it went dead until the
notification expired. And the cards' rectangle is now *measured*
(`MenuSession.toastFrame` reads `agentFrame(sid: "notifications")`) rather than
guessed at two lines of summary and three of body per card.

Measuring costs one thing worth knowing: the rectangle comes from the layout,
and `setToasts` runs from the D-Bus pump, which the frame loop drains *before*
it builds the tree. So the region update is deferred with `FrameTasks.after` —
reading it inline measures the stack as it was one toast ago, and on the first
toast there is no node to measure at all.

What remains true is what `ToastStack`'s own comment says: toasts live inside
the panel's surface, so they cannot be deeper than it is, cannot sit at the
bottom of the screen, and go with the panel if it restarts. Those are the
reasons to give notifications their own surfaces one day; the input region was
not one of them.

## Starting things with the session

Two layers, and the split is deliberate.

**The desktop's own parts** — panel, dock, context menu — are `[shell]` in
`lava.conf`, started and supervised by `ShellSupervisor`: restarted with
backoff, abandoned after enough failures, stopped on the way out. A session
without them is broken, so the compositor treats them as its own. The menu is
the one that is idle almost all the time — it draws when a menu is open and
never otherwise — so the heartbeat that catches a wedged panel says nothing
about it, and only the process ending brings it back.

**The user's programs** — tray applets, an idle inhibitor, a notification
daemon — go in `~/.config/lava/autostart`, a plain shell script run with
`/bin/sh` once the socket, the control plane and the shell are up:

```sh
# ~/.config/lava/autostart
blueman-applet &
nm-applet --indicator &
pasystray &
```

Fire and forget, not supervised: an applet that exits was either told to or is
not installed, and neither improves by being restarted every ten seconds. It
runs after the panel is *spawned* rather than after the tray exists, which is
enough — a StatusNotifierItem re-registers when the watcher appears.

**A nested session does not run it.** Applets are singletons on the session
bus, and the second `nm-applet` either fights the first for the tray or exits.
The test is whether the compositor inherited a `WAYLAND_DISPLAY` or `DISPLAY`,
so headless test runs skip it too.

## Where to change what

| Goal | Start here |
|---|---|
| Widget / layout / state | `Sources/LavaUI/*.swift` |
| Editor correctness / search / undo | `Sources/LavaText` |
| Draw commands / mesh / glyphs | `Sources/LavaUI/DrawList.swift`, `canvas/src/render/draw_command.hpp` |
| Vulkan pipelines / text atlas / images | `canvas/src/render/` |
| Shared draw arena IPC | `canvas/src/ipc/draw_arena.*` |
| Font identity / registration | `canvas/src/render/font_key.*`, `Font.swift`, IDL `RegisterFont` |
| Control-plane API | `idl/lava.npidl` then `scripts/gen_stubs.sh` |
| Compositor windows / input / workspaces | `compositor/src/main.cpp` |
| Compositor config (`lava.conf`) | `compositor/src/config.*`, `compositor/README.md` |
| Window corner rounding | `QuadRenderer::pushCornerMask`, `quad.frag` kind 4 |
| Window shadows (focused strongest) | `SurfaceRegistry::applyShadow`, `quad.frag` kind 5 |
| Window chrome an app draws itself | `Sources/LavaUI/WindowControls.swift` |
| Pointer image (`.cursor(_:)`) | `Sources/LavaUI/Cursor.swift`, `AppWindow::setCursorShape`, IDL `SetCursor` |
| Draggable panes | `Sources/LavaUI/SplitView.swift` |
| LavaEditor split panes (`Ctrl+W`, `:sp`/`:vs`, View → Split) | `Sources/LavaEditorApp/{EditorPanes,EditorSession+Panes}.swift`. `documents` stays the window's open files and `activeIndex` the focused pane's tab in front; each `EditorPane` lists the documents it has tabs for, with its own `EditorController` and tab scroll, and `PaneLayout` is the binary split tree (`paneFractions` by split id). Two hooks keep code that edits `documents` working on the focused pane unchanged: `syncPanesWithDocuments` (new documents join the focused pane, closed ones leave all) and `syncFocusedPaneActive`. One pane is the window as before — `tabs(of:)` is all documents until split. A file in two panes is one buffer: `EditingSlot.claim` (LavaUI) swaps each editor's caret and wrapped rows (`TextViewParts`) in and out of the document's one `TextEditingState`, so text and undo are shared and the caret is not. Every pane shows its own document's problems and git marks (`languageDecorations(for:)`, `changeMarks(_:for:)`, their memos per document and keyed on the text, so an edit in one pane does not re-diff another's file); the language server's colours, completion, hover and chat are the focused pane's. A diff in front of the focused pane takes the whole area (`showsOnlyFocusedPane`). Panes are saved with the session. **Dragging a tab** (`EditorSession+TabDrag.swift`) reorders its strip, moves it into another pane's strip or middle, or splits a pane when let go of near its edge (`PaneDropZone`, LavaExplorerCore — the explorer's drop rules); every strip reports its frames into `stripFrames` / `tabFrames` keyed by `PaneTab`, the ghost is drawn over the whole window, and a pane a tab left with none closes |
| Folding, resizable sections down a column (the sidebar's) | `Sources/LavaUI/SectionStack.swift` (keyed sections; a header that always shows over a body that folds; the open bodies share the height by weight, and a divider moves height between the nearest open section above and below without running a body, as `VSplitView`'s does); the editor's use is `Sources/LavaEditorApp/SidebarSections.swift` — `SidebarSections` per panel (`ProjectSession.sections`, `SourceControlModel.sections`) and `SidebarSectionHeader`. A panel's main list is a headerless first section (the files, the changes); later sections — COMMITS, and extensions' — fold under headers. Flex factors are rescaled to sum to the number open: under 1, Yoga hands out only that share of the room |
| Dropdown / one-of-many switcher | `Sources/LavaUI/ComboBox.swift` |
| Restoring where an editor was | `EditorPosition`, `EditorController.position()/restore(_:)` |
| LavaEditor diff and git gutter | `Sources/LavaDiffCore` (line diff, slider, word changes, side-by-side rows; tested), `Sources/LavaGitCore` (libgit2 through `CGit2`; a commit goes through the `git` command only when the repository signs commits or has a commit hook), `Sources/LavaEditorApp/{DiffModel,DiffView,EditorSession+Diff,EditorSession+Git}.swift`; the gutter is `EditorLineMark` on `EditorView`. HEAD's copy is fetched once per document and every keystroke diffs against it in memory. The side-by-side view is two `EditorView`s: `DiffAlignment` (LavaDiffCore) says what each side marks, `lineGaps` (`RowGaps` in LavaText, the row↔slot mapping every row-to-pixel conversion goes through) pads the shorter side with hatched blank rows, `rangeFills` are the changed words, and an `EditorScrollLink` scrolls both. The right side is the document itself when the comparison is against its own text, re-diffed 120 ms after typing pauses. **Switching branches and worktrees** (Git → Switch Branch or Worktree…, or a click on the branch chip in a sidebar header): `GitRepository.branches()` / `worktrees()` / `checkout(branch:)` in `Sources/LavaGitCore/GitBranches.swift` (tested), `Sources/LavaEditorApp/{BranchPicker,BranchPickerView}.swift`. A worktree is opened as the folder — no checkout — and unmodified tabs of the old tree are replaced by the same path in the new one (closed where it has none); tabs with unsaved edits stay on their own tree's file. A branch is checked out in place with `GIT_CHECKOUT_SAFE`, which writes nothing if any change would be overwritten and the picker lists those files; it is refused outright while a tab of the tree has unsaved edits, then unmodified tabs are re-read and closed where the branch has no file. A branch checked out in another worktree opens that worktree instead. **The Source Control panel's COMMITS list**: `GitRepository.log(limit:)` / `changes(in:)` (`Sources/LavaGitCore/GitLog.swift`, tested — a revwalk from HEAD; a commit's files against its first parent, renames found), read in `ProjectSession.refreshStatus` only when HEAD moved; a commit opens to its files, and a file opens read-only in the diff view (`EditorSession.compareCommitFile`). **The overview ruler** — ticks on the editor's own vertical scrollbar for the gutter's change bars (left half), errors and warnings (right half) and search matches (across) — is `EditorView(overviewMarks: true)`, off by default: `LeafNode.overviewMarks` maps lines through the same rows and blank rows as the thumb, merges by pixel row and caches until its inputs change (`EditorOverviewMarksTests`). On the editor, not `ScrollView`: only the editor knows where a line is. **Per-change buttons** between the sides (→ revert into the file, + stage, − unstage) appear on git's two halves of a working change only (`DiffModel.sides`): `HunkApply` (LavaDiffCore, tested) carries one hunk to the other side's text, `GitRepository.stageContents` writes a whole file into the index (`git_index_add_from_buffer`), and the column follows the editors through `EditorScrollLink.offsetY`. A revert edits the buffer through the diff's own editor (`newController`) — the main one is not mounted while a diff is up. **The panel's right-click menus** are `Sources/LavaEditorApp/SourceControlMenu.swift` (changes: open, stage/unstage/discard, stash, reveal, copy patch and paths; COMMITS: hash, message, a file's change and paths). Open File (HEAD) and Open File at This Commit open a read-only tab of that revision (`EditorSession.openRevision`, a `DocumentPreview` whose content is `.text(RevisionText)`, with no source tab). They act on the selection, which takes Ctrl and Shift (`ListSelection` in LavaProjectCore, tested), and so do a row's buttons and Space/Delete. Stash and pop go through the `git` command (`GitStash.swift`): libgit2 1.9 stashing some paths still resets every other file in the working tree |
| Syntax colours: which name a span is, which colour a name gets | `HighlightName` in `Sources/LavaText/HighlightName.swift`: a span's `styleIndex` is a registered name (`keyword`, `function.method` — tree-sitter's capture names), the first eight in the order the lexer and rule lists always used. `CodeStyle(colors:)` colours by name and falls back along the dots, so a theme lists only names whose colour differs from their parent's; a name with nothing coloured above it is plain text. `CodeStyle(palette:)` stays positional for apps whose indices are their own (TraceLoom, the demo). The editor's theme is `Language.codeStyle`, its language-server mapping `EditorSession.semanticStyle`. **Three layers per line, bottom up**: a `HighlightSource` (`Sources/LavaText/HighlightSource.swift` — the syntax tree, for C, C++, Python and Swift) where it has the line, else the `SyntaxHighlighter` (the regex lexer, now only a stand-in there), then language-server tokens over either |
| LavaEditor semantic tokens (language-server colours) | **Which server takes a C-family file** is `LanguageServerConfig.select` (`Sources/LavaLSPCore/LanguageServerConfig.swift`, tested): clangd when a compile database lists it (meson's `build/compile_commands.json` lists canvas and the compositor; a header counts when a file in its folder or the one above is listed), else sourcekit-lsp when it is in a SwiftPM package — sourcekit-lsp reads the package's build settings and runs clangd itself with them, so a C target's `include` folder resolves (plain clangd reported `'lava_pulse.h' file not found` on every `Sources/C*` target) — else clangd. A user `editor.json` that sets sourcekit-lsp's `languages` to Swift alone opts out. `Sources/LavaEditorApp/LanguageServers.swift`: asked for the tab in front only, when typing pauses. A server runs while it belongs to what the window has open: each `sync` stops servers no tab uses whose root is unrelated to the folder (a package nested in it is related), and restarts any whose settings changed (`retireUnrelatedServers`, `retireChangedServers`). sourcekit-lsp answers **empty** until it has loaded the package's build settings (4–8 s on this repository) and sends no refresh after, so an empty answer for a non-empty file is kept as stale and asked again with back-off. Answers are cached per file in `$XDG_CACHE_HOME/lavaeditor/semantic-tokens` (`SemanticTokenCache` in LavaLSPCore, tested): used only for exactly the text and server they came from, shown at once on open and replaced by the server's answer — written when the answer is for the file as saved. Neither server's own cache covers this: `.cache/clangd` is a symbol index, and both rebuild a file's AST on every start. **Warming** (`editor.warmSemanticTokens`, on by default) fills it for files nobody opened, through the servers already running: one file at a time, open → ask → close, only while idle — 3 s since typing, nothing of the user's waiting, no `$/progress` running (sourcekit-lsp's Indexing), not on battery — and only through a server that has answered a tab. Order: the session's tabs, their folders, then `ProjectFiles.list` (`rg --files`). `isCurrent` reads one header line per entry, so a warm cache is checked in moments. **Servers crash on particular files** — sourcekit-lsp SIGSEGVs on any file reading a `public lazy var` of another module (`UIFont.contentDigest`: `EmbeddedPreview.swift`, `Examples/EditorExtensions/JSONOverview.swift`) when its background preparation builds that module with `-experimental-lazy-typecheck` plus `-experimental-skip-all-function-bodies`; a compiler bug, swiftlang/swift#87407 (two-command `swiftc` reproduction in the comments). `.sourcekit-lsp/config.json` sets `backgroundPreparationMode: noLazy` for this repository, which avoids it — keep it until that issue is fixed. **Each package under `Examples/` is a root of its own** — the nearest `Package.swift` picks the root, so it gets its own sourcekit-lsp — and has its own `.sourcekit-lsp/config.json` naming the WASM Swift SDK (`swiftPM.swiftSDK`, the one `build.sh` uses): `LavaModelGuest` and `LavaUIGuest` keep their API under `#if os(WASI)`, and a host build of an example reported `Cannot find 'EditorCommands' in scope` on every use. A new example needs the file, and a new SDK version means updating it beside `build.sh`. Any server can still have such a file, so a warm request that crashes or times out (a timeout is the same crash seen early; the *next* request is only where it shows) quarantines that file in the cache until it changes and stops warming that server for the session: at most one restart of the client's three. Measured: ~1 file a second on this repository once indexing ends |
| LavaEditor syntax tree and indentation on Enter | `Sources/LavaEditorSyntax`: `SyntaxDocument` is the document's parse (one per `EditorDocument`, for every feature that reads syntax), following the buffer through `TextEditingState.changes(since:)` (`Sources/LavaText/TextChangeLog.swift`) and parsing whole only when the state cannot say. It parses on a worker queue of its own, from a byte copy the worker keeps up to date with those splices — **never hand it the editor's `String`**: a snapshot shares the buffer, and the next keystroke copies the whole file. The editor feeds it from `EditorView(followBuffer:)`, called from `configure` once a frame when the revision moved; the worker reparses 30 ms after typing pauses, and a question (Enter) waits behind the edits for at most `answerTimeout` (50 ms) and then keeps the line's indentation. Python, C and C++ are tree-sitter, and their rules are `Queries/<language>/indents.scm` — capture names in `IndentQuery.swift`, `; inherits: c` for C++; a new tree-sitter language is a grammar package plus a query folder. `highlights.scm` is the grammar's own file, copied in and marked where it came from, with a section of ours at the end — captures are `HighlightName`s, and the rules are tree-sitter's own highlighter's: of the patterns capturing one node the **last** in the file wins, a node inside another overrides it for its extent, `_` captures colour nothing; `#match?`/`#eq?`/`#any-of?` are evaluated on bytes in `HighlightQuery` (SwiftTreeSitter's own evaluation assumes UTF-16 ranges). The worker reparses and re-highlights the wanted lines on each batch of edits and publishes a `HighlightLayer`; drawing waits up to `highlightWait` (8 ms) for the revision on screen, and otherwise uses a line's old spans only where its text is unchanged. Measured on 35,000 lines of C: a one-character reparse is 1.6 ms with tree-sitter at -O2 and 8–12 ms at -O0, so a debug build typing in a huge file shows the lexer on the edited line for a frame now and then. Swift is SwiftSyntax (`SwiftTree`): tree-sitter maintains no Swift grammar. Its colours are the toolchain's own classifier (SwiftIDEUtils, `SwiftTree.highlights`) mapped onto the same names, plus two contexts it calls identifiers — an import's module, a modifier's `set` — found by walking only the requested lines' tokens. Gated on `canImport(SwiftIDEUtils)` separately from the parser. 1 ms a keystroke on `DrawList.swift` (3,500 lines). `_` in a query does not match `ERROR`, which half-typed code mostly is — name it. Tested in `Tests/LavaEditorSyntaxTests` against fresh parses after every edit |
| LavaEditor touching its folder at all (the remote seam) | Every read, write, listing, watch, search, git call, language server and shell of the open folder goes through the window's `EditorSession.files` (`WorkspaceFiles`), `.workspaceSearch`, `.git` (`WorkspaceGit` → `any WorkspaceRepository`), `.processes` (`WorkspaceProcesses`, language servers as bytes) and `.workspaceTerminals` — each with today's code as its `Local…` side, which a remote host will run too. **Do not reach for `FileManager`, `GitRepository.containing`, `Process` or `PtySession` for the folder's files in new editor code**: it works locally and silently breaks a remote window. What is the laptop's whatever the folder — settings, caches, session files, extensions, tool lookup, the agents — stays off it. Plan and status: `docs/lavaeditor-remote.md` |
| LavaEditor's remote host (`lava-editor-host`) | `idl/editor_host.npidl` → `Sources/LavaEditorHostAPI`; servants and the wire conversions in `Sources/LavaEditorRemote` (each servant is the editor's own `Local…` code), the binary in `Sources/LavaEditorHost`; tests in `Tests/LavaEditorRemoteTests` run the servants in-process and the real binary over QUIC with client certificates. The editor's side is `RemoteWorkspace` in the same library (the seam over the proxies, synchronous, failures as the local types), chosen per window at launch as a `WorkspaceSeam` — `LavaEditor --remote <ssh destination> /path/on/host`, or File → Open Remote Folder…, which starts the editor that way in a new window and follows its log (`RemoteFolders.swift`; recents are the jump list's "Remote Folders"), whose `SSHBootstrap` copies the host, exchanges certificates and starts it (`lava-editor-host --detach`; `LAVA_EDITOR_SSH` swaps in a stand-in ssh for tests); a remote window (`EditorSession.isRemote`) writes none of the laptop's session, recents or jump list. Language servers and shells run on the host and outlive a dropped connection for a grace period (`HostProcessTable`; the editor's `RemoteProcessChannel` attaches again with nothing lost — numbered output, counted input). Everything else below `EditorHost` is activated for the calling session (transient POA, `privateSession`) and handed out **once per session** — a Swift proxy never releases its reference, so a servant that activated per call would grow with use. A servant reads its session through `sessionContext` only in a method's synchronous part. `docs/lavaeditor-remote.md` → The host |
| LavaEditor project tree (Ctrl+B, Open Folder…, `LavaEditor <dir>`) | `Sources/LavaProjectCore` (`ProjectTree`: lazy listing, expand/reveal/restore; `GitDecorations`: status per row, folders take the loudest mark below them; tested), `Sources/LavaEditorApp/{ProjectSession,ProjectSidebar,EditorSession+Project}.swift`. `FolderWatcher` watches the visible folders and `.git`, so a commit in a terminal refreshes the letters and the gutter's copy of HEAD. Open files are watched apart from the tree — every open file's folder, whatever folder is open (`EditorSession+DiskChanges.swift`) — and a save checks the file is still what the buffer last matched (`EditorDocument.disk`) before writing, asking Overwrite / Load from Disk / Cancel when another program changed it |
| LavaEditor Problems panel (View → Problems, Ctrl+Shift+M; the status bar's counts) | `ProblemList` / `Problem` in `Sources/LavaLSPCore/Problems.swift` (tested): every problem grouped by file in path order, by position within one, rows with ids that survive a republish. A problem keeps its range's encoding — UTF-16 from most servers, UTF-8 bytes from an extension — and `DocumentPositions` turns it into characters only against the text it lands in. `Sources/LavaEditorApp/ProblemsPanel.swift`: `ProblemsModel` (folding, selection, and extensions' problems by `extension/command`, then path), `EditorSession.problemList` (the servers' `LanguageServers.diagnostics` plus those), and `ProblemsView`, walked like the search results. It is the bottom panel's second view (`TerminalPanel.content`), so it needs no shell and the last shell exiting does not close it. Extensions report through `CommandHost.PublishDiagnostics` (any file, kept until the command reports that file again or extensions reload) and `DocumentActionProvider.SetDiagnostics` (its document, each discovery pass); both are underlined in the editor too (`EditorSession.languageDecorations`). A server publishes only for files it has open, so problems of a closed tab go with it. A server that advertises `diagnosticProvider` (typescript-go: it pushes nothing useful) is **pulled** instead (`textDocument/diagnostic`, `LSPClient.scheduleDiagnostics`) and its pushes ignored for tabs: 200 ms after an edit, on open, save and `workspace/diagnostic/refresh`; when its problems depend on other files only the tab in front (`LSPClient.focus`) is pulled again and the rest when they come to the front; a `ServerCancelled` is retried with back-off, six times at most. clangd, sourcekit-lsp and typescript-language-server advertise none, so they push as before |
| LavaEditor's own settings files (`editor.json`, `.lava/settings.json`): completion, hover, problems as you type | `Sources/LavaSettingsLanguageServer` (tested): a `LavaLanguageServer` run in the editor's process — `SettingsCursor` finds the key path at the caret in half-typed JSON with `//` comments, `SettingsFeatures` completes keys and values (schema keys, language ids, server names, fonts, extensions' declared settings by scope; a folder file is not offered a server's `command`), hovers with what a setting does, its default and the value in effect and from which file, and runs `EditorSettings`' own check on the unsaved text. What each setting is lives in `SettingsSchema` (`Sources/LavaEditorSettings/SettingsSchema.swift`): **a new setting needs an entry there** (`testEveryEditorSettingIsDescribed` fails otherwise). The editor's side is `Sources/LavaEditorApp/SettingsServer.swift`: the config's command is a marker `SettingsServerProcesses` catches before anything is spawned (so remote windows get it too), the files get the language id `lava-settings`, and `refreshSettingsServer` hands over the other file, extensions and fonts after every settings or extension reload. Hover needs `eldocMode`, as every server's does. A completion whose `textEdit` is a plain range now replaces all of it, past the caret (a quoted key's closing quote) |
| LavaEditor command palette (Alt+X, View → Run Command…) | The commands are the menu bar's items: `EditorSession.commandMenu` builds the same `MenuBar` the app hands `LavaHost.run`, and `MenuModel.commands` / `CommandFilter` (`Sources/LavaMenu/MenuCommands.swift`, tested) flatten and rank it — every typed word must match, initials work (`tsw`), recent use (`commandHistory` in settings) breaks ties. Only enabled items are offered, without the recent-file rows. A command is a `MenuItem` with a stable id; an extension's `command` and `selectionEdit` rows are in the Extensions menu and come along, with a manifest `"shortcut"` (`KeyShortcut(label:)`) that gives way to any the editor's own menus use — the Extensions menu is built after them for that. `Sources/LavaEditorApp/{CommandPalette,CommandPaletteView}.swift`. The window drops the character a shortcut's press typed (`WindowScope.swallowShortcutText`): the compositor sends Alt+X as a key and an `x` |
| LavaEditor Find File (Ctrl+X Ctrl+F / Ctrl+X F) | `Sources/LavaEditorApp/{FindFile,FindFileView,KeyChords}.swift` for the minibuffer and input. `Sources/LavaProjectCore` owns path editing, metadata formatting, fuzzy matching and chord transitions. Project listing and ranking run on workers. |
| LavaEditor project search (Ctrl+Shift+F) | `Sources/LavaProjectCore/{ProjectSearch,ProjectSearchEngine,ProjectSearchText}.swift` (tested, including parity with `rg` on the same text), `Sources/LavaEditorApp/{SearchPanelModel,SearchPanel,EditorSession+Search}.swift`. ripgrep walks the disk once per query; a document with unsaved edits answers for its own file, searched in Swift and re-searched 150 ms after typing pauses, and its file is read again (`rg -- <path>`) when the edits are saved or discarded. A regex Swift's engine rejects leaves that file's disk result. **History**: the query and both file filters are remembered per workspace file, folder or remote folder (`ProjectSearchHistory` in LavaProjectCore, tested; the `projectSearchHistory` app setting keyed like `ExtensionEnablement.Workspace.key`, the 20 most recently searched kept, never a `.lava-workspace` file, which may be shared) when a search is submitted, a result opened, or a selection searched with Ctrl+Shift+F; Ctrl+Up/Down in a box walks its own list, back to what was typed. Right at the end of the query reaches the Aa/ab/.* buttons (`TextField.onKey` with a `KeyContext` says where the caret is): Left/Right along them, Space/Enter to flip, Left from the first or Escape back to the query with the caret at its end |
| TraceLoom tabs and workspaces | `Sources/TraceLoomApp/{LogDocument,TraceLoomSession}.swift`, `TraceLoomCore/Workspace.swift` |
| KeePass password manager | `Sources/LavaPassCore`, `Sources/LavaPassApp`, `Sources/CLavaPass`; `docs/lavapass.md`. Real vaults disable the development agent; use `--demo` for UI tests. |
| File explorer browse / list | `Sources/LavaExplorerCore`, `Sources/LavaExplorerApp` |
| File explorer on a server (FTP/FTPS/SFTP) | `RemoteURL` / `RemoteListing` / `RemoteSource` in `LavaExplorerCore`, `Sources/LavaRemote`, `Sources/CLavaRemote`, `LavaExplorerApp/RemoteSession.swift`; `docs/lavaexplorer.md` → Servers |
| Settings → Network (link details, saved profiles, editing IPv4/DNS, VPN import) | `Sources/LavaSettings/NetworkPage.swift`; the draft and its checks are `ProfileForm` in `LavaNetworkCore`; `lava_net_update` / `lava_net_import` in `Sources/CLavaNet`. Settings opens its `NetworkSession(agent: false)` — one agent per user, and the panel is it. Saves go through `Update` (not libnm's `Update2`) and send no secrets, so NetworkManager keeps the ones it has |
| Panel network applet, NetworkManager secret agent | `Sources/CLavaNet` (libnm on its own thread, the agent, keyring, VPN plugins' `--external-ui-mode` dialogs), `Sources/LavaNetworkCore` (which rows, the glyph), `Sources/LavaNetwork` (`NetworkSession`), `Sources/LavaPanel/NetworkApplet.swift`. Tests run against `tools/mock_networkmanager.py`; libnm will not register an agent with a NetworkManager root does not own, so the agent is tested through `lava_net_test_get_secrets` |
| Settings → Bluetooth (this computer's name and visibility, paired devices: rename, trust, block, forget; search and pair) | `Sources/LavaSettings/BluetoothPage.swift`; wording and lists in `BluetoothRows`; `lava_bt_set_alias` / `_set_blocked` / `_set_discoverable` in `Sources/CLavaBluetooth`. Settings opens `BluetoothSession(agent: false)`, so a pairing started there is asked through the panel's agent — BlueZ falls back to the default one. Its search stops on leaving the page and after two minutes |
| Panel Bluetooth applet, pairing agent | `Sources/CLavaBluetooth` (BlueZ's object tree over GDBus on its own thread, and an `org.bluez.Agent1` that answers only bluetoothd), `Sources/LavaBluetoothCore` (which devices, what an error means, the agent's wording), `Sources/LavaBluetooth` (`BluetoothSession`), `Sources/LavaPanel/BluetoothApplet.swift`. Pairing trusts and connects, as blueman does; search runs only while the "Add a device" pane is open. Tests run against `tools/mock_bluez.py`; its Pair never calls an agent, so the agent is tested by calling it through the bus (`lava_bt_test_call_agent`). `LAVA_BT_AGENT=0` for a second panel |
| Mouse and touchpad settings (speed, acceleration, natural scrolling, tapping, scroll and click method, smooth scrolling) | `[mouse]` / `[touchpad]` parsed in `compositor/src/pointer_settings.*` (tested), applied per libinput device in `pointer_config.cpp` as it is plugged in, on SIGHUP and on `SetPointer`; `Sources/LavaSettings/PointerPage.swift`. Headless and nested sessions have no libinput devices, so the page says none is connected there |
| The panel bar's look (docked/floating, glass, chips, workspace dots, tray capsule, clock, the lava button) | `Sources/LavaPanel/PanelLook.swift` (`PanelMetrics`, `PanelPalette`, `LavaButton`); `[panel] style` in `lava.conf` or `LAVA_PANEL_STYLE`, docked by default. The surface is deeper than the bar — it holds the shadow — and reserves only `PanelMetrics.reserved`. The power button's card is `Sources/LavaPanel/PowerApplet.swift`. A card that scrolls (`ScrollingCard`) follows the height of its rows while it is up — `PopupFit` → `LavaClient.resizePopup` → IDL `ResizePopup`, placed again under the anchor it opened with. **Known gap:** the cards cast no shadow (the design's `shadow-lg`) — a popup is furniture, which the compositor gives none, and the surface is cut to the card with no room for one |
| How every menu looks (the panel's, a tray icon's, the desktop's right-click) | `Sources/LavaContextMenu/MenuLook.swift` and `MenuPlate`. A row's glyph is SVG path data in `MenuItem.icon` (`MenuItemModel.icon`), a caption is a `heading` row (`MenuEntry.heading`); one glyph on a plate gives every row the column. **Known gaps:** no shadow under the plate, as with the panel's cards; and a row's glyph keeps its colour under the pointer, where the design turns it `accent-800` — a hover fill is renderer-side and recolours nothing inside the row |
| Panel battery applet (glyph in the system capsule, the card) | `PowerSupply` / `BatteryStatus` in `Sources/LavaShell/PowerSupply.swift` (tested against fake sysfs trees) read `/sys/class/power_supply` directly — no UPower; `Sources/LavaPanel/BatteryApplet.swift` polls it on the clock's thread, 5 s (2 s while the card is open), and averages the draw for the time left. `LAVA_POWER_SUPPLY=<dir>` reads a directory of one's own instead — the way to show a discharging battery headless |
| Panel global menu (import side) | `canvas/src/menu/menu_import.*`, `Sources/LavaUI/PanelMenu.swift` |
| Window list / dock | `SubscribeWindows` in the IDL, `Sources/LavaDock/` |
| Dock pins (per workspace, `~/.config/lava/dock-pins`) | `DockPins` in `Sources/LavaShell` (tested): `[N]` is workspace N's, an empty one is none; a workspace with no section shows `[*]`, else `DockPins.builtInDefaults`, minus any this install cannot start |
| Dock jump lists (an app's recent workspaces/folders on its icon's menu) | `JumpList` in `Sources/LavaShell/JumpList.swift` (tested): `$XDG_DATA_HOME/lava/jumplists/<desktop id>.json`, sections of items, written by the app under a `flock` with an atomic rename and read by the dock when its menu opens; an item runs the entry's own `Exec=` with its `arguments` appended (`DesktopEntry.launch(arguments:)`), never a command of its own, and is hidden once its `path` is gone. An app's Open Recent list is a `JumpListRecents` — kept there and nowhere else, carried over once from `settings.json`: LavaEditor's workspaces and folders (`RecentProjects`), LavaPlayer's files, TraceLoom's workspaces, LavaPDF's documents |
| Dock window preview (hover a stack) | `Sources/LavaDock/WindowPreview.swift`; live thumbnails are `ImageSurface`, room comes from `SetPanelThickness`, freshness from `ForgetWindowPoster` |
| 3D app switcher | `LavaSwitcher`, launched by Ctrl+Tab / Alt+Tab; live posters via `ImageSurface` (the poster cache is dropped when its overlay opens) |
| Switching windows with no overlay | `SurfaceRegistry::cycleTarget` + `BindingAction::StackCycle`/`WindowCycle` — Mod+Tab walks the focused app's own windows, Mod+Left/Right the workspace; the ring is creation order, because the stacking order moves under the keys pressing it |
| Stream delivery to clients | `StreamPump` in `compositor/src/control_plane.cpp` |
| Why a frame was late | `compositor/src/frame_probe.*` (`LAVA_FRAME_PROBE=1`) |
| When a frame is drawn (pacing) | `SurfaceRegistry::animate`, `Output::on_frame` |
| Frame handover / fences | `DmabufImage::publishFence`, `CanvasSurface::frameFence` |
| Client open / Present / input stream | `Sources/LavaClient/` |
| Scene nodes / renderer-owned scroll + hover | `RenderWindow::scrollScene`, `advanceSceneAnimations`, `DrawList.nodeFlags` |
| Who draws the title bar | `ToplevelDecoration::apply`, `Server::serverDecorated` |
| Window position / maximize restore | `compositor/src/window_memory.*`, `SurfaceRegistry::applyInitialPlacement` |
| Popups (a client's own) | `Server::on_new_popup`, `Popup::on_commit`, `Server::popupBounds` |
| The desktop's context menu | `Server::openContextMenu` / `applyMenuChoice` (what is on it, what it does), `Sources/LavaContextMenu/` (drawing), IDL `SubscribeMenu` |
| The bar with nothing focused (Desktop, Go, Workspaces, Help) | `Sources/LavaPanel/DesktopMenus.swift`; places are `Places.standard` from LavaExplorerCore, opened by launching `LavaExplorer <path>`; workspaces from `SubscribeWindows`, switched with `SwitchWorkspace`; Show desktop is `ToggleShowDesktop`; "Change wallpaper…" is `LavaSettings --section background`; About Lava is under Help; glyphs are `MenuGlyphs` |
| The panel's Window menu (any focused window) | `MenuSession.windowMenu` in `Sources/LavaPanel/main.swift`, `SurfaceRegistry::centerWindow` / `closeWindow` |
| Always on top / overlay stacking | `ClientSurface::StackRank`, `SurfaceRegistry::setAlwaysOnTop`, `restackRanked` |
| Which pixels of a surface take input | `point_accepts_input` hooks, `ClientSurface::acceptsInput`, `SetInputRegion` |
| Minimum window size | IDL `SetMinSize`, `SurfaceRegistry::minFor`, `LavaClient.setMinimumSize` |
| Focus, including clicking the desktop | `Server::focusSurface`, `Server::blurAll` |
| Print Screen → clipboard | `Server::requestScreenshot`, `Clipboard::setImagePng` |
| Bindless texture table / its overflow | `QuadRenderer::textureSlot`, `ImageAtlas` |
| Blur (backdrop + content) | `BlurPass`, `quad.frag` kinds 2/6, `DrawList.withBlurScope` |
| Terminal reflow on resize | `TerminalScreen.reflow`, `rowWrapped` |
| LavaEditor's terminal panel (Ctrl+` / Ctrl+J, Ctrl+Shift+` for another) | `Sources/LavaEditorApp/{TerminalPanel,TerminalPanelView}.swift` over `Sources/LavaTerminal` (`TerminalGrid`, `TerminalSession(workingDirectory:)`). The shell sees keys before the editor's menu shortcuts (`FocusManager.focus(keysBeforeShortcuts:)`) and declines only `TerminalPanel.editorKeeps`; the grid's `Canvas(focusID:)` is what keeps that focus alive, since the window drops focus held by an id not in the tree. The PTY child (`Sources/LavaTermCore/PtySession.swift`) resets every signal to default before exec — LavaEditor ignores SIGINT, and an ignored signal survives exec |
| LavaEditor extensions (Extensions menu, gutter ▶, inline hints, language servers) | An extension is `$XDG_DATA_HOME/lavaeditor/extensions/<dir>/` holding `extension.json` plus `model.wasm` and/or `view.wasm` (WASM only — native `.so` libraries and `idl/editor_extension.npidl` were removed); user data only, never a folder's `.lava/` (the same trust rule as language-server commands). Manifest: `ExtensionCatalog.swift`. Kinds: `command` (`CommandExtension.swift`, 30 s), `selectionEdit` (`SelectionExtension.swift`, 15 s, refused if selection changed), `documentActions` (`EditorSession+LineActions.swift`; discovery after typing pauses, hint rows are `RowGaps` entries moved through `TextDiff.newLine(forOld:)` until the next answer arrives), `sidebarSection`, `fileDecorations`, `viewSurface`, and `sidebarView`. **Extensions → Manage Extensions…** (Ctrl+Shift+X) is an overlay of every installed extension as a card (`ExtensionManager.swift`, `ExtensionManagerView.swift`): `ExtensionCatalog.installed` lists every folder with a manifest, off and broken ones included (`InstalledExtension`: `name`, `description`, `version`, `publisher`, `email`, `icon` — a PNG/SVG in the folder — and what it adds, derived), while the rest of the catalog holds only what is on and loads. On/off globally and per workspace is `ExtensionEnablement` (LavaProjectCore, tested) in `editor-extensions.json` beside `editor.json` — the editor's own, never `.lava/settings.json`, since a repository must not turn on code — keyed by workspace file, folder, or `remote:<host>:<path>` (kept apart from the local path); the settings watch reloads it, and `syncExtensionEnablement` reloads only the extensions whose state for the window changed (`EditorSession+ExtensionEnablement.swift`). Uninstall moves the folder to the freedesktop Trash, or removes only the link of a development install. A manifest may also declare `languages` (Emacs-style modes coloured by `CodeLexer`) and `languageServers` (either a native `"command": [...]` or `"server": "model"`, merged into `LanguageServerConfig.from` after the user's `lsp.servers` so `editor.json` always wins on name clashes). All non-view kinds and model-backed language servers run on `ModelCommands` (one `model.wasm` instance per extension per session, locally or on `LavaEditorHost` for remote folders, over `LavaExtensionProtocol`) |
| LavaEditor inline Git blame (Ctrl+X B) | `Sources/LavaEditorApp/{Blame,BlameCard}.swift` maps the caret line through the shared Git baseline diff. `LavaGitCore/GitBlame.swift` pins blame to that baseline's HEAD on a worker. `EditorView(lineEndHint:)` anchors a selectable overlay to the row it painted. A commit, checkout or reset made outside the editor is noticed through inotify on the folders git writes when HEAD moves (`GitRepository.headFolders`: the git folder, the common folder, the branch ref's folder), never by polling. |
| LavaEditor inline chat (Ctrl+I, Assistant menu) | `Sources/LavaAgentCore` (tested: Claude Code's session files — `~/.claude/projects/<cwd with non-alphanumerics as ->/<id>.jsonl`, titled from each file's last 256 KiB only, since they run to tens of MB — the `stream-json` events, the prompt, the `replace`-fenced proposal, line/character arithmetic), `Sources/LavaEditorApp/{ClaudeChatProcess,InlineChat,InlineChatView}.swift`. One `claude -p --input-format/--output-format stream-json` per open box, follow-ups on its stdin; a chosen session is resumed with `--fork-session` so the original (maybe open in a terminal) is never appended to. Tools are `Read,Grep,Glob` under `dontAsk`: the agent cannot write, it proposes the full new text of the asked-about lines, which opens as a read-only `DiffModel(proposalAccept:)` and applies through `EditorController.insert` as one undo step — refused if those lines changed since the question. The reminder about the `replace` block goes with every message: Haiku ignored the system-prompt instruction alone. `LAVAEDITOR_CLAUDE_MODEL` picks the model (tests use `haiku`). The box is an **editor zone**: the app reserves `EditorLineGap` rows, `EditorView(zone:)` writes where it drew that gap into an `EditorZoneAnchor` on every paint, and `.editorZone` (`Sources/LavaUI/EditorZone.swift`) draws the view there in the same frame — the editor scrolls client-side, so no layout pass knows where a line is — and lays it out there on the next (`FrameTasks.after`; a level raised during emit is cleared at frame end), which is when its clicks catch up. A box whose laid-out size differs from the gap waits a frame rather than drawing at the wrong width. The zone node clips, so a box scrolled half out of the editor takes no clicks outside it; its height comes from the app (`.editorZone(rows:)`) so a box that grows is laid out at its new size in the same frame. **Codex** (`CodexChatProcess.swift`, `CodexSessions` in LavaAgentCore): `codex exec` once per turn — `exec fork <id>` first (or `exec` for a new session), then `exec resume <the fork's thread>` — with the prompt on stdin (`-`) and the instructions leading the first message, since Codex has no flag to append them. Sessions are `~/.codex/sessions/**/rollout-*.jsonl` (first line `session_meta`: id, cwd, `thread_source` — only `user` is listed; `guardian_review` threads are Codex's own), named from `session_index.jsonl`, else the last prompt in `history.jsonl`, else the rollout's first user message (`exec` sessions are not in the history). **Read-only needs two settings**: `sandbox_mode="read-only"` alone let a fork write a file — with `approval_policy="on-request"` the model asks to escalate, and `approvals_reviewer="auto_review"` in the user's config approves it unasked; `approval_policy="never"` closes that. `resume`/`fork` take neither `-s` nor `-C`, hence `-c` and the process's working directory. `LAVAEDITOR_CODEX_MODEL` picks the model. **In this session** (the default once a session is picked; the pill beside it switches to Fork): `InPlaceChannel.swift` puts the question into the session itself, so it lands in that conversation — Codex by `codex queue --resume`; Claude, when `claude agents` does not list it, by `claude -p --resume` in auto mode; when it runs in one of the editor's own terminal tabs (its pid's ancestry reaches the tab's `shellPid`), by typing it there as a bracketed paste and Enter; anywhere else it is refused. The answer is read back from the session file (`TranscriptTail(fromEnd:)`), and the turn is over when the `-p` process ends, when `claude agents` stops calling it busy, or when the Codex rollout's turn closes. It is the user's real agent with its tools, so it is not asked for a `replace` block; files it writes (`TranscriptEntry.editedPaths`) are listed in the box, and open unmodified tabs whose bytes changed are re-read (`rereadChangedDocuments`) as it goes and when it finishes. The editor drops `CLAUDECODE`, `CLAUDE_PID`, `CLAUDE_EFFORT` and `CLAUDE_CODE_*` at startup: launched from inside a Claude Code session, every shell in its terminal panel inherited that session's id and messaging token, and a `claude` started there took itself for its child and never registered with `claude agents` |
| LavaEditor Agents view (sidebar, the bot glyph) | `Sources/LavaEditorApp/{AgentsPanel,SessionTranscript}.swift` over LavaAgentCore's `AgentTranscript.swift` (tested). One row per worktree: branch, changed files, and the newest Claude Code or Codex session whose recorded folder it is, with a dot — working / waiting for you / stopped. Liveness of Claude sessions is `claude agents --json` (~150 ms, lists interactive and background sessions with `status: busy`), polled every 3 s on a worker only while the view is shown; a `claude -p` turn is not in that list, so a session written in the last 15 s also counts as working. Codex has no such list: its state is whether the rollout's last `task_started` has a `task_complete`/`turn_aborted` after it. Managed sessions run in a private per-user tmux server (`DetachedAgents.swift`). An agent tab (`AgentTerminalTab.swift`, `DocumentPreview.Content.terminal`) runs the tmux viewer in a local PTY. Closing the tab or editor detaches the viewer. Assistant → Stop Agent ends the pane. The Agents sidebar can reopen a detached pane and tmux admits one viewer at a time. Session metadata lives on the pane's tmux session, and the tab order and selection are checkpointed in local app settings per folder or workspace. After tmux exits, saved conversations can still be resumed from their usual rows. Unmanaged live sessions still open their transcript when the editor cannot reach their terminal. The row's **Chat** pill opens the session's chat as a tab (a `DocumentPreview` with no source, `.chat`), which tails the file (`TranscriptTail`: the last 2 MiB first, then only appended bytes, once a second) — the chat shows the agent at work wherever it runs. Sending never makes a second writer (`ClaudeDelivery.swift`, shared with the inline box): Codex through `codex queue --resume`; a Claude session `claude agents` does not list gets one more turn in Claude Code's background service, `claude --bg --resume` in auto mode — and Claude Code may run it as a **copy** under a new id (it does whenever something still holds the session, which a stopped background session counts as), so the `backgrounded · <id>` it prints is read and the new file followed; a running one has the message typed into its terminal as a bracketed paste — the editor tab it runs in, or a tab the editor opens with `claude attach <short id>` for a background session (kept in `attachedTerminals`, ready once the tab's title names Claude) — and one in a terminal that is not the editor's is refused. **+ Claude / + Codex** open the CLI itself, interactively, in a new editor tab in the repository, with no prompt (`startNewAgent`): the worktree and branch are named in that window, where pasting a screenshot and selecting text work as in any terminal. A worktree the agent makes shows up as a row like any other. Claude Code bases it on `origin/HEAD`, not the local HEAD, so unpushed commits are not in it. Test agents come out with `claude rm <id>`, which removes their worktree and branch too. "Open in Terminal" types `claude --resume`, `claude attach <name>` (background) or `codex resume` into a new terminal in the session's folder. Starting a background session in a folder needs Claude Code's workspace trust, which is the user's to give |
| Which keys a client hears at all (client mode) | `glfw_key` in `compositor/src/main.cpp`: XKB keysym → GLFW code. Punctuation, shifted or not, maps to the physical key's code; anything unmapped arrives as key 0 |
| LavaUI in a WebAssembly extension guest (`LavaUIGuest` / `LavaModelGuest` SDKs, fonts, images, remote models) | Main-package targets: `Sources/CLavaUIHost` (`lava_ui_v1` C import ABI), `Sources/LavaGuestCanvas` (WASI Swift draw-command structs & font/string stand-ins, layout-tested against `CxxCanvas` in `DrawListWireValueTests`), `Sources/LavaUIResources` (bundled fonts separated so `LavaUI` has no `Bundle.module` / Foundation on WASI), `Sources/LavaUI` (engine-free core plus `Native/` and `Guest/`), `Sources/LavaBinaryCoding` (stdlib-only binary Codable + `JSONValue`), `Sources/LavaUIGuest` (`GuestApp`, `GuestChannel`, `HostDocument`, `HostFonts`, re-exporting `LavaUI` and `LavaBinaryCoding`), `Sources/CLavaModelHost` (`lava_model_v1`), `Sources/LavaModelGuest` (`ModelHostExecutor`, `HostProcess`, `ModelChannel`), and `Sources/LavaJSONRPC` (stdlib-only JSON-RPC 2.0 for a model speaking a protocol such as LSP: `MessageFramer`, `RPCMessage`, and the `RPCConnection` actor routing requests to typed `RPCHandlers` — notifications in order, requests concurrent and cancellable by `$/cancelRequest`; re-exported by LavaModelGuest; `JSONValue` writing and `JSONValueEncoder`/`Decoder` are in LavaBinaryCoding), and `Sources/LavaLanguageServer` on top of it (a model as a language server: the LSP types, `TextDocument` with UTF-8 ↔ UTF-8/UTF-16 position conversion and incremental changes, and the `LanguageServer` actor doing initialize, sync and lifecycle so an extension supplies only `Features` closures — hover, definition, completion, semantic tokens as byte ranges, diagnostics re-run and published per change. Opt-in, not re-exported: its `Codable` conformances cost every linking binary ~219 KB. `Tests/LavaLanguageServerInteropTests` runs the editor's real `LSPClient` against it in one process through a `WorkspaceProcesses` that hands the bytes over). The editor connects to `"server": "model"` language servers via `ModelLanguageServerProcesses` → `ModelCommands.openLanguageServer` carrying `Content-Length`-framed bytes over `EditorInvocation.languageServer` / `ModelNotice.languageServerOutput` (`LanguageServer.serveEditor` in the guest SDK; tested in `ExtensionLanguageServerTests` including against the real compiled `Examples/GLSL`, `Examples/GN`, `Examples/Meson` and `Examples/CMake` model.wasm). `tools/wasm-guest-parity` is the side-by-side WASI-vs-native parity harness (`./scripts/test-wasm-guest.sh` builds it, checks binary size, and runs the differential check); `docs/adr/` holds ADRs 001–004; `Examples/JSONOverview` and `Examples/SwiftTestRunner` are the reference WASM extensions; `Examples/GLSL` (glslangValidator problems + Explorer badges, plus a `LavaLanguageServer` for built-in hover, go-to-definition for functions/structs/macros/`#include`s, and semantic tokens) `Examples/GN` (a language server for GN build files over a stdlib-only `GNCore`: `$var` in strings, hover with build arguments' comments, labels, imports and templates to their definitions, completion, bracket and import problems) `Examples/Meson` (the same for meson.build, with variables followed through `subdir` into the files that ran first and options from `meson.options`; without it `meson.build` falls back to Python), `Examples/CMake` (the same for CMakeLists.txt and .cmake, following CMake's scoping: `include` shares a scope, `add_subdirectory` inherits it at the call, functions, targets and cache entries are global) and `Examples/TextCommands` are model-only ones. The editor's side is `Sources/LavaGuestHost` (`GuestFonts`, `GuestImages`), `EmbeddedDrawFrame(imageIDs:fontIDs:)` / `drawEmbedded(fonts:images:)`, `Sources/LavaGuestRuntime` (`ViewGuest`, WasmKit) and engine-free `Sources/LavaModelRuntime` (`ModelGuest`, WasmKit — shared with headless `LavaEditorHost` via `RemoteExtensions`). A `viewSurface` extension (`view.wasm` + optional `model.wasm`) opens as a tab or side-by-side pane through `Sources/LavaEditorApp/{GuestViewPreview,WorkspaceExtensions}.swift`. A `sidebarView` is the same module as a view of the sidebar: an icon in the activity bar after the editor's own (the manifest's `icon`, SVG path data in a 24-unit box), no document, one guest per window kept running while another view is shown, restarted when the folder changes or the extension reloads, and the Explorer again when it is uninstalled (`Sources/LavaEditorApp/ExtensionSidebar.swift`, `SidebarView.extensionView`; the saved session keeps `ext:<extension>/<command>`). SwiftTestRunner's "Testing" is one. A `sidebarSection` (`"container": "explorer"` or `"sourceControl"`) is rows, not a view: the model answers `sectionChildren` (rows under a row, or the top) and `sectionAction` (a row's button or menu entry) with `SectionItem`s — label, description, tone, badge, SVG icon, a file to open (confined to the folder by the editor), actions — and the editor draws them as its own rows in a `SectionStack` section after the panel's own (`Sources/LavaEditorApp/ExtensionSection.swift`, types in `Sources/LavaExtensionProtocol/SidebarSection.swift`). Rows are asked for when shown, when opened, after an action, from the header's refresh button, and when the model sends `ModelNotice.sectionChanged` on its channel (`EditorCommands.sectionChanged` in the guest SDK) — the channel a commands model had and nothing listened to, so no ABI change; `ModelCommands` decodes it, and a reset after the first is a restarted model, which re-asks everything. TextCommands' TODOs (Explorer) and Branches (Source Control) are examples. A `fileDecorations` extension marks the Explorer's own rows: the model answers `decorations` with `FileDecoration`s (path, tone, a badge of up to two characters, tooltip, whether folders above take the tone), merged across providers by `ProjectDecorations` in LavaProjectCore (tested; beside `GitDecorations`, not in it) and drawn with an extension's tone over git's colour and its badges before git's letter. Asked when a folder opens, on every `ProjectSession.refreshStatus` request (`onRefresh`, before the repository check, so non-git folders too — the folder watch, so saves and builds), on `ModelNotice.decorationsChanged` (`EditorCommands.decorationsChanged`) and after a reload; one question per provider in flight, a second one queued (`Sources/LavaEditorApp/ExtensionDecorations.swift`). TextCommands' TODO Marks is one. A manifest can also declare **languages** (`languages`: id, title, file extensions or names, comment markers, keywords, lowercase types, built-ins, brace indentation) — an Emacs-style mode: files it takes are no longer plain text, are coloured by `CodeLexer` over that table, and commands match them by id (`Sources/LavaEditorApp/DeclaredLanguage.swift`; `Language` is a struct with the editor's own as static members, and a declared language takes only what `Language.of` would call plain; installed by `ExtensionCatalog.discover`). `Examples/GLSL` declares GLSL and provides its language server (`hover`, `definition`, `semanticTokens`). The view is kept between frames, and takes input, in an `EmbeddedWindow` (`Sources/LavaUI/EmbeddedWindow.swift`, tested): `LavaWindow`'s input path without the window, drawing flat embedded frames — wheel moves the producer's own offset, hover/press tints draw into the frame (`DrawList.flatHoverTint`). A guest draws in the editor's `Theme`, handed over as `ThemeWire` bytes. What a view or model prints (WASI stdout/stderr through `GuestOutput`, non-blocking pipes drained after each call; `lava_model_log`; over the host as `ExtensionEventKind.log`) and why one stopped go to the panel's EXTENSIONS view (`ExtensionLog`, View → Extension Log), not the editor's stderr: 2,000 lines kept per extension, a filter by extension, and each extension's lines also in `$XDG_STATE_HOME/lavaeditor/logs/extensions/<id>.log` (`ExtensionLogFiles`, rotated at 2 MiB; the editor's own notes in `logs/extensions.log`). The extensions folder is watched (`EditorSession+ExtensionReload.swift`): a changed `.wasm` or manifest reloads the catalog and restarts that extension's open views, so install a module being developed as a symlink into its build output — the link's target folder is watched too. A model's files (`file_read`/`file_write`/`file_list`, confined by `WorkspaceScope`) are answered on its own machine and its editor requests (`open_file`, `show_notice`) by the editor showing its view — ADR 004, "What a model may ask, and of whom"; the editor side is `EditorSession+ExtensionActions.swift`. `command`, `selectionEdit` and `documentActions` can be served by a `model.wasm` with no `library` (`ModelCommands`, one instance per extension for the session; `invoke`/`invocation_reply` carrying `LavaExtensionProtocol` types; ADR 004, "Commands on a model"); `Examples/TextCommands` is one. A C++-interop target importing `LavaGuestRuntime` or `LavaModelRuntime` needs `wasmKitUnderCxx` |
| Perf scenarios | `Sources/LavaBench/`, `docs/performance.md` |
| LavaEditor integration tests and full-window benchmarks | `LavaEditorApp` is a library target (`Sources/LavaEditor/main.swift` is the thin executable entry point). Headless multi-step `EditorSession` tests live in `Tests/LavaEditorAppTests/` (isolated scratch `XDG_CONFIG_HOME`/`XDG_DATA_HOME` + temp git repos; run via `swift test --scratch-path .build/debug-only --filter EditorSessionIntegrationTests`). Full-window `EditorWorkspaceWindow` performance scenarios (`lavaeditor.*`, backed by `EditorBenchFixture` in `Sources/LavaEditorApp/EditorBenchmarks.swift`) live in `Sources/LavaBench/EditorAppScenarios.swift` and compare against `Benchmarks/baseline.json` (`./.build/release/LavaBench --filter lavaeditor`) |
| Tracy zones, frames, plots | Swift: `Trace` in `Sources/LavaUI/Trace.swift` over the C shim `canvas/trace/` (CTracy, the process's one client). C++: Tracy.hpp macros; GPU zones `CANVAS_GPU_ZONE` from `canvas/src/render/gpu_trace.hpp`, one Vulkan context per `RenderWindow`. Engine and compositor include `util/tracy.hpp`, never Tracy's headers directly, so a build without the submodule still compiles |
| App demos | `Sources/HelloWorld/`, Spotify/TraceLoom/LavaTerm apps |
| Fit / 1:1 / cursor-anchored zoom | `Sources/LavaViewCore/Viewport.swift` (pure, tested); the app only feeds it the canvas box |
| Turning pixels, and what a turned photo is saved as | `canvas/src/render/exif.cpp` turns them, asked for via `ImageTurn`; `Rotation` / `SaveTarget` in `LavaViewCore` decide which turn and which format; `Editor.encodeJpeg` / `canvas::encodeRgbaJpeg` are the encoder |
| Video frames from a client's GPU (dma-buf → compositor texture) | `Sources/CLavaVideo` (EGL + GBM + mpv), IDL `AttachVideoBuffer`, `CanvasRenderer::attachVideoBuffer`, `TextureManager::refreshFromImported` |
| LavaPlayer controls, tracks, subtitles | `Sources/LavaPlayerApp` (`Bars.swift` for the track buttons, `PlayerKeys.swift`), `Track` in `LavaPlayerCore` |
| Desktop entry for an app that opens files | `packaging/apps.conf` — the tenth field is `MimeType`, and declaring one is what adds `%F` to the Exec |

## Conventions agents should follow

1. **Do not** put draw-list pixels on NPRPC. Arenas for geometry; RPC for
   names, surfaces, present, input.
2. **Do not** hand-edit `Sources/LavaIDL/lava.swift` or
   `compositor/src/gen/*` except for a one-off; regenerate from IDL.
3. **Do not** link NPRPC into `LavaUI`. Keep unsafeFlags out of the framework
   package.
4. Prefer **UTF-8 byte offsets** for hot text paths (`LavaText`); grapheme
   walks are O(n) and show up as typing cost on large buffers. Asking a
   shaped line about many columns — spans, matches, fills — goes through
   `ShapedRun.columns()` (built once, kept with the run by `UIFont.shapedRun`),
   never `caretX(for:)` plus `index(_:offsetBy:)` per column: that was a walk
   of the line per span, and 130 ms a frame scrolling past one 8,000-character
   Markdown table row in this file. `emitCodeLine` also draws only what falls
   inside the editor's width.
5. Keep pure logic in `LavaText` / `*Core` so tests stay headless.
6. Match existing prose style in this codebase: short comments that explain
   *why*, especially around process boundaries and ownership.
7. After behavior changes that affect frame cost, consider `LavaBench` and
   `docs/performance.md` (work *counts* gate harder than noisy ms).
8. Client input release coordinates use **content** space (title bar offset);
   see compositor cursor release path if clicks “miss” by a constant Y.
9. Verify claims about pixels by rendering and looking, not by reading the
   layout tree. Several bugs here — a clipped row in a scroll container, a
   panel fill painted over everything — are invisible in `layout_tree` and
   obvious in a screenshot.
10. Say plainly what you could not test. Whole classes of behaviour here
    (real pointer input, foreign-window pixels) have no headless path, and a
    confident claim about one of them is a claim nobody checked.

## Docs index

| Doc | Topic |
|---|---|
| `README.md` | Build, run, depend on LavaUI from another package |
| `docs/api.md` | Application-facing LavaUI API |
| `docs/getting-started.md` | From an empty package to a running window |
| `docs/site/README.md` | The docs site (lavaui.nikitapn.com): `scripts/docs-api.sh`, guides, deploy |
| `docs/performance.md` | LavaBench design and baselines |
| `docs/agent.md` | Runtime agent TCP / MCP control plane |
| `docs/client-server-gaps.md` | Client vs host feature gaps |
| `docs/lavaview.md` | LavaView: what it does, what it cannot, and what to add next |
| `docs/desktop-apps.md` | What the desktop still lacks, app by app, with costs |
| `docs/lavashot.md` | LavaShot: the capture path, the export trick, what is missing |
| `docs/lavaplayer.md` | LavaPlayer: how a frame reaches the screen, seeking, subtitles and tracks, keys |
| `docs/lavaexplorer.md` | LavaExplorer: browse and open, what it will not do yet |
| `docs/lavaeditor-remote.md` | LavaEditor remote workspaces: a sketch — the host over NPRPC/QUIC, the seam under the disk, phases, macOS |
| `docs/lavaeditor-extensions.md` | Writing LavaEditor extensions: the manifest, every kind, the model and view SDKs, limits, building and the development loop |
| `docs/retained-scene-tree.md` | Retained tree / invalidation notes |
| `docs/nprpc-client-stream-gap.md` | Historical SHM stream bug (resolved) |
| `docs/install.md` | Debian/Arch bootstrap, NPRPC, Docker, QEMU VM |
| `compositor/README.md` | Compositor + optional VM workflow |
| `idl/lava.npidl` | Control plane contract (authoritative) |
