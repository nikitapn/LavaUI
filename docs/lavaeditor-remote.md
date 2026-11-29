# LavaEditor: remote workspaces (sketch)

A plan, not a spec. Nothing here is built yet. It is written down so that the
first change — a seam under everything that touches the disk — can be made
with the rest of the shape in mind.

## Goal

Open a folder on another machine and have the editor behave as it does
locally: the project tree with git status, search, language servers with
their colours and diagnostics, the diff view and Source Control, the
terminal, extensions. Typing stays local and instant; only what needs the
remote machine's files or processes goes over the wire.

Not a goal: editing over SFTP. LavaRemote could do that today, and it would
give a text editor whose language servers, git, search and terminal all run
against a disk that does not have the files.

## The split

```text
┌────────────── laptop ──────────────┐        ┌──────────── remote ────────────┐
│ LavaEditor                         │        │ lava-editor-host (static)      │
│  · buffers, undo, carets           │  QUIC  │  · files: stat/list/read/write │
│  · syntax trees, highlighting      │ ◀────▶ │  · watch (inotify)             │
│  · diff, layout, drawing           │ NPRPC  │  · search (ripgrep)            │
│  · semantic-token cache (per host) │        │  · git (libgit2)               │
│  · settings, fonts, sessions       │        │  · sourcekit-lsp, clangd       │
│                                    │        │  · PTYs                        │
│                                    │        │  · extension workers           │
└────────────────────────────────────┘        └────────────────────────────────┘
```

Everything keyed by a document's text stays local: the syntax worker already
works from its own byte copy, and highlighting, indentation on Enter and the
diff against HEAD run on the buffer. Everything keyed by the project's files
or processes moves to the host.

The headless half of the editor is already mostly separate modules, which is
what makes this tractable: `LavaProjectCore` (tree, search, file listing),
`LavaGitCore` (libgit2), `LavaLSPCore` (the language-server client and its
config), and the terminal session in `LavaTerminal`. The host is those modules
behind an IDL, plus a process table.

## Connecting

1. **Bootstrap over `ssh`.** The editor runs `ssh <host>` with the user's own
   config and keys — no second authentication system. It checks `uname -sm`,
   and copies the matching host binary into `~/.cache/lava-editor-host/<hash>/`
   if that version is not there yet. The same trick VS Code's Remote-SSH uses.
2. **The host binary is static.** Swift's static Linux SDK (musl) builds
   `lava-editor-host` as one file with no toolchain on the remote. libgit2
   links in; `rg`, `sourcekit-lsp` and `clangd` are the remote's own, found
   the way the local editor finds them today.
3. **Start and hand over.** `ssh` starts the host with `--listen`, and the
   host prints one line on stdout: a port, a one-time token, and its
   self-signed certificate's fingerprint. The `ssh` session is the trust
   anchor for all three.
4. **Connect over QUIC.** NPRPC speaks QUIC natively (ngtcp2), with
   multiplexed streams — a big search result does not hold up a keystroke's
   completion request. The editor pins the fingerprint, presents the token
   once, and keeps the connection. QUIC survives the laptop changing networks.
5. **Fallback: TCP through the `ssh` connection** (`-L`), for networks that
   drop UDP. Same IDL, same stubs, a different endpoint.

The host lives while a connection does, plus a grace period (a minute) so a
dropped Wi-Fi does not kill the language servers and terminals. It exits
when the period runs out.

## The host's interfaces (IDL sketch)

One object per concern, so that each can be versioned and tested on its own.
Shapes, not final signatures.

```text
interface RemoteFileSystem {
  Stat(path) -> FileInfo;
  List(dir) -> vector<DirEntry>;                 // the project tree's lazy listing
  Read(path, maxBytes) -> bytes;                 // a document load
  Write(path, bytes, expectedMTime) -> FileInfo; // atomic rename; refuses if changed
  Trash / Rename / CreateFile / CreateFolder;
  Watch(paths) -> stream<FileEvent>;             // inotify on the host
}

interface RemoteSearch {
  Search(query, options) -> stream<SearchHit>;   // ripgrep, cancellable
  ListFiles(root) -> stream<string>;             // Find File, warming order
}

interface RemoteGit {
  Status(); Contents(path, revision); Stage; Unstage; Discard;
  StageContents; Commit; Log(limit); Changes(oid); Blame(path, oid);
  Branches; Worktrees; Checkout; Stash; PopStash; Patch;
  HeadMoved() -> stream<HeadState>;              // what headFolders + inotify do now
}

interface RemoteProcesses {
  // A language server: the editor's LSP client stays local and talks
  // JSON-RPC to these bytes as it does to a local pipe today.
  SpawnLanguageServer(config, root) -> bidi_stream<bytes, bytes>;
  // A terminal: bytes both ways, plus resize and exit.
  SpawnTerminal(cwd, size) -> bidi_stream<TerminalInput, TerminalOutput>;
}
```

