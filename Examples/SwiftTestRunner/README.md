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

Neither module links `Foundation`.

## Build & Install

```sh
./Examples/SwiftTestRunner/build.sh --install
```

Then open any `.swift` file in a SwiftPM package (local or remote!) in
`LavaEditor` and open **Swift Test Runner** from the tab's preview options.
