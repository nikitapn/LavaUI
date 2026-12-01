# LavaUI in a WASI guest

The first step of [ADR 002](../docs/adr-002-wasm-view-layout.md): LavaUI's
own sources, built for `wasm32-unknown-wasip1`, lay out a view with Yoga
and record it into a draw list inside the guest. The editor's validator for
extension frames accepts that frame.

The faces are the editor's: the host answers the guest's font calls with
its own FreeType and HarfBuzz, and the guest's frame comes out identical to
the same view laid out natively.

```text
host: first frame: identical — 15 commands, 171 glyphs; guest frame in 74.0 ms
host: hovering Run: identical — 16 commands, 171 glyphs; guest frame in 0.2 ms
host: the pointer gone: identical — 15 commands, 171 glyphs; guest frame in 0.2 ms
host: Run 2: identical — 16 commands, 171 glyphs; guest frame in 4.4 ms
host: the failing row expanded: identical — 18 commands, 225 glyphs; guest frame in 2.6 ms
host: the filter focused: identical — 18 commands, 225 glyphs; guest frame in 10.5 ms
host: typed "nest": identical — 14 commands, 125 glyphs; guest frame in 9.0 ms
host: erased: identical — 18 commands, 225 glyphs; guest frame in 2.7 ms
host: typing while blurred went nowhere: identical — 17 commands, 225 glyphs; guest frame in 2.6 ms
host: filtered to "pars": identical — 15 commands, 142 glyphs; guest frame in 2.8 ms
host: the document edited, the filter kept: identical — 16 commands, 160 glyphs; guest frame in 3.5 ms
host: 4 of 4 passed: identical — 17 commands, 196 glyphs; guest frame in 3.1 ms
host: the same document again: identical — 17 commands, 196 glyphs; guest frame in 0.2 ms
host: the editor went dark: identical — 17 commands, 196 glyphs; guest frame in 2.7 ms
host: a move over nothing asks for no frame (a typed frame took 9.0 ms)
host: replayed with the editor's faces [100, 101, 102]
```

The view (`Sources/Demo/DemoView.swift`) is a `VStack` of an `HStack` (a
title and a count in SemiBold, a `Spacer`), a `ForEach` of `Text` rows
whose ✓ and ✗ Figtree lacks, and a paragraph that wraps, padded and given a
background. The host compiles
the same file natively and checks:

1. **The editor's validator** accepts the frame, with the guest's registered
   faces as its font map.
2. **The native layout** of the same view gives the same frame: every
   command byte for byte, and every glyph's id and position. The font ids
   are each side's own and must correspond one to one.
3. **Replayed** through `drawEmbedded`, each glyph's face is the editor's
   face for the guest's id.

## Build and run

From the repository root, with Swift 6.4.3 and its WASM SDK (`swift-6.4.3-RELEASE_wasm`):

```sh
./scripts/test-wasm-guest.sh
```

Or step by step from this directory:

```sh
swift build --build-system native --swift-sdk swift-6.4.3-RELEASE_wasm -c release --product Demo \
    -Xcxx -fno-exceptions \
    -Xswiftc -Xclang-linker -Xswiftc -mexec-model=reactor \
    -Xlinker --export=lava_start -Xlinker --export=lava_frame -Xlinker --export=lava_input -Xlinker --strip-all
cd .. && swift build --package-path lavaui-guest/host --build-system native -c release \
    --scratch-path .build/lavaui-guest-host
.build/lavaui-guest-host/release/LavaUIHost lavaui-guest/.build/wasm32-unknown-wasip1/release/Demo.wasm
```

The demo package depends directly on the main package's `LavaUIGuest` library
product (no symlinks). The host depends on the main package by path too, for
`LavaGuestRuntime`, `LavaGuestHost` and `LavaUI`.

## How

`LavaUI` itself builds on both Linux and `wasm32-unknown-wasip1`:

- `Sources/LavaUI/` holds the engine-free core (no Foundation, no C++ engine),
  with Linux-only files under `Sources/LavaUI/Native/` (`#if !os(WASI)`) and
  the two WASI stand-ins (`GuestEditor`, `FoundationStandIns`) under
  `Sources/LavaUI/Guest/` (`#if os(WASI)`).
