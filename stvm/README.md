# stvm

A complete compiler pipeline for a subset of **IEC 61131-3 Structured Text**:
source → AST → LLVM IR → custom register-machine bytecode → interpreter.

The point of the project is the *pipeline*, not the language. The language is
small on purpose; every stage is real and independently inspectable.

```
  .st  ──flex/bison──▶  AST  ──Sema──▶  typed AST  ──IRGen──▶  LLVM IR
                                                                   │
                                                        LLVM opt passes
                                                                   │
                                                                   ▼
   stvm-run  ◀──────────  .stvm bytecode  ◀──RegBytecodeEmitter── LLVM IR
```

## Build

Needs LLVM (≥ 15, developed against 22), Bison ≥ 3.5, Flex ≥ 2.6, CMake ≥ 3.20,
and a C++17 compiler.

```sh
cmake -S . -B build
cmake --build build -j
ctest --test-dir build
```

## Try it

```sh
cat > blink.st <<'EOF'
FUNCTION Sum : INT
VAR_INPUT
    n : INT;
END_VAR
VAR
    i, acc : INT;
END_VAR
    FOR i := 1 TO n DO
        acc := acc + i;
    END_FOR;
    Sum := acc;
END_FUNCTION

PROGRAM Demo
    PRINT_INT(Sum(10));
END_PROGRAM
EOF

./build/stc blink.st -o blink.stvm   # compile
./build/stvm-run blink.stvm          # => 55
```

Inspect any stage:

```sh
./build/stc --emit-ast  blink.st     # type-checked AST
./build/stc --emit-llvm blink.st     # LLVM IR (after -O passes)
./build/stc --emit-asm  blink.st     # stvm register assembly
./build/stvm-run --trace blink.stvm  # per-instruction execution trace
```

Call a single function by name, which is also the hot-swap lookup path:

```sh
./build/stvm-run --call Sum --arg 10 blink.stvm   # => 55 (0x00000037)
```

## Layout

| Path | What it is |
| --- | --- |
| `grammar/st.l`, `grammar/st.y` | Flex scanner + Bison parser (C++ skeleton, variant semantic values) |
| `include/st/AST.h` | AST node definitions |
| `src/Sema.cpp` | Name resolution, type checking, implicit-promotion insertion |
| `src/IRGen.cpp` | AST → LLVM IR |
| `src/RegBytecodeEmitter.cpp` | LLVM IR → register bytecode, plus the disassembler |
| `include/stvm/bytecode.h` | Register ISA X-macro table and container format shared by compiler and VM |
| `vm/stvm.c` | The interpreter — freestanding C99 |
| `vm/main.c` | Host runner (all the file/stdio/heap code lives here) |
| `tests/cases/*.st` | Golden tests, run at `-O0` … `-O3` |
| `tests/bench/` | Compute-bound benchmark workload |
| `src/ModuleWriter.h` | Container serialisation |

## The language

```
PROGRAM name ... END_PROGRAM          exactly one per module; the entry point
FUNCTION name : TYPE ... END_FUNCTION assign to the function's own name to
                                      set its result
VAR / VAR_INPUT / VAR_GLOBAL ... END_VAR

Types:       BOOL, INT (= DINT), REAL
Statements:  := · IF/ELSIF/ELSE · WHILE · REPEAT/UNTIL · FOR/TO/BY · RETURN · EXIT
Operators:   + - * / MOD · AND OR XOR NOT · = <> < <= > >=
Literals:    123 · 16#FF · 2#1011 · 1.5 · 3.0e8 · TRUE · FALSE
Comments:    (* block *) and // line
Builtins:    PRINT_INT PRINT_REAL PRINT_BOOL · ABS MIN MAX · TICKS_MS
Quality:     BOOL/INT/REAL QUALIFIED · VAR_EXTERNAL ... := REMOTE('node')
             VALUE_OR HOLD_LAST IS_GOOD IS_BAD IS_UNCERTAIN QUALITY_OF WITH_QUALITY
```

Keywords and identifiers are case-insensitive. `AND`/`OR` short-circuit on
`BOOL` and are bitwise on `INT`.

### Deliberate deviations from IEC 61131-3

- **`INT` is 32-bit**, not 16-bit, and `DINT` is a synonym. A single word width
  keeps the VM to one set of arithmetic opcodes. Adding real 16-bit `INT` means
  adding truncating variants to the ISA.
- **No implicit narrowing.** `REAL → INT` is a hard error rather than a silent
  truncation — a classic source of field bugs. Only `INT → REAL` is implicit.
- No arrays, structs, `VAR_IN_OUT`, function blocks, `TIME`, or `STRING` yet.
  See *Extending* below.

## The register VM

A 32-bit register machine. Values are one word, interpreted as `int32` or `float`
by the opcode; `BOOL` is a word holding 0 or 1.

Every opcode is defined once, in the `STVM_REG_OPCODE_TABLE` X-macro table in
`include/stvm/bytecode.h`. The interpreter, the disassembler and the emitter all
derive from that table, so they cannot drift out of sync. Adding an instruction
means adding one row and one `case`.

