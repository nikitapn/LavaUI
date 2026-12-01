# ADR 004. Run extension views in LavaEditor and models with the workspace

**Status** Accepted for editor integration.

## Context

A view should respond to input while the workspace host is busy or
disconnected. The same extension also needs to run workspace operations on
the machine that owns the files and tools. [ADR 002](adr-002-wasm-view-layout.md)
establishes guest-side layout and native draw replay.
[ADR 003](adr-003-swift-guests.md) establishes the Swift-only core-WASM ABI.
This decision adds the same view and model boundary for local and remote
workspaces.

## Decision

Build and package the extension once. A Swift package can contain a view
target, a model target, and a shared module of extension-defined message
types. An extension with both roles ships `view.wasm` and `model.wasm`.
LavaEditor chooses where to instantiate the model when it opens the
workspace. The view uses the same API in either mode.

| Workspace | View | Model | Delivery |
| --- | --- | --- | --- |
| Local | WASM store inside LavaEditor | Separate WASM store inside LavaEditor | In-process message queue |
| Remote | WASM store inside LavaEditor | WASM store in the workspace extension host | Generic NPRPC messaging over the workspace connection |

The view owns focus, selection, scrolling, drag, animations, Yoga layout,
and draw capture. Font measurement, shaping, and image services used for
drawing run on the editor's machine. LavaEditor validates and replays the
frame through its existing rendering path. Keeping the producer local
supersedes the earlier plan to send remote extension draw lists over the
workspace connection.
[Embedded frame validation](../../Sources/LavaUI/EmbeddedDrawFrame.swift)
[Earlier remote extensions plan](../../docs/lavaeditor-remote.md#extensions)

The model owns workspace operations and their authoritative state. It runs
on a queue separate from view execution when it is inside LavaEditor. The
view reads the latest local snapshot and sends semantic actions
asynchronously. For example, expanding a group in a test panel can update
the view immediately. Running its tests sends an action to the model,
which publishes progress as the tests finish. The editor can draw the
next frame while that action is pending.
[Workspace service boundary](../../Sources/LavaEditorApp/WorkspaceSeam.swift)

## View and model messages

The extension defines the payloads for its actions, replies, snapshots,
and updates. The SDK's codec is BinaryCoding ([async/coding](../async/coding)):
shared Swift `Codable` types to compact, self-describing bytes, with only
the standard library, since a guest without Foundation is half the size
([async/README.md](../async/README.md)). It is 46% of JSON's size and 70% of
a binary property list's, and it treats its input as untrusted. A paired view and
model may choose another encoding and agree on their payload schema
version. The extension's payload schema and the SDK's core-WASM ABI have
separate versions.

### One channel per view and model

A view and its model share a single channel, and either side may send any
message at any time. The host does not distinguish requests, replies and
updates. An extension that wants a reply matched to its request uses a
correlation helper in the SDK, written in Swift on top of the channel.
The host guarantees three things, which every extension would otherwise
reinvent:

- **Whole messages, in order.** One `send(bytes)` arrives as exactly one
  `onMessage(bytes)` on the other side, never split or joined, in the
  order sent.
- **A reset event.** Both sides hear `onReset` when the channel starts
  over — a remote connection dropped and came back, or the model instance
  was replaced. Bytes alone cannot tell a view its snapshot is stale.
- **Bounded queues.** Each direction holds a bounded number of bytes. A
  view's `send` fails at once when its queue is full and never blocks, so
  a stalled model cannot freeze input. A model's `send` may wait for
  room, since the model runs on its own queue. Dropping or merging
  intermediate updates, such as keeping only the latest snapshot, is the
  extension's choice.

LavaEditor delivers the channel in process for a local workspace. For a
remote one, the extension host carries it as a stream over the workspace's
NPRPC connection. The local case uses the same encoded messages as the
remote one rather than a direct call, so that a local test exercises the
remote behaviour. Host capabilities for workspace access are granted
separately from message delivery.

The SDK makes the extra code small: the shared module's `Codable` message
types and a `Channel<ViewMessage, ModelMessage>` reduce the common case
to `channel.send(.runTests(group))` and a `switch` in the receiving
handler.

### On reset

On `onReset`, replace the view's model snapshot and discard updates from
the previous session. Preserve transient view state where it still applies
to the fresh snapshot. Retry actions with side effects only when the
extension defines how to resolve or safely repeat them. LavaEditor owns
unsaved document text and checks the document revision before applying an
edit sent back by a model.
[ADR 003 document contract](adr-003-swift-guests.md#decision)

## Single-threaded instances

Swift for WASI has no threads (`wasi-threads` is experimental), so each
view and model instance is single-threaded and driven by the host. The
host calls in — `onMessage`, `onReset`, a frame, a timer, a process event
— and each call returns promptly. Separate view and model instances keep
the view responsive whatever the model is doing. A call that runs too long
is interrupted by the fuel or epoch deadline, which discards the instance.

Long work is therefore never a blocking call. A model starts it through a
host capability and hears about its progress as events.

- **Swift concurrency.** The SDK's executor is the guest's default and main
  executor, installed with SE-0471's executor factory
  (`_createExecutors`), and is a `SchedulingExecutor` for `Task.sleep`.
  After each event the host delivers, the SDK runs queued jobs until none
  is left, then returns. Continuations waiting on an event resume when it
  arrives, so `async`/`await` works on one thread. A delayed job waits on a
  host timer. The runtime's older enqueue hooks, which JavaScriptKit's event
  loop sets, are not enough: since Swift 6.2 `Task.sleep` never reaches
  them. Prototyped in [async/](../async/README.md). A ticker, an 8 MiB echo
  through `cat` with write backpressure, `clangd`'s `initialize`, and a
  cancelled sleep all interleave on one thread as they would natively. The
  factory and executor protocols are SPI in Swift 6.4, so the SDK pins its
  toolchain and keeps the executor internal.
- **Processes.** The host starts a native process, holds its pipes and does
  the blocking reads and writes on its own threads. `write(handle, bytes)`
  queues on the host and returns at once. Past the queue's limit the call
  says so, and a `writable` event follows once the queue drains. Output
  arrives as `onOutput(handle, stdout|stderr, bytes)`, then
  `onExit(handle, status)`. The SDK turns these into an `AsyncStream`, so
  a model can write `for await chunk in server.output { … }`.
- **Forwarding a language server.** A model can start a native LSP server
  through that capability, frame its messages (`Content-Length`) in Swift,
  and pass them to the view over the channel or to the editor. This is for
  protocols the editor does not speak: a debug adapter, a test runner's
  stream, or requests its LSP client does not make. An extension that only
  provides a language server declares the command in its manifest
  instead. The editor's own client then runs it through
  `WorkspaceProcesses`, on the host for a remote folder, with its
  restarts, semantic-token cache, problem list and reattaching. No
  language-server bytes pass through WASM in that case.

## What a model may ask, and of whom

A model's imports (`lava_model_v1`, `Sources/CLavaModelHost`) fall into two
groups by which machine answers them, and the split is what keeps a remote
workspace from being a special case.

- **The workspace** answers on the model's own machine — the host, for a
  remote folder: processes, timers, and files (`file_read`, `file_write`,
  `file_list`; `HostFiles` in the guest SDK). File calls return a request id
  and answer through `lava_event`, like processes, so a slow disk never holds
  a guest inside a host call where no deadline reaches it. Paths resolve
  inside the workspace root with links followed (`WorkspaceScope`); writes
  are atomic. They read the disk, not the editor's unsaved buffers.
- **The editor** answers where the view is: `open_file` (path, line,
  column) and `show_notice` (`ModelEditor`). These are requests, not
  calls: they return at once, the editor acts after, and a remote host
  forwards them over the model's channel (`ExtensionEventKind.openFile`,
  `.notice`), dropping them while no view is attached. The path is checked
  against the workspace on the model's machine, before it travels. A
  model gets ten in a burst and four a second after that.

Confining file calls to the workspace is about mistakes — a path built from
a compiler message, a `../` — not a sandbox: a model can start processes,
and they can reach whatever the user can.

## Commands on a model

The extension kinds that used to need a native library — `command`,
`selectionEdit`, `documentActions` — can be served by `model.wasm` instead:
a manifest with a `model` and no `library` gets them answered by the model
(`InstalledCommand.servedByModel`). A model can serve them and pair with a
view at once.

The editor keeps **one instance per extension for this**, separate from any
view's instance, started on first use and kept for the session —
discovery runs every time typing pauses, and starting a module each time
would be most of its cost. It runs where views' models do: in the editor,
or on the host for a remote folder. A request is an `invoke` event (11)
carrying an `EditorInvocation`; the model answers once with
`invocation_reply` and an `InvocationResult` (both in
`LavaExtensionProtocol`, stdlib-only, encoded with `LavaBinaryCoding`). In
the guest SDK it is `EditorCommands.serve { invocation in … }`, each
request in a task of its own.

The editor applies an answer exactly as it applies a library's
(`ModelCommands+Kinds.swift` converts it into the native outcome): edits as
one undo step and only if the document has not changed since; problems by
file; line actions after the same checks; a notice. Files to open go through
`ModelEditor.openFile` while the request runs, so they are checked against
the workspace like any other. Deadlines are the native ones — 30 s a command,
10 s discovery, 10 minutes an action — except a selection edit, which gets
15 s rather than 5 because the first request also compiles the module. A
request the editor stops waiting for is abandoned, freeing one of the
model's 16 slots; a model that stops is started again on the next request.

`Examples/TextCommands` is a model-only extension with all three kinds.

## Model lifetime

A model is stateful on the host, like a language server: a test run in
progress is its state. A dropped connection detaches the model instead of
ending it. The model keeps running for the same grace period as the host's
language servers and shells (`HostProcessTable`, 60 s), and only the
laptop that started it may reattach. On reattach both sides hear
`onReset`. The view asks for a fresh snapshot, and the test run has
carried on meanwhile. A model the host no longer has is started again,
and its view hears `onReset` the same way.

## First integration check

Run the same extension bundle against a local workspace and a remote one.
Give the model a deliberately slow operation and verify that input,
scrolling, and repaint continue in the view while the reply is pending.
Check that both placements decode the same payloads, that a reconnect
refreshes the model snapshot, and that frame replay works in both
`LAVA_CLIENT` rendering modes. Start a native process from the model and
read its output with `for await`, to confirm that the host-driven executor
resumes the model on output events.
