# LavaEditor

Start with [LavaEditorApp](../../Sources/LavaEditorApp) and
[LavaEditorAppTests](../../Tests/LavaEditorAppTests). See the [extension guide](../lavaeditor-extensions.md),
[remote workspace guide](../lavaeditor-remote.md), and [Vim handoff](../lavaeditor-vim-handoff.md).
View and model guest internals are covered in [WASM extensions](wasm.md).

## Tests

```bash
./test-debug.sh --filter EditorSessionIntegrationTests
./build-release.sh --product LavaBench
./.build/release/LavaBench --filter lavaeditor
```

## Editing, layout and language support

### LavaEditor split panes (`Ctrl+W`, `:sp`/`:vs`, View → Split)

[`EditorPanes.swift`](../../Sources/LavaEditorApp/EditorPanes.swift), [`EditorSession+Panes.swift`](../../Sources/LavaEditorApp/EditorSession+Panes.swift). `documents` stays the window's
open files and `activeIndex` the focused pane's tab in front; each `EditorPane` lists the
documents it has tabs for, with its own `EditorController` and tab scroll, and `PaneLayout` is
the binary split tree (`paneFractions` by split id). Two hooks keep code that edits `documents`
working on the focused pane unchanged: `syncPanesWithDocuments` (new documents join the focused
pane, closed ones leave all) and `syncFocusedPaneActive`. One pane is the window as before —
`tabs(of:)` is all documents until split. A file in two panes is one buffer:
`EditingSlot.claim` (LavaUI) swaps each editor's caret and wrapped rows (`TextViewParts`) in
and out of the document's one `TextEditingState`, so text and undo are shared and the caret is
not. Every pane shows its own document's problems and git marks (`languageDecorations(for:)`,
`changeMarks(_:for:)`, their memos per document and keyed on the text, so an edit in one pane
does not re-diff another's file); the language server's colours, completion, hover and chat are
the focused pane's. A diff in front of the focused pane takes the whole area
(`showsOnlyFocusedPane`). Panes are saved with the session. **Dragging a tab**
(`EditorSession+TabDrag.swift`) reorders its strip, moves it into another pane's strip or
middle, or splits a pane when let go of near its edge (`PaneDropZone`, LavaExplorerCore — the
explorer's drop rules); every strip reports its frames into `stripFrames` / `tabFrames` keyed
by `PaneTab`, the ghost is drawn over the whole window, and a pane a tab left with none closes

### LavaEditor diff and git gutter

[`Sources/LavaDiffCore`](../../Sources/LavaDiffCore) (line diff, slider, word changes, side-by-side rows; tested),
[`Sources/LavaGitCore`](../../Sources/LavaGitCore) (libgit2 through `CGit2`; a commit goes through the `git` command only
when the repository signs commits or has a commit hook),
[`DiffModel.swift`](../../Sources/LavaEditorApp/DiffModel.swift), [`DiffView.swift`](../../Sources/LavaEditorApp/DiffView.swift), [`EditorSession+Diff.swift`](../../Sources/LavaEditorApp/EditorSession+Diff.swift), [`EditorSession+Git.swift`](../../Sources/LavaEditorApp/EditorSession+Git.swift); the
gutter is `EditorLineMark` on `EditorView`. HEAD's copy is fetched once per document and every
keystroke diffs against it in memory. The side-by-side view is two `EditorView`s:
`DiffAlignment` (LavaDiffCore) says what each side marks, `lineGaps` (`RowGaps` in LavaText,
the row↔slot mapping every row-to-pixel conversion goes through) pads the shorter side with
hatched blank rows, `rangeFills` are the changed words, and an `EditorScrollLink` scrolls both.
The right side is the document itself when the comparison is against its own text, re-diffed
120 ms after typing pauses. **Switching branches and worktrees** (Git → Switch Branch or
Worktree…, or a click on the branch chip in a sidebar header): `GitRepository.branches()` /
`worktrees()` / `checkout(branch:)` in [`Sources/LavaGitCore/GitBranches.swift`](../../Sources/LavaGitCore/GitBranches.swift) (tested),
[`BranchPicker.swift`](../../Sources/LavaEditorApp/BranchPicker.swift), [`BranchPickerView.swift`](../../Sources/LavaEditorApp/BranchPickerView.swift). A worktree is opened as the
folder — no checkout — and unmodified tabs of the old tree are replaced by the same path in the
new one (closed where it has none); tabs with unsaved edits stay on their own tree's file. A
branch is checked out in place with `GIT_CHECKOUT_SAFE`, which writes nothing if any change
would be overwritten and the picker lists those files; it is refused outright while a tab of
the tree has unsaved edits, then unmodified tabs are re-read and closed where the branch has no
file. A branch checked out in another worktree opens that worktree instead. **The Source
Control panel's COMMITS list**: `GitRepository.log(limit:)` / `changes(in:)`
([`Sources/LavaGitCore/GitLog.swift`](../../Sources/LavaGitCore/GitLog.swift), tested — a revwalk from HEAD; a commit's files against its
first parent, renames found), read in `ProjectSession.refreshStatus` only when HEAD moved; a
commit opens to its files, and a file opens read-only in the diff view
(`EditorSession.compareCommitFile`). **The overview ruler** — ticks on the editor's own
vertical scrollbar for the gutter's change bars (left half), errors and warnings (right half)
and search matches (across) — is `EditorView(overviewMarks: true)`, off by default:
`LeafNode.overviewMarks` maps lines through the same rows and blank rows as the thumb, merges
by pixel row and caches until its inputs change (`EditorOverviewMarksTests`). On the editor,
not `ScrollView`: only the editor knows where a line is. **Per-change buttons** between the
sides (→ revert into the file, + stage, − unstage) appear on git's two halves of a working
change only (`DiffModel.sides`): `HunkApply` (LavaDiffCore, tested) carries one hunk to the
other side's text, `GitRepository.stageContents` writes a whole file into the index
(`git_index_add_from_buffer`), and the column follows the editors through
`EditorScrollLink.offsetY`. A revert edits the buffer through the diff's own editor
(`newController`) — the main one is not mounted while a diff is up. **The panel's right-click
menus** are [`Sources/LavaEditorApp/SourceControlMenu.swift`](../../Sources/LavaEditorApp/SourceControlMenu.swift) (changes: open,
stage/unstage/discard, stash, reveal, copy patch and paths; COMMITS: hash, message, a file's
change and paths). Open File (HEAD) and Open File at This Commit open a read-only tab of that
revision (`EditorSession.openRevision`, a `DocumentPreview` whose content is
`.text(RevisionText)`, with no source tab). They act on the selection, which takes Ctrl and
Shift (`ListSelection` in LavaProjectCore, tested), and so do a row's buttons and Space/Delete.
Stash and pop go through the `git` command (`GitStash.swift`): libgit2 1.9 stashing some paths
still resets every other file in the working tree

### Syntax colours: which name a span is, which colour a name gets

`HighlightName` in [`Sources/LavaText/HighlightName.swift`](../../Sources/LavaText/HighlightName.swift): a span's `styleIndex` is a
registered name (`keyword`, `function.method` — tree-sitter's capture names), the first eight
in the order the lexer and rule lists always used. `CodeStyle(colors:)` colours by name and
falls back along the dots, so a theme lists only names whose colour differs from their
parent's; a name with nothing coloured above it is plain text. `CodeStyle(palette:)` stays
positional for apps whose indices are their own (TraceLoom, the demo). The editor's theme is
`Language.codeStyle`, its language-server mapping `EditorSession.semanticStyle`. **Three layers
per line, bottom up**: a `HighlightSource` ([`Sources/LavaText/HighlightSource.swift`](../../Sources/LavaText/HighlightSource.swift) — the
syntax tree, for C, C++, Python and Swift) where it has the line, else the `SyntaxHighlighter`
(the regex lexer, now only a stand-in there), then language-server tokens over either

### LavaEditor semantic tokens (language-server colours)

**Which server takes a C-family file** is `LanguageServerConfig.select`
([`Sources/LavaLSPCore/LanguageServerConfig.swift`](../../Sources/LavaLSPCore/LanguageServerConfig.swift), tested): clangd when a compile database
lists it (meson's `build/compile_commands.json` lists canvas and the compositor; a header
counts when a file in its folder or the one above is listed), else sourcekit-lsp when it is in
a SwiftPM package — sourcekit-lsp reads the package's build settings and runs clangd itself
with them, so a C target's `include` folder resolves (plain clangd reported `'lava_pulse.h'
file not found` on every `Sources/C*` target) — else clangd. A user `editor.json` that sets
sourcekit-lsp's `languages` to Swift alone opts out.
[`Sources/LavaEditorApp/LanguageServers.swift`](../../Sources/LavaEditorApp/LanguageServers.swift): asked for the tab in front only, when typing
pauses. A server runs while it belongs to what the window has open: each `sync` stops servers
no tab uses whose root is unrelated to the folder (a package nested in it is related), and
restarts any whose settings changed (`retireUnrelatedServers`, `retireChangedServers`).
sourcekit-lsp answers **empty** until it has loaded the package's build settings (4–8 s on this
repository) and sends no refresh after, so an empty answer for a non-empty file is kept as
stale and asked again with back-off. Answers are cached per file in
`$XDG_CACHE_HOME/lavaeditor/semantic-tokens` (`SemanticTokenCache` in LavaLSPCore, tested):
used only for exactly the text and server they came from, shown at once on open and replaced by
the server's answer — written when the answer is for the file as saved. Neither server's own
cache covers this: `.cache/clangd` is a symbol index, and both rebuild a file's AST on every
start. **Warming** (`editor.warmSemanticTokens`, on by default) fills it for files nobody
opened, through the servers already running: one file at a time, open → ask → close, only while
idle — 3 s since typing, nothing of the user's waiting, no `$/progress` running
(sourcekit-lsp's Indexing), not on battery — and only through a server that has answered a tab.
Order: the session's tabs, their folders, then `ProjectFiles.list` (`rg --files`). `isCurrent`
reads one header line per entry, so a warm cache is checked in moments, and each start asks again
only about files changed since. Each file goes to the server `LanguageServerConfig.choose` gives
it (a tab's choice, with the `Reason`); left out are vendored code (`SemanticTokenWarmup.isVendored`:
`.gitmodules` paths and folders like `third-party/` — 7 000 of this repository's files, and a TBB
test header kept sourcekit-lsp's clangd at 100%) and files whose flags only a guess would give
(`worthAsking`: C-family outside a compile database and outside a package's `Sources/` / `Tests/`).
The cache holds 20 000 entries; at 2 000 the pass evicted its own work and restarted every launch.
**View → Language Servers** (`LanguageServers` "Control from the menu"): Cache Colours for Whole
Project (`cacheWholeProject` — starts the servers files need, ignores `$/progress` and battery,
reports to Output → *Language servers: Colour cache*), restart / stop (all, or the tab's server),
Clear Colour Cache, Reset Index for This File's Server (`resetIndexes`, one server; also the
Output pane's Reset pill beside Restart/Stop) and Reset All Caches and Indexes (the colour cache too).
A reset removes clangd's `.cache/clangd/index` and sourcekit-lsp's `.build/index-build`, after the
server has exited. sourcekit-lsp plans that build
once, so a file added to a path dependency outside the package (ForgeSDK under a Forge project's
`Scripts/`) stays missing from it and its API is reported as unknown until the reset.
Every server's stderr and its starts and exits stream to an Output channel of its own
(`LSPEvent.log` / `.launched`), with Restart/Stop beside the channel picker; a warm file over 5 s
or timing out is named there. A timeout quarantines the file; three and the server is left alone.
[`.clangd`](../../.clangd) keeps clangd's background index off `third-party/` sources. **Servers crash on
particular files** — sourcekit-lsp SIGSEGVs on any file reading a `public lazy var` of another
module (`UIFont.contentDigest`: `EmbeddedPreview.swift`,
`Examples/EditorExtensions/JSONOverview.swift`) when its background preparation builds that
module with `-experimental-lazy-typecheck` plus `-experimental-skip-all-function-bodies`; a
compiler bug, swiftlang/swift#87407 (two-command `swiftc` reproduction in the comments).
[`.sourcekit-lsp/config.json`](../../.sourcekit-lsp/config.json) sets `backgroundPreparationMode: noLazy` for this repository,
which avoids it — keep it until that issue is fixed. **Each package under `Examples/` is a root
of its own** — the nearest `Package.swift` picks the root, so it gets its own sourcekit-lsp —
and has its own [`.sourcekit-lsp/config.json`](../../.sourcekit-lsp/config.json) naming the WASM Swift SDK (`swiftPM.swiftSDK`, the
one `build.sh` uses): `LavaModelGuest` and `LavaUIGuest` keep their API under `#if os(WASI)`,
and a host build of an example reported `Cannot find 'EditorCommands' in scope` on every use. A
new example needs the file, and a new SDK version means updating it beside `build.sh`. Any
server can still have such a file, so a warm request that crashes or times out (a timeout is
the same crash seen early; the *next* request is only where it shows) quarantines that file in
the cache until it changes and stops warming that server for the session: at most one restart
of the client's three. Measured: ~1 file a second on this repository once indexing ends

### LavaEditor syntax tree and indentation on Enter

[`Sources/LavaEditorSyntax`](../../Sources/LavaEditorSyntax): `SyntaxDocument` is the document's parse (one per `EditorDocument`,
for every feature that reads syntax), following the buffer through
`TextEditingState.changes(since:)` ([`Sources/LavaText/TextChangeLog.swift`](../../Sources/LavaText/TextChangeLog.swift)) and parsing whole
only when the state cannot say. It parses on a worker queue of its own, from a byte copy the
worker keeps up to date with those splices — **never hand it the editor's `String`**: a
snapshot shares the buffer, and the next keystroke copies the whole file. The editor feeds it
from `EditorView(followBuffer:)`, called from `configure` once a frame when the revision moved;
the worker reparses 30 ms after typing pauses, and a question (Enter) waits behind the edits
for at most `answerTimeout` (50 ms) and then keeps the line's indentation. Python, C and C++
are tree-sitter, and their rules are `Queries/<language>/indents.scm` — capture names in
`IndentQuery.swift`, `; inherits: c` for C++; a new tree-sitter language is a grammar package
plus a query folder. `highlights.scm` is the grammar's own file, copied in and marked where it
came from, with a section of ours at the end — captures are `HighlightName`s, and the rules are
tree-sitter's own highlighter's: of the patterns capturing one node the **last** in the file
wins, a node inside another overrides it for its extent, `_` captures colour nothing;
`#match?`/`#eq?`/`#any-of?` are evaluated on bytes in `HighlightQuery` (SwiftTreeSitter's own
evaluation assumes UTF-16 ranges). The worker reparses and re-highlights the wanted lines on
each batch of edits and publishes a `HighlightLayer`; drawing waits up to `highlightWait` (8
ms) for the revision on screen, and otherwise uses a line's old spans only where its text is
unchanged. Measured on 35,000 lines of C: a one-character reparse is 1.6 ms with tree-sitter at
-O2 and 8–12 ms at -O0, so a debug build typing in a huge file shows the lexer on the edited
line for a frame now and then. Swift is SwiftSyntax (`SwiftTree`): tree-sitter maintains no
Swift grammar. Its colours are the toolchain's own classifier (SwiftIDEUtils,
`SwiftTree.highlights`) mapped onto the same names, plus two contexts it calls identifiers — an
import's module, a modifier's `set` — found by walking only the requested lines' tokens. Gated
on `canImport(SwiftIDEUtils)` separately from the parser. 1 ms a keystroke on `DrawList.swift`
(3,500 lines). `_` in a query does not match `ERROR`, which half-typed code mostly is — name
it. Tested in [`Tests/LavaEditorSyntaxTests`](../../Tests/LavaEditorSyntaxTests) against fresh parses after every edit

