# Application entry points

See [Package.swift](../../Package.swift) for the product and target graph.
App entry points use [LavaHost](../../Sources/LavaHost) to select windowed or client mode.
Keep pure logic in the corresponding core targets so their tests can run headlessly.

## App sources and guides

| App | Sources | Guide |
|---|---|---|
| HelloWorld demo | [HelloWorld](../../Sources/HelloWorld) | [Getting started](../getting-started.md) |
| LavaExplorer | [App](../../Sources/LavaExplorerApp), [core](../../Sources/LavaExplorerCore), [remote](../../Sources/LavaRemote) | [File manager and test servers](../lavaexplorer.md) |
| LavaView | [App](../../Sources/LavaViewApp), [core](../../Sources/LavaViewCore) | [Image viewer](../lavaview.md) |
| LavaPlayer | [App](../../Sources/LavaPlayerApp), [core](../../Sources/LavaPlayerCore), [video bridge](../../Sources/CLavaVideo) | [Video player](../lavaplayer.md), [dma-buf handoff](client.md#image-and-video-transfer) |
| LavaPDF | [App](../../Sources/LavaPDFApp), [core](../../Sources/LavaPDFCore), [Poppler bridge](../../Sources/CLavaPDF) | Exact-zoom tiles through `uploadPixels`. Outline and links use poppler-glib. |
| LavaShot | [App](../../Sources/LavaShotApp), [core](../../Sources/LavaShotCore) | [Screenshot and export](../lavashot.md) |
| LavaPass | [App](../../Sources/LavaPassApp), [core](../../Sources/LavaPassCore), [KeePass bridge](../../Sources/CLavaPass) | [Password manager](../lavapass.md) |
| LavaTerm | [App](../../Sources/LavaTermApp), [terminal view](../../Sources/LavaTerminal), [core and PTY](../../Sources/LavaTermCore) | The terminal panel in LavaEditor shares the session and view. |
| LavaSpotify | [App](../../Sources/SpotifyApp), [core](../../Sources/SpotifyCore) | [Spotify setup](../lavaspotify.md) |
| LavaWeather | [App](../../Sources/WeatherApp), [core](../../Sources/WeatherCore) | Open-Meteo, with no API key. |
| TraceLoom | [App](../../Sources/TraceLoomApp), [core](../../Sources/TraceLoomCore) | [Rule assistant](../rule-assistant.md) |
| LavaForge | [App](../../Sources/LavaForgeApp), [core](../../Sources/LavaForgeCore), [engine](../../Sources/LavaForgeEngine) | [Forge](forge.md) |
| LavaEditor | [App](../../Sources/LavaEditorApp), [text engine](../../Sources/LavaText) | [Editor](editor.md) |

## Source entry points

### TraceLoom tabs and workspaces

[`LogDocument.swift`](../../Sources/TraceLoomApp/LogDocument.swift), [`TraceLoomSession.swift`](../../Sources/TraceLoomApp/TraceLoomSession.swift), `TraceLoomCore/Workspace.swift`

### KeePass password manager

[`Sources/LavaPassCore`](../../Sources/LavaPassCore), [`Sources/LavaPassApp`](../../Sources/LavaPassApp), [`Sources/CLavaPass`](../../Sources/CLavaPass); [`docs/lavapass.md`](../lavapass.md). Real
vaults disable the development agent; use `--demo` for UI tests.

### File explorer browse / list

[`Sources/LavaExplorerCore`](../../Sources/LavaExplorerCore), [`Sources/LavaExplorerApp`](../../Sources/LavaExplorerApp)

### File explorer on a server (FTP/FTPS/SFTP)

`RemoteURL` / `RemoteListing` / `RemoteSource` in `LavaExplorerCore`, [`Sources/LavaRemote`](../../Sources/LavaRemote),
[`Sources/CLavaRemote`](../../Sources/CLavaRemote), `LavaExplorerApp/RemoteSession.swift`; [`docs/lavaexplorer.md`](../lavaexplorer.md) → Servers

### Terminal reflow on resize

`TerminalScreen.reflow`, `rowWrapped`

### Fit / 1:1 / cursor-anchored zoom

[`Sources/LavaViewCore/Viewport.swift`](../../Sources/LavaViewCore/Viewport.swift) (pure, tested); the app only feeds it the canvas box

### Turning pixels, and what a turned photo is saved as

[`canvas/src/render/exif.cpp`](../../canvas/src/render/exif.cpp) turns them, asked for via `ImageTurn`; `Rotation` / `SaveTarget`
in `LavaViewCore` decide which turn and which format; `Editor.encodeJpeg` /
`canvas::encodeRgbaJpeg` are the encoder

### Video frames from a client's GPU (dma-buf → compositor texture)

[`Sources/CLavaVideo`](../../Sources/CLavaVideo) (EGL + GBM + mpv), IDL `AttachVideoBuffer`,
`CanvasRenderer::attachVideoBuffer`, `TextureManager::refreshFromImported`

### LavaPlayer controls, tracks, subtitles

[`Sources/LavaPlayerApp`](../../Sources/LavaPlayerApp) (`Bars.swift` for the track buttons, `PlayerKeys.swift`), `Track` in
`LavaPlayerCore`

## Environment

| Variable | Effect |
|---|---|
| `LAVA_PLAYER_MPV="a=b c=d"` | LavaPlayer: extra mpv options, as `mpv --a=b` would take them (`ao=null` for a silent test run) |
