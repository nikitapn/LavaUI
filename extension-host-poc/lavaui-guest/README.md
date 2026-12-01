# LavaUI in a WASI guest

The first step of [ADR 002](../docs/adr-002-wasm-view-layout.md): LavaUI's
own sources, built for `wasm32-unknown-wasip1`, lay out a view with Yoga
and record it into a draw list inside the guest. The editor's validator for
extension frames accepts that frame.

The faces are the editor's: the host answers the guest's font calls with
its own FreeType and HarfBuzz, and the guest's frame comes out identical to
the same view laid out natively.

```text
host: instantiated in 34 ms
host: font_load /lavaui/fonts/Figtree-Regular.ttf at 14.0 px → 0
host: font_load /lavaui/fonts/Figtree-SemiBold.ttf at 14.0 px → 1
host: font_load /lavaui/fonts/NotoSansSymbols2-Regular.ttf at 14.0 px → 2
demo: 8 commands, 154 glyphs, the bold face is font 1
host: frame of 8 commands and 154 glyphs
host: lava_start returned [i32(0)] in 71 ms
host: 1. the validator accepts it, fonts [1, 2]
host: 2. identical to the native layout: 154 glyphs, 8 commands; fonts 0 Figtree-Regular.ttf ↔ 100, 1 Figtree-SemiBold.ttf ↔ 101, 2 NotoSansSymbols2-Regular.ttf ↔ 102
host: 3. replayed with the editor's faces [100, 101, 102]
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

From this directory, with Swift 6.4.3 and its WASM SDK:

```sh
swift build --build-system native --swift-sdk swift-6.4.3-RELEASE_wasm -c release --product Demo \
    -Xswiftc -Xclang-linker -Xswiftc -mexec-model=reactor -Xlinker --export=lava_start -Xlinker --export=lava_frame -Xlinker --strip-all
cd .. && swift build --package-path lavaui-guest/host --build-system native -c release \
    --scratch-path .build/lavaui-guest-host
.build/lavaui-guest-host/release/LavaUIHost lavaui-guest/.build/wasm32-unknown-wasip1/release/Demo.wasm
```

The host depends on the main package by path, for `LavaGuestHost` and
LavaUI, so its first build compiles the engine.

## How

The sources are the repository's, symlinked: `Sources/LavaUI` links 88 of
LavaUI's files, and `CYoga`, `LavaText` and `LavaMenu` link whole targets.
A build here compiles exactly what the editor compiles. What a guest cannot
build is left out or replaced, and that list is the seam.

**No C++ interop.** Swift 6.4.3's WASI SDK cannot import any C++ header
into Swift. Its libc++ and wasi-libc module maps form a cycle
(`SwiftWASILibc → std_inttypes_h → SwiftWASILibc`), reproduced with a
one-struct header and not fixed by `-fbuiltin-headers-in-system-modules`.
LavaUI needs C++ only for the engine's draw-command structs, so
`Sources/CxxCanvas` declares them in Swift: the same fields in the same
order with the same defaults, checked against the header's `static_assert`
sizes. Yoga is C++ behind a C API and compiles in its own target, without
exceptions; WASI has no exception runtime, and Yoga's fatal assertion
aborts instead.

**Stand-ins for the engine.** Each keeps the name LavaUI uses, so LavaUI's
files compile unchanged:

| Stand-in | For | Answered by |
| --- | --- | --- |
| `CxxCanvas.canvas.Font` | FreeType and HarfBuzz behind `UIFont` | the host: `font_load`, `font_measure`, `font_shape`, `font_wrap` |
| `CxxStdlib.std.string` | the one libc++ type `Font.swift` passes | a Swift `String` |
| `Editor` (`GuestEditor.swift`) | the engine and window | its own frame buffers; frames go to `frame_submit`, fonts and images to `resource_register_*` |
| `Trace` | Tracy | nothing |
| `LavaResources` | the bundle | a host path (`/lavaui`), since a guest has no filesystem |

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

Checked headless under a test compositor, in both rendering modes — the
compositor's renderer (`LAVA_CLIENT=1`) and the editor's own: the demo
draws in the editor's monospace face, its title in the SemiBold it
registered, and ✓ ✗ from Noto Sans Symbols 2 through the fallback chain.

Not yet:

- **Input.** The guest's `Editor` drops input; nothing is delivered.
- **The document.** The view does not read the tab it previews.
- **Bounds on the guest.** A guest that loops forever holds its queue,
  and its memory is WasmKit's default. The core prototype's fuel and epoch
  deadlines are what bound it there.
- **Faces outside the roots.** An editor face in `~/.local/share/fonts` is
  not offered, and the guest falls back to its own; slot 0 is then drawn
  in a face it did not lay out with.
- **`-D_Bool=bool`.** Every C++-interop target that imports
  `LavaGuestRuntime` needs it (`wasmKitUnderCxx`): WasmKit's C header is
  loaded for clients too, as C++.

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

- **Input** into the guest, and the document to the view (see In the
  editor), then bounds on a guest's time and memory.
- **From spike to targets.** The stand-ins become a real target, with LavaUI
  split into a part with no engine and the engine's part, instead of
  symlinks and a file list here.
