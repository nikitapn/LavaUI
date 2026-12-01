# WebAssembly extension host — prototype plan

**Status:** Superseded / graduated (`docs/adr/`, `Sources/LavaUIGuest`, `Sources/LavaModelGuest`, `Sources/LavaGuestRuntime`, `Sources/LavaModelRuntime`, `tools/wasm-guest-parity`) · **Date:** 2026-11-30

## 1. Objective

Determine whether Swift extensions compiled to WebAssembly can run safely and efficiently inside a shared extension-host process, using either WasmKit or Wasmtime. Keep the main application separate from the host so a runtime or native middleware failure does not terminate the application.

The deliverable is two runnable hosts executing the **same guest binaries and test suite**, a benchmark report, and an architecture decision record (ADR). Do not build a full extension framework until these experiments pass.

## 2. Architecture candidates

```mermaid
flowchart TD
    A[Main application / supervisor] -->|IPC| B[Extension host process]
    B --> C[Extension manager and capability API]
    C --> D[Runtime adapter]
    D --> E[WasmKit or Wasmtime]
    E --> F[Extension A: private store and memory]
    E --> G[Extension B: private store and memory]
```

The two engines are alternatives, not dependencies that must coexist in one production binary.

| Candidate | Implementation | Build | Purpose |
|---|---|---|---|
| A | Swift host + WasmKit | SwiftPM | Evaluate Swift-native embedding and maintainability |
| B | C++ host + Wasmtime | CMake | Evaluate runtime controls, performance and native integration |
| B2 (optional) | Swift host + thin C ABI over C++ Wasmtime adapter | SwiftPM/CMake | Evaluate retaining a Swift manager without exposing C++ ownership to Swift |

Wasmtime provides a C API and C++ wrappers. A dedicated Swift binding is not a prerequisite: Swift can import a C interface via a Clang module map. Direct Swift/C++ interop is another option, but defer it until needed. If the entire extension host and middleware are C++, IPC already provides a language-neutral boundary; no Swift binding is necessary at all.

Do not try to share implementation code between A and B initially. Share the protocol, guest SDK, fixtures, tests and benchmark definitions. Keep runtime-specific ownership and threading inside each adapter.

## 3. Repository layout

```text
extension-host-poc/
  README.md
  abi/extension-v1.md
  abi/manifest.schema.json
  guest-sdk/                  # Swift package
  guests/                     # Swift fixtures + tiny WAT fixtures
  hosts/
    wasmkit/Package.swift
    wasmtime/CMakeLists.txt
  protocol/                   # JSON-RPC contract and fixtures
  tests/                      # Black-box integration harness (Python)
  benchmarks/                 # Runner and raw JSON/CSV results
  scripts/                    # Build, inspect, run, test
  docs/adr-001-runtime.md
```

Use Linux x86-64 as the initial target (Debian 12 is a reasonable baseline), with macOS/arm64 as a later portability check. Pin the Swift toolchain, matching WASM SDK, WasmKit release, Wasmtime release and C++ compiler. Record engine configuration and build flags in every benchmark. Do not silently use floating dependencies.

## 4. Shared guest ABI (v1)

Start with core wasm32, single-threaded, private linear memory, synchronous calls, and only necessary WASI Preview 1 imports. Build the regular Swift WASM SDK first; evaluate Embedded Swift as a separate size experiment, since its language/runtime support differs.

Illustrative ABI (the exact Swift export/import annotations must be verified against the pinned SDK):

```wat
;; guest exports
(export "memory" (memory 0))
(export "extension_init" (func $init))   ;; () -> i32 status
(export "extension_run" (func $run))     ;; (i32 ptr, i32 len) -> i32 status
(export "extension_alloc" (func $alloc)) ;; (i32 len) -> i32 ptr
(export "extension_free" (func $free))   ;; (i32 ptr, i32 len) -> ()
;; guest imports, module "host_v1"
(import "host_v1" "log" (func $log (param i32 i32) (result i32)))
(import "host_v1" "emit_result" (func $emit (param i32 i32) (result i32)))
```