- `Sources/LavaUIResources` holds the bundled fonts (mirroring
  `CanvasResources`) so `LavaUI` has no `resources:` declaration and SwiftPM
  does not synthesize a Foundation-importing `Bundle.module` accessor on WASI.
- `Sources/CLavaUIHost` declares the `lava_ui_v1` C import ABI.
- `Sources/LavaGuestCanvas` provides the Swift draw-command layouts (verified
  byte-for-byte against `CxxCanvas` in `DrawListWireValueTests`) and the WASI
  `canvas.Font` and `std.string` stand-ins.
- `Sources/LavaUIGuest` re-exports `LavaUI` and provides `GuestApp`,
  `HostDocument`, and `HostFonts`, so a view extension is a package with one
  dependency (`LavaUIGuest`) and three `@_cdecl` exports.

**No C++ interop on WASI.** Swift 6.4.3's WASI SDK cannot import any C++ header
into Swift. Its libc++ and wasi-libc module maps form a cycle
(`SwiftWASILibc → std_inttypes_h → SwiftWASILibc`), reproduced with a
one-struct header and not fixed by `-fbuiltin-headers-in-system-modules`.
LavaUI needs C++ only for the engine's draw-command structs, so
`Sources/LavaGuestCanvas` declares them in Swift: the same fields in the same
order with the same defaults, checked against `CxxCanvas` in
`DrawListWireValueTests`. Yoga is C++ behind a C API (`CYoga` in `canvas/`) and
compiles with `-Xcxx -fno-exceptions` on WASI (no exception runtime; Yoga's
fatal assertion aborts instead).

**Stand-ins for the engine.** Each keeps the name LavaUI uses, so LavaUI's
files compile unchanged:

| Stand-in | For | Answered by |
| --- | --- | --- |
| `LavaGuestCanvas.canvas.Font` | FreeType and HarfBuzz behind `UIFont` | the host: `font_load`, `font_measure`, `font_shape`, `font_wrap` |
| `LavaGuestCanvas.std.string` | the one libc++ type `Font.swift` passes | a Swift `String` |
| `Editor` (`Sources/LavaUI/Guest/GuestEditor.swift`) | the engine and window | its own frame buffers; frames go to `frame_submit`, fonts and images to `resource_register_*` |
| `Trace` (`Sources/LavaUI/Trace.swift`) | Tracy | no-op when not `LAVA_TRACY && os(Linux)` |
| `LavaResources` (`Sources/LavaUI/Resources.swift`) | the bundle | a host path (`/lavaui`), since a guest has no filesystem |

The host imports are `Sources/CLavaUIHost/include/CLavaUIHost.h`
(`lava_ui_v1`).

## The editor's fonts

`Sources/LavaGuestHost` in the main package is what the editor answers a
guest with, and it knows nothing of WebAssembly: a runtime copies bytes out
of the guest's memory, calls it, and copies the answer back (`host/`, over
WasmKit).

- **`GuestFonts`** holds one engine `canvas.Font` for each face a guest
  loads, and forwards `font_measure`, `font_shape`, `font_wrap`,
  `font_set_features` and `font_set_tracking` to it. These are the calls the
  guest's `canvas.Font` stand-in makes where native LavaUI calls the engine,
  so a guest's measurements are the editor's.
- **`font_wrap` returns the lines, not offsets.** The engine rebuilds
  wrapped lines, collapsing a run of spaces at a break, so a line is not a
  slice of what was sent. Lines come back NUL-separated, with the byte count
  needed so the guest can ask again with room.
- **The font map.** `resource_register_font` gives a face an id, from 1, and
  the guest stamps it into its glyphs. `fontMap` is those faces, and
  `EmbeddedDrawFrame(…, fontIDs:)` and `drawEmbedded(…, fonts:)` take it, so a
  frame can use any of them; slot 0 is still the viewport's face. Replay
  registers a mapped face with the engine the first time it draws it.
- **Fallback faces.** Natively an app builds a fallback chain from the
  font files it finds and attaches it with `UIFont.useFallbacks`. A guest
  cannot look for files, so the editor offers its chain (`font_fallbacks`,
  `HostFonts.fallbacks(pixelSize:)` in the guest), as paths the guest can
  name; faces it cannot name are left out. The guest attaches it the same
  way, and LavaUI's own fallback code runs unchanged: a face is loaded and
  registered (`font_load`, `resource_register_font`) only when a character
  first needs it, and its glyphs carry its id in the font map. In the demo,
  the first ✓ brings in Noto Sans Symbols 2 as font 2. `GuestFonts(fallbacks:)`
  is where the editor passes its chain; the default is LavaUI's symbols face
  and the system's broad one.