### LavaEditor project tree (Ctrl+B, Open Folder…, `LavaEditor <dir>`)

[`Sources/LavaProjectCore`](../../Sources/LavaProjectCore) (`ProjectTree`: lazy listing, expand/reveal/restore;
`GitDecorations`: status per row, folders take the loudest mark below them; tested),
[`ProjectSession.swift`](../../Sources/LavaEditorApp/ProjectSession.swift), [`ProjectSidebar.swift`](../../Sources/LavaEditorApp/ProjectSidebar.swift), [`EditorSession+Project.swift`](../../Sources/LavaEditorApp/EditorSession+Project.swift).
`FolderWatcher` watches the visible folders and `.git`, so a commit in a terminal refreshes the
letters and the gutter's copy of HEAD. Open files are watched apart from the tree — every open
file's folder, whatever folder is open (`EditorSession+DiskChanges.swift`) — and a save checks
the file is still what the buffer last matched (`EditorDocument.disk`) before writing, asking
Overwrite / Load from Disk / Cancel when another program changed it

### LavaEditor Problems panel (View → Problems, Ctrl+Shift+M; the status bar's counts)

`ProblemList` / `Problem` in [`Sources/LavaLSPCore/Problems.swift`](../../Sources/LavaLSPCore/Problems.swift) (tested): every problem
grouped by file in path order, by position within one, rows with ids that survive a republish.
A problem keeps its range's encoding — UTF-16 from most servers, UTF-8 bytes from an extension
— and `DocumentPositions` turns it into characters only against the text it lands in.
[`Sources/LavaEditorApp/ProblemsPanel.swift`](../../Sources/LavaEditorApp/ProblemsPanel.swift): `ProblemsModel` (folding, selection, and
extensions' problems by `extension/command`, then path), `EditorSession.problemList` (the
servers' `LanguageServers.diagnostics` plus those), and `ProblemsView`, walked like the search
results. It is the bottom panel's second view (`TerminalPanel.content`), so it needs no shell
and the last shell exiting does not close it. Extensions report through
`CommandHost.PublishDiagnostics` (any file, kept until the command reports that file again or
extensions reload) and `DocumentActionProvider.SetDiagnostics` (its document, each discovery
pass); both are underlined in the editor too (`EditorSession.languageDecorations`). A server
publishes only for files it has open, so problems of a closed tab go with it. A server that
advertises `diagnosticProvider` (typescript-go: it pushes nothing useful) is **pulled** instead
(`textDocument/diagnostic`, `LSPClient.scheduleDiagnostics`) and its pushes ignored for tabs:
200 ms after an edit, on open, save and `workspace/diagnostic/refresh`; when its problems
depend on other files only the tab in front (`LSPClient.focus`) is pulled again and the rest
when they come to the front; a `ServerCancelled` is retried with back-off, six times at most.
clangd, sourcekit-lsp and typescript-language-server advertise none, so they push as before

### LavaEditor's own settings files (`editor.json`, `.lava/settings.json`): completion, hover, problems as you type

[`Sources/LavaSettingsLanguageServer`](../../Sources/LavaSettingsLanguageServer) (tested): a `LavaLanguageServer` run in the editor's
process — `SettingsCursor` finds the key path at the caret in half-typed JSON with `//`
comments, `SettingsFeatures` completes keys and values (schema keys, language ids, server
names, fonts, extensions' declared settings by scope; a folder file is not offered a server's
`command`), hovers with what a setting does, its default and the value in effect and from which
file, and runs `EditorSettings`' own check on the unsaved text. What each setting is lives in
`SettingsSchema` ([`Sources/LavaEditorSettings/SettingsSchema.swift`](../../Sources/LavaEditorSettings/SettingsSchema.swift)): **a new setting needs an
entry there** (`testEveryEditorSettingIsDescribed` fails otherwise). The editor's side is
[`Sources/LavaEditorApp/SettingsServer.swift`](../../Sources/LavaEditorApp/SettingsServer.swift): the config's command is a marker
`SettingsServerProcesses` catches before anything is spawned (so remote windows get it too),
the files get the language id `lava-settings`, and `refreshSettingsServer` hands over the other
file, extensions and fonts after every settings or extension reload. Hover needs `eldocMode`,
as every server's does. A completion whose `textEdit` is a plain range now replaces all of it,
past the caret (a quoted key's closing quote)

### LavaEditor command palette (Alt+X, View → Run Command…)

The commands are the menu bar's items: `EditorSession.commandMenu` builds the same `MenuBar`
the app hands `LavaHost.run`, and `MenuModel.commands` / `CommandFilter`
([`Sources/LavaMenu/MenuCommands.swift`](../../Sources/LavaMenu/MenuCommands.swift), tested) flatten and rank it — every typed word must
match, initials work (`tsw`), recent use (`commandHistory` in settings) breaks ties. Only
enabled items are offered, without the recent-file rows. A command is a `MenuItem` with a
stable id; an extension's `command` and `selectionEdit` rows are in the Extensions menu and
come along, with a manifest `"shortcut"` (`KeyShortcut(label:)`) that gives way to any the
editor's own menus use — the Extensions menu is built after them for that.
[`CommandPalette.swift`](../../Sources/LavaEditorApp/CommandPalette.swift), [`CommandPaletteView.swift`](../../Sources/LavaEditorApp/CommandPaletteView.swift). The window drops the
character a shortcut's press typed (`WindowScope.swallowShortcutText`): the compositor sends
Alt+X as a key and an `x`

### LavaEditor Find File (Ctrl+X Ctrl+F / Ctrl+X F)

[`FindFile.swift`](../../Sources/LavaEditorApp/FindFile.swift), [`FindFileView.swift`](../../Sources/LavaEditorApp/FindFileView.swift), [`KeyChords.swift`](../../Sources/LavaEditorApp/KeyChords.swift) for the minibuffer and input.
[`Sources/LavaProjectCore`](../../Sources/LavaProjectCore) owns path editing, metadata formatting, fuzzy matching and chord
transitions. Project listing and ranking run on workers.

### LavaEditor project search (Ctrl+Shift+F)

[`ProjectSearch.swift`](../../Sources/LavaProjectCore/ProjectSearch.swift), [`ProjectSearchEngine.swift`](../../Sources/LavaProjectCore/ProjectSearchEngine.swift), [`ProjectSearchText.swift`](../../Sources/LavaProjectCore/ProjectSearchText.swift) (tested,
including parity with `rg` on the same text),
[`SearchPanelModel.swift`](../../Sources/LavaEditorApp/SearchPanelModel.swift), [`SearchPanel.swift`](../../Sources/LavaEditorApp/SearchPanel.swift), [`EditorSession+Search.swift`](../../Sources/LavaEditorApp/EditorSession+Search.swift). ripgrep
walks the disk once per query; a document with unsaved edits answers for its own file, searched
in Swift and re-searched 150 ms after typing pauses, and its file is read again (`rg --
<path>`) when the edits are saved or discarded. A regex Swift's engine rejects leaves that
file's disk result. **History**: the query and both file filters are remembered per workspace
file, folder or remote folder (`ProjectSearchHistory` in LavaProjectCore, tested; the
`projectSearchHistory` app setting keyed like `ExtensionEnablement.Workspace.key`, the 20 most
recently searched kept, never a `.lava-workspace` file, which may be shared) when a search is
submitted, a result opened, or a selection searched with Ctrl+Shift+F; Ctrl+Up/Down in a box
walks its own list, back to what was typed. Right at the end of the query reaches the Aa/ab/.*
buttons (`TextField.onKey` with a `KeyContext` says where the caret is): Left/Right along them,
Space/Enter to flip, Left from the first or Escape back to the query with the caret at its end

### LavaEditor inline Git blame (Ctrl+X B)

[`Blame.swift`](../../Sources/LavaEditorApp/Blame.swift), [`BlameCard.swift`](../../Sources/LavaEditorApp/BlameCard.swift) maps the caret line through the shared Git
baseline diff. `LavaGitCore/GitBlame.swift` pins blame to that baseline's HEAD on a worker.
`EditorView(lineEndHint:)` anchors a selectable overlay to the row it painted. A commit,
checkout or reset made outside the editor is noticed through inotify on the folders git writes
when HEAD moves (`GitRepository.headFolders`: the git folder, the common folder, the branch
ref's folder), never by polling.

## Remote workspaces

### LavaEditor touching its folder at all (the remote seam)

Every read, write, listing, watch, search, git call, language server and shell of the open
folder goes through the window's `EditorSession.files` (`WorkspaceFiles`), `.workspaceSearch`,
`.git` (`WorkspaceGit` → `any WorkspaceRepository`), `.processes` (`WorkspaceProcesses`,
language servers as bytes) and `.workspaceTerminals` — each with today's code as its `Local…`
side, which a remote host will run too. **Do not reach for `FileManager`,
`GitRepository.containing`, `Process` or `PtySession` for the folder's files in new editor
code**: it works locally and silently breaks a remote window. What is the laptop's whatever the
folder — settings, caches, session files, extensions, tool lookup, the agents — stays off it.
Plan and status: [`docs/lavaeditor-remote.md`](../lavaeditor-remote.md)

### LavaEditor's remote host (`lava-editor-host`)

[`idl/editor_host.npidl`](../../idl/editor_host.npidl) → [`Sources/LavaEditorHostAPI`](../../Sources/LavaEditorHostAPI); servants and the wire conversions in
[`Sources/LavaEditorRemote`](../../Sources/LavaEditorRemote) (each servant is the editor's own `Local…` code), the binary in
[`Sources/LavaEditorHost`](../../Sources/LavaEditorHost); tests in [`Tests/LavaEditorRemoteTests`](../../Tests/LavaEditorRemoteTests) run the servants in-process
and the real binary over QUIC with client certificates. The editor's side is `RemoteWorkspace`
in the same library (the seam over the proxies, synchronous, failures as the local types),
chosen per window at launch as a `WorkspaceSeam` — `LavaEditor --remote <ssh destination>
/path/on/host`, or File → Open Remote Folder…, which starts the editor that way in a new window
and follows its log (`RemoteFolders.swift`; recents are the jump list's "Remote Folders"),
whose `SSHBootstrap` copies the host, exchanges certificates and starts it (`lava-editor-host
--detach`; `LAVA_EDITOR_SSH` swaps in a stand-in ssh for tests); a remote window
(`EditorSession.isRemote`) writes none of the laptop's session, recents or jump list. Language
servers and shells run on the host and outlive a dropped connection for a grace period
(`HostProcessTable`; the editor's `RemoteProcessChannel` attaches again with nothing lost —
numbered output, counted input). Everything else below `EditorHost` is activated for the
calling session (transient POA, `privateSession`) and handed out **once per session** — a Swift
proxy never releases its reference, so a servant that activated per call would grow with use. A
servant reads its session through `sessionContext` only in a method's synchronous part.
[`docs/lavaeditor-remote.md`](../lavaeditor-remote.md) → The host

## Terminals, extensions and agents

### LavaEditor's terminal panel (Ctrl+` / Ctrl+J, Ctrl+Shift+` for another)

[`TerminalPanel.swift`](../../Sources/LavaEditorApp/TerminalPanel.swift), [`TerminalPanelView.swift`](../../Sources/LavaEditorApp/TerminalPanelView.swift) over [`Sources/LavaTerminal`](../../Sources/LavaTerminal)
(`TerminalGrid`, `TerminalSession(workingDirectory:)`). The shell sees keys before the editor's
menu shortcuts (`FocusManager.focus(keysBeforeShortcuts:)`) and declines only
`TerminalPanel.editorKeeps`; the grid's `Canvas(focusID:)` is what keeps that focus alive,
since the window drops focus held by an id not in the tree. The PTY child
([`Sources/LavaTermCore/PtySession.swift`](../../Sources/LavaTermCore/PtySession.swift)) resets every signal to default before exec —
LavaEditor ignores SIGINT, and an ignored signal survives exec

### LavaEditor extensions (Extensions menu, gutter ▶, inline hints, language servers)

An extension is `$XDG_DATA_HOME/lavaeditor/extensions/<dir>/` holding `extension.json` plus
`model.wasm` and/or `view.wasm` (WASM only — native `.so` libraries and
`idl/editor_extension.npidl` were removed); user data only, never a folder's `.lava/` (the same
trust rule as language-server commands). Manifest: `ExtensionCatalog.swift`. Kinds: `command`
(`CommandExtension.swift`, 30 s), `selectionEdit` (`SelectionExtension.swift`, 15 s, refused if
selection changed), `documentActions` (`EditorSession+LineActions.swift`; discovery after
typing pauses, hint rows are `RowGaps` entries moved through `TextDiff.newLine(forOld:)` until
the next answer arrives), `sidebarSection`, `fileDecorations`, `viewSurface`, and
`sidebarView`. **Extensions → Manage Extensions…** (Ctrl+Shift+X) is an overlay of every
installed extension as a card (`ExtensionManager.swift`, `ExtensionManagerView.swift`):
`ExtensionCatalog.installed` lists every folder with a manifest, off and broken ones included
(`InstalledExtension`: `name`, `description`, `version`, `publisher`, `email`, `icon` — a
PNG/SVG in the folder — and what it adds, derived), while the rest of the catalog holds only
what is on and loads. On/off globally and per workspace is `ExtensionEnablement`
(LavaProjectCore, tested) in `editor-extensions.json` beside `editor.json` — the editor's own,
never `.lava/settings.json`, since a repository must not turn on code — keyed by workspace
file, folder, or `remote:<host>:<path>` (kept apart from the local path); the settings watch
reloads it, and `syncExtensionEnablement` reloads only the extensions whose state for the
window changed (`EditorSession+ExtensionEnablement.swift`). Uninstall moves the folder to the
freedesktop Trash, or removes only the link of a development install. A manifest may also
declare `languages` (Emacs-style modes coloured by `CodeLexer`) and `languageServers` (either a
native `"command": [...]` or `"server": "model"`, merged into `LanguageServerConfig.from` after
the user's `lsp.servers` so `editor.json` always wins on name clashes). All non-view kinds and
model-backed language servers run on `ModelCommands` (one `model.wasm` instance per extension
per session, locally or on `LavaEditorHost` for remote folders, over `LavaExtensionProtocol`)

### LavaEditor inline chat (Ctrl+I, Assistant menu)

[`Sources/LavaAgentCore`](../../Sources/LavaAgentCore) (tested: Claude Code's session files — `~/.claude/projects/<cwd with
non-alphanumerics as ->/<id>.jsonl`, titled from each file's last 256 KiB only, since they run
to tens of MB — the `stream-json` events, the prompt, the `replace`-fenced proposal,
line/character arithmetic),
[`ClaudeChatProcess.swift`](../../Sources/LavaEditorApp/ClaudeChatProcess.swift), [`InlineChat.swift`](../../Sources/LavaEditorApp/InlineChat.swift), [`InlineChatView.swift`](../../Sources/LavaEditorApp/InlineChatView.swift). One `claude -p
--input-format/--output-format stream-json` per open box, follow-ups on its stdin; a chosen
session is resumed with `--fork-session` so the original (maybe open in a terminal) is never
appended to. Tools are `Read,Grep,Glob` under `dontAsk`: the agent cannot write, it proposes
the full new text of the asked-about lines, which opens as a read-only
`DiffModel(proposalAccept:)` and applies through `EditorController.insert` as one undo step —
refused if those lines changed since the question. The reminder about the `replace` block goes
with every message: Haiku ignored the system-prompt instruction alone.
`LAVAEDITOR_CLAUDE_MODEL` picks the model (tests use `haiku`). The box is an **editor zone**:
the app reserves `EditorLineGap` rows, `EditorView(zone:)` writes where it drew that gap into
an `EditorZoneAnchor` on every paint, and `.editorZone` ([`Sources/LavaUI/EditorZone.swift`](../../Sources/LavaUI/EditorZone.swift))
draws the view there in the same frame — the editor scrolls client-side, so no layout pass
knows where a line is — and lays it out there on the next (`FrameTasks.after`; a level raised
during emit is cleared at frame end), which is when its clicks catch up. A box whose laid-out
size differs from the gap waits a frame rather than drawing at the wrong width. The zone node
clips, so a box scrolled half out of the editor takes no clicks outside it; its height comes
from the app (`.editorZone(rows:)`) so a box that grows is laid out at its new size in the same
frame. **Codex** (`CodexChatProcess.swift`, `CodexSessions` in LavaAgentCore): `codex exec`
once per turn — `exec fork <id>` first (or `exec` for a new session), then `exec resume <the
fork's thread>` — with the prompt on stdin (`-`) and the instructions leading the first
message, since Codex has no flag to append them. Sessions are
`~/.codex/sessions/**/rollout-*.jsonl` (first line `session_meta`: id, cwd, `thread_source` —
only `user` is listed; `guardian_review` threads are Codex's own), named from
`session_index.jsonl`, else the last prompt in `history.jsonl`, else the rollout's first user
message (`exec` sessions are not in the history). **Read-only needs two settings**:
`sandbox_mode="read-only"` alone let a fork write a file — with `approval_policy="on-request"`
the model asks to escalate, and `approvals_reviewer="auto_review"` in the user's config
approves it unasked; `approval_policy="never"` closes that. `resume`/`fork` take neither `-s`
nor `-C`, hence `-c` and the process's working directory. `LAVAEDITOR_CODEX_MODEL` picks the
model. **In this session** (the default once a session is picked; the pill beside it switches
to Fork): `InPlaceChannel.swift` puts the question into the session itself, so it lands in that
conversation — Codex by `codex queue --resume`; Claude, when `claude agents` does not list it,
by `claude -p --resume` in auto mode; when it runs in one of the editor's own terminal tabs
(its pid's ancestry reaches the tab's `shellPid`), by typing it there as a bracketed paste and
Enter; anywhere else it is refused. The answer is read back from the session file
(`TranscriptTail(fromEnd:)`), and the turn is over when the `-p` process ends, when `claude
agents` stops calling it busy, or when the Codex rollout's turn closes. It is the user's real
agent with its tools, so it is not asked for a `replace` block; files it writes
(`TranscriptEntry.editedPaths`) are listed in the box, and open unmodified tabs whose bytes
changed are re-read (`rereadChangedDocuments`) as it goes and when it finishes. The editor
drops `CLAUDECODE`, `CLAUDE_PID`, `CLAUDE_EFFORT` and `CLAUDE_CODE_*` at startup: launched from
inside a Claude Code session, every shell in its terminal panel inherited that session's id and
messaging token, and a `claude` started there took itself for its child and never registered
with `claude agents`

### LavaEditor Agents view (sidebar, the bot glyph)

[`AgentsPanel.swift`](../../Sources/LavaEditorApp/AgentsPanel.swift), [`SessionTranscript.swift`](../../Sources/LavaEditorApp/SessionTranscript.swift) over LavaAgentCore's
`AgentTranscript.swift` (tested). One row per worktree: branch, changed files, and the newest
Claude Code or Codex session whose recorded folder it is, with a dot — working / waiting for
you / stopped. Liveness of Claude sessions is `claude agents --json` (~150 ms, lists
interactive and background sessions with `status: busy`), polled every 3 s on a worker only
while the view is shown; a `claude -p` turn is not in that list, so a session written in the
last 15 s also counts as working. Codex has no such list: its state is whether the rollout's
last `task_started` has a `task_complete`/`turn_aborted` after it. Managed sessions run in a
private per-user tmux server (`DetachedAgents.swift`). An agent tab (`AgentTerminalTab.swift`,
`DocumentPreview.Content.terminal`) runs the tmux viewer in a local PTY. Closing the tab or
editor detaches the viewer. Assistant → Stop Agent ends the pane. The Agents sidebar can reopen
a detached pane and tmux admits one viewer at a time. Session metadata lives on the pane's tmux
session, and the tab order and selection are checkpointed in local app settings per folder or
workspace. After tmux exits, saved conversations can still be resumed from their usual rows.
Unmanaged live sessions still open their transcript when the editor cannot reach their
terminal. The row's **Chat** pill opens the session's chat as a tab (a `DocumentPreview` with
no source, `.chat`), which tails the file (`TranscriptTail`: the last 2 MiB first, then only
appended bytes, once a second) — the chat shows the agent at work wherever it runs. Sending
never makes a second writer (`ClaudeDelivery.swift`, shared with the inline box): Codex through
`codex queue --resume`; a Claude session `claude agents` does not list gets one more turn in
Claude Code's background service, `claude --bg --resume` in auto mode — and Claude Code may run
it as a **copy** under a new id (it does whenever something still holds the session, which a
stopped background session counts as), so the `backgrounded · <id>` it prints is read and the
new file followed; a running one has the message typed into its terminal as a bracketed paste —
the editor tab it runs in, or a tab the editor opens with `claude attach <short id>` for a
background session (kept in `attachedTerminals`, ready once the tab's title names Claude) — and
one in a terminal that is not the editor's is refused. **+ Claude / + Codex** open the CLI
itself, interactively, in a new editor tab in the repository, with no prompt (`startNewAgent`):
the worktree and branch are named in that window, where pasting a screenshot and selecting text
work as in any terminal. A worktree the agent makes shows up as a row like any other. Claude
Code bases it on `origin/HEAD`, not the local HEAD, so unpushed commits are not in it. Test
agents come out with `claude rm <id>`, which removes their worktree and branch too. "Open in
Terminal" types `claude --resume`, `claude attach <name>` (background) or `codex resume` into a
new terminal in the session's folder. Starting a background session in a folder needs Claude
Code's workspace trust, which is the user's to give

## Integration and benchmarks

### LavaEditor integration tests and full-window benchmarks

`LavaEditorApp` is a library target ([`Sources/LavaEditor/main.swift`](../../Sources/LavaEditor/main.swift) is the thin executable
entry point). Headless multi-step `EditorSession` tests live in [`Tests/LavaEditorAppTests/`](../../Tests/LavaEditorAppTests)
(isolated scratch `XDG_CONFIG_HOME`/`XDG_DATA_HOME` + temp git repos; run via `swift test
--scratch-path .build/debug-only --filter EditorSessionIntegrationTests`). Full-window
`EditorWorkspaceWindow` performance scenarios (`lavaeditor.*`, backed by `EditorBenchFixture`
in [`Sources/LavaEditorApp/EditorBenchmarks.swift`](../../Sources/LavaEditorApp/EditorBenchmarks.swift)) live in
[`Sources/LavaBench/EditorAppScenarios.swift`](../../Sources/LavaBench/EditorAppScenarios.swift) and compare against [`Benchmarks/baseline.json`](../../Benchmarks/baseline.json)
(`./.build/release/LavaBench --filter lavaeditor`)

## Environment

| Variable | Effect |
|---|---|
| `LAVA_EDITOR_PROBE=1` | Editor hot paths (hit test, caret, selection, emit) with the buffer offset each was working at — see `EditorProbe` |