The LSP client deliberately stays on the laptop. `LavaLSPCore` already
handles a server answering empty before it has loaded the build, refreshes,
crash quarantine, the semantic-token cache and its warming — all of that is
editor policy, and moving it would mean a second copy of it on the host. The
host only pipes bytes to the server process. Paths in LSP messages need no
translation: the remote server sees the remote paths the editor uses.

## The seam in the editor

What changes first, and with no behaviour change: everything that touches the
disk goes through one protocol, with today's code as its local
implementation.

| Today | Through |
|---|---|
| `ProjectTree` listing, `ProjectFiles.list` (`rg --files`) | `WorkspaceFiles.list` |
| `FolderWatcher` (inotify) | `WorkspaceFiles.watch` |
| `ProjectSearchEngine` (ripgrep) | `WorkspaceSearch` |
| `EditorDocument.load` / save, Revert File, reloads after a discard | `WorkspaceFiles.read` / `write` |
| `GitRepository` | `WorkspaceGit` (a protocol; `GitRepository` the local one) |
| `LanguageServers` spawning a process | `WorkspaceProcesses.languageServer` |
| `TerminalSession` spawning a PTY | `WorkspaceProcesses.terminal` |

Locations become a `WorkspaceLocation` — a host (or none) and a path — rather
than a bare `URL` wherever a document, a tab, a recent folder or a jump list
entry names a file. `file://` stays the local case. A recent remote folder is
then `lava-remote://host/path`, and the dock's jump list can open it.

Doing the seam first means it can land and be tested on its own: every
existing test keeps passing against the local implementation, and a fake one
can stand in for the network in tests of the editor's side.

## Extensions

The extension host is already NPRPC: the editor starts a supervisor, the
worker `dlopen`s the extension, and each side holds a proxy for the other
(`runEditorCommand` hands the library a `CommandHost` to call back into). For
a remote folder, the worker runs on the remote machine — an extension that
runs `swift test` has to — and its `CommandHost` proxy points back at the
editor through the same QUIC connection instead of shared memory.

Two parts need more than a new endpoint:

- **The shared-memory ring.** Selection edits and embedded draw lists ride a
  12 MiB ring per connection today. Over the network those are messages, and
  a large selection is a large message — fine, but the size limit and the
  replay of draw lists (`EmbeddedPreview`) need checking against it.
- **Embedded surfaces** draw LavaUI into a document by handing the editor a
  draw list in shared memory. Remotely, the draw list is copied over the
  stream each frame it changes. Likely good enough for previews; worth a
  measurement before promising it.

Extensions that only read the document and send edits back could keep
running locally. The manifest could say which an extension is, defaulting to
the remote side.

## Phases

1. **The seam**, locally. No new feature; the editor reads the disk through
   the protocols above.
2. **The host with files, search and git.** Open a remote folder: the tree,
   documents, saving, search, Source Control, blame, the diff view.
3. **Language servers and terminals** over `bidi_stream`s.
4. **Extensions** on the remote side.
5. **Reconnecting**: unsaved buffers survive a dropped connection (they are
   local already), the host's grace period keeps servers and shells, and the
   editor reattaches to both.

## macOS

The laptop side will one day be a Mac. That is its own project, but it bears
on choices made here:

- **The host stays Linux-first.** Remote machines are the Linux boxes; a
  macOS host would need FSEvents instead of inotify, which the `Watch`
  interface already hides.
- **The editor on macOS runs windowed**, not as a compositor client: LavaUI's
  GLFW path, Vulkan through MoltenVK. Nothing in this plan depends on the
  compositor.
- **Linux-only pieces of the editor today**: `FolderWatcher` (inotify), the
  extension supervisor's subreaper (`PR_SET_CHILD_SUBREAPER` in
  `CExtensionHost`), the PTY child setup, and `LavaHost`'s compositor
  discovery. Behind the seam, a remote workspace moves the first three onto
  the Linux host, which makes "a Mac editing a Linux box" an easier first
  macOS target than a fully local Mac editor. (The clipboard is fine:
  windowed GLFW has text, and only pictures need the compositor.)

## Open questions

- **Auth beyond the token**: whether the host should also check the
  connecting client's certificate, as NPRPC Monitor does with telemetry
  clients.
- **Several windows on one host**: one host per connection, or one per user
  per machine that every window shares (one set of language servers).
- **Large files**: `Read` with a cap and a stream for anything larger, or
  always a stream.
- **The semantic-token cache**: keyed by host and path locally, or kept on
  the host next to the files it describes.
- **ripgrep and the language servers missing** on the remote: say so in the
  editor, or ship static `rg` alongside the host.