- **Paths.** A guest names fonts by path, and only two kinds open: `/lavaui/…`,
  LavaUI's bundled fonts (`LavaResources.root` on the host), and
  `/usr/share/fonts/…`. Absolute paths only, with no `.` or `..`.
- **Limits.** 64 faces each for loading and for the map, 1 MiB of text per
  call, sizes up to 1024 px, and raster flags LavaUI never sets refused.
  Strings must be UTF-8.

The comparison needs distinct font ids on the native side, and a headless
client's engine answers 0 for every face, so the host gives its headless
editor a resource host that numbers faces the way a compositor does.

**Left out**, as the editor's and not a guest's: `Editor.swift`,
`LavaWindow.swift`, `LavaApp.swift`, the engine's and the draw arena's
frame sinks and resource host, `FileDialog`, `AppSettings`, `MenuHost`,
`PanelMenu`, `MenuBarView`, `StatusNotifier`, `Notifications`, `GLibPump`,
the agent server and its layout dump, `FontCatalog` and `FontChooser`
(Fontconfig).

**In the repository** (commit 5c2e9f1), only moves:

- `WindowID` and `NodeRegistries` moved out of `Editor.swift` and
  `LavaWindow.swift`.
- The engine's sinks moved out of `FrameSink.swift`, and the engine's
  resource host out of `ResourceHost.swift`.
- `MonotonicTime` keeps `DispatchTime` where Dispatch exists.

Native behaviour is unchanged.

## Input

The view lives between frames in an `EmbeddedWindow` (LavaUI,
`Sources/LavaUI/EmbeddedWindow.swift`): the tree is kept, so `@State`,
focus and scroll positions survive, and input reaches it through the same
`LayoutHost` walks and routers `LavaWindow` uses — clicks, presses, drags,
focus, keys, text, overlays, Escape. The guest's side is `GuestApp`
(`Sources/LavaUI/GuestApp.swift` here): `start` once, then `lava_frame`
and `lava_input`, which carries one event as scalars and answers whether
the view wants a new frame. `ViewGuest.input(_:)` sends it.

The host's check runs a script — click Run, expand the failing row, focus
the filter, type "nest", Backspace, type while blurred — against the guest
and a native `EmbeddedWindow` with the same view, and after every step the
frames are identical and both agree whether a frame is due. The demo
(`DemoView`) is a counter, rows that expand on a click, and a filter field.

Two things the renderer does for a window are the producer's here, because
a flat frame has no scene nodes for the renderer to act on:

- **Wheel scrolling** moves the producer's own scroll offset, one notch
  72 px as the renderer's, and the frame bakes it in. A widget that claims
  the wheel (`ScrollRouter`) still gets it first.
- **Hover** is resolved by a hit-test walk on each move (`HoverState`),
  since no renderer reports it, and the hovered node's **tint** is drawn
  into the frame (`DrawList.flatHoverTint`): the colour the renderer would
  lay over the node, inset and rounded as it would, over the node's own
  paint, and not while something is dragged. A move onto another node is a
  new frame (0.1–0.2 ms in the guest: no body, no layout); a move within
  one is none. The press tint, a held button's, is not drawn.

**The editor's theme.** The guest draws in the editor's `Theme`, not
LavaUI's default: `theme_get` hands it over as `ThemeWire` bytes (LavaUI,
compiled on both sides; colours as four floats, so exact), and
`theme_generation` is a counter the guest's `GuestApp` reads before each
frame. When it moves, the guest sets `Theme.current`, which re-runs
whatever read it — the editor switching themes reaches a running view with
its state intact. `ViewGuest.theme` is what the editor sets.

The caret is the renderer's `blinkRect`, which the validator now accepts: a
focused field costs the guest no frames while it blinks.

## The document

