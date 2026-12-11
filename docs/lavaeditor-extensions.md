# Writing LavaEditor extensions

An extension adds commands, previews, sidebar views, rows in the Explorer
and Source Control, and marks on files to LavaEditor. It is a folder with a
manifest and one or two WebAssembly modules written in Swift. They run
inside the editor, or beside the folder on the remote host when the folder
is remote, with no change to the extension.

This page is for extension authors. Why it is built this way is in the
ADRs: [001](adr/adr-001-runtime.md) (the runtime),
[003](adr/adr-003-swift-guests.md) (Swift guests) and
[004](adr/adr-004-extension-view-model.md) (views, models and remote
folders).

## The two modules

| Module | Runs | Does | SDK |
|---|---|---|---|
| `model.wasm` | in the editor, or on the remote host for a remote folder | answers the editor's requests; reads and writes the folder's files; starts processes | `LavaModelGuest` |
| `view.wasm` | always in the editor | a LavaUI view drawn in a tab or in the sidebar | `LavaUIGuest` |

Most extensions need only a model. A model answers questions with data,
and the editor draws the answer with its own widgets: menu commands, edits,
problems, gutter buttons, sidebar rows, file colours and badges. Write a
view only when the extension needs to draw something of its own, such as a
test runner's tree or a document overview.

