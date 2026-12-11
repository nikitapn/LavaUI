# WASM guests and extension runtimes

Start with [LavaUIGuest](../../Sources/LavaUIGuest),
[LavaModelGuest](../../Sources/LavaModelGuest), and the [extension authoring guide](../lavaeditor-extensions.md).
Run [scripts/test-wasm-guest.sh](../../scripts/test-wasm-guest.sh) after changing portable framework or guest code.

## WasmKit is prebuilt in release, for debug builds too

Extension guests run in WasmKit, an interpreter, and at `-Onone` it is about
fifty times slower: the parity demo's frames took 135–385 ms in a debug build
against 2–10 ms in release, and SwiftTestRunner's view, with 1,855 tests, was
stopped at its deadline. SwiftPM cannot optimise one dependency inside a debug
build — an `-O` unsafe flag on WasmKit's targets halves it at best, and the
rest needs whole-module optimisation, which a debug build's per-file outputs
refuse. So [`scripts/prebuild-wasmkit.sh`](../../scripts/prebuild-wasmkit.sh) builds WasmKit once, in release, as
one static archive ([`third-party/wasmkit-prebuilt`](../../third-party/wasmkit-prebuilt), the version `Package.swift`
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

## SDK and host wiring

### Guest SDKs and language servers

Main-package targets: [`Sources/CLavaUIHost`](../../Sources/CLavaUIHost) (`lava_ui_v1` C import ABI),
[`Sources/LavaGuestCanvas`](../../Sources/LavaGuestCanvas) (WASI Swift draw-command structs & font/string stand-ins,
layout-tested against `CxxCanvas` in `DrawListWireValueTests`), [`Sources/LavaUIResources`](../../Sources/LavaUIResources)
(bundled fonts separated so `LavaUI` has no `Bundle.module` / Foundation on WASI),
[`Sources/LavaUI`](../../Sources/LavaUI) (engine-free core plus `Native/` and `Guest/`), [`Sources/LavaBinaryCoding`](../../Sources/LavaBinaryCoding)
(stdlib-only binary Codable + `JSONValue`), [`Sources/LavaUIGuest`](../../Sources/LavaUIGuest) (`GuestApp`, `GuestChannel`,
`HostDocument`, `HostFonts`, re-exporting `LavaUI` and `LavaBinaryCoding`),
[`Sources/CLavaModelHost`](../../Sources/CLavaModelHost) (`lava_model_v1`), [`Sources/LavaModelGuest`](../../Sources/LavaModelGuest) (`ModelHostExecutor`,
`HostProcess`, `ModelChannel`), and [`Sources/LavaJSONRPC`](../../Sources/LavaJSONRPC) (stdlib-only JSON-RPC 2.0 for a model
speaking a protocol such as LSP: `MessageFramer`, `RPCMessage`, and the `RPCConnection` actor
routing requests to typed `RPCHandlers` — notifications in order, requests concurrent and
cancellable by `$/cancelRequest`; re-exported by LavaModelGuest; `JSONValue` writing and
`JSONValueEncoder`/`Decoder` are in LavaBinaryCoding), and [`Sources/LavaLanguageServer`](../../Sources/LavaLanguageServer) on top
of it (a model as a language server: the LSP types, `TextDocument` with UTF-8 ↔ UTF-8/UTF-16
position conversion and incremental changes, and the `LanguageServer` actor doing initialize,
sync and lifecycle so an extension supplies only `Features` closures — hover, definition,
completion, semantic tokens as byte ranges, diagnostics re-run and published per change.
Opt-in, not re-exported: its `Codable` conformances cost every linking binary ~219 KB.
[`Tests/LavaLanguageServerInteropTests`](../../Tests/LavaLanguageServerInteropTests) runs the editor's real `LSPClient` against it in one
process through a `WorkspaceProcesses` that hands the bytes over). The editor connects to
`"server": "model"` language servers via `ModelLanguageServerProcesses` →
`ModelCommands.openLanguageServer` carrying `Content-Length`-framed bytes over
`EditorInvocation.languageServer` / `ModelNotice.languageServerOutput`
(`LanguageServer.serveEditor` in the guest SDK; tested in `ExtensionLanguageServerTests`
including against the real compiled [`Examples/GLSL`](../../Examples/GLSL), [`Examples/GN`](../../Examples/GN), [`Examples/Meson`](../../Examples/Meson) and
[`Examples/CMake`](../../Examples/CMake) model.wasm).

### Parity harness and reference extensions

[`tools/wasm-guest-parity`](../../tools/wasm-guest-parity) is the side-by-side WASI-vs-native
parity harness (`./scripts/test-wasm-guest.sh` builds it, checks binary size, and runs the
differential check); [`docs/adr/`](../adr) holds ADRs 001–004; [`Examples/JSONOverview`](../../Examples/JSONOverview) and
[`Examples/SwiftTestRunner`](../../Examples/SwiftTestRunner) are the reference WASM extensions; [`Examples/GLSL`](../../Examples/GLSL) (glslangValidator
problems + Explorer badges, plus a `LavaLanguageServer` for built-in hover, go-to-definition
for functions/structs/macros/`#include`s, and semantic tokens) [`Examples/GN`](../../Examples/GN) (a language server
for GN build files over a stdlib-only `GNCore`: `$var` in strings, hover with build arguments'
comments, labels, imports and templates to their definitions, completion, bracket and import
problems) [`Examples/Meson`](../../Examples/Meson) (the same for meson.build, with variables followed through `subdir`
into the files that ran first and options from `meson.options`; without it `meson.build` falls
back to Python), [`Examples/CMake`](../../Examples/CMake) (the same for CMakeLists.txt and .cmake, following CMake's
scoping: `include` shares a scope, `add_subdirectory` inherits it at the call, functions,
targets and cache entries are global) and [`Examples/TextCommands`](../../Examples/TextCommands) are model-only ones.

### Host and editor integration

The editor's side is [`Sources/LavaGuestHost`](../../Sources/LavaGuestHost) (`GuestFonts`, `GuestImages`),
`EmbeddedDrawFrame(imageIDs:fontIDs:)` / `drawEmbedded(fonts:images:)`,
[`Sources/LavaGuestRuntime`](../../Sources/LavaGuestRuntime) (`ViewGuest`, WasmKit) and engine-free [`Sources/LavaModelRuntime`](../../Sources/LavaModelRuntime)
(`ModelGuest`, WasmKit — shared with headless `LavaEditorHost` via `RemoteExtensions`). A
`viewSurface` extension (`view.wasm` + optional `model.wasm`) opens as a tab or side-by-side
pane through [`GuestViewPreview.swift`](../../Sources/LavaEditorApp/GuestViewPreview.swift), [`WorkspaceExtensions.swift`](../../Sources/LavaEditorApp/WorkspaceExtensions.swift). A
`sidebarView` is the same module as a view of the sidebar: an icon in the activity bar after
the editor's own (the manifest's `icon`, SVG path data in a 24-unit box), no document, one
guest per window kept running while another view is shown, restarted when the folder changes or
the extension reloads, and the Explorer again when it is uninstalled
([`Sources/LavaEditorApp/ExtensionSidebar.swift`](../../Sources/LavaEditorApp/ExtensionSidebar.swift), `SidebarView.extensionView`; the saved session
keeps `ext:<extension>/<command>`). SwiftTestRunner's "Testing" is one.

