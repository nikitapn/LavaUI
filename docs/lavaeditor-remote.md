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

For the estimated work to use an Apple Silicon Mac as the workspace host, see
[Developing on a Mac from LavaEditor on Linux](lavaeditor-macos-host.md).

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
config), and the PTY in `LavaTermCore`. The host is those modules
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
3. **Trust, set up over `ssh`.** Mutual TLS, as NPRPC's telemetry clients
   already do it (`quic_client_ca_file`). The `ssh` keys themselves cannot be
   reused — OpenSSH keys are not X.509, and they often live in `ssh-agent` or
   on a hardware key where TLS cannot reach them — so `ssh` is the anchor
   that *sets up* the certificates instead: each laptop makes a client
   certificate once, the bootstrap appends it to the host's trusted-clients
   file (`~/.config/lava-editor-host/clients.pem`; OpenSSL takes self-signed
   certificates listed there as trust anchors), and brings the host's own
   certificate fingerprint back to pin. No token. Revoking a laptop is
   deleting its entry.
4. **Start or find the host.** One host per user per machine (below). The
   bootstrap starts it if none is running, and either way it prints its
   port on stdout.
5. **Connect over QUIC.** NPRPC speaks QUIC natively (ngtcp2), with
   multiplexed streams — a big search result does not hold up a keystroke's
   completion request. QUIC survives the laptop changing networks.
6. **Fallback: TCP through the `ssh` connection** (`-L`), for networks that
   drop UDP. Same IDL, same stubs, a different endpoint; the tunnel is the
   authentication there.

Steps 1 to 5 are `SSHBootstrap` (`Sources/LavaEditorRemote/SSHBootstrap.swift`),
run by `LavaEditor --remote <destination> /path/on/host`; 6 is not built yet.
What it settled:

- **Four kinds of ssh call**, none of them anything a login shell has to
  parse beyond plain words: `sh -s` with a script on stdin (the probe, then
  trust-and-start, which carries the laptop's certificate as a heredoc),
  `mkdir -p .cache/…` and `cat > .cache/…/lava-editor-host.part` for the
  upload, and `ssh -G` for the address. A fish login shell sees nothing it
  could misread. Each runs with `BatchMode=yes`: nothing can answer a
  password prompt, so the user's keys or agent have to let it in.
- **The binary's folder is the first 16 hex digits of its SHA-256**, so a
  different build is copied and an identical one never is. It is copied
  only to a machine whose `uname -sm` is this one's — the editor carries
  one binary.
- **`lava-editor-host --detach`** starts the host in a session of its own
  and returns once it has printed the reference; or prints the running
  one's. The child closes every descriptor above stderr. Without that it
  held one of the ssh session's pipes and the session never ended — the
  bootstrap waited on it for as long as the host ran. `--replace` stops a
  running host first, which the editor asks for once when `Hello` raises
  `ProtocolMismatch`; `--stop` only stops it. The lock file holds the pid.
- **The laptop's certificate** goes into `clients.pem` only if its body is
  not there already. **The host's** comes back and is pinned as
  `~/.config/lavaeditor/remote/hosts/<destination>.pem`, replacing what was
  pinned for that name — it came over ssh — and `hosts.pem` is rebuilt from
  them all, then set on the running `Rpc`.
- **The reference is pointed at `ssh -G`'s `hostname`**, keeping the port:
  the host names itself by `gethostname`, which the laptop may not resolve.
- **A running host reads `clients.pem` again on SIGHUP**, which `--detach`
  sends it and waits for (`host.trusted` changes) before printing the
  reference: a laptop added while the host ran was otherwise refused at the
  handshake. A host from before SIGHUP meant reload exits on it instead,
  and the new one serves in its place.
- **A host started from another binary replaces the running one**, or a fix
  never reaches a machine whose host keeps running. Two laptops with
  different builds would take turns replacing it; rare enough for now.
- **Every certificate's subject is unique** (a random `serialNumber` beside
  the CN; `SelfSignedCertificate`). A bundle of self-signed anchors is
  searched by subject, and only the first anchor of a name is tried: two
  laptops both called `laptop`, or two hosts both `lava-editor-host`, and
  only the first could connect. Older certificates without one are made
  again on next use.