A view previews a tab, and gets its text as the editor has it — unsaved
edits included. Like the theme, it is pulled: `document_generation` is a
counter the guest's `GuestApp` reads before each frame, and when it moves
the guest fetches the text (`document_get`, UTF-8) and the path
(`document_path`, a name to show, not a file it can open), sets
`HostDocument.current` and marks the view's globals changed. A view that
reads it in its root is built again with the new text, and its `@State`
stays: an expanded row stays expanded, a filter keeps its text. Up to
8 MiB, the editor's preview limit (`ViewGuest.maximumDocumentBytes`); the
same text twice is no frame at all.

The demo is now a viewer of what it previews: `DemoView(bold:log:)` reads a
`.testlog` — `Suite Name`, then `test: passed|failed detail` per line — and
the host's script edits it mid-run (a failure fixed, a test added) and
checks both sides still agree, with the filter kept.

In the editor, the tab is handed the source tab's text whenever the
preview refreshes, which is when it is brought to the front, and sends it
with the next frame request; a guest running on is never restarted for it.

## In the editor

`LavaGuestRuntime` (main package) runs a view guest in a WASM store inside
LavaEditor, over WasmKit, as ADR 004 places it: `ViewGuest` instantiates the
module with WASI and no directories, links `lava_ui_v1` to `GuestFonts`,
calls `lava_start` once and `lava_frame(width, height, scale)` per frame.
The PoC host above is a client of it too.

An extension declares a view as a `viewSurface` command, with the module
beside its manifest instead of a library:

```json
{
  "schemaVersion": 1,
  "id": "guest-demo",
  "view": "view.wasm",
  "commands": [
    { "id": "results", "title": "Test Results View", "kind": "viewSurface", "fileExtensions": ["testlog"] }
  ]
}
```

It is offered where a preview is, on a tab's right-click menu, and opens as a
tab (`GuestViewPreview`). The guest runs on a queue of its own; the tab
asks for a frame whenever its size, scale or face changes, keeps the last
frame up meanwhile, validates each one with the guest's font map and
replays it with `drawEmbedded`. The face the tab draws with is offered as
the guest's viewport face (`font_viewport`, `HostFonts.viewport()`), so the
guest lays out with the editor's own font; a change of face starts the guest
again.

Checked headless under a test compositor, in both rendering modes, input,
theme (Paper windowed) and hover tints included — the
compositor's renderer (`LAVA_CLIENT=1`) and the editor's own: the demo
draws in the editor's monospace face, its title in the SemiBold it
registered, and ✓ ✗ from Noto Sans Symbols 2 through the fallback chain.

In the tab, a press gives the view the keyboard, as a field takes it: keys
and characters go to the guest until focus moves elsewhere, and the guest
hears it lose focus. Pointer moves are coalesced; events queue in order and
go to the guest before the next frame, which is rendered only if the view
asks for one.

Not yet:

- **The press tint** of a held button (above).
- **Key releases**, and characters of more than one scalar, which arrive as
  one event per scalar.
- **Faces outside the roots.** An editor face in `~/.local/share/fonts` is
  not offered, and the guest falls back to its own; slot 0 is then drawn
  in a face it did not lay out with.
- **`-D_Bool=bool`.** Every C++-interop target that imports
  `LavaGuestRuntime` needs it (`wasmKitUnderCxx`): WasmKit's C header is
  loaded for clients too, as C++.

## Bounds

A view is someone else's code running inside the editor, so `ViewGuest`
bounds it (`ViewGuest.Limits`), as the core prototype bounded its guests
(`hosts/wasmkit`):

- **Time.** Every call has a deadline: 1 s for a frame or an event, 5 s for
  instantiating, `lava_start` and the first frame, where most of the guest
  runs and is compiled for the first time. The engine is built with epoch
  interruption — a check at every function entry and loop header — and a
  timer thread advances the epoch every 10 ms; a call past its deadline
  traps. A debug build of the editor gives ten times as long, since its
  interpreter is unoptimised. Fuel would count work exactly, at a cost on
  every operator; a deadline is the bound that matters to someone waiting
  on a tab, and costs nothing measurable here — the demo's frames take what
  they took before (73 ms first, then 3–9 ms).
- **Memory.** Linear memory may grow to 256 MiB and a table to 2^20
  elements (`ResourceLimiter`, SPI in WasmKit 0.5.0, hence
  `@_spi(Fuzzing)`). A refused growth returns -1 to the guest, whose
  allocator then traps; the limiter remembers refusing, so the failure
  says memory rather than "unreachable".
