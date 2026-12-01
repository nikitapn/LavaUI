# JSONOverview (WASM View Extension)

A pure `view.wasm` LavaUI extension (ADR 002 / ADR 004) that renders an
interactive JSON tree overview directly inside a LavaEditor preview tab —
no native `.so`, no Foundation dependency, ~9 MiB stripped.

## Features

- Live updates as you type in any `.json` tab (`HostDocument.current`), keeping
  UI state (sort order, collapsed paths, filter query) across edits.
- Collapsible objects and arrays (`Expand All` / `Collapse All` / click row).
- Ascending / descending key sort (`Order: A → Z` / `Z → A`).
- Real-time key & value filtering (`TextField`).
- Follows `Theme.current` automatically (light & dark).

## Build & Install

```sh
./Examples/JSONOverview/build.sh --install
```

Then open any `.json` file in `LavaEditor` and pick **JSON Overview** from the
tab's preview options.