This is an interface sketch, not a complete compilable WAT module. Guest build must export the actual symbols; inspect with wasm-tools or equivalent. Determine whether the SDK output requires a WASI command `_start` or reactor `_initialize` and ensure initialization runs once before extension_init. Do not assume a Swift executable can be invoked as a reactor unchanged.

Contract:
- UTF-8 JSON payloads, max 64 KiB per request/result initially; status 0 = success, nonzero = guest-defined recoverable error.
- Host allocates request space through guest allocator, copies bytes, invokes run, then frees on normal return. On trap discard store rather than calling guest cleanup.
- Guest owns its buffers; host copies emitted output immediately. No retained pointers, native references, or Swift object layouts across the boundary.
- Validate pointer/length using unsigned, widened arithmetic against current memory size; cap payload before allocating; re-acquire memory views after calls that can grow memory.
- At most one result per invocation. Buffer it until successful return; discard on trap. Future external side effects are not automatically rolled back.
- Use a versioned manifest with extension ID, ABI version, entrypoint, permissions and resource requests. Host policy overrides requested limits. Reject incompatible ABI and unexpected imports/exports before instantiation.

Swift SDK should expose a friendly `Extension.run(context:request:) throws` abstraction over this ABI. Convert expected Swift errors into status/result messages within the guest. Never attempt to transfer Swift errors directly across WASM.

## 5. Host architecture and lifecycle

Each extension has its own store/instance, private memory, capability context and invocation queue. Reuse engine/compiler and immutable compiled modules where supported, but never mutable guest state. Serialize calls per instance; allow different instances to run on different workers only according to each engine's threading contract. Never hold manager locks across guest calls; disallow synchronous re-entry in v1.

Lifecycle: discovered → validated → instantiated → ready → running → ready (success/recoverable error) or failed (trap/timeout) → disposed → restarted or disabled.

Define a common logical adapter (not a cross-language ABI):

```text
compile(bytes) -> Module
instantiate(module, capabilities, limits) -> Instance
invoke(instance, request, deadline) -> Result
interrupt(instance or execution token)
dispose(instance)
```

Normalize outcomes: ok, guest_error, validation_error, denied, trap, timeout, resource_limit, host_error, worker_died. Preserve engine diagnostics separately; do not classify every trap as a timeout. Track request ID, extension ID, generation and elapsed time. Discard failed instances; restart lazily, with a crash-loop cutoff (e.g. three failures in 60 seconds, configurable). Never automatically replay side-effecting requests.

### A — WasmKit spike

1. Add pinned WasmKit dependency to SwiftPM; load bytes, instantiate and invoke a minimal WAT guest.
2. Register host imports, then run the same compiled Swift guest used by B.
3. Verify actual public API for store isolation, memory access, trap propagation, memory/table limits and interruption. WasmKit 0.5.0 release information lists fuel and epoch interruption; older releases may lack these controls. Verify APIs and behavior at the selected tag rather than assuming parity with Wasmtime.
4. Exercise fuel, deadlines, concurrency and memory growth. If hard memory limits cannot be enforced, test validated module limits plus OS limits, or mark the shared-host candidate as failing the production gate.

### B — Wasmtime/C++ spike

1. Link pinned Wasmtime C API distribution with CMake; use official C++ wrapper if available for that exact version, otherwise write a minimal RAII layer over C API.
2. Create an engine and compiled module cache; use a separate store and linker/capability context per extension as needed. Keep mutable store access exclusive.
3. Implement host callbacks, pointer validation and status mapping. Convert C++ exceptions before crossing C callback boundaries. Explicitly manage lifetimes for engine, store, modules, errors and traps.
4. Configure fuel (`wasmtime_config_consume_fuel_set`, `wasmtime_context_set_fuel`) and epoch interruption (`wasmtime_config_epoch_interruption_set`, `wasmtime_context_set_epoch_deadline`, `wasmtime_engine_increment_epoch`). Set deadlines before running; refresh on each invocation. Use a shared watchdog that advances engine epochs; stores have independent deadlines.
5. Configure `wasmtime_store_limiter` for memory, tables and instance counts; verify rejection of oversized initial memories as well as growth. Fuel is deterministic within the selected engine/configuration, not comparable to WasmKit fuel units.
6. Optional B2: expose opaque handles, fixed-width types, explicit buffer ownership and C status codes via `extern "C"`; import using SwiftPM system-library target/module map. No exceptions or C++ objects across this bridge.

