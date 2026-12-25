# LavaForge In-Game PLC Programming Specification

## 1. Vision & Gameplay Loop

An engineer in LavaForge carries a **Laptop** (`L` hotkey, or clicking a placed **PLC Controller** cabinet in Operate mode) and programs automation logic directly inside the 3D world:

- **PLC Controllers** (`logic.plc`) are physical buildable cabinets placed on constructs (dams, pump houses, substations).
- Each controller runs an isolated, deterministic scan cycle (default **10 Hz**) driving local actuators (sluice gates, turbines, pumps, valves, lamps) and reading local sensors (head, flow, power, water level).
- **Controller-to-controller communication**: Controllers read values published by remote controllers (`VAR_EXTERNAL ... := REMOTE('node')`) with **OPC UA quality propagation** (`GOOD`, `UNCERTAIN`, `BAD`). If a remote controller loses power or a cable is cut, its values automatically become `BAD` quality — and the compiler enforces explicit fault-handling decisions (`VALUE_OR`, `HOLD_LAST`, `IS_GOOD`, `IS_BAD`) before any untrusted value can drive a branch or physical output.
- **Multiple programming languages, one bytecode**:
  - Milestone 1: **IEC 61131-3 Structured Text (ST)** edited in LavaUI's `EditorView`.
  - Future milestones: **Ladder Diagrams (LD)** and **Function Block Diagrams (FBD)** lowering into the exact same AST / LLVM IR pipeline and register bytecode.

---

## 2. Compiler & VM Architecture (`stvm/`)

Rather than shipping a full hardware compiler toolchain or a slow unoptimized interpreter, LavaForge uses the in-repo **`stvm/`** compiler & register-VM pipeline:

```
  .st (or LD/FBD)
       │
       ▼  (stvm helper binary: `stc`, statically linked with middle-end LLVM)
  Flex/Bison ──▶ Typed AST (Sema + OPC UA quality checks) ──▶ LLVM IR ──▶ LLVM -O2 passes
                                                                               │
                                                                 RegBytecodeEmitter
                                                                               │
                                                                               ▼
                                                                      .stvm bytecode
                                                                               │
       ┌───────────────────────────────────────────────────────────────────────┘
       ▼  (embedded inside LavaForgeEngine: freestanding C99 `libstvm`)
  CLavaForgeSTVM register VM (2.5 ns/insn, retained globals, step budget, hot-swap)
```

### Why Option 1: Embedded `libstvm` + Statically-Linked `stc` Helper Binary

| Component | Lives in | Dependencies | Why |
|---|---|---|---|
| **Register VM (`libstvm`)** | `Sources/CLavaForgeSTVM` (inside `LavaForgeEngine`) | Freestanding C99 only (zero LLVM, zero libc I/O) | Compiles in < 0.2 s, runs at ~2.5 ns/insn (~2.5× faster than stack ISA), deterministic per-tick step limit, retained globals across hot-swap. |
| **Compiler (`stc`)** | Prebuilt standalone helper binary (`third-party/llvm-opt-prebuilt/out/bin/stc`) | Statically linked against **target-free LLVM** (`LLVM_TARGETS_TO_BUILD=""`) | Zero hardware codegen backends (cuts LLVM build time ~70% and static size dramatically), zero RTTI/ABI conflict with Swift C++ interop, zero impact on incremental Swift relink times, and compiler crashes cannot crash the game process. |
| **Laptop UI** | `Sources/LavaForgeApp/LaptopOverlay.swift` (and later standalone `LavaForgeEngine`) | `LavaUI` (`EditorView`), `LavaForgeCore` | Decoupled from editor-only `ForgeSession` so it moves directly into standalone `LavaForgeEngine` once `canvas/` is integrated. |

### Target-Free LLVM Middle-End Prebuild
`stc` only uses LLVM's target-independent IR and optimization passes — never x86, ARM, or WebAssembly codegen:
- Components linked: `core`, `support`, `irreader`, `passes`, `analysis`, `transformutils`, `scalaropts`, `instcombine`.
- Built **once** via [`scripts/prebuild-llvm-opt.sh`](../scripts/prebuild-llvm-opt.sh) into `third-party/llvm-opt-prebuilt/out/` (mirroring `scripts/prebuild-wasmkit.sh`), producing a self-contained static `stc` binary that ships alongside `LavaForgeEngine`.