Module layout (little-endian throughout):

```
stvm_header_t                        magic, version, flags, counts, entry function
stvm_func_entry_t[num_funcs]         code offset/size, param & reg counts, name hash
stvm_tag_t[num_tags]                 external (remote) tag bindings
uint8_t[code_size]                   code blob for every function
uint32_t[num_globals]                global initialisers
char[strings_size]                   NUL-separated tag path strings
```

Globals live outside call frames and persist across calls — that is what makes
retained PLC state work, and what a hot-swap has to preserve.

### How SSA becomes register bytecode

LLVM IR is already SSA register-based, so walking the IR directly maps most
instructions one-to-one into frame-local register slots without needing a
TableGen backend:

1. **Registers.** Each function's frame window holds `[0 .. nparams)` for
   parameters, one register per non-void SSA value, a constant pool, a shared
   contiguous call-argument block, and scratch registers.
2. **Constant pooling.** Constants are materialised once at function entry into
   pooled registers, so loop bodies do not reload loop-invariant constants on
   every iteration.
3. **PHI nodes** become parallel copies in the predecessor. `optimize()` runs
   `BreakCriticalEdges` first, so predecessors of multi-entry blocks have a
   single successor. Copy cycles such as `(a, b) := (b, a)` are broken using a
   scratch register.
4. **Fall-through branches** are elided when the target is the next block in
   layout order, and `JZ`/`JMP` pairs collapse to a single `JNZ` when the false
   edge falls through.

You can watch LLVM's optimiser reach all the way through to the custom target:

```sh
./build/stc -O0 --emit-asm blink.st   # a real loop
./build/stc -O2 --emit-asm blink.st   # LDI8 r0, 55; SYSCALL 0, r0; RET
```

## Quality propagation (OPC UA)

A value read from another controller is not just data — it carries an OPC UA
`StatusCode` saying whether you can believe it. This compiler tracks that code
as part of the type and propagates it through expressions, but **refuses to let
it reach a branch or a physical output without an explicit decision**.

That split is the whole design. Fully automatic propagation cannot work: `IF`
must take *some* branch and a coil must energise or not, and which one is a
process decision no mechanical rule can make. Fully manual handling gets the
interesting cases wrong. So: propagation is mechanical and consistent, every
*decision* is explicit and greppable in source.

### Declaring a remote tag

```
VAR_EXTERNAL
    PumpStatus : BOOL QUALIFIED := REMOTE('/WATER_PUMP/STATUS.OUT', '/WATER_PUMP/STATUS.Q');
    PumpFlow   : REAL QUALIFIED := REMOTE('/WATER_PUMP/FLOW.OUT');
END_VAR
```

The `.Q` node being a separate tag is a transport artifact — binding both paths
in one declaration means the value and its status can never drift apart in
program text. The quality path is optional: omit it when the server returns a
StatusCode alongside the value. `QUALIFIED` also works on locals, `VAR_GLOBAL`,
parameters and function results.

A remote tag starts at `BadWaitingForInitialData`, so a program that runs before
its first successful read sees Bad rather than a plausible-looking zero.

### What the compiler rejects

```
IF PumpStatus THEN ...          error: QUALIFIED value used in an IF condition
LocalCoil := PumpStatus;        error: ... in assignment to 'LocalCoil'
PRINT_BOOL(PumpStatus);         error: ... in PRINT_BOOL
```

Each error names the discharge operators. Passing a plain value *to* a
`QUALIFIED` parameter is fine (it becomes Good); the reverse would silently drop
the StatusCode, so it is an error.

### Discharge and inspection

| operator | meaning |
| --- | --- |
| `VALUE_OR(x, sub)` | `x` if its quality is Good, else the substitute — fail-safe |
| `HOLD_LAST(x)` | freeze the most recent Good value (hidden retained global, one per call site) |
| `IS_GOOD(x)` / `IS_BAD(x)` / `IS_UNCERTAIN(x)` | test severity, for an explicit `IF` |
| `QUALITY_OF(x)` | the raw StatusCode, for logging or forwarding upstream |
| `WITH_QUALITY(v, q)` | attach a StatusCode to a plain value |

### Propagation rules

Severity is the lattice: Good < Uncertain < Bad. Worst wins, *except* where an
operand already decides the result on its own:

| operation | rule |
| --- | --- |
| `a AND b` | either operand **FALSE + Good** → `FALSE, Good`, whatever the other is |
| `a OR b` | either operand **TRUE + Good** → `TRUE, Good` |
| otherwise | value = computed, quality = worst(a, b) |
| `NOT a`, unary `-` | quality unchanged |
| arithmetic, comparisons, `MIN`/`MAX`/`ABS`/`SQRT` | worst(operands); no shortcut exists |

The short circuit is the rule that makes quality survivable in the field.
Without it a single dead comms link degrades every interlock that mentions
it — and quality systems that behave that way get bypassed.

One consequence worth knowing: `a AND b` evaluates `b` in a case plain
short-circuiting would not — when `a` is FALSE but Bad, the FALSE cannot be
trusted, so `b` still has to be examined.

