# LavaHost, LavaClient and NPRPC

Start with [LavaHost](../../Sources/LavaHost), [LavaClient](../../Sources/LavaClient),
and the [control-plane IDL](../../idl/lava.npidl). See the [client/server gaps](../client-server-gaps.md)
and the [resolved SHM stream issue](../nprpc-client-stream-gap.md) for background.

## Client lifecycle and protocol

[NPRPC setup](../install.md) covers the supported sibling checkout
(`../nprpc`) and [fetch script](../../scripts/fetch-nprpc.sh). SwiftPM gates
client products on finding `nprpc_swift`.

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
  [`docs/native-menus.md`](../native-menus.md).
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
- Adding a call: edit [`idl/lava.npidl`](../../idl/lava.npidl), run [`scripts/gen_stubs.sh`](../../scripts/gen_stubs.sh), implement
  the servant in [`compositor/src/control_plane.cpp`](../../compositor/src/control_plane.cpp), add the virtual to
  `CompositorHost` (`control_plane.hpp`) and the body on `SurfaceRegistry`.
  Method indices are positional — regenerating both stubs together is what
  keeps client and server agreeing.

## Image and video transfer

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
  OpenGL and software — so [`Sources/CLavaVideo`](../../Sources/CLavaVideo) runs mpv's GL renderer on a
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
  [`docs/lavaplayer.md`](../lavaplayer.md).

## Source entry points

### Control-plane API

[`idl/lava.npidl`](../../idl/lava.npidl) then [`scripts/gen_stubs.sh`](../../scripts/gen_stubs.sh)

### Stream delivery to clients

`StreamPump` in [`compositor/src/control_plane.cpp`](../../compositor/src/control_plane.cpp)

### Client open / Present / input stream

[`Sources/LavaClient/`](../../Sources/LavaClient)

### Minimum window size

IDL `SetMinSize`, `SurfaceRegistry::minFor`, `LavaClient.setMinimumSize`

## Environment

| Variable | Effect |
|---|---|
| `LAVA_CLIENT=1` | App as compositor client |
| `LAVA_COMPOSITOR_IOR` | Client: the compositor reference to use, overriding the one named by `WAYLAND_DISPLAY` |
| `NPRPC_SWIFT_PATH` | Override path to `nprpc_swift` package |
| `NPRPC_ROOT` / `NPRPC_BUILD_DIR` | In-tree nprpc link for Swift bridge |
