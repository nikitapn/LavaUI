# Canvas and Vulkan renderer

Start with [rendering](../../canvas/src/render), [shared-memory arenas](../../canvas/src/ipc),
[shaders](../../canvas/src/shaders), and [headless C++ tests](../../canvas/tests).
Regenerate checked-in SPIR-V with [canvas/scripts/compile_shaders.sh](../../canvas/scripts/compile_shaders.sh)
after changing canvas shaders. For scene nodes, see [renderer-owned scrolling and hover](lavaui.md#renderer-owned-scrolling-and-hover).

## Colour and compositing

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
  transparent part of a surface. **Read [`docs/colour-and-blending.md`](../colour-and-blending.md) before
  picking any alpha value** — it has the numbers, what the change cost (blur
  and mipmaps now average encoded values) and what it did not (`Scene3D`
  lighting converts explicitly on the CPU and is unaffected).
- **Backdrop blur captures this surface's own framebuffer**
  (`RenderDevice::resolveImage`), never the desktop. A client cannot frost what
  is behind its window; that would need a compositor-side effect.
- Blur scopes do **not** nest — the outermost wins (`DrawList.withBlurScope`).

## Texture ownership and decoding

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
- **A camera raw is opened by finding the picture inside it, not by developing
  it.** A CR2 is a TIFF whose directories hold, among other things, the JPEG the
  camera's own processor produced — already white-balanced and tone-mapped, and
  for a viewer the *right* image rather than a fallback. `readRawPreview`
  ([`canvas/src/render/raw_preview.cpp`](../../canvas/src/render/raw_preview.cpp)) walks the directory chain and takes the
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

### Findings from the first report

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
windows in parallel" in [`docs/performance.md`](../performance.md)). The switch is set in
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

## Source entry points

### Shared draw arena IPC

`canvas/src/ipc/draw_arena.*`

### Font identity / registration

`canvas/src/render/font_key.*`, `Font.swift`, IDL `RegisterFont`

### Window corner rounding

`QuadRenderer::pushCornerMask`, `quad.frag` kind 4

### Frame handover / fences

`DmabufImage::publishFence`, `CanvasSurface::frameFence`

### Bindless texture table / its overflow

`QuadRenderer::textureSlot`, `ImageAtlas`

### Blur (backdrop + content)

`BlurPass`, `quad.frag` kinds 2/6, `DrawList.withBlurScope`

## Environment

| Variable | Effect |
|---|---|
| `LAVA_VRAM_STATS=1` | Compositor: GPU memory report to stderr, every 10s (`=N` for N seconds, `=verbose` for every allocation). Rides the output frame, so an idle desktop stops reporting — `kill -USR2` dumps one on demand |
| `LAVA_IMAGE_BUDGET_MB=N` | Any canvas process: ceiling for standalone image textures, in use and dormant together (default 512) |
| `LAVA_IMAGE_CACHE_MB=N` | The dormant half of that — the most held on spec when there is room (default 256) |
| `LAVA_IMAGE_SPECULATION=0`/`1` | Pins the dormant half off/on instead of following the screens. A test lever — see `Server::syncImageSpeculation` |
| `LAVA_MSAA=N` | Any canvas process: the sample count of a **3D scene's own pass** (1/2/4/8; 4 by default) — the main pass is single-sampled regardless. Overrides `[render] msaa` |
| `LAVA_SCROLL_EASING=N` | Any canvas process: how long a wheel scroll takes to settle, in ms (`off`/0: each notch lands in one frame). Overrides `[render] scroll-easing` (default 75) |
| `LAVA_PARTIAL_REDRAW=0` | Any canvas process: draw every frame whole, as before, instead of only the tiles `FrameDamage` found changed (`RenderWindow::recordPartialRedraw`). The A/B, and the escape hatch for a stale region — a texture whose pixels changed under the same image view is the one case the tile hashes cannot see |
| `LAVA_SHARED_DEPTH=0` | Compositor: one depth attachment per window again, for comparing against the shared one |
| `LAVA_EXPORT_BLIT=1` | Compositor: blit each frame into the exported dma-buf instead of resolving into it, as it did before — the A/B for that change, and the escape hatch where a driver dislikes it |
| `LAVA_BLUR_SHIFT=N` | Any canvas process: octaves below the window the blur pyramid starts at (0/1/2). 0 captures at window size, as it did before |
| `CANVAS_VK_VALIDATION=1` | Vulkan validation layers |
