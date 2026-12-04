# SwiftTestRunner (Paired WASM View + Model Extension)

A complete ADR 004 paired extension split into two tiny WASI modules sharing a
typed `LavaBinaryCoding` protocol (`SwiftTestProtocol`):

- **`view.wasm`** (`SwiftTestView` over `LavaUIGuest`): runs inside `LavaEditor`
  and draws an interactive test runner tab (`Refresh`, `Run All`, `Cancel`,
  filter `TextField`, per-test `Run` button, expandable failure diagnostics,
  and live build/test log tail).
- **`model.wasm`** (`SwiftTestModel` over `LavaModelGuest`): runs next to the
  workspace — locally inside `LavaEditor` for local folders, or uploaded once
  by SHA-256 and executed inside `lava-editor-host` for remote folders! Spawns
  `swift test list` and `swift test --filter …` via `HostProcess`, streams live
  pass/fail status snapshots over `ModelChannel`, and survives dropped remote
  connections across the host's grace period (replaying the live snapshot on
  `reset`).

The panel and gutter action share a SwiftPM scratch directory at
`.build/lavaeditor-tests` in the package they run against. The first discovery
builds its own debug test products, which later discoveries reuse. Swift 6.4.3’s
default build system stores generated module maps for Debug and Release in
one directory per scratch path. Using the terminal’s scratch path for test
discovery made the next release build copy those maps again and recompile
WasmKit. Separate scratch paths also let the two builds acquire independent
SwiftPM locks.

Neither module links `Foundation`.

## The Testing sidebar view

The same `view.wasm` is also a `sidebarView`, **Testing**: the flask in the
sidebar's activity bar opens the runner there, for the window's folder rather
than beside a file. It is its own instance with its own model, apart from any
runner tab, and keeps running while another sidebar view is shown.

## The Swift Tests lens

The same `model.wasm` also serves a `documentActions` command, **Swift Tests**:
in any Swift file of a SwiftPM package, a green ▶ in the gutter and a **Run**
hint above every test — `@Test` functions and `test…` methods of `XCTestCase`
subclasses, including those in an extension of one declared in the same file.
A click checks the file is saved, finds its test target from
`swift package describe`, builds and lists the tests, and runs exactly that one
with `swift test --skip-build --filter`; the result is the notice. Everything
goes through `HostFiles` and `HostProcess`, so on a remote folder it runs on
the host. The editor keeps one instance of the model for the lens, apart from
the runner tabs' instances.

Tests are found by `SwiftTestDiscovery`, a scanner rather than SwiftParser:
SwiftParser is large, and inside the WASM interpreter a big file risks the
model's per-call deadline on every typing pause. It skips comments and string
literals (multi-line, raw, interpolated) and follows braces; it does not
evaluate `#if`, and does not know about a test class declared in another file
when the tests are in an extension of it. On this repository it finds exactly
the XCTest tests `swift test list` does. `./Examples/SwiftTestRunner/check-discovery.sh`
checks it natively with plain `swiftc`.

It replaces the native `Examples/SwiftTestExtension`, which needs the
toolchain's SwiftParser libraries and a native worker process.

## Build & Install

```sh
./Examples/SwiftTestRunner/build.sh --install
```

Then open any `.swift` file in a SwiftPM package (local or remote!) in
`LavaEditor` and open **Swift Test Runner** from the tab's preview options.
