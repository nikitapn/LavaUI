# TextCommands (a model-only WASM extension)

Menu commands, selection edits and line actions served by `model.wasm` — no
view, no native library (ADR 004, "Commands on a model"). The editor keeps
one instance of the model for the session and asks it with
`EditorCommands.serve`; it runs on the remote host for a remote folder.

| Command | Kind | Shows |
| --- | --- | --- |
| Sort Lines (WASM) | `command` | edits to the document, one undo step |
| Count Words (WASM) | `command` | a notice |
| Open Project README (WASM) | `command` | `HostFiles.list`, `ModelEditor.openFile` |
| Mark TODOs (WASM) | `command` | problems in the Problems panel |
| Format / Compact JSON (WASM) | `selectionEdit` | edits inside the selection |
| TODO Lens | `documentActions` | a hint and a gutter button on each TODO line |

The JSON commands use `LavaBinaryCoding.JSONValue`, so numbers go through
`Double`: integers up to 2^53 print as integers, anything else as Swift
prints a `Double`.

## Build & install

```sh
./Examples/TextCommands/build.sh --link     # links into the extensions folder
./Examples/TextCommands/build.sh --install  # or copies
```

With `--link`, rebuilding is enough: the editor watches the link targets and
reloads the extension.