A view and a model in one extension are a pair. The view handles input and
drawing, the model holds the state and does the work, and they talk over
one channel (see [A view with a model](#a-view-with-a-model)).

## What an extension can add

Each entry in the manifest's `commands` has a `kind`:

| Kind | What the user sees | Served by |
|---|---|---|
| `command` | an item in the Extensions menu and the command palette (Alt+X) | model |
| `selectionEdit` | a menu item that replaces the selection | model |
| `documentActions` | buttons in the gutter, hint lines above lines, problems, all refreshed when typing pauses | model |
| `sidebarSection` | rows in a folding section of the Explorer or Source Control | model |
| `fileDecorations` | colours, badges and tooltips on the Explorer's own rows | model |
| `viewSurface` | a preview tab or a side pane for a matching document (tab menu → Open Preview) | view, optionally with a model |
| `sidebarView` | an icon in the activity bar that opens a view of the sidebar | view, optionally with a model |
| `sidebarContainer` | an icon in the activity bar that opens a view of the extension's own sections, drawn by the editor | model (its sections) |

## The folder

```text
~/.local/share/lavaeditor/extensions/      ($XDG_DATA_HOME/lavaeditor/extensions)
  my.extension/
    extension.json
    model.wasm
    view.wasm         (only with a view)
```

The editor reads every folder there at startup. It watches the folder
too: a changed manifest or `.wasm` reloads that extension and restarts its
open views, and Extensions → Reload Extensions does the same by hand.
Files may be symbolic links, which is how to develop one (see
[The development loop](#the-development-loop)).

Extensions are read only from the user's data folder, never from the
folder being edited. Opening a repository cannot install code.

### Managing them

Extensions → Manage Extensions… (Ctrl+Shift+X, or the palette) lists every
installed extension as a card: its icon, name, version, publisher, the
description, what it adds (worked out from the manifest), and why it is
broken if it is. From a card:

- **On / Off**, everywhere, or **in this workspace** only. A workspace's
  choice wins over the global one, and *Use global setting* drops it. The
  workspace is the window's workspace file, else its folder; a remote
  folder is its own workspace, apart from the same path on this machine.
  A window with no folder has only the global choice.
- **Uninstall** moves the folder to the Trash. An extension installed as
  a link (the development loop) loses only the link; its build folder is
  untouched.
- **Log** shows its lines in the Extension Log, **Folder** opens its folder.

The choices are kept in `~/.config/LavaEditor/editor-extensions.json`
(`$XDG_CONFIG_HOME`), beside `editor.json`, and every open window follows
a change. Never in a folder's `.lava/settings.json`: a repository must not
be able to turn on an extension its user turned off. An extension that is
off is not loaded at all: no commands, languages, language servers or
views, and nothing it claims (a file suffix, a server name) stands in
another's way.

## The manifest

```json
{
  "schemaVersion": 1,
  "id": "examples.text-commands",
  "name": "Text Commands",
  "description": "Sort lines, format JSON, and list TODOs.",
  "version": "1.0.0",
  "publisher": "Examples",
  "email": "examples@example.com",
  "icon": "icon.svg",
  "model": "model.wasm",
  "commands": [
    { "id": "sort-lines", "title": "Sort Lines", "kind": "command", "shortcut": "Ctrl+Alt+S" },
    { "id": "format-json", "title": "Format JSON", "kind": "selectionEdit", "languages": ["json"] },
    { "id": "todos", "title": "TODOs", "kind": "sidebarSection", "container": "explorer" },
    { "id": "todo-marks", "title": "TODO Marks", "kind": "fileDecorations" }
  ]
}
```

| Field | Meaning |
|---|---|
| `schemaVersion` | `1`. |
| `id` | The extension's id: lowercase letters, digits, `-`, `.` and `_`. Unique among installed extensions. |
| `name` | What the extension manager calls it. The `id` when absent. |
| `description` | A sentence or two for its card, up to 1024 bytes; the manager's search reads it. |
| `version` | Free text for now, `"1.2.0"`: nothing compares versions yet. |
| `publisher` | Who made it. |
| `email` | The publisher's address, shown beside the name: `name@example.com`. |
| `icon` | A `.png` or `.svg` file in the extension's folder, about 128 px square, for its card. Not the commands' `icon`, which is SVG path data for the activity bar. Without one the card shows the name's first letter. |
| `model` | The model's file name, ending in `.wasm`. Required for every kind a model serves. |
| `view` | The view's file name, ending in `.wasm`. Required for `viewSurface` and `sidebarView`. |
| `commands` | The entries below. May be left out by an extension that only declares languages or language servers. |
| `languages` | Languages it declares, see [Languages](#languages). |
| `languageServers` | Language servers it provides (native `"command"` or `"server": "model"`). |
| `settings` | Settings its model reads, see [Settings](#settings). Needs a `model`. |
| `configuresServers` | Language servers its model may configure for the open folder with `ModelEditor.configureServer`, whoever provides them: `["clangd"]`. Needs a `model`. |

Each command:

| Field | Meaning |
|---|---|
| `id` | Unique within the extension, with the same characters as the extension id. It is what the model sees in each request. |
| `title` | The menu item, the palette row, the section header, the sidebar view's name. |
| `kind` | One of the kinds above. |
| `languages` | Editor language ids it applies to: `swift`, `json`, `plain`, …. `plain` includes untitled buffers. |
| `fileExtensions` | File name suffixes without the dot, case-insensitive. Either selector matching is enough; with neither, the command applies everywhere. |
| `shortcut` | `command` and `selectionEdit` only. Written as the palette shows shortcuts, such as `"Ctrl+Alt+J"`. A printable key needs Ctrl, Alt or Super. A shortcut the editor already uses stays the editor's, and Reload Extensions says so. |
| `icon` | `sidebarView` and `sidebarContainer` only. SVG path data in a 24-unit box, stroked like [Lucide](https://lucide.dev) icons: one string, or up to 16. Without it the view gets a generic glyph. |
| `container` | `sidebarSection` only, and required: `"explorer"`, `"sourceControl"`, or the `id` of a `sidebarContainer` of the same extension, whose view then holds it. |

A manifest that breaks any of these is skipped, and the reason is in the
Extension Log (View → Extension Log) and on its card in the extension
manager, which still offers to uninstall it.

## Languages

An extension can declare a language, the way an Emacs package adds a
major mode. Files with its extensions stop being plain text: the status bar
names the language, the editor colours and indents them, commands can match
them with `"languages": ["<id>"]`, and `editor.languages.<id>` settings
apply. No module is needed; it is all in the manifest.

```json
"languages": [{
  "id": "glsl",
  "title": "GLSL",
  "fileExtensions": ["glsl", "vert", "frag"],
  "lineComment": "//",
  "blockComment": ["/*", "*/"],
  "preprocessor": true,
  "keywords": ["uniform", "layout", "if", "return"],
  "types": ["vec4", "mat4", "sampler2D"],
  "builtinFunctions": ["texture", "mix"],
  "builtinVariables": ["gl_Position"],
  "indentation": "braces"
}]
```

| Field | Meaning |
|---|---|
| `id` | Lowercase letters, digits, `-`, `.` and `_`, and not one of the editor's own (`swift`, `c`, `python`, …). |
| `title` | What the status bar calls it. |
| `fileExtensions`, `fileNames` | The files it takes, case-insensitive; at least one. |
| `lineComment`, `blockComment` | Comment markers; a block comment is coloured on every line it spans. `nestedComments` for a language whose block comments nest. |
| `strings` | `[{"open": "\"", "close": "\"", "multiline": false, "escapes": true}]`. Default: `"…"` and `'…'` with backslash escapes. |
| `preprocessor` | A `#` first on a line colours the directive. |
| `keywords`, `types`, `builtinFunctions`, `builtinVariables` | Words, coloured as the theme colours `keyword`, `type`, `function.builtin` and `variable.builtin`. At most 5,000 together. |
| `capitalizedAreTypes` | Colour every capitalised word as a type. Off unless set. |
| `wordCharacters` | Characters that continue a word, as one string. CMake's `"/.-+"` reads `include/a.hpp` as one word, so the `include` in it is not coloured as the command. |
| `indentation` | `"braces"` (indent after `{`, outdent at `}`) or `"inherit"` (keep the line's), the default. |

The editor keeps its own languages: a declared language takes only files
the editor would open as plain text. When two extensions claim one suffix,
the first installed keeps it and the Extension Log says which lost.
Colouring is the editor's table-driven lexer (`CodeLexer`); grammars and
semantic colouring from a model are not part of this yet.

## Writing a model

A model is a Swift executable target built for WASI. Its `lava_start`
starts the SDK and answers requests:

```swift
import LavaModelGuest

@_cdecl("lava_start")
func start() {
    ModelHost.start {
        await EditorCommands.serve { invocation in
            switch invocation {
            case .command("sort-lines", let context):
                return sortLines(context)
            case .selectionEdit("format-json", let selection):
                return format(selection)
            default:
                return InvocationResult(error: "\(invocation.commandID) is not something this model does.")
            }
        }
    }
}
```

`EditorCommands.serve` runs each request in a task of its own, so a slow
one does not hold up the next, and its return value is the answer. A
thrown error becomes the answer's `error`. The editor starts one instance
of the model per extension for these requests and keeps it for the
session, so state kept in globals survives between requests. If the model
crashes or traps, it is started again on the next request.

The model is single-threaded: Swift for WASI has no threads. `async` and
`await` still work. The SDK runs a host-driven executor, so a model can
await a file, a process's output, or `Task.sleep` without blocking
anything else.

The request and answer types are in `LavaExtensionProtocol`, which the SDK
re-exports. Every text offset in them is a **UTF-8 byte offset**, never a
character count, so a model can slice text without walking characters.

### Requests and answers

`EditorInvocation` is the request; `InvocationResult` is the answer. Which
fields of the answer count depends on the request:

| Request | When | Answer |
|---|---|---|
| `.command(commandID, context: CommandContext)` | the user runs it | `edits`, `diagnostics`, `message` |
| `.selectionEdit(commandID, selection: SelectionSnapshot)` | the user runs it with a selection | `edits` inside the selection |
| `.discoverActions(commandID, document: ActionDocument)` | a matching document opens, and each time typing pauses | `lineActions`, and `diagnostics` (nil leaves the last ones) |
| `.runAction(commandID, document:, actionID:)` | the user clicks a gutter button or a hint | `message` |
| `.sectionChildren(commandID, parentID:, context: SectionContext)` | a section is shown, a row is opened, or the section is refreshed | `sectionItems`, or `error` to show in place of the rows |
| `.sectionAction(commandID, itemID:, actionID:, context:)` | a row's button or menu entry | `message`; the section's rows are asked for again after |
| `.decorations(commandID, context: SectionContext)` | a folder opens, files change, or the model says so | `fileDecorations`, replacing the last answer |

`error`, when set, is shown instead of everything else.

**Edits** (`TextEdit`: `start`, `end`, `text`) are byte ranges of the
whole document, in order and not overlapping. The editor applies a batch
as one undo step, and only if the document has not changed since the
request. Otherwise it drops the whole batch rather than guess. A
`selectionEdit`'s ranges must lie inside the selection, and the result
may be at most 8 MiB. `TextEdit.apply(_:to:)` performs the same checks the
editor does, for tests.

**`CommandContext`** is the tab in front: `path` (empty if never saved),
`language`, `projectRoot`, the whole `text` with unsaved edits,
`selectionStart`, `selectionEnd` and `caret`. `hasDocument` is false for a
preview, a terminal, or a document over 8 MiB; the other fields are then
empty. `selectedText` and `selectedLines` cover the usual arithmetic.

**Problems** (`FileDiagnostics`: a path and a list of `Diagnostic`) go to
the Problems panel (Ctrl+Shift+M) and are underlined in the editor. Lines
are zero-based, and columns are zero-based UTF-8 bytes within their line.
Each answer replaces what this command said before about that file, and
an empty list clears it.

**Line actions** (`LineAction`: a zero-based `line`, an `id`,
`gutterPlay` for a ▶ button, and `hint` for clickable text above the
line) are the code-lens pattern: the Swift Test Runner's "Run test" is one.
Discovery runs often, so keep it to a scan of the text and leave real work
to `runAction`.

**Language servers** (`languageServers` in `extension.json`) route hover,
go-to-definition, completion, semantic tokens and published diagnostics
through the editor's own LSP client. Each entry names `name`, `languages`,
optional `rootMarkers`, `initializationOptions` and `settings`, and either
a native `"command": [...]` (run on the workspace's machine) or
`"server": "model"` (served by `model.wasm` via `LavaLanguageServer` and
`LanguageServer.serveEditor`). Entries merge after the user's `lsp.servers`,
so `editor.json` always wins on a name clash (including `enabled: false`).

**Configuring a server at run time.** A model can point a server at what
it knows and the settings files do not — a build extension that lets the
user pick a build folder tells clangd where that folder's compile database
is:

```swift
ModelEditor.configureServer("clangd", ServerOverlay(
    arguments: ["--compile-commands-dir=out/debug", "--query-driver=/usr/bin/g++*"]))
```

The manifest must name the server in `configuresServers`; otherwise the
editor refuses and says so in the Extension Log. The overlay is applied
after the user's and the folder's settings: `arguments` are appended to the
command, `initializationOptions` and `settings` merge over the server's
(objects key by key, anything else replaced). A change to `arguments` or
`initializationOptions` restarts the server; a change to `settings` alone is
sent to it (`workspace/didChangeConfiguration`), so it keeps its index. A
server the user disabled stays disabled. An overlay is not written to any
file: it lasts while the folder is open and until Reload Extensions, so a
model sets it again when it starts. `nil` takes it away. A
`--compile-commands-dir` argument also counts in choosing the server: the
files its database lists go to that server, though the database is in a
build folder beside the sources rather than above them.

**Asking the user.** A model can ask the user to pick from a list, or to
type a line, in the editor's palette, and wait for the answer:

```swift
let config = await ModelEditor.pick(configs.map { PickItem(id: $0, label: $0, description: "out.\($0)") },
                                    title: "Configuration", placeholder: "Pick a build")
let target = await ModelEditor.input(title: "Target", value: lastTarget)
```

Typing narrows a pick as it narrows commands; the answer is the row's
`id`, or the text, or nil when the user pressed Escape. A model may ask
only while it answers something the user did — a command, a line action,
a section's action — or within two seconds of one, or of a message from
its view. A question nobody asked for is refused: nil at once, and a line
in the Extension Log. One question is open at a time. The time the user
spends answering does not count against the request's deadline: a
command that asks waits as long as the user does, and has its whole
deadline again after.

While it answers any request, a model may also ask the editor to open a
file (`ModelEditor.openFile(path, line:, column:)`) or show a notice
(`ModelEditor.showNotice`).

### Settings

An extension declares its settings in the manifest, and the user sets them
in the files the editor's own settings live in — `editor.json`, and the
folder's `.lava/settings.json` — under the extension's id:

```json
"settings": [
  { "key": "config", "type": "string", "title": "Build configuration", "scope": "folder" },
  { "key": "jobs", "type": "number", "default": 8 },
  { "key": "includeDirs", "type": "array", "default": [] }
]
```

```json
// .lava/settings.json
{ "extensions": { "my.extension": { "config": "debug" } } }
```

| Field | Meaning |
|---|---|
| `key` | Letters, digits, `-` and `_`; once each. |
| `type` | `string`, `number`, `boolean`, `array` or `object`. |
| `default` | Its value when no file sets it, of that type; `null` without one. |
| `scope` | `user` or `folder`: the only file that may set it. Without it either may, and the folder's wins. |
| `title`, `description` | What it is, for people reading the manifest. |

The editor resolves them as it resolves its own: the folder's file over
the user's over the default. A value of the wrong type, or in a file its
scope does not allow, is passed over, and the notice bar names its file
and line, as it does for the editor's own settings.

A model reads them with `ModelSettings`. The editor sends every model of
the extension its settings when it starts — the commands model and each
view's, local or on the remote host — and again whenever a file changes
one:

```swift
await ModelSettings.ready()                      // the first delivery
let config = ModelSettings.value("config").string
let jobs = try ModelSettings.decode("jobs", as: Int.self)
for await changed in ModelSettings.changes() where changed.contains("config") { reload() }
```

`ModelSettings.set(key, value, in: .folder)` (or `.user`) writes one, and
`nil` removes it. The editor checks the key, the type and the scope,
writes the file, and the new value comes back as a change. Like the
editor's own settings writes, it rewrites the file as sorted JSON, without
its comments. Refusals are in the Extension Log.

### Sections

A `sidebarSection` puts rows under a header in the Explorer or Source
Control, after the panel's own list. The editor draws them like its own
rows, with the same fonts, hover, folding and right-click menu. The model
only describes them. A section is data, not a view: a row is a
`SectionItem`.

| Field | Meaning |
|---|---|
| `id` | Unique in the section and **stable**: it keeps a row open and selected across a refresh. |
| `label`, `description`, `tooltip` | The text, quieter text after it, and the tooltip. |
| `icon` | SVG path data in a 24-unit box, like a manifest icon. |
| `tone` | `normal`, `dim`, `added`, `modified`, `deleted`, `conflicted`, `error`, `warning` or `info`: names, not colours, so the theme picks the shade git's marks use. |
| `badge` | A short pill at the row's end: `"3"`, `"M"`. |
| `hasChildren`, `startsExpanded` | Whether the row opens; its rows are asked for with its `id` as `parentID`. |
| `openPath`, `openLine`, `openColumn` | A file to open on click, with a one-based line and column, or 0. The path must be inside the open folder. |
| `actions` | `SectionAction`s: each is an entry in the row's menu, and also a button on the row when it has an `icon`. |

`SectionContext` gives what the section usually needs without asking back:
the project root, the selected paths (the Explorer's row or Source
Control's changes), and the document in front.

The editor asks for rows when the section is shown, when a row opens,
after an action, and from the header's refresh button. A model that learns
of a change on its own, such as a process exiting or a timer firing, calls
`EditorCommands.sectionChanged(commandID, itemID:)`. With `itemID` nil it
refreshes the whole section and every open row.

### File decorations

A `fileDecorations` provider marks the Explorer's own rows. Each
`FileDecoration` has a `path` (absolute, or relative to the project root;
a folder's path marks the folder), a `tone`, a `badge` of one or two
characters, a `tooltip`, and `propagates`, which lets the folders above
take the tone. That is how a language-server extension colours a folder
that contains an error.

Several providers may mark one file. The file takes the loudest tone (an
error outranks a warning, which outranks a change), every badge, and every
tooltip. An extension's tone is drawn over git's colour, and its badges
come before git's letter.

The editor asks when a folder opens, whenever files in it change (saves,
checkouts, builds), and after a reload. It sends one request per provider
at a time; a second one arriving meanwhile is sent after the first is
answered. A model whose marks change for another reason, such as
diagnostics arriving from a server it runs, calls
`EditorCommands.decorationsChanged(commandID)`.

### What a model can reach

| API | What it does |
|---|---|
| `ModelHost.workspaceRoot` | The open folder, on the model's machine. |
| `HostFiles.read`, `readText`, `write`, `list` | The folder's files on disk. Not the editor's unsaved edits; those come in the request. Paths are absolute or relative to the root, and must stay inside it once links are followed. Writes are atomic. A whole read or a write is at most 16 MiB. |
| `HostFiles.watch` | Changes to files and folders in the workspace, as `HostWatch.changes`: batches of `FileChange` (`created`, `modified`, `deleted`, `overflow`), each `latency` (200 ms) after its first change. A folder is watched one level deep, or every level with `recursive: true`; `matching` filters names with `fnmatch` patterns such as `"*.json"`. A file is watched through its folder, so a build that renames a new file over it reports `modified`, and a file not made yet can be watched while its folder exists. A file being written reports when it is closed. Call `stop()` when done: a watch runs until then. |
| `HostFiles.readJSON`, `JSONStreamParser` | JSON files of any size, as events (`LavaJSONStream`, re-exported by the SDK): `beginObject`, `key`, `string`, … each with its nesting depth. The handler returns `.skip` to pass over a member or container without decoding its strings, or `.collect` to get it whole as one `JSONValue` — the entries of a large list, one at a time. `readJSON` reads through `chunks`, so each piece is parsed in a call of its own and stays within the call deadline; the guest interpreter parses about 8 MB a second. |
| `HostFiles.stat`, `listWithStatus` | A file's `FileStatus` — kind, size, modification time, and an `identity` that changes when the file is replaced — without reading it; a folder's entries with theirs in one request. What to check before reading a file again. |
| `HostFiles.read(_:offset:length:expecting:)`, `chunks` | Files of any size, in pieces of at most 16 MiB. `chunks(path)` is an `AsyncSequence` of pieces, one read ahead of the loop and no further, so a large file never sits in the model's memory whole. Each piece is checked against the status the file had at the start: when a build replaces the file halfway, the next piece throws a `HostFileError` whose `isStale` is true, and the model starts over rather than mixing two versions. |
| `HostProcess.start(argv)` | A native process in the folder: `output` and `errors` as `AsyncStream`s, `write` (it waits when the pipe is full), `closeInput`, `stop`, `exitStatus`. |
| `HostProcess.start(argv, directory:, environment:, inheritEnvironment:)` | The same, in a folder inside the workspace, with variables set (or removed, with a nil value) over the inherited environment, or over none. `argv[0]` is found on the resulting `PATH`; there is no shell. Throws a `ProcessStartError` with the errno: `EPERM`, `ENOENT` or `ENOTDIR` for the folder, `EAGAIN` past the process limit. |
| `ModelHost.environment` | The environment processes inherit, on the model's machine: the remote host's for a remote folder, whose `PATH` may not be the editor's. |
| `Task.sleep` | Timers. |
| `ModelHost.log`, `print` | Lines in the Extension Log. `ModelHost.log` arrives at once; `print` is buffered by the WASI C library and can show up late. |
| `ModelOutput.channel(name)` | An output channel in the panel's Output view: `append` text as it comes (a line may arrive in pieces), `clear`, `show`. Sent in batches every 100 ms; 20,000 lines kept a channel. `show` brings the panel up on it only while the user has just asked the extension for something, as with `pick`. From the model serving commands and sections; a view's model talks to its view. |
| `ModelSettings` | The extension's settings, as the manifest declares them: `ready()`, `value`, `decode`, `changes()`, `set`. See [Settings](#settings). |
| `ModelEditor.pick`, `input` | A question in the editor's palette, awaited: the picked row's id or the text, nil when dismissed or refused. See [Asking the user](#requests-and-answers). |
| `ModelEditor.openFile`, `showNotice`, `configureServer` | Requests to the editor showing the extension. They return at once: false when refused on the spot (too many too fast, a path outside the workspace, a name that is not a server's). |
| `LanguageServer` | A language server (`LavaLanguageServer`, a separate product to depend on): supply `Features` — hover, definition, completion, semantic tokens, diagnostics — as closures over a `TextDocument` and a UTF-8 offset; initialize, document sync and position encodings are handled. `LanguageServer.serveEditor` serves the editor's sessions for a `"server": "model"` entry in the manifest; `Examples/GLSL` does this. |
| `RPCConnection`, `RPCHandlers` | JSON-RPC 2.0 (`LavaJSONRPC`): framing, typed request and notification handlers, cancellation, requests of its own. For a model that speaks a protocol to a process it starts, and the base `LanguageServer` is built on. `JSONValueEncoder` and `JSONValueDecoder` turn `Codable` values into `JSONValue` and back. |

Keeping file calls inside the folder catches mistakes, such as a path built
from a compiler message or a stray `../`. It is not a sandbox: a model can
start processes, and they can reach whatever the user can. Install only
extensions you trust.

## Writing a view

A view is a LavaUI view, the same framework as the editor, running in its
own WebAssembly instance. It exports three functions, and four with a
model:

```swift
import LavaUIGuest

@_cdecl("lava_start")
func start() -> Int32 {
    let editor = Editor()
    guard let font = HostFonts.viewport() else { return 1 }
    font.useFallbacks(HostFonts.fallbacks(pixelSize: font.pixelSize), into: editor)
    GuestApp.start(editor: editor, font: font) {
        OverviewView(document: HostDocument.current)
    }
    return 0
}

@_cdecl("lava_frame")
func frame(width: Float, height: Float, scale: Float) -> Int32 {
    GuestApp.frame(width: width, height: height, scale: scale)
}

@_cdecl("lava_input")
func input(kind: Int32, x: Float, y: Float, dx: Float, dy: Float, code: Int32, mods: Int32, flags: Int32) -> Int32 {
    GuestApp.input(kind: kind, x: x, y: y, dx: dx, dy: dy, code: code, mods: mods, flags: flags)
}

// Only a view paired with a model:
@_cdecl("lava_channel_event")
func channelEvent() -> Int32 { GuestApp.channelEvent() }
```

`GuestApp` keeps the view in an `EmbeddedWindow`: layout, focus, hover,
scrolling and keyboard work as they do in any LavaUI window, and each frame
is sent to the editor, which checks it and draws it in the tab or the
sidebar.

- **The document.** `HostDocument.current` is the tab the view previews,
  as the editor has it, unsaved edits included. A view that reads it in
  `body` is rebuilt when it changes, and its `@State` is kept. A
  `sidebarView` previews nothing, so it is empty there.
- **The theme.** The editor's theme is `Theme.current` inside the view,
  and follows when the user switches themes.
- **Fonts.** `HostFonts.viewport()` is the editor's face at the tab's size.
  Lay text out with it: it is the face the editor draws slot 0 with.
  `HostFonts.fallbacks` names the editor's fallback chain, and each face
  is loaded only when a character needs it. Faces bundled in
  `LavaResources.fontsDirectory` (Figtree) can be loaded by path.
- **No Foundation.** Keep both modules free of Foundation. It is most of
  a guest's size: the SDK check went from 55.7 MB to about 9 MB without
  it, and `LavaUI`'s core does not use it.

A `viewSurface` with `languages` or `fileExtensions` is offered for
matching documents in the tab's menu (Open Preview, Preview to Side). A
`sidebarView` gets an activity-bar icon. It runs for the window rather than
for a tab, keeps running while another sidebar view is shown, and is
restarted when the folder changes.

### A view with a model

A paired view and model share one channel. Either side may send at any
time, and the host promises three things:

- **Whole messages, in order.** One `send` arrives as one message,
  never split or merged.
- **A reset.** Both sides hear a reset when the channel starts over: the
  first attach, a remote connection that dropped and came back, or a model
  that was restarted. On a reset, the model sends a fresh snapshot, and
  the view replaces its copy and drops updates from before.
- **Bounded queues.** A view's `send` never blocks: it returns false when
  the queue is full, so a busy model cannot freeze input. Messages are at
  most 4 MiB.

```swift
// The model
for await event in ModelChannel.events {
    switch event {
    case .reset: try ModelChannel.send(ModelToView.snapshot(state))
    case .message(let bytes): handle(try BinaryDecoder().decode(ViewToModel.self, from: bytes))
    }
}

// The view
GuestChannel.onReset { store.clear() }
GuestChannel.onMessage { bytes in store.apply(bytes) }   // an @Observable store redraws what read it
GuestChannel.send(ViewToModel.run(testID))
```

The message types are the extension's own. Put them in a module both
targets import, and encode them with `BinaryEncoder` from
`LavaBinaryCoding`, which the SDKs re-export. It encodes `Codable` types
compactly with only the standard library. It encodes keys by name, so a
new optional field or a new enum case does not break an older peer.

For anything that changes often, send the change rather than the whole
state. The Swift Test Runner sends one snapshot on reset and then
`TestUpdate`s per test, coalesced every 100 ms. Sending its 287 KB list for
every result is what made scrolling 1,855 tests slow, since a guest pays
to decode every byte.

## Remote folders

Nothing changes for the author. For a remote folder the model runs on the
host, next to the files, so `HostFiles`, `HostProcess` and the paths in
every request are the host's. The view stays in the editor, and the
channel is carried over the workspace connection.

A model on the host outlives a dropped connection by 60 seconds, as the
host's shells and language servers do. A test run carries on, and when
the editor reconnects both sides hear a reset.

## Limits

| | Limit |
|---|---|
| A model call (an event, a request handed in) | 2 s before it is stopped; 20 s in a debug build of the editor |
| A model starting | 5 s; 50 s in a debug build |
| A model's memory | 256 MiB |
| A model's processes | 8 at once |
| Requests unanswered | 16 per model; past the deadline below the editor stops waiting and the slot is freed |
| Deadlines | 30 s a command, 15 s a selection edit, 10 s discovery, 10 minutes a line action, 15 s section rows and decorations, 30 s a section action |
| A request or answer | 20 MiB; documents over 8 MiB are not sent |
| A channel message | 4 MiB; 256 messages or 8 MiB queued |
| File requests | 16 in flight; 16 MiB a whole read, a write, or one piece of a ranged read |
| File watches | 32 a model, covering 256 folders together (a recursive watch counts each folder under it); a batch past 1,000 changes arrives as one `overflow` |
| Editor requests (`openFile`, `showNotice`) | 10 in a burst, then 4 a second |

The 2-second limit is for one call into the model, not for a request.
Awaiting a file or a process returns to the host, so a request can take
as long as its deadline allows. Code that computes for seconds without
awaiting is what gets stopped.

A view is bounded the same way: 1 s a call (a frame, an input event; 10 s
in a debug build), 5 s to start, 256 MiB of memory. A view that runs over
is stopped, and the Extension Log says why.

## Building

An extension is a SwiftPM package that depends on this repository. Its
targets are executables built for WASI as reactors:

```swift
// swift-tools-version: 6.4
import PackageDescription

let package = Package(
    name: "MyExtension",
    dependencies: [.package(name: "helloworld", path: "../..")],   // this repository
    targets: [
        .executableTarget(name: "MyModel",
                          dependencies: [.product(name: "LavaModelGuest", package: "helloworld")]),
        .executableTarget(name: "MyView",
                          dependencies: [.product(name: "LavaUIGuest", package: "helloworld")]),
    ]
)
```

```sh
swift build --package-path . --build-system native \
    --swift-sdk swift-6.4.3-RELEASE_wasm -c release --product MyModel \
    -Xswiftc -Xclang-linker -Xswiftc -mexec-model=reactor \
    -Xlinker --export=lava_start -Xlinker --export=lava_alloc \
    -Xlinker --export=lava_free -Xlinker --export=lava_event \
    -Xlinker --strip-all
```

A view exports `lava_start`, `lava_frame` and `lava_input`, plus
`lava_channel_event` when it has a model. Add `-Xcxx -fno-exceptions`
for a view. Copy the example `build.sh` files rather than typing these:
they also check the module's size (16 MiB at most).

The WebAssembly Swift SDK must match the toolchain: `swift sdk list`
shows what is installed, and `SWIFT_WASM_SDK` overrides the default in
the scripts.

**Editor support.** `LavaModelGuest` and `LavaUIGuest` keep their API
under `#if os(WASI)`, so sourcekit-lsp needs to build the package for WASI
too, or every SDK call shows as missing. Put a `.sourcekit-lsp/config.json`
in the package:

```json
{
  "backgroundPreparationMode": "noLazy",
  "swiftPM": { "swiftSDK": "swift-6.4.3-RELEASE_wasm" }
}
```

## The development loop

1. Build, then link the outputs into the extensions folder instead of
   copying them: `Examples/TextCommands/build.sh --link` shows how. The
   editor watches the link's target too, so each rebuild reloads the
   extension in a running editor.
2. Open View → Extension Log. Whatever the model or view prints, every
   `ModelHost.log` line, and every failure (a manifest refused, a trap, a
   timeout) is there, labelled `<extension>/model` or `/view`. The combo
   box shows one extension's lines, and Log File opens its file: each
   extension's lines are also written to
   `~/.local/state/lavaeditor/logs/extensions/<id>.log`
   (`$XDG_STATE_HOME`), across restarts and windows, moved to `.log.1`
   at 2 MiB. The editor's own notes are in `logs/extensions.log`.
3. The first request after a reload compiles the module, which can take
   about 5 seconds for an 8 MB model. Wait for it before concluding that
   nothing happens.

A debug build of the editor runs guests as fast as a release build only
with [prebuilt WasmKit](agents/wasm.md#wasmkit-is-prebuilt-in-release-for-debug-builds-too).
Without it, WasmKit runs about fifty times slower and a large view can hit
its deadlines.

To test without the editor:
- `./scripts/test-wasm-guest.sh` checks the SDK itself: it builds a demo
  view for WASI and compares its frames with the same view built natively.
- `Tests/LavaGuestRuntimeTests` and `Tests/LavaModelRuntimeTests` run real
  example modules headlessly. Copy one of those tests to drive your own.

## Examples

| Example | Shows |
|---|---|
| [`Examples/TextCommands`](../Examples/TextCommands/README.md) | a model only: every command kind, the TODOs section (Explorer), Branches (Source Control) with a row action, and TODO marks on files |
| [`Examples/GLSL`](../Examples/GLSL/README.md) | a declared language (colours, indentation, the status bar), and a model: hover on built-ins, a compiler run on the unsaved buffer after typing pauses (`documentActions` problems), every shader in the folder marked in the Explorer (`fileDecorations`, `decorationsChanged`), and logic kept in a stdlib-only target checked natively |
| [`Examples/JSONOverview`](../Examples/JSONOverview/README.md) | a view only: a preview of the JSON document in front |
| [`Examples/SwiftTestRunner`](../Examples/SwiftTestRunner/README.md) | a view with a model: a tab and a sidebar view, `swift test` run by the model, a snapshot then diffs over the channel, and Run Test hints in the editor |
