# Meson for LavaEditor

Meson build files — `meson.build`, `meson.options`, `meson_options.txt` —
as a language, with a language server that runs as a WASM model
(`model.wasm`), locally or on the host of a remote folder. Without this
extension the editor colours `meson.build` as Python.

**Colours.** The manifest's tables give `CodeLexer` the keywords, built-in
functions and objects, `#` comments and `'…'` / `'''…'''` strings. The model
adds methods (`cc.find_library`), keyword arguments (`install :`) and an
f-string's `@name@`.

**Hover.** Built-in functions, objects, common methods and keyword
arguments get a line from the reference manual. A variable shows the value
it has at that point and where it was set, with the comment above that.
Meson runs one program across the tree, so the value is followed through
`subdir`: the parent above the `subdir('…')` call, and sibling folders it
ran first. `get_option('…')` shows the option's type, default and
description, or says the project has none of that name.

**Go to definition.** Variables (to the assignment in effect, in whichever
file), options (to `meson.options`), `subdir('…')` (to its meson.build) and
source files named in strings.

**Completion.** Option names inside `get_option('`, methods after `.`,
keyword arguments inside a call, functions, objects and the variables set
so far.

**Problems.** Brackets that do not match or are never closed, `if` /
`foreach` blocks closed by the wrong `end…` or never, `elif`/`else`
outside an `if`, unclosed strings, a `subdir` with no meson.build, files in
`files()` that are not there, and `get_option` of an option the project
does not declare.

The project root is the highest folder, in an unbroken run of folders with
a meson.build, whose meson.build calls `project()` — a subproject under
`subprojects/` is a root of its own.

## Build and install

Needs the WASM Swift SDK `build.sh` names.

```sh
./Examples/Meson/build.sh --install   # or --link, to pick up rebuilds live
```

`./Examples/Meson/check.sh` runs `MesonCore`'s checks natively.