---

## 3. Language & Quality Propagation

Built directly on `stvm`'s IEC 61131-3 Structured Text subset:

- **Program units**: `PROGRAM Main ... END_PROGRAM`, `FUNCTION Name : TYPE ... END_FUNCTION`
- **Variables**: `VAR`, `VAR_INPUT`, `VAR_GLOBAL` (retained across ticks and hot-swaps), `VAR_EXTERNAL ... := REMOTE('node')`
- **Types**: `BOOL`, `INT` (32-bit, alias `DINT`), `REAL` (32-bit float), plus `QUALIFIED` variants carrying OPC UA `StatusCode`
- **Control flow**: `IF / ELSIF / ELSE`, `WHILE`, `REPEAT / UNTIL`, `FOR / TO / BY`, `RETURN`, `EXIT`
- **Quality operators**: `VALUE_OR`, `HOLD_LAST`, `IS_GOOD`, `IS_BAD`, `IS_UNCERTAIN`, `QUALITY_OF`, `WITH_QUALITY`

### Example: Dam Spillway & Turbine Controller
```iecst
VAR_GLOBAL
    target_head : REAL := 2.5;
END_VAR
VAR_EXTERNAL
    upstream_flow : REAL QUALIFIED := REMOTE('intake_plc.ch1');
END_VAR

PROGRAM DamController
VAR
    head, safe_flow, opening : REAL;
END_VAR
    head := TURBINE_HEAD(1);
    safe_flow := VALUE_OR(upstream_flow, 0.0);

    IF head > target_head THEN
        opening := MIN(1.0, (head - target_head) * 0.4);
    ELSE
        opening := 0.0;
    END_IF;

    SET_GATE(2, opening);
    IF IS_BAD(upstream_flow) THEN
        PRINT_REAL(-1.0); // sensor fault alert
    END_IF;
END_PROGRAM
```

### Signals from touchscreens

A touchscreen's `CH1 = ON` / `CH1 = OFF` buttons publish on that panel's own channels, whether or not the laptop or any other PLC runs. A program reads them by the panel's part number, which the HMI builder shows in its title and beside the button:

```iecst
VAR_EXTERNAL
    start : BOOL QUALIFIED := REMOTE('5:4.ch1');
END_VAR
```

- The signal is `BAD` until the button is first pressed, while the panel has no power, and once it is removed. When power returns, the last press counts again. Presses are not saved with the scene.
- `REMOTE('ch1')` without a sender takes the channel from any that is online: PLCs first, then the panel pressed last. Name the panel where more than one thing sends on the channel.

---

## 4. VM Execution Model & Hardware Syscall ABI

### Scan Cycle & Isolation
- **Fixed scan rate**: Running controllers tick at **10 Hz** (`0.1 s` sim time) during `Engine.tick(delta:)` when unpaused, plus one immediate tick on Deploy for instant feedback.
- **Hard step budget**: Each `stvm_run(...)` call is bounded by a per-tick instruction limit (e.g. `50_000` instructions). Exceeding it sets the controller state to `FAULT (step limit exceeded)` without stalling the engine frame.
- **No direct host memory access**: The VM operates strictly on its own register frame, globals array, and bytecode buffer. All world interaction crosses a narrow syscall table.
- **Hot-swap with retained state**: Re-deploying a modified `.stvm` module copies retained `VAR_GLOBAL` values by name hash when types match, so live PID integrators and counters survive edits.