A `sidebarSection`
(`"container": "explorer"` or `"sourceControl"`) is rows, not a view: the model answers
`sectionChildren` (rows under a row, or the top) and `sectionAction` (a row's button or menu
entry) with `SectionItem`s — label, description, tone, badge, SVG icon, a file to open
(confined to the folder by the editor), actions — and the editor draws them as its own rows in
a `SectionStack` section after the panel's own ([`Sources/LavaEditorApp/ExtensionSection.swift`](../../Sources/LavaEditorApp/ExtensionSection.swift),
types in [`Sources/LavaExtensionProtocol/SidebarSection.swift`](../../Sources/LavaExtensionProtocol/SidebarSection.swift)). Rows are asked for when shown,
when opened, after an action, from the header's refresh button, and when the model sends
`ModelNotice.sectionChanged` on its channel (`EditorCommands.sectionChanged` in the guest SDK)
— the channel a commands model had and nothing listened to, so no ABI change; `ModelCommands`
decodes it, and a reset after the first is a restarted model, which re-asks everything.
TextCommands' TODOs (Explorer) and Branches (Source Control) are examples.

A `fileDecorations`
extension marks the Explorer's own rows: the model answers `decorations` with `FileDecoration`s
(path, tone, a badge of up to two characters, tooltip, whether folders above take the tone),
merged across providers by `ProjectDecorations` in LavaProjectCore (tested; beside
`GitDecorations`, not in it) and drawn with an extension's tone over git's colour and its
badges before git's letter. Asked when a folder opens, on every `ProjectSession.refreshStatus`
request (`onRefresh`, before the repository check, so non-git folders too — the folder watch,
so saves and builds), on `ModelNotice.decorationsChanged` (`EditorCommands.decorationsChanged`)
and after a reload; one question per provider in flight, a second one queued
([`Sources/LavaEditorApp/ExtensionDecorations.swift`](../../Sources/LavaEditorApp/ExtensionDecorations.swift)). TextCommands' TODO Marks is one.

