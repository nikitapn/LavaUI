# Shared WebAssembly extension host POC

Two native worker implementations run the same Swift WebAssembly reactor
and WAT fixtures. A worker holds a separate store and memory for each loaded
extension. The Python supervisor owns the worker process and restarts it
after a crash or an unresponsive native callback.

## Run it

From this directory, on Linux x86-64 with Swift 6.4.3, CMake 3.25+, GCC 16.2.1,
nlohmann-json 3.12.0, Python 3.10+, curl, tar, and util-linux, run the following commands.

```sh
./scripts/build.sh
python3 scripts/demo.py wasmkit
python3 scripts/demo.py wasmtime
python3 tests/integration.py
python3 benchmarks/run.py
```

The build downloads pinned WasmKit and Wasmtime releases and the matching
regular Swift WASI SDK. It keeps dependencies, binaries, and logs in
`.build/`. Set `CXX` explicitly to try another compiler. The benchmark
records the actual compiler. The benchmark runner writes raw samples to
`.build/benchmarks.json`.

```sh
python3 tests/integration.py --repetitions 100 --cycles 1000
SANITIZE=1 ./scripts/build.sh
env -u LD_PRELOAD ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1 python3 tests/integration.py wasmtime-asan
```

The full integration run includes repeated one-second deadlines. Use
`--deadline-repetitions` to shorten those cases during development.
The ASan/UBSan build instruments the C++ host and bridge. It uses the
pinned, prebuilt Wasmtime library.

## Boundaries

The prototype works outside the main Swift package. Native LavaEditor and
LavaUI retain ownership of windows, Yoga layout, Vulkan, and editor state.
The guest builds with a small SDK and sends JSON across the ABI. UI-producing
extensions can later return a data model for native rendering. Arbitrary
LavaUI guest views would require a separate WASI renderer/layout seam.

- [Guest ABI](abi/extension-v1.md)
- [Supervisor protocol](protocol/README.md)
- [Benchmark results](benchmarks/README.md)
- [Runtime decision](docs/adr-001-runtime.md)
- [Component Model prototype](component/README.md)
- [View layout in the guest](docs/adr-002-wasm-view-layout.md)
- [Swift guests without the Component Model](docs/adr-003-swift-guests.md)
