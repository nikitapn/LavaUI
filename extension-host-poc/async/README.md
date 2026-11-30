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

Run these from `extension-host-poc/`. The WasmKit host uses the WasmKit
0.5.0 that the [core prototype](../README.md) pinned, from its dependency
cache. The Wasmtime host (`async/wasmtime`, C++ over the 40.0.4 C API) is
built when the core prototype's Wasmtime download is there
(`scripts/build.sh --dependencies-only`):

```sh
.build/async-wasmtime/async-extension-host-wasmtime .build/async-guest/wasm32-unknown-wasip1/release/Model.wasm
```

`WASMTIME_CACHE_CONFIG` names a Wasmtime cache configuration file, a TOML
`[cache]` table with a `directory`, to keep the compiled module between
runs.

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
- **Size.** See below: 6.06 MB without Foundation.

## Under Wasmtime

The same `Model.wasm`, unchanged, under a host of the same shape over
Wasmtime's C API (`async/wasmtime/async_host.cpp`). The executor lives in
the guest, so the engine only delivers events. Every scenario passes:

```text
 2141.5 ms  model: started
 2157.8 ms  echo: 8388608 of 8388608 bytes back, intact, cat exited 0, the writer waited for room 5 times
 2172.3 ms  lsp: clangd clangd version 23.1.5 linux x86_64-pc-linux-gnu answered initialize in 0.014114675 seconds
 2172.9 ms  lsp: server exited 0
 2182.6 ms  tick 1
 …
 2384.1 ms  tick 6
 2404.5 ms  cancel: the sleeper ended with CancellationError 3.4292e-05 seconds after cancel()
 2804.8 ms  cancel: its timer fired meanwhile, and nothing ran twice
 2804.8 ms  host: the guest finished with 0 after 408 calls into it, 28.0 ms inside them; 9 timers
```

| | WasmKit 0.5.0 | Wasmtime 40.0.4 |
| --- | ---: | ---: |
| Ready to run (compile and instantiate) | 49 ms | 2,140 ms cold, 142 ms from its cache |
| Time inside the guest, whole run | 313 ms | 18–28 ms |
| 8 MiB echo through `cat` | ≈270 ms | 16 ms |
| `clangd` `initialize`, request to answer | 31 ms | 13–14 ms |
| Tick spacing asked for 40 ms | 44 ms | 40.3 ms |
| Cancelled sleep resumed after `cancel()` | 0.9 ms | 0.04 ms |

- **Guest work is ~15× faster under Wasmtime's JIT.** The echo and the
  language server are done before the first tick, so this run shows no
  interleaving. The WasmKit run shows it, and the executor is the same
  code.
- **Wasmtime pays at start.** It compiles the 12.7 MB module with Cranelift
  every time unless its cache is configured; with the cache, 142 ms,
  matching [ADR 001](../docs/adr-001-runtime.md)'s 146 ms. WasmKit compiles
  lazily and is ready in 49 ms, then interprets.
- **The hosts differ only in plumbing.** The C++ host reads 64 KiB at a
  time, so it made 408 calls into the guest to WasmKit's 3,099 for the
  same bytes, and its timers are plain sleeping threads rather than
  `DispatchQueue.asyncAfter`, hence the tighter ticks.

## Without Foundation

The guest now links only the standard library, `_Concurrency` and the SDK.
JSON is `JSONValue` (`guest/Sources/HostAsync/JSONValue.swift`), a small
parser over bytes, instead of FoundationEssentials' `JSONDecoder`. The LSP
framer finds `\r\n\r\n` with a byte search: `firstRange(of:)` links all
of Swift's regex engine (`_StringProcessing` and `_RegexParser`, 4,700
functions).

| Guest | Stripped size |
| --- | ---: |
| With FoundationEssentials | 12.7 MB |
| Standard library only, `firstRange(of:)` still in | 7.6 MB |
| Standard library only (now) | 6.06 MB |
| Floor: one `log` call and nothing else | 5.57 MB |

The floor is the whole standard library and its Unicode tables. Its
archive is not built for dead-stripping, so `-Osize`, `-function-sections`
and `--gc-sections` change almost nothing (6.05 MB). The SDK, the
concurrency runtime and this model add about 0.5 MB to it. Only Embedded
Swift goes below the floor, and LavaUI cannot be built for it.

| | 12.7 MB guest | 6.06 MB guest |
| --- | ---: | ---: |
| WasmKit, ready to run | 49 ms | 26 ms |
| Wasmtime, cold compile | 2,140 ms | 972 ms |
| Wasmtime, from its cache | 142 ms | 62 ms |

## Messages without Foundation: BinaryCoding

`async/coding` is the codec a view and its model use on their channel:
`Codable` to bytes and back with nothing but the standard library, built
for the guest and natively (`swift test --package-path async/coding`). The
format is described in `Sources/BinaryCoding/Format.swift`.

- **Self-describing, with tagged values.** A decoder checks every type and
  steps over a field it does not know, so peers a field apart still talk.
  Order does not matter, and an integer reads into any type it fits.
- **Key names once per message**, in a table, referred to by index.
  Integers are LEB128, signed ones zigzagged. `[UInt8]` is written whole.
- **Untrusted input.** Lengths are checked against the bytes left, nesting
  is bounded (256), and strings must be valid UTF-8. The tests decode
  every truncation of a message and 20,000 random and corrupted ones
  without a trap.

10,000 rows of a test-result struct, natively in release:

| | Size | Encode | Decode |
| --- | ---: | ---: | ---: |
| BinaryCoding | 426 KB | 32.5 ms | 23.3 ms |
| Foundation `JSONEncoder` | 918 KB | 21.5 ms | 26.6 ms |
| Foundation binary property list | 609 KB | | |

In the guest it adds 90 KB, for 6.15 MB. The model round-trips a
200-entry progress message (3,470 bytes) in 1.2 ms under Wasmtime and
22 ms under WasmKit. Encoding allocates a reference per value, which is
where it loses to JSON; writing straight to bytes is the optimisation if
that ever matters.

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
