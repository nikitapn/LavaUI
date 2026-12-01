# ADR 002. Lay out extension views in WASM and render them in LavaEditor

**Status** Accepted for prototyping.

## Context

LavaEditor's native `embeddedSurface` extensions already lay out view trees
offscreen and submit surface-local draw commands and positioned glyphs.
LavaEditor validates the frame, clips it to the preview, and merges it into
its own draw list. The same editor frame goes to the compositor with
`LAVA_CLIENT=1` or to the in-process renderer with `LAVA_CLIENT=0`.
[Native producer example](../../Examples/EditorExtensions/JSONOverview.swift)
[Frame validation](../../Sources/LavaUI/EmbeddedDrawFrame.swift)
[Replay](../../Sources/LavaUI/DrawList.swift)
[Rendering mode selection](../../Sources/LavaHost/LavaHost.swift)

The full LavaUI WASI build currently stops at Fontconfig. A separate probe
ran the repo's Yoga sources as WASM and type-checked their C API from Swift.
LavaUI still imports `CxxCanvas` through core paths such as `DrawList`,
`FrameSink`, `UIFont`, and `Editor`. The component prototype provides a
versioned WIT contract and a native worker outside the editor process.
[Package dependencies](../../Package.swift)
[Component prototype](../component/README.md)

## Decision

Compile a guest subset of LavaUI that can build views, lay them out with
Yoga, and capture draw commands in surface-local coordinates. The guest
receives viewport size and scale from LavaEditor and gets font and image
information through explicit host imports. It submits one complete frame
tagged with the viewport and frame IDs. LavaEditor remains responsible for
frame validation, clipping, replay, resource registration, and presentation
through the selected rendering mode.

The native extension host owns CPU text measurement and shaping. Reuse
the canvas font code with FreeType and HarfBuzz. The existing headless font
test already builds that code independently of the GPU renderer. A
measurement call takes a font handle, text, and the layout constraints it
needs. It returns layout metrics and an opaque shaped-run handle. The
guest chooses the final text placement, then the host resolves the handle
to positioned glyphs when it converts the captured frame for replay. Cache
results by font identity, text, shaping options, and layout constraints so
repeated Yoga measurements can reuse the work.
[Headless font target](../../canvas/meson.build)
[Current text measurement and shaping](../../Sources/LavaUI/Font.swift)

Separate the guest frame sink and resource proxies from the concrete
`Editor` and the `CxxCanvas` buffer types. Use portable records at the
guest boundary and explicit encoding into the existing embedded-frame
format on the native side. Keep the window loop, Fontconfig discovery, and
Vulkan backend in native targets or behind native build conditions. This
experiment targets a headless WASI guest.
[Draw-list capture](../../Sources/LavaUI/EmbeddedDrawFrame.swift)
[Current frame sink](../../Sources/LavaUI/FrameSink.swift)
[Embedded surface protocol](../../idl/editor_extension.npidl)

## Resource ownership

- The extension host caches CPU font faces. A font identity includes the
  exact face bytes, face index, 26.6 size, and raster flags. Keep shaping
  options with the shaped run. LavaEditor registers the same face with
  `GPUResourceHost`, which resolves to the renderer that owns the glyph
  atlas. Replay maps the producer's font handle to that renderer's font ID.
  The existing frame format accepts just slot zero, the viewport face.
  Additional faces and fallbacks will need a validated font map.
  [Font registration](../../Sources/LavaUI/Font.swift)
- Image requests use extension-scoped assets. The guest receives a handle
  and the dimensions needed for layout. LavaEditor maps that handle to a
  texture registered through its resource host. The first experiment can
  reuse the frame-local image upload already implemented by
  `EmbeddedPreview`. Cache or transfer changed image data so repeated
  frames can reuse the existing texture.
  [Image upload and reuse](../../Sources/LavaEditorApp/EmbeddedPreview.swift)
- Font, image, and shaped-run handles are scoped to the extension or
  viewport that owns them. The host checks each handle when it converts a
  frame. LavaEditor validates the resulting frame before replay and
  rejects stale viewport output. Keep the last complete preview while a
  replacement frame is pending.
  [Viewport tracking and replay](../../Sources/LavaEditorApp/EmbeddedPreview.swift)

## First experiment

**Status:** the guest half works ([lavaui-guest](../lavaui-guest/README.md)).
LavaUI's own sources build for WASI with stand-ins for the engine, and a
`VStack` of `Text` lays out with Yoga in the guest. The frame it records
passes the editor's `EmbeddedDrawFrame` validation. Still open: real fonts
from the editor, and the replay.


Render a real Swift `VStack` with `Text` and one image from a WASM guest.
Use the viewport font so the existing single-font validator can replay the
frame as written. Verify measured text and replayed glyph placement agree,
and that the preview appears and clips correctly in both rendering modes.
Resize the viewport and check that a response for the old viewport is
discarded. Exercise a malformed frame through the existing validation path.

The current Component Model prototype uses bounded JSON IPC for text
commands. Keep this first frame within the available transport budget.
Larger draw lists and images will need a separately bounded frame transport
before this becomes a general preview SDK.
[Prototype limits](../abi/policy.json)
