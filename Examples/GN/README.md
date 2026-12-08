# GN for LavaEditor

GN build files — `BUILD.gn`, `.gni` and the root `.gn` — as a language, with
a language server that runs as a WASM model (`model.wasm`), locally or on the
host of a remote folder.

**Colours.** The manifest's tables give `CodeLexer` the keywords, target
types, built-in functions and variables, `#` comments and strings. The model
adds what a word list cannot: `$var` and `${…}` inside strings, and calls of
templates (anything called that is not a built-in), as well as the name in
`template("…")`.

**Hover.** Built-ins get a line from `gn help`. A variable shows its value
and where it is set; a build argument from `declare_args` also shows the
comment above it, as `gn args --list` does. A template shows the comment
above its `template("…")`. A label (`"//base"`, `":helper"`) shows the
target it names, or says it does not exist.

**Go to definition.** Imports go to the file; labels go to the target in its
`BUILD.gn`; a template call goes to its `template("…")`; a variable goes to
where it is first set, in this file, the files it imports, or the build
config named in `.gn` (which every file imports implicitly).

**Completion.** Built-ins, templates, build arguments and variables in scope.

**Problems.** Brackets that do not match or are never closed, strings not
closed on their line, unclosed `${`, and imports of files that are not there.

`//` is the folder holding the nearest `.gn` above the file, no higher than
the opened folder; with none, the opened folder.

## Build and install

Needs the WASM Swift SDK `build.sh` names.

```sh
./Examples/GN/build.sh --install   # or --link, to pick up rebuilds live
```

`./Examples/GN/check.sh` runs `GNCore`'s checks natively.
