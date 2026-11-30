# Component Model extension prototype

A single native Wasmtime worker loads independently built C, Rust, and
Swift components. All three derive guest bindings from the same versioned
[WIT world](wit/extension.wit). They implement a command that trims trailing
spaces and tabs from the end of a document.

## Build and run

The build uses the Linux x86-64 dependencies from the
[core prototype](../README.md), plus Rust 1.94.0 with the
`wasm32-unknown-unknown` target. If you use rustup, install that target
before building.

```sh
rustup toolchain install 1.94.0 --profile minimal --target wasm32-unknown-unknown
./component/build.sh
python3 component/tests/integration.py
```

Run these commands from `extension-host-poc/`. The build downloads pinned
`wit-bindgen` and `wasm-tools` binaries, uses the Swift WASI SDK's C sysroot,
and generates C and Rust bindings during the build. Swift imports the
generated C bindings through Clang. The build validates all three
components against the WIT world. Files land under `.build/component/`,
and the worker lands at `.build/wasmtime/wasmtime-component-host`.

To test the C++ bridge with sanitizers on a machine that permits
LeakSanitizer’s process checks, use the following commands.

```sh
SANITIZE=1 ./component/build.sh
env -u LD_PRELOAD ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1 \
    python3 component/tests/integration.py --sanitized
```

## Contract

The supervisor uses the existing framed IPC. An invocation request carries
a snapshot as `{"revision": 9301, "text": "é 🟠  "}`. The worker passes a
typed snapshot through the canonical ABI and returns a typed edit plan or
a command error. It checks that the returned revision matches, that ranges
are ordered and within the original UTF-8 text, that they land on code point
boundaries, and that edit count and replacement bytes fit policy. Applying
the plan to an editor buffer would also require checking the current buffer
revision at the point of application.

The linker exposes only the WIT logging interface. Each component has a
private store with a single linear memory capped at 64 MiB. The worker
applies fuel and epoch limits to instantiation and invocation, including
canonical ABI cleanup. The integration test exercises unknown imports,
oversized memory, failed growth, invalid edit ranges, typed errors,
guest traps, deadlines, and restart after worker death.

The worker reuses its IPC and lifecycle from the core prototype. Editor
integration and parallel execution remain separate experiments.

## Native Swift WIT probe

The working fixture uses Embedded Swift and Clang interop with the
generated C bindings. These bindings marshal strings, records, and
results and handle canonical ABI cleanup. A regular Swift build of the
same source retained WASI Preview 1 runtime imports. The Embedded Swift
component imports only logging.

For the C-free path, we ran WasmKit 0.5.0's
`WITOverlayGenerator.generateGuest` against the same versioned WIT world.
Its generated snapshot, edit, result, and guest protocol type-checked
with a minimal command implementation using Swift 6.4.3 in Swift 5
language mode with the experimental `Extern` feature. Two gaps remain
for this world.

- The generated `LavaEditorLogging` namespace is empty. The guest needs
  a lowering wrapper for the imported `log(string)` function.
- The generated command and post-return exports omit the interface
  version `@0.1.0`. The component build expects the versioned names.

The generator also emits a dependency on WasmKit's `_CabiShims` module
for runtime initialization. Swift can declare raw Wasm imports and
exports directly. A C-free guest still needs the canonical ABI bindings
and component metadata for this world. The prototype keeps the working
WIT-generated C bindings until the Swift generator covers that path.
[WasmKit guest generator](https://github.com/swiftwasm/WasmKit/blob/0.5.0/Sources/WITOverlayGenerator/GuestGenerators/GuestWorldGenerator.swift)
[WasmKit export naming](https://github.com/swiftwasm/WasmKit/blob/0.5.0/Sources/WITOverlayGenerator/CanonicalABI/CanonicalName.swift)
[Swift Wasm attributes](https://github.com/swiftlang/swift/blob/main/docs/ReferenceGuides/UnderscoredAttributes.md)