- **Stopped for good.** A guest that trapped for any reason has memory in
  an unknown state, so every later call fails at once with the reason it
  stopped. The tab says it — "The view was stopped: the view ran for more
  than 1 s without returning. Reopen the tab to start it again." — and
  reopening starts it fresh.

`Tests/LavaGuestRuntimeTests` runs guests written in WAT that misbehave on
purpose: a frame that never returns (stopped at 0.21 s of a 0.2 s
deadline), a first frame and a `lava_start` that never return (the start
deadline), growth past the ceiling, a module declaring too much memory up
front, runaway recursion, and two guests at once, one stopped and one not.

In the editor, headless, a module that draws one frame and then loops in
`lava_input`: the editor answered its agent port in under 75 ms throughout,
since the guest runs on a queue of its own, and the tab said the view was
stopped once the (debug) deadline passed.

## Without Foundation

The guest links no Foundation: **8.1 MB** stripped, down from 55.7 MB, and
ready to run in 38 ms under WasmKit. The frame is unchanged. Foundation was
most of the size because the full module brings
internationalisation and ICU's data. A guest of the standard library alone is
5.6 MB ([async/README.md](../async/README.md)), so LavaUI, LavaText,
LavaMenu and Yoga are the other 2.5 MB.

What LavaUI's portable files used Foundation for is now in
`Sources/LavaUI/Portable.swift` (tested against Foundation in
`Tests/LavaUITests/PortableTests.swift`):

| Was | Now |
| --- | --- |
| `FileHandle.standardError.write` | `StandardError.write`, `write(2)` |
| `ProcessInfo…environment` | `ProcessEnvironment.value`, `getenv` |
| `String(format:)` | `NumberFormat.fixed`, `.hex`, `.padded` |
| `NSString` path methods, `FileManager.fileExists` | `FilePath.join`, `.lastComponent`, `.exists` (`access`) |
| `trimmingCharacters(in:)` | `trimmingSpaces()`, `trimmingWhitespace()` |
| `range(of:)` on a markdown line | `firstRange(ofBytes:from:)`, exact UTF-8 |
| `NSLock` | `Lock`: still `NSLock` natively, nothing in a guest, which has one thread |
| `Date()` for a double click | `MonotonicTime.seconds()` |

`sin`, `sqrt` and the rest come from Foundation natively, as before, and
from `WASILibc` in a guest (`#if os(WASI)`). `NSLock` in LavaText's
highlight-name registry is `Synchronization.Mutex` everywhere.

Behind `#if !os(WASI)`, as the editor's:

- `UIImage.loadAsset(named:bundle:)`. A guest has no `Bundle`.
- Rule-list highlighting (`SyntaxHighlighter(rules:)`): `NSRegularExpression`,
  and Swift's `Regex` would add 1.6 MB to every guest. A rule list
  highlights nothing there; a `StatefulLexer` works.
- `registerImageAsync`'s thread. A guest calls the host inline.

The public API names `CGRect`, `CGPoint`, `CGFloat` and `URL`, which are
Foundation's on Linux. A guest gets stand-ins with what LavaUI uses of them
(`Sources/LavaUI/FoundationStandIns.swift` here), so native API is unchanged.

**A release build of LavaUI needs its first file to import Foundation.**
With `import Foundation` gone from `AgentId.swift`, the whole-module build
stopped finding the `String(std.string)` initializer in `Editor.swift` and
`Font.swift`; a debug build was fine. Bisected to that one file; importing
Foundation later in another file does not help. `AgentId.swift` keeps a
native-only import, with that comment.

**Benchmarks** (`LavaBench`, release, HEAD and this change interleaved,
four runs each): work counters are identical, and most scenarios are within
±3% with mixed signs. The wrapped-editor scenarios (`editor.wrap-open`,
`-resize`, `-type`) came out 4–6% slower in every run, which nothing
changed here explains — none of the replaced calls is on those paths, and
putting Foundation back in `SoftWrap.swift` changed nothing. Unexplained,
not attributed.

## What is next

- **The press tint**, and text as it is typed. A view previewing a tab beside its source would want the
  text as it is typed, not when the preview comes to the front.
- **From spike to targets.** The stand-ins become a real target, with LavaUI
  split into a part with no engine and the engine's part, instead of
  symlinks and a file list here.
