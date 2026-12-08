# CMake for LavaEditor

CMake files — `CMakeLists.txt` and `*.cmake` — as a language, with a
language server that runs as a WASM model (`model.wasm`), locally or on the
host of a remote folder.

**Colours.** The manifest's tables give `CodeLexer` the commands, keyword
arguments (`PUBLIC`, `REQUIRED`, `STREQUAL`, …), common variables, `#`
comments and `"…"` / `[[…]]` strings. The model adds `${…}` references,
`$<…>` generator expressions, calls of the project's own functions and
macros, target names, and `#[[…]]` comments past their first line.

**Hover.** Commands and keyword arguments get a line from CMake's help. A
variable shows the value it has at that point and where it was set, with
the comment above that and an option's or cache entry's help. The value is
followed the way CMake scopes it: this file and what it `include`d so far,
then up through each `add_subdirectory` to the value at that call — a
sibling folder's variables do not leak — and any cache entry of the
project. A function or macro shows its parameters and comment; a target
its kind and comment.

**Go to definition.** Variables, functions and macros, targets (in
whichever folder), `add_subdirectory(…)` (to its CMakeLists.txt),
`include(…)` (a path, or a module on `CMAKE_MODULE_PATH`) and source files.

**Completion.** Variables after `${`; commands and the project's functions
where a command goes; inside arguments, targets, variables and keywords.

**Problems.** Unclosed commands, strings, brackets and `${`; `if` /
`foreach` / `while` / `function` / `macro` / `block` closed by the wrong
`end…()` or never; `else`/`elseif` outside an `if`; an `add_subdirectory`
with no CMakeLists.txt, an `include` of a file that is not there, and
sources of `add_executable` / `add_library` / `target_sources` that are not
there.

The project root is the highest folder above the file, up to the opened
folder, whose CMakeLists.txt calls `project()`.

## Build and install

Needs the WASM Swift SDK `build.sh` names.

```sh
./Examples/CMake/build.sh --install   # or --link, to pick up rebuilds live
```

`./Examples/CMake/check.sh` runs `CMakeCore`'s checks natively.