## 6. Capability and resource policy

Start deny-by-default. Expose only logging and result emission, then add a mock document-read capability requiring explicit permission. Configure any WASI imports minimally: no inherited environment, preopened directories, sockets or stdin unless specifically necessary. Keep guest stdout/stderr bounded and separate from protocol framing. Inspect SDK-required imports instead of enabling all OS access indiscriminately.

Provisional limits (tune from measured normal workloads): 64 MiB linear memory per instance, 64 KiB payload, 1 s guest execution deadline, bounded tables and instance count, bounded output and log rate, maximum four simultaneous invocations. Use fuel as a second defense; choose per-engine budgets experimentally. Apply limits to initialization/start functions too. Memory limit is not total host RSS; compiled code, runtime metadata, native buffers and virtual reservations need separate measurement and admission limits.

Host callbacks must be short, bounded and nonblocking. Guest interruption does not guarantee interruption of native callbacks. For future async APIs use request handles and later event delivery rather than blocking the worker. Enforce wall-clock timeout at supervisor level as a final fallback; if host is unresponsive, terminate/restart the process. Consider OS restrictions and process memory limits in production; WASM alone cannot contain engine defects or unsafe native imports.

## 7. Test matrix (same binary and expectations on both engines)

Run each potentially fatal fixture under an external supervisor with a hard timeout; collect exit status, logs and heartbeat. Keep healthy extension B loaded and check its state before/after extension A fails.

| Fixture | Expected outcome |
|---|---|
| Swift hello / JSON echo | Exact response, host logging works |
| Persistent counter | Separate instances maintain independent state |
| Swift throw | Recoverable guest_error; next call works |
| Swift fatalError / nil unwrap | Guest trap or controlled failure; host and B survive |
| WAT unreachable / out-of-bounds load | Trap; B continues |
| Recursive stack exhaustion | Controlled failure; host survives |
| Infinite loop / start-function loop | Interrupted within deadline + tolerance |
| Memory growth / oversized initial memory | Growth fails or instantiation rejected; host survives |
| Malformed module / missing import / wrong signature | Validation or instantiation error |
| Forged pointer, overflow length, oversized payload | Host rejects; no invalid native access |
| Missing capability / disallowed WASI import | Denied; no external effect |
| Log/result flooding | Quota enforced, memory bounded |
| Trap after emitting result | No committed success response |
| Many concurrent calls / repeated reload | No races, leaks or state contamination |
| Blocked native callback (test-only) | Supervisor timeout/restart; not claimed as guest-only recovery |
| Deliberate host abort (test-only) | Main supervisor survives, detects death, restarts host |

For Swift fixtures verify actual emitted code: optimized builds may eliminate intended failures or loops; use deterministic WAT cases as controls. Test at least 100 repetitions of each guest failure and a 1,000-cycle instantiate/dispose soak. Run C++ bridge with ASan/UBSan where supported. Treat a host crash from guest-controlled input as a blocker, even if supervisor recovers.

## 8. Supervisor and IPC

Prototype a small Python supervisor/test client first; production supervisor can be Swift, C++ or another language. Use length-framed JSON-RPC over stdin/stdout or local sockets (choose stdin/stdout initially). Reserve stderr for diagnostic logs. Implement `load`, `invoke`, `unload`, `list`, `ping`, `shutdown`; host responds with normalized status and diagnostics. Bound input length before parsing. Track pending requests; fail them explicitly if host dies. Restore configured extensions from manifests, not from potentially corrupt in-memory state.

The prototype must distinguish **guest trap recovery** (only failed instance restarted) from **host process recovery** (all hosted instances lost). A small pool of extension-host processes is a possible production compromise if the blast radius or native callback risk is too high.

## 9. Benchmark protocol

Use release builds, identical guest artifacts and inputs, same machine, same concurrency and policy. Measure compilation separately from instantiation and invocation; record cold and warm results, with and without execution metering where safe. Do not compare different compiler optimization levels as if they were engine differences.