A manifest can also declare **languages** (`languages`: id, title, file extensions or names,
comment markers, keywords, lowercase types, built-ins, brace indentation) — an Emacs-style
mode: files it takes are no longer plain text, are coloured by `CodeLexer` over that table, and
commands match them by id ([`Sources/LavaEditorApp/DeclaredLanguage.swift`](../../Sources/LavaEditorApp/DeclaredLanguage.swift); `Language` is a
struct with the editor's own as static members, and a declared language takes only what
`Language.of` would call plain; installed by `ExtensionCatalog.discover`). [`Examples/GLSL`](../../Examples/GLSL)
declares GLSL and provides its language server (`hover`, `definition`, `semanticTokens`).

### Embedded drawing, reload and logs

The view is kept between frames, and takes input, in an `EmbeddedWindow`
([`Sources/LavaUI/EmbeddedWindow.swift`](../../Sources/LavaUI/EmbeddedWindow.swift), tested): `LavaWindow`'s input path without the window,
drawing flat embedded frames — wheel moves the producer's own offset, hover/press tints draw
into the frame (`DrawList.flatHoverTint`). A guest draws in the editor's `Theme`, handed over
as `ThemeWire` bytes. What a view or model prints (WASI stdout/stderr through `GuestOutput`,
non-blocking pipes drained after each call; `lava_model_log`; over the host as
`ExtensionEventKind.log`) and why one stopped go to the panel's EXTENSIONS view
(`ExtensionLog`, View → Extension Log), not the editor's stderr: 2,000 lines kept per
extension, a filter by extension, and each extension's lines also in
`$XDG_STATE_HOME/lavaeditor/logs/extensions/<id>.log` (`ExtensionLogFiles`, rotated at 2 MiB;
the editor's own notes in `logs/extensions.log`). The extensions folder is watched
(`EditorSession+ExtensionReload.swift`): a changed `.wasm` or manifest reloads the catalog and
restarts that extension's open views, so install a module being developed as a symlink into its
build output — the link's target folder is watched too. A model's files
(`file_read`/`file_write`/`file_list`, confined by `WorkspaceScope`) are answered on its own
machine and its editor requests (`open_file`, `show_notice`) by the editor showing its view —
ADR 004, "What a model may ask, and of whom"; the editor side is
`EditorSession+ExtensionActions.swift`. `command`, `selectionEdit` and `documentActions` can be
served by a `model.wasm` with no `library` (`ModelCommands`, one instance per extension for the
session; `invoke`/`invocation_reply` carrying `LavaExtensionProtocol` types; ADR 004, "Commands
on a model"); [`Examples/TextCommands`](../../Examples/TextCommands) is one. A C++-interop target importing `LavaGuestRuntime`
or `LavaModelRuntime` needs `wasmKitUnderCxx`