### Hardware & Network Syscall Table
| Syscall | Signature | Description |
|---|---|---|
| `PRINT_INT` / `PRINT_REAL` / `PRINT_BOOL` | `(val) -> void` | Appends timestamped line to the controller's console ring buffer (last 64 lines). |
| `TICKS_MS` | `() -> INT` | Simulation elapsed time in milliseconds. |
| `POWER_MADE` / `POWER_USED` | `() -> REAL` | Current power grid generation / load in watts. |
| `TURBINE_FLOW` / `TURBINE_HEAD` | `(device: INT) -> REAL` | Live flow (m³/s) and head (m) of a turbine part. |
| `GATE_OPEN` | `(device: INT) -> REAL` | Current gate opening (`0.0 ... 1.0`). |
| `SET_GATE` | `(device: INT, open: REAL) -> void` | Command sluice gate target opening (`0.0 ... 1.0`). |
| `SET_TURBINE` | `(device: INT, on: BOOL) -> void` | Enable/disable a turbine. |
| `SET_PUMP` | `(device: INT, on: BOOL) -> void` | Start or stop a pump. Start them one after the other, or the grid may trip. |
| `TANK_LEVEL` | `(device: INT) -> REAL` | How full a tank is (`0.0 ... 1.0`). |
| `WATER_DEPTH` | `(device: INT) -> REAL` | The water where a float sensor (`logic.float`) stands, in meters. |
| `REMOTE_READ` | `(endpointHash: INT) -> (val, statusCode)` | Read a published signal from another controller (`GOOD` if powered & online, `BAD` if unpowered/missing). |
| `PUBLISH` | `(signalHash: INT, val) -> void` | Publish a named signal for other controllers to `REMOTE(...)` read. |

`device` names a machine as `construct * 100000 + part`: `500012` is part 12 of construct 5. Part ids start at 1 in every construct, so a part id alone is ambiguous. One still works: it is looked for in the controller's own construct first, then in the others, and only among parts of the right kind. The laptop's device list inserts the full number.

---

## 5. Scene Persistence & Process Boundary

- **Buildable part**: `logic.plc` (**PLC Controller**, `2×2×1` cells = `0.50 × 0.50 × 0.25 m`) under `Power › Automation`.
- **Persistence in `scene.json`**: Stored on `PlacedPart.state` (`program: String?`, `programRunning: Bool?`, `controllerName: String?`). On scene load, any `logic.plc` with `programRunning == true` compiles via `stc` and resumes automatically.
- **App ↔ Engine RPC (`idl/forge.npidl`)**:
  - `string PlcAction(action: in string, controllerId: in string, source: in string)` supporting `"deploy"`, `"stop"`, `"status"` (agents use `program` and `get_program` of `tools/lava_forge_mcp.py`).
- **Laptop Overlay (`LavaUI`)**:
  - Opened with `L` or clicking a `logic.plc` in Operate mode.
  - Left: `EditorView` with ST syntax highlighting, line numbers, **Run / Stop**, and controller selector (`Laptop` or any placed `PLC Controller`).
  - Right: **Connected Devices & Remote Signals** inspector (live readings + click-to-insert snippets).
  - Bottom: **Compiler Diagnostics & Console Output** (clickable `line:col` errors).

---

## 6. Phased Implementation Plan

1. **Phase 1 — Prebuild & `CLavaForgeSTVM`**
   - Add [`scripts/prebuild-llvm-opt.sh`](../scripts/prebuild-llvm-opt.sh) to prebuild target-free LLVM static libraries once and build the statically-linked `stc` helper binary.
   - Vendor `vm/stvm.c` + `include/stvm/bytecode.h` into `Sources/CLavaForgeSTVM` and add unit tests loading & running `.stvm` register bytecode.
2. **Phase 2 — Engine PLC Manager & Hardware Syscalls**
   - Add `logic.plc` part and `PartState.program` persistence in `LavaForgeCore`.
   - Implement `PLCController.swift` in `LavaForgeEngine` invoking `stc -O2` on deploy, ticking `stvm` instances at 10 Hz with step limits, and bridging gates, turbines, power, and `REMOTE(...)` quality signals.
   - Expose `PlcAction` over NPRPC and `plc_*` in `ForgeAgentServer` / `lava_forge_mcp.py`.
3. **Phase 3 — In-Game Laptop Overlay (`LavaUI`)**
   - Build `LaptopOverlay.swift` using `LavaUI`'s `EditorView`, live device telemetry sidebar, and console/error panel.
4. **Phase 4 — Ladder Diagrams & FBD**
   - Add visual Ladder / FBD editor modes in the Laptop overlay that compile to the same `stc` AST / `.stvm` register bytecode.