- **The same laptop opening a folder it already holds gets it** without
  `--take-over`: the same client certificate is the same laptop, and the
  usual case is an editor started again after one that exited, whose
  connection the host has not yet noticed is gone (QUIC's idle timeout,
  30 s). Another laptop is still asked.
- **The binary has to run there**: a debug build links
  `libswiftSwiftOnoneSupport.so`, which a machine with only the Swift
  runtime lacks. Until the host is built with the static SDK, the editor
  carries a release one (`LAVA_EDITOR_HOST_BINARY` points at another).

Checked against a Debian container over real ssh: the tree, Source Control,
and discarding an untracked file — which found the bug below, the missing
`~/.local/share` on a server, and the shared certificate subjects.

**An exception reply was malformed whenever it outgrew its first buffer**
(nprpc d9a35c6, npidl's Swift servants): the header went into memory the
growing buffer had left, the client read the message's text as a frame
length and dropped the connection — and every object of the session with
it, so the next calls on the new connection were "Object not found" and
"trying to access secured object". Short errors fit and never showed it.

Tested against a stand-in `ssh` that runs each command here with a home of
its own (`LAVA_EDITOR_SSH`): first contact copies, trusts, starts and pins;
a second copies nothing and finds the same host; a replace starts another;
the editor then opens the folder. Not yet against a real second machine.

## One host per user, objects per session

A host runs as the Unix user who logged in and serves every connection of
that user — several windows, several laptops, several folders. Another user
on the machine is another Unix account and gets their own host; a host
running as one user never serves another's files.

The host publishes one persistent object, and everything else is handed out
per session:

```text
interface RemoteHost {                                  // persistent
  OpenWorkspace(root) -> Workspace;                     // transient, this session's
}
interface Workspace {
  Files() -> RemoteFileSystem; Search() -> RemoteSearch;
  Git() -> RemoteGit;          Processes() -> RemoteProcesses;
}
```

NPRPC does this today: `Poa::activate_object(servant, flags, ctx)` with the
caller's `SessionContext` puts the object in that session's `ref_list`, which
is released when the client disconnects. What it lacks against CORBA — a
servant manager creating objects on first request — is not needed here.

Two layers, because releasing on disconnect would otherwise fight the grace
period:

- **Session handles** — the `Workspace` and its four objects — are created
  through `ctx` and die with the connection.
- **Processes** — language servers and shells — belong to the host
  (`HostProcessTable`), not to the session that started them. A dropped
  connection detaches them and a grace period (a minute, `--grace`) starts,
  so a dropped Wi-Fi does not kill the servers and shells; the same laptop
  reconnecting attaches to them again (Language servers and shells, below).
  Watches and repositories are cheap to open again and are the session's.
- **The host itself** exits once it has been idle for ten minutes
  (`--idle-exit`): no workspace open — a window's goes with its session —
  and no process left, not even one in its grace period. The next window
  to reach for it finds nothing at the address it had and runs the
  bootstrap, which starts another.

**A folder is open in one editor at a time.** In one editor process, opening
it again focuses the window that has it. From a second laptop it is a
take-over — "open on <laptop>; open it here?" — and the old session loses
the workspace while servers and terminals carry over. Sharing is not an
option: the LSP client is local, and two editors would send one server
conflicting `didOpen`s and edits. The other laptop is named by its
certificate: NPRPC's `SessionContext` carries the client certificate's
SHA-256 (`quic_client_fingerprint`, `quicClientFingerprint` in Swift), the
client identity everything else can use.

## The host's interfaces

The contract is `idl/editor_host.npidl` (module `lava.editorhost`), generated
into the `LavaEditorHostAPI` target by `scripts/gen_stubs.sh`. One object per
concern, each mirroring one of the editor's seams, so the editor's remote side
is a thin adapter and the host's side is the editor's own `Local…` code behind
a servant. `EditorHost` is persistent: `Hello` checks the protocol version
(`HostProtocolVersion.current`), and `OpenWorkspace` hands out this session's
`Workspace`, which hands out the rest. Decisions the sketch below did not have:

- **A write is three calls**: `BeginWrite` (checks the mtime, returns a token),
  `WriteData` (a `client_stream` into a file beside the original), and
  `CommitWrite` (the rename, answering with the new `FileInfo`). A client
  stream's method returns nothing, so the commit is its own call — which is
  also what makes a dropped connection harmless.
- **Search lines carry their text**, not a preview: a line's identity is a
  hash of its text that differs between processes, so the editor builds the
  preview and the hash itself.
- **Results come in batches**: `Files` streams `vector<string>`, a few hundred
  paths a message rather than one; `SearchBatch` is a message because the last
  one says whether the search stopped at its limit (`capped`).
- **Fields avoid Swift keywords** — npidl does not escape them, so a field
  named `protocol` does not compile.
- **Language servers' output is one ordered stream** of stdout, stderr and the
  exit, so "exit after the output drained" needs no second channel.

The sketch it grew from:

```text
interface RemoteFileSystem {
  Stat(path) -> FileInfo;
  List(dir) -> vector<DirEntry>;                 // the project tree's lazy listing
  Read(path) -> stream<FileChunk>;               // FileInfo first, then bytes
  Write(path, expectedMTime) -> client_stream<bytes> -> FileInfo;
  Trash / Rename / CreateFile / CreateFolder;
  Watch() -> bidi_stream<folders, changed>;      // inotify on the host: the set to
                                                 // watch in, debounced changed sets out
}

interface RemoteSearch {
  Search(query, options) -> stream<SearchHit>;   // ripgrep, cancellable
  ListFiles(root) -> stream<string>;             // Find File, warming order
}

interface RemoteGit {
  Status(); Contents(path, revision); Stage; Unstage; Discard;
  StageContents; Commit; Log(limit); Changes(oid); Blame(path, oid);
  Branches; Worktrees; Checkout; Stash; PopStash; Patch;
  HeadFolders();                                 // watched through RemoteFileSystem.Watch
}

interface RemoteProcesses {
  // A language server: the editor's LSP client stays local and talks
  // JSON-RPC to these bytes as it does to a local pipe today.
  SpawnLanguageServer(config, root) -> bidi_stream<bytes, bytes>;
  // A terminal: bytes both ways, plus resize and exit.
  SpawnTerminal(cwd, size) -> bidi_stream<TerminalInput, TerminalOutput>;
}
```

**Files always stream**, whatever their size. A call that returns bytes and
sometimes fits works in testing and breaks on somebody's large log — the
lesson of the shared-memory reply cap in AGENTS.md — and one path for every
file brings cancel, progress and backpressure with it. A QUIC stream is
cheap, so a small file costs about what one call would, and NPRPC's
server streams are pulled, which suits reading. A write checks
`expectedMTime` when it opens, goes into a temporary file, and is renamed
over the original only when the client says it is complete: a connection
that drops mid-save leaves the old file as it was. The editor still waits
for the whole file before showing it, as it does locally — streaming changes
the wire, not the document model.

One thing in the client is the laptop's and must not be: `initialize` sends
the editor's pid as `processId`, which clangd and sourcekit-lsp watch to exit
when it is gone. On a host that pid is a stranger's or nobody's, so the host
rewrites it to its own (or the remote `WorkspaceProcesses` sends null).

The LSP client deliberately stays on the laptop. `LavaLSPCore` already
handles a server answering empty before it has loaded the build, refreshes,
crash quarantine, the semantic-token cache and its warming — all of that is
editor policy, and moving it would mean a second copy of it on the host. The
host only pipes bytes to the server process. Paths in LSP messages need no
translation: the remote server sees the remote paths the editor uses.

## The host

`Sources/LavaEditorRemote` is both ends of the wire that are not generated:
the conversions between the editor's value types and the IDL's (`Wire.swift`),
and the host's servants, each over the editor's own `Local…` code.
`Sources/LavaEditorHost` is the `lava-editor-host` binary around them. Tests
run the servants in-process over shared memory and TCP — two transports are
two sessions, which is what a take-over needs — and start the real binary
for QUIC (`Tests/LavaEditorRemoteTests`).

```text
lava-editor-host [--port N] [--hostname NAME] [--state DIR] [--grace SECONDS]
                 [--idle-exit SECONDS]
```

- **State** is `~/.config/lava-editor-host/`: `clients.pem`, which the
  bootstrap fills and without which the host will not start, and the host's
  own `host.pem` and `host.key`, made with `openssl` on first start.
- **One per user**: `$XDG_RUNTIME_DIR/lava-editor-host/host.lock` is held for
  the host's life, and `host.ior` holds its reference. A second start prints
  the running host's reference and exits, so the bootstrap runs the same
  command either way. The reference is the only line on stdout.
- **The certificate's name is fixed**, `lava-editor-host`
  (`HostCertificate.serverName`), and the editor checks against it
  (`RpcBuilder.quicClientServerName`, added to nprpc for this) rather than
  the address it dialled: a host is reached at whatever address the laptop
  has for it, which its certificate cannot know, and what identifies it is
  the certificate itself, pinned by the bootstrap.
- **Everything below `EditorHost` is the session's**: activated on a
  transient POA with the caller's context and `privateSession`, so another
  client cannot call it and the session's disconnect releases it. A
  workspace hands out one `Files`, `Search`, `Git` per session, and `Git`
  one repository object per working tree, because a Swift proxy does not
  release its reference — asked again, the same object comes back, and
  nothing grows with use.
- **A take-over revokes** the old workspace's lease: its objects refuse with
  the new machine's name, its watches stop, and its `Events` stream says
  `takenOver`. The same session opening the same folder again gets the same
  workspace.
- **A read is the whole file before the first chunk**, and a search runs
  ripgrep to its end before the first batch, so a failure is raised rather
  than cutting the answer short. The cost: cancelling a search does not stop
  ripgrep on the host (a search is capped at its limit, so that is at most
  one walk).
- **Language servers and shells** run on the host, outliving the
  connection (below).

### Language servers and shells

`RemoteProcesses` (`Sources/LavaEditorRemote/HostProcesses.swift`) starts
both: `LanguageServer(command, directory)` and `Shell(cols, rows,
directory)` each return an id, and `Attach(id, next)` is a `bidi_stream` of
input one way and numbered events the other. Starting and attaching are
separate so that a process outlives its stream:

- **It belongs to the host.** A connection that drops ends the stream and
  detaches the process; it runs on for the grace period, and is ended then
  if nobody attached. Only `Stop` ends it sooner. Only the laptop that
  started it may attach — its certificate's fingerprint, or its name over a
  transport without one — and another laptop taking the folder over ends
  the old one's processes, which its editor has no client state for.
- **Nothing is lost or doubled across a drop.** Output events are numbered
  and kept until the editor says it has them (`received`, every 32 events or
  256 KiB); an attach asks from the first one it lacks. Input is counted
  where it lands on the host, and every event says how much (`inputTaken`);
  the editor keeps what the host has not confirmed and sends it again after
  `attached`, along with a closed stdin and the terminal's size. So the LSP
  client, whose framing a lost byte would break, sees a pause and nothing
  else — and so does a shell, which keeps its variables, its jobs and its
  scrollback.
- **Backpressure, not loss.** The host keeps at most 16 MiB of a server's
  output (4 MiB of a shell's) that the editor has not confirmed; past that it
  stops reading the process, which blocks on its output as a program does in
  a paused terminal. Stream writes wait for the reader's credits both ways.
- **Servers see the host, not the laptop.** `processId` in `initialize` is
  rewritten to the host's pid (clangd and sourcekit-lsp exit when it goes),
  and servers start in a login shell's environment, read once: the host was
  started by a non-interactive ssh command whose `PATH` has no toolchain.
  Shells are login shells in a PTY on the host (`PtySession`, moved to
  `LavaTermCore` for this — `LavaTerminal` has the UI).

On the editor's side `RemoteProcessChannel` is one process across
sessions: it attaches on each new session, and a stream that ends with no
exit is how an idle window notices the connection went. A server the host
no longer has — the grace period ran out, the host was replaced — reaches
the LSP client as an exit, which restarts it on whatever host answers now;
a shell prints why it ended.

Checked headless against the real host through the stand-in ssh: clangd
started there (a child of the host, its diagnostics in the window), a shell
in the project with the host's `HOME`; the host paused for 40 s, past the
idle timeout — "Lost the connection", then "Reconnected", the same shell
with its variable set and the same clangd answering an edit; and the editor
killed outright, after which the host ended both 90 s later (the idle
timeout and the grace). `Tests/LavaEditorRemoteTests/RemoteProcessesTests`
cuts a TCP connection through a proxy in the test, twice while a server is
being written to, and checks every byte came back once, in order.

Two transports did not end a session's streams when its connection went —
nprpc's TCP on both sides, and QUIC on the server's — so a servant reading
a stream from a client that had gone waited forever. Both do now (nprpc
d3b6883, 4691f30), as shared memory already did.

Two things in nprpc's Swift runtime had to change first, both found here:
a servant's `sessionContext` was a field on the servant, so two clients'
calls at once could read each other's session (now per thread); and an
activated Swift servant was never released, so a transient object's servant
outlived its session and no deinit ever said the client had gone (now
released when the POA lets go).

## The editor's side

`RemoteWorkspace` (`Sources/LavaEditorRemote/RemoteWorkspace.swift`) is the
seam over a host: `RemoteWorkspaceFiles`, `RemoteWorkspaceSearch`,
`RemoteWorkspaceGit` and its `RemoteWorkspaceRepository`, each the
generated proxies plus `Wire.swift`'s conversions. The seam is synchronous,
so every call waits for its answer (bounded, so a host gone quiet is an
error, not a hung window); the editor already makes the slow ones from
workers. A failure keeps the type the editor handles locally — a
`FileAccessError` for a path, `ProjectSearchError.failed` for a search,
`GitCheckoutError` for a refused checkout — with the host's wording, and
a git failure is a `HostFailure` carrying git's own message. Proxies wait
30 s (files), 60 s (git) and 120 s (search) rather than nprpc's 1 s.

A window is local or remote for its life: `EditorSession(seam:)` takes a
`WorkspaceSeam`, built once at launch.

```text
LavaEditor --remote <reference, or a file holding it> /path/on/host [file…] [--take-over]
```

connects before the window opens. The laptop's certificate is
`~/.config/lavaeditor/remote/client.pem` (made on first use, `RemoteIdentity`),
and the hosts it trusts are `hosts.pem` beside it — until the bootstrap
exists, the host's `host.pem` goes there by hand and `client.pem` into the
host's `clients.pem`. The TLS settings go onto the process's running
`Rpc` (`configureQuicClientTls`, `configureQuicClientServerName`), since
the selection extensions start it first at launch.

A remote window leaves this laptop's records alone — the saved session,
recent files and folders, `lastWorkspace` — which name local paths
(`EditorSession.isRemote`). Its language servers and shells run on the
host, never here against a folder that is not here. Another editor taking
the folder over puts a notice in the window.

**Opening one from the editor**: File → Open Remote Folder… (or Alt+X) is a
minibuffer for `host:/path`, `host:~/path` or a host alone (its home), with
the recent remote folders under it (`Sources/LavaEditorApp/RemoteFolders.swift`).
The folder opens in a new window — a window's seam is fixed for its life —
which is this editor started again with `--remote`; the minibuffer follows
that process's stderr, kept in `$XDG_CACHE_HOME/lavaeditor/remote/<host>.log`,
showing the bootstrap's steps until the new window prints that it connected,
or the reason it exited. A folder open on another machine offers to take it
over (Enter again). The same laptop is not another machine: a second window
on a folder one already has takes it from that window, which says so.
Recent remote folders are the jump list's "Remote Folders" section, written
by the remote window once connected; each item is the editor's own
`--remote <host> <path>`, with no local path for the dock to find missing,
so the dock offers them as File → Open Recent Remote Folder does.

**A remote window says so**: the status bar starts with the host's name and
a dot — green while it answers, the accent colour while reconnecting, red
when it could not — and the title is `LavaEditor — <host>`.

**What the host lacks is said up front.** `EditorHost.MissingTools` names
whichever of `rg`, `clangd`, `sourcekit-lsp` and `pylsp` is not on the host's PATH,
and the window says so when it connects, with what each is for. A server
missing there is refused by name rather than started to fail; a search
says ripgrep is not installed on the host. The host's PATH is a login
shell's (read once at start, `/usr/bin/env -0` under `$SHELL -l`): it was
started by a non-interactive ssh command, whose PATH misses `~/.cargo/bin`
and toolchains in `/opt`.

Checked headless against a host on the same machine: the tree, a document
with its gutter against HEAD, saving (the mode kept, nothing left beside
the file), a file made outside appearing in the tree, project search,
Source Control's changes and COMMITS, and a commit from the panel.

## The seam in the editor

What changes first, and with no behaviour change: everything that touches the
disk goes through one protocol, with today's code as its local
implementation.

| Today | Through | |
|---|---|---|
| `EditorDocument.load` / save, Revert File, the diff's reads, re-reads after a checkout or an agent's edit | `WorkspaceFiles.read` / `write` | done |
| `ProjectTree` listing, Find File's folders and details | `WorkspaceFiles.list` / `info` | done |
| New File, New Folder, Rename, Move to Trash, discarding untracked files | `WorkspaceFiles` | done |
| `ProjectFiles.list` (`rg --files`) for Find File's project list | `WorkspaceSearch.files` | done |
| `FolderWatcher` (inotify) on the tree's open folders and `.git` | `WorkspaceFiles.watcher` | done |
| Blame's watch on where HEAD lives | `headFolders` from the repository, watched through `WorkspaceFiles.watcher` | done |
| `ProjectSearchEngine` (ripgrep), and its re-reads of files whose edits were saved or discarded | `WorkspaceSearch.search` | done |
| `GitRepository`: the gutter's HEAD copy, Compare with HEAD, the diff view, Source Control, COMMITS, blame, the branch picker | `WorkspaceGit` → `WorkspaceRepository` (`GitRepository` the local one) | done |
| The Agents view's worktrees and agent tabs' branch labels | with the agents, which run on the laptop | |
| `LanguageServers` spawning a process | `WorkspaceProcesses.languageServer` (bytes; the client stays here) | done |
| Choosing a server (root markers, compile databases), warming's list and reads | `ServerFiles` from `WorkspaceFiles`, `WorkspaceSearch.files` | done |
| `TerminalSession` spawning a PTY | `WorkspaceTerminals` (`Sources/LavaTermCore`; bytes and a size, the screen stays here) | done |

`WorkspaceFiles`, `WorkspaceSearch` (`Sources/LavaProjectCore`),
`WorkspaceGit` (`Sources/LavaGitCore`) and `WorkspaceProcesses`
(`Sources/LavaLSPCore`) are synchronous, as every caller is, and
`WorkspaceTerminals` (`Sources/LavaTermCore`) hands back a shell that
streams; `EditorSession.files`, `.workspaceSearch`, `.git`, `.processes` and
`.workspaceTerminals` are the window's, and the `Local…` implementations today's code, which the host will
run too. LavaLSPCore depends on none of the others, so choosing a server asks
its three questions of the disk — exists, modified, read — as `ServerFiles`
closures the app builds from the window's files.
A repository crosses as `any WorkspaceRepository`; what it answers with —
statuses, logs, blame, contents at a revision — are LavaGitCore's value
types already. Unsaved buffers stay out of
search: the panel searches them itself and lays them over the answer,
whichever machine it came from. What is the
laptop's whatever the folder — settings, caches, session and workspace
files, extensions, the home folder's tools — stays off it on purpose.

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

1. **The seam**, locally — done (November 2026). No new feature; the editor
   reaches its folder only through the protocols above. What is left on
   `GitRepository` and local processes directly is the agents', which run on
   the laptop.
2. **The host with files, search and git.** Open a remote folder: the tree,
   documents, saving, search, Source Control, blame, the diff view. The IDL
   is written (`idl/editor_host.npidl`), the host serves it, and
   `LavaEditor --remote <ssh destination> /path` sets everything up over
   ssh and opens the folder (Connecting, and below), and so does File →
   Open Remote Folder…, with recent remote folders in the menu and the
   dock. Not planned for now: a TCP fallback for networks that block UDP,
   which would need more of nprpc than a proxy over ssh is worth.
3. **Language servers and terminals** on the host — done (November 2026,
   Language servers and shells above), with the grace period and the
   editor reattaching.
4. **Extensions** on the remote side.
5. **Reconnecting** — done (below; processes with phase 3).

## Reconnecting

Every object a host hands out is its session's, so a dropped connection
leaves a window holding nothing that answers. `RemoteConnection`
(`Sources/LavaEditorRemote/RemoteConnection.swift`) is the window's hold on
the folder across that: every seam call goes through it, and one that fails
because the session is gone — `RpcError` `connectionFailure` or
`noEndpoint`, or `ExceptionObjectNotExist`/`ExceptionBadAccess` from a host
that no longer knows its objects — reconnects and runs once more on the new
session's objects. Not a timeout: a slow search is not run twice.

- **Same host first, for 5 s**: a laptop that slept past the idle timeout
  finds its host still there, and `hello` + `OpenWorkspace` on the
  persistent `EditorHost` are all it takes (40 ms on loopback, no ssh).
  Then **`reach`**: the ssh bootstrap again, for a host that was replaced
  or a machine that restarted.
- **One reconnect at a time**; calls that failed meanwhile retry on its
  session. A call still waiting on the old session is given up as soon as a
  newer one exists — it waits on a port nobody answers, and the window
  would wait with it — which is safe, since its session's objects are gone
  and it can have done nothing.
- **Watches open again** on each new session with the folders they had, and
  a watch's stream ending under it is how a window nobody is typing in
  notices first: it reconnects from the background, backing off up to 30 s
  while there is no network. A repository finds its tree again by its root.
  Events (`takenOver`) are listened for again.
- **The window says so**: "Lost the connection to … — reconnecting…",
  "Reconnected to …", or why it could not.
- **A stopping host closes its connections** (nprpc 08b67d3, `CONNECTION_CLOSE`
  before the socket goes; the host drops its runtime on SIGTERM), so a
  replaced host is noticed at once instead of after the idle timeout.

Checked against the Debian container: paused for 45 s (a laptop asleep:
neither side hears the other), the window said it had lost the connection,
and on its own after resuming said it was back, with a file made there
meanwhile in its tree. `Tests/LavaEditorRemoteTests/ReconnectTests` covers a
host that went away (found through `reach`) and one still there that has
forgotten the window (found without).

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

Settled: authentication is mutual TLS set up over `ssh` (Connecting), there
is one host per user per machine with objects per session (above), and files
always stream (the IDL sketch).

- **The semantic-token cache** stays on the laptop, keyed by path as for a
  local file: a folder on another machine is rarely at the same path as
  one here, and a stale entry is only checked against the text anyway.
- **ripgrep and the language servers missing** on the remote: the editor
  says so (above); nothing is shipped alongside the host.
