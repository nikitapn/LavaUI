# TextCommands (a model-only WASM extension)

Menu commands, selection edits, line actions and sidebar sections served by `model.wasm` — no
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
| TODOs | `sidebarSection` in the Explorer | files with a TODO or FIXME (`git grep`), opening to their lines; a line opens the file there |
| TODO Marks | `fileDecorations` | the Explorer's own rows: FIXME files in the warning colour, TODO-only in the info colour, a count badge and a tooltip; folders take the loudest beneath |
| Branches | `sidebarSection` in Source Control | local branches, the checked-out one marked; a row's button or menu shows its last commit |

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
