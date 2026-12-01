# LavaUI in a WASI guest

The first step of [ADR 002](../docs/adr-002-wasm-view-layout.md): LavaUI's
own sources, built for `wasm32-unknown-wasip1`, lay out a view with Yoga
and record it into a draw list inside the guest. The editor's validator for
extension frames accepts that frame.

```text
host: font_load /lavaui/fonts/Figtree-Regular.ttf at 14.0 px → face 0
demo: 6 commands, 80 glyphs, the editor's validator accepts the frame
host: frame of 6 commands and 80 glyphs
  rect        x    0.0 y    0.0 w  320.0 h  120.0 color fff2f7f7
  text        at   12.0,   25.0  "ParserTests"
  text        at  206.0,   25.0  "2 of 3 passed"
  text        at   24.0,   49.0  "✓ testParsesEmpty"
  text        at   24.0,   73.0  "✓ testParsesNested"
  text        at   24.0,   97.0  "✗ testRejectsTrailing"
host: lava_start returned 0 in 69 ms
```

The view is a `VStack` of an `HStack` (a title, a `Spacer`, a count) and a
`ForEach` of `Text` rows, padded and given a background
(`Sources/Demo/Demo.swift`). The layout is right: 12 px padding, the count
pushed to the right edge (it ends at 308 = 320 − 12), rows 24 px apart
(an 18 px line and 6 px spacing), and rows indented 12 + 12 px.

## Build and run

From this directory, with Swift 6.4.3 and its WASM SDK:

```sh
swift build --build-system native --swift-sdk swift-6.4.3-RELEASE_wasm -c release --product Demo \
    -Xswiftc -Xclang-linker -Xswiftc -mexec-model=reactor -Xlinker --export=lava_start -Xlinker --strip-all
cd .. && swift build --package-path lavaui-guest/host --build-system native -c release \
    --scratch-path .build/lavaui-guest-host --cache-path .build/swift-cache --force-resolved-versions
.build/lavaui-guest-host/release/LavaUIHost lavaui-guest/.build/wasm32-unknown-wasip1/release/Demo.wasm
```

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
(`lava_ui_v1`). The host here (`host/`) answers fonts with stand-in metrics:
every character is 0.56 em wide and its glyph id is its scalar value. That
is why the frame above reads back as text. The editor will answer with its
own FreeType and HarfBuzz, so a guest's measurements are the ones its
replay draws.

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

- **Real fonts.** The editor as host: `UIFont` natively behind the
  `lava_ui_v1` font calls, and a font map so a frame can use more than the
  viewport's face (the embedded-frame format takes slot 0 only).
- **Replay.** The frame into `EmbeddedPreview` in both rendering modes, and
  input coming the other way, which the guest `Editor` drops today.
- **From spike to targets.** The stand-ins become a real target, with LavaUI
  split into a part with no engine and the engine's part, instead of
  symlinks and a file list here.
