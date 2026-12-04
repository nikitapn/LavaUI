# GLSL (a model-only WASM extension)

Declares the **GLSL** language, so shader files are no longer plain text:
keywords, the lowercase types (`vec4`, `mat3`, `sampler2D`), the built-in
variables (`gl_Position`) and functions (`texture`, `mix`), comments and
preprocessor lines are coloured, `{` indents, and the status bar says GLSL.
That part is the manifest's `languages` entry and needs no module.

Its model also acts as a language server (`LavaLanguageServer`) through the
editor's own LSP client:

- **Hover** on built-ins: every built-in function's signatures and summary,
  the `gl_*` variables, and the types (`vec3`, `mat3x4`, `usampler2DArray`).
- **Go to definition** (Ctrl+click): jumps to the shader's own functions,
  structs, interface blocks, macros, globals, and `#include` targets (as
  well as definitions inside `#include`d files).
- **Semantic tokens**: colours user-defined structs/blocks (`type`), user
  function declarations and calls (`function`), `#define` macros (`macro`),
  and non-swizzle struct fields (`property`) on top of `CodeLexer`'s
  keyword/built-in palette.

And it checks GLSL shaders with `glslangValidator`:

- **In the document**, each time typing pauses, from the text in the editor,
  unsaved edits included. Problems are underlined and listed in Problems
  (Ctrl+Shift+M). An error inside an `#include`d file is shown on the
  `#include` line, naming the file and its line.
- **In the Explorer**, every shader in the folder, from disk. A file with
  errors is red with its error count as a badge (warnings: the warning
  colour and their count), and the folders above it take the colour. The
  shader you are editing follows the buffer until it is saved.

| Command | Kind | |
| --- | --- | --- |
| GLSL | `languages` | `.glsl .vert .frag .geom .comp .tesc .tese .mesh .task` and the ray-tracing stages |
| GLSL Problems | `documentActions` | files in the GLSL language (`"languages": ["glsl"]`) |
| GLSL Marks | `fileDecorations` | the folder's shaders, listed by `rg --files` (so what git ignores is left out) |
| `glsl` | `languageServers` (`"server": "model"`) | hover, go-to-definition, and semantic tokens through `LavaLanguageServer` |

It needs `glslangValidator` (glslang) on `PATH` where the folder is: the
remote host, for a remote folder. Without it the extension says so once in
the Extension Log and checks nothing.

## How a shader is checked

- **Stage**: from the extension (`blur.frag`), from the extension before
  `.glsl` (`blur.frag.glsl`), or from a `#pragma shader_stage(fragment)`
  line, as glslc reads it. A `.glsl` with none of those is a file other
  shaders include, and is not compiled on its own.
- **Vulkan or OpenGL**: Vulkan (`-V --target-env vulkan1.2`) when the text
  uses something only Vulkan has — `set =`, `push_constant`,
  `gl_VertexIndex`, `GL_EXT_nonuniform_qualifier`, the ray-tracing and mesh
  extensions; otherwise OpenGL (`-l`). Plain checking would not resolve
  `#include`, and `-G` holds OpenGL shaders to SPIR-V's rules.
- **Includes** are looked up beside the shader (`-I<its folder>`), with
  `GL_GOOGLE_include_directive`.
- Nothing is written: `-V` gets `-o /dev/null`, or it would leave a `.spv`
  in the folder.
- glslang gives a line but no column. The quoted token in the message
  (`'tint' : undeclared identifier`) is underlined when the line has it;
  otherwise the whole line. glslang usually stops at the first error in a
  function, so fixing one can show the next.

The Explorer's marks are compiled again for a shader whose text changed,
and for all of them when an include-only file changes.

## Known limits

- An open document is checked again when you type in it or open it. A
  change to a file it includes updates the Explorer's mark at once, but the
  document's underlines only after its next edit.
- Problems for files you have not opened are in the Explorer, not in the
  Problems panel: a `documentActions` answer is about its own document.
- At most 2,000 shaders are checked, four at a time.

## Build & install

```sh
./Examples/GLSL/check.sh              # the parsing and placement, natively, against the real compiler
./Examples/GLSL/build.sh --link       # links into the extensions folder
./Examples/GLSL/build.sh --install    # or copies
```

`check.sh` also checks every shader under `canvas/src/shaders/2d` the way
the model does, and expects them all to be clean.
