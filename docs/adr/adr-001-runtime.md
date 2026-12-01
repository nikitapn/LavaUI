# ADR 001. Use WasmKit for the first native editor integration experiment

**Status** Accepted for the core-WASM experiment. The Component Model section is superseded by [ADR 003](adr-003-swift-guests.md).

## Context

LavaEditor currently keeps one native discovery worker per reusable extension
and launches a fresh worker for individual commands. This POC validates a
different process boundary. One native worker can host multiple Swift WASM
extensions, each with its own store, memory, capabilities, and mutable state.
A process supervisor remains outside the worker. The same wasm reactor and
failure fixtures run in both candidates.

## Decision

Use the **Swift WasmKit host** for core-WASM editor integration experiments
with lightweight text commands and document actions. Retain the **C++ Wasmtime host** as the
comparison target. Keep the framed process protocol independent of Swift
types. A later Wasmtime worker can use that protocol directly.

The release benchmark favors WasmKit for first-use latency without a
persistent cache and for memory with a small number of Swift guests. Wasmtime's JIT is faster for warm
instantiation and larger text transformations. The serial beta path should
measure real extension invocation cadence, where a cold load may matter
more than a 64 KiB transformation. The [benchmark report](../benchmarks/README.md)
gives the measured tradeoffs and sample counts. The cold-start audit
measured 146 ms with a populated Wasmtime disk cache, so the uncached
comparison mainly matters at first install or when that cache is invalidated.

WasmKit fits the editor's toolchain and removes the separately shipped
Wasmtime library for machines with the matching Swift runtime. The tested
WasmKit version exposes its memory/table limiter as SPI, and its trap
reasons are package-private. The adapter therefore uses SPI and normalizes
fuel and deadline traps from diagnostics. Wasmtime has public limit and
trap-code APIs. A supported replacement for the SPI and diagnostic matching
is required for WasmKit production support.

## Prototype evaluation

Both engines passed compatibility, isolated-state recovery, bounded runaway
execution, memory/table ceilings, capability denial, and the supervisor's
native-crash test. The scores prioritize the first editor experiment.

| Criterion | Weight | WasmKit | Wasmtime |
| --- | ---: | ---: | ---: |
| Performance | 30% | 4 | 4 |
| Integration and maintenance | 30% | 5 | 3 |
| Operational controls and diagnostics | 25% | 3 | 5 |
| Distribution and portability on the current Linux stack | 15% | 4 | 3 |
| Weighted score | | **4.05** | **3.85** |

Distribution favors WasmKit where LavaEditor already provides its Swift
runtime. The experiment covers Linux x86-64. Packaging other targets needs
its own validation.

## Consequences

- The main app owns LavaUI, Yoga, Vulkan, and editor state. A WASI build of
  LavaUI stopped at the native Fontconfig dependency in LavaFontCore. The
  guest links FoundationEssentials and the ABI SDK. The first UI-facing
  extension can return data for views the native editor owns.
- A trap invalidates one instance. A wedged or crashed worker invalidates
  everything in that worker. Keep the supervisor process boundary and
  evaluate a small process pool if long tasks delay interactive actions.
  The benchmark's 1/2/4 callers contend for a single worker.
- The existing native worker continues serving extensions that need
  subprocesses, filesystem access or embedded draw surfaces. For example,
  SwiftTestExtension depends on the compiler's SwiftSyntax libraries and
  starts build/test commands. Supporting it requires a deliberate host
  capability and process lifecycle contract.
- The fixed 64 KiB request/result cap works for the fixtures. Large editor
  selections and document views require a bounded transfer design. The
  current editor's native extension path already sizes its transport for
  substantially larger selections.
- The POC verifies per-store resource ceilings and process recovery.
  Aggregate RSS admission, OS-level restrictions, module validation and
  compilation budgets, and asynchronous worker execution remain part of
  selecting a production runtime.

## Alternatives

Wasmtime is the stronger candidate if warm throughput, API stability, or
large text transforms dominate measured editor workloads. The C++ worker
keeps C ownership behind the process interface and can embed native
middleware without a Swift binding.

A Swift wrapper over the C API can be evaluated if the application needs a
Swift worker manager and Wasmtime simultaneously. The prototype needs one
supervisor contract and already exercises both engines through it.

## Component Model and a language-neutral SDK

Use a versioned WIT package as the source for the public extension contract
if LavaEditor supports independently authored extensions in multiple
languages. A world declares what the guest exports and the editor
capabilities it imports. Generate guest bindings with each language's
component toolchain. Rust provides an initial guest, Swift checks the
existing developer workflow, and JavaScript or Python checks a guest that
brings its own language runtime. Publish support for toolchains tested
against the exact same WIT world. See the [WIT reference](https://component-model.bytecodealliance.org/design/wit.html)
and the [guest toolchain guide](https://component-model.bytecodealliance.org/language-support.html).

The first world can expose a stateless command that accepts a document
snapshot and returns typed edits or a typed error. The snapshot carries a
revision, edits use UTF-8 byte offsets, and the editor validates them
against that revision before applying them as one undo step. Keep the
logging import explicit. Keep permissions and per-instance limits in host
policy. Native LavaUI can render typed contributions in a later world.

Component bindings handle marshaling at the guest boundary. The process
supervisor remains independent and can keep its existing framed IPC.
A Component Model test must exercise canonical ABI allocation, traps,
deadline interruption, capability denial and resource limits again,
including any internal modules a toolchain embeds.

Start the component experiment with Wasmtime. The pinned 40.0.4 C API
distribution contains component construction, linking and calls. A Rust
worker is also an option when generated host bindings are valuable.
WasmKit 0.5.0 exposes preliminary Component Model support behind a
non-default trait. Its core-WASM measurements here do not establish
component compatibility. Swift's native WIT tooling is preliminary. The
[component prototype](../component/README.md) verifies Embedded Swift
through Clang interop with the WIT-generated C bindings.
[Wasmtime component API](https://docs.wasmtime.dev/api/wasmtime/component/index.html)
[WasmKit feature status](https://github.com/swiftwasm/WasmKit/blob/0.5.0/README.md#status)
[Swift WebAssembly vision](https://github.com/swiftlang/swift-evolution/blob/main/visions/webassembly.md)