Ties in the join keep the left operand, so a specific sub-code
(`BadNoCommunication`) survives in preference to a bare `Bad`. Codes pass
through untouched, so what an OPC UA server sent reaches your historian intact.

### Getting values in

`VAR_EXTERNAL` declarations become a value/quality global pair plus an entry in
the module's **tag table**, which records the node paths. The comms stack
subscribes by path and writes both words:

```c
int t = stvm_tag_find(&mod, "/WATER_PUMP/STATUS.OUT");
stvm_tag_write(&vm, t, value, STVM_Q_GOOD);     /* between scans */
```

Binding by *name* rather than global index is what lets a hot-swapped module
re-attach to live subscriptions after its global layout changes.

`stvm-run` stands in for the comms stack:

```sh
./build/stvm-run --tags module.stvm                              # list bindings
./build/stvm-run --tag '/WATER_PUMP/STATUS.OUT=1:0x80310000' module.stvm
```

**Staleness is the runtime's job, not the compiler's.** If the remote controller
stops publishing, the last value is still sitting in memory looking perfectly
fine — quality must be degraded on max-age expiry by whatever owns the
subscription. That is the single most important quality source and no ST
expression computes it.

### Cost

Only qualified expressions pay: a `nullptr` quality means statically Good, so
unqualified code generates byte-identical IR to before the feature existed. A
qualified expression roughly doubles its instruction count, which is why
qualification is opt-in per declaration — keep local I/O and local computation
plain.

## Targeting Cortex-M3

`vm/stvm.c` is freestanding C99: no `malloc`, no `stdio`, no global mutable
state. The embedder supplies every buffer, so all VM memory can be a static
`.bss` block sized at build time. Everything host-specific — file IO, `printf`
syscalls, the heap — lives in `vm/main.c`, which you replace with your firmware
`main`.

```c
static stvm_word_t  stack[128];
static stvm_word_t  locals[512];
static stvm_frame_t frames[32];
static stvm_word_t  globals[64];

stvm_module_t mod;
stvm_module_load(&mod, (const void *)FLASH_SLOT_ADDR, slot_size);

stvm_vm_t vm;
stvm_init(&vm, &mod, stack, 128, locals, 512, frames, 32, globals, 64);
vm.syscall = board_syscall;     /* GPIO, timers, fieldbus... */
vm.step_limit = 100000;         /* bound each scan cycle */

for (;;) stvm_run_entry(&vm);   /* the PLC scan loop */
```

The bytecode image is read in place and never copied, so it can stay in flash.
Code is read bytewise and multi-byte immediates are not alignment-padded, so an
image at any offset is fine.

**Measured size:** the interpreter compiles to **7.8 KB of text on x86-64
`-O2`**. Thumb-2 `-Os` should be smaller, but that is unverified — no
`arm-none-eabi` toolchain was available here, so treat the ARM figure as an
open question rather than a claim.

### Hot-swapping

The pieces are in place, but the swap itself is **not implemented** — this is
the next thing to build:

- `stvm_func_entry_t::name_hash` is an FNV-1a of the *source* name, so a
  reloaded module can be re-resolved by name rather than by index
  (`stvm_module_find`). `stvm-run --call <name>` exercises exactly this path.
- Globals are separate from code and from call frames, so state can be carried
  across a reload.
- Modules are position-independent: all branches are PC-relative and all calls
  go through the function table.

What is still missing: a second flash slot with an A/B switch, a safe swap point
(between scan cycles, with an empty call stack), and a global-layout check so
state is only carried over when the new module's globals still match.

## Extending

| Goal | Where to start |
| --- | --- |
| New statement / operator | `grammar/st.y` → `AST.h` → the switches in `Sema.cpp` and `IRGen.cpp`. `-Wswitch` finds every site. |
| New opcode | One row in the `STVM_REG_OPCODE_TABLE` X-macro, one `case` in `vm/stvm.c`, one emission site. |
| New builtin | `lookupBuiltin` + `checkBuiltin` in `Sema.cpp`, `codegenBuiltin` in `IRGen.cpp`. Lower it to a syscall or an LLVM intrinsic. |
| Arrays / structs | The emitter currently rejects any `alloca` or non-global pointer that survives mem2reg. Needs GEP lowering and a frame-memory addressing mode. |
| More than 255 registers | Widen register operand fields from `u8` to `u16`. The emitter already reports this limit. |
| Swap in ANTLR4 | Replace `grammar/` and `Driver.cpp`. The AST is the frontend boundary — nothing downstream changes. ANTLR's C++ runtime is not packaged on Arch, so it needs a `FetchContent` source build; that is why this uses Bison. |
| Native code too | The LLVM module is a normal module — add a `TargetMachine` and emit an object file alongside the bytecode. |

## Testing

Each `tests/cases/*.st` carries its expected output in a trailing comment:

```
(* EXPECT:
55
*)
```

`tests/RunCase.cmake` compiles and runs it at `-O0`, `-O1`, `-O2` and `-O3` and
diffs stdout against that block, so any optimisation that changes observable
behaviour fails the build.