| Metric | Method |
|---|---|
| Cold startup | Fresh host + compile + instantiate + first response; 30 runs |
| Warm load | Instantiate cached module; 100 runs |
| Invocation overhead | 10,000 trivial calls after warmup; p50/p95/p99 |
| Real workload | JSON parsing and text transformation, fixed 1 KiB/64 KiB inputs |
| Host-call overhead | 1, 100, 1,000 small callbacks per invocation |
| Memory | Baseline/delta RSS and virtual memory for 1/10/50 idle and active instances |
| Concurrency | 1/2/4 workers, throughput and tail latency |
| Recovery | Time from trap to next successful call; interruption overshoot |
| Distribution | Host binary/dependency size and guest artifact size |
| Maintenance | Build complexity, runtime-specific code, diagnostics, portability |

Record machine/OS, versions, flags, guest SHA-256, raw samples and failures in machine-readable output. Report median and tail latency, not just averages. Use subprocess isolation for benchmark runs and avoid treating process-wide RSS as per-instance linear memory. Compare optional native/process baseline only after the shared WASM suite works.

## 10. Milestones and completion criteria

- [ ] M0 — Toolchain: pin dependencies, build regular Swift WASM guest, inspect imports/exports and initialization contract.
- [ ] M1 — Happy path: both hosts load identical binary, invoke run, exchange JSON and log; independent state confirmed.
- [ ] M2 — Isolation: traps, invalid memory and stack exhaustion mapped to failures; healthy extension survives.
- [ ] M3 — Limits and policy: enforce guest deadlines, memory limits, denied imports and host callback quotas.
- [ ] M4 — Lifecycle: supervisor protocol, restart and crash-loop handling; soak and concurrency tests.
- [ ] M5 — Benchmarks: reproducible raw results, comparison table and ADR with chosen engine and language boundary.

Hard gates: identical guest compatibility; no host termination on ordinary guest traps; bounded runaway guest execution (initial target 1 s + 250 ms tolerance on unloaded test machine); enforceable per-instance linear-memory ceiling; private state and denied unauthorized access; healthy-instance recovery checks; supervisor survives deliberate native crash. A missing or unverified control is a failed gate, not a passing score. These tests are necessary engineering evidence, not proof of security.

For candidates passing gates, rate 1–5 with measured evidence: performance 30%, integration/maintenance 30%, operational controls and diagnostics 25%, deployment footprint/portability 15%. Weights are provisional. Prefer the simpler architecture if both meet actual application budgets. Document rejected alternatives and unresolved risks.

## 11. Initial recommendation and open decisions

Build WasmKit first for the shortest Swift-to-Swift feedback loop, and Wasmtime/C++ second against the same ABI. Keep C++ middleware a legitimate production option rather than a workaround. Do not build a comprehensive Swift binding to Wasmtime before learning whether it is needed. If Wasmtime wins and the host is already separated by IPC, an entirely C++ host may be the cleanest design. If Swift ownership of the manager matters, implement the thin C bridge.

Deferred decisions: full WASI support, asynchronous guest APIs, WIT/component model, extension signing, package distribution, persistence, OS sandbox implementation, production pool sizing and support for native libraries. No performance winner has been established; no prototype code has yet been executed.

## 12. Reference material

- Swift WASM setup: https://www.swift.org/documentation/articles/wasm-getting-started.html
- Swift WASM embedding guide: https://docs.swift.org/latest/documentation/wasmguide/
- WasmKit repository: https://github.com/swiftwasm/WasmKit
- WasmKit releases and API overview: https://swiftpackageindex.com/swiftwasm/WasmKit
- Wasmtime C API: https://docs.wasmtime.dev/c-api/wasmtime_8h.html
- Wasmtime C++ API: https://docs.wasmtime.dev/c-api/classwasmtime_1_1Store_1_1Context.html
- Wasmtime interruption: https://docs.wasmtime.dev/examples-interrupting-wasm.html
- Wasmtime configuration: https://docs.wasmtime.dev/c-api/config_8h.html

References checked 2026-11-30; use documentation matching pinned releases when implementing.
