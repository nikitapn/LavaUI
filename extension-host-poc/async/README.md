# Host-driven Swift concurrency in a WASM guest

The prototype [ADR 004](../docs/adr-004-extension-view-model.md) asked for
first. A WASM guest is single-threaded. Can extension code still be plain
`async` Swift, with the host driving it?

Yes. The guest's model runs four things at once on one thread, driven only
by calls from the host:

- a ticker on `Task.sleep`;
- 8 MiB echoed through `cat`, with the writer suspending whenever the host
  holds a megabyte for the process;
- `clangd` asked `initialize` over its stdio, framed and unframed in Swift;
- a task cancelled in the middle of `Task.sleep`.

```text
   65.0 ms  model: started
  121.1 ms  tick 1
  165.2 ms  tick 2
  …
  341.0 ms  tick 6
  344.9 ms  echo: 8388608 of 8388608 bytes back, intact, cat exited 0, the writer waited for room 10 times
  377.8 ms  lsp: clangd clangd version 23.1.5 linux x86_64-pc-linux-gnu answered initialize in 0.030895691 seconds
  378.8 ms  lsp: server exited 0
  400.5 ms  cancel: the sleeper ended with CancellationError 0.000897602 seconds after cancel()
  801.1 ms  cancel: its timer fired meanwhile, and nothing ran twice
  801.4 ms  host: the guest finished with 0 after 3099 calls into it, 312.9 ms inside them; 9 timers
```

## Build and run

Swift 6.4.3 and its `swift-6.4.3-RELEASE_wasm` SDK (`swift sdk list`).

```sh
./async/build.sh
.build/async-host/release/async-extension-host .build/async-guest/wasm32-unknown-wasip1/release/Model.wasm
```

Run these from `extension-host-poc/`. The host uses the WasmKit 0.5.0 that
the [core prototype](../README.md) pinned, from its dependency cache.

## How it works

**The executor** (`guest/Sources/HostAsync/HostExecutor.swift`) is the
guest's default and main executor. It is installed with
`_createExecutors(factory:)`, the executor factory of SE-0471, before the
first task.

- Every job goes into its queue: a new task, a resumed continuation, a
  cancelled sleep.
- Each export the host calls (`lava_start`, `lava_event`) ends by running
  that queue until it is empty.
- A job scheduled for later (`Task.sleep`) reaches its `SchedulingExecutor`
  conformance and waits on a host timer, whose event queues it again.

The older runtime hooks (`swift_task_enqueueGlobal_hook` and its delay and
deadline siblings, which JavaScriptKit's event loop sets) were the first
attempt. They saw new tasks, but `Task.sleep` never reached them. Since
Swift 6.2 a sleep asks the default executor, which only the factory
replaces, and the ticker hung.

**The capabilities** (`guest/Sources/HostAsync/Host.swift`, the host's
`main.swift`) never block the guest:

- `process_start` returns a handle.
- `process_write` queues the bytes on the host and returns at once. It
  returns 1 when the queue is past its limit (1 MiB), and a `writable`
  event follows when the queue has drained below half. The SDK's `write`
  suspends on that event.
- The process's output arrives as `stdout`/`stderr` events, with at most 16
  chunks in flight per pipe. A guest that does not keep up stops the host
  reading, which pauses the process rather than filling memory.
- `exited` comes after the last output.
- The SDK turns these events into an `AsyncStream` and continuations.

**The host** calls the guest only from one serial queue. Reader, writer and
timer threads post events to that queue, so the instance is never entered
twice.

## What it showed

- **One-thread `async` works.** `for await` over a process's output,
  `async let`-style concurrent tasks, `Task.sleep`, and cancellation behave
  as they do natively. A cancelled sleep resumes within a millisecond, and
  its timer firing later finds nothing to run.
- **Timers are only as tight as the host's.** Ticks asked for 40 ms land
  44 ms apart, the slack of `DispatchQueue.asyncAfter`.
- **The guest's own work is interpreter work.** Of the 800 ms run, 313 ms was
  spent inside the guest. Most of it was the echo's byte-by-byte checksum of
  8 MiB under WasmKit's interpreter. The cancellation first appeared to take
  11 ms; that was printing `type(of: error)`, whose first metadata demangling
  is slow under the interpreter. Extension code should avoid reflection on
  hot paths.
- **Size.** The guest is 12.7 MB stripped, nearly all of it Foundation
  (`JSONDecoder` from FoundationEssentials). A guest SDK that keeps to the
  standard library would be far smaller.

## Caveats

- `_createExecutors`, `ExecutorFactory`, `MainExecutor` and
  `SchedulingExecutor` are SPI (`ExperimentalCustomExecutors`,
  `ExperimentalScheduling`) in Swift 6.4. The SDK pins its toolchain, and
  the executor stays internal to the SDK so extension code never names
  them. A Swift release that changes them changes one file.
- A long synchronous loop in the guest still blocks every task in that
  instance until it yields. The fuel and epoch deadlines of the core
  prototype are what end a runaway one. They are not wired up here.
- WASI here is WasmKit's full `WASIBridgeToHost`, not the core prototype's
  restricted list. The capability boundary is not what this prototype tested.
