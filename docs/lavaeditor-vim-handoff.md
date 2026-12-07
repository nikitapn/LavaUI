# LavaEditor Vim mode — session handoff

Where the Vim work stands as of 2026-12-03, and what to pick up next. The plan
is [the Vim roadmap](lavaeditor-vim-roadmap.md), the decision record is
[ADR 005](adr/adr-005-vim-mode.md), and the user-facing key list is
[the settings guide](lavaeditor-settings.md#vim-editing). Nothing is pushed.

## Done in this session

Roadmap milestones 5 to 8 are shipped, plus everyday keys that sit outside the milestones.

| Commit | What |
| --- | --- |
| `1824a60` | `:s`/`:%s` with a live inline preview (struck-through match, replacement beside it); live `/` highlighting |
| `7aa9db0` | Search and substitute fills rounded like the selection |
| `69e1dce` | Vim command line under a shorter status bar, with live hints (`[No match]`, `[Unknown command]`, counts) and Vim's messages |
| `1c5c644` | Bracket and quote text objects |
| `731b768` | Milestone 7: `I A o O P r J D C X s S Y`, `f F t T ; ,`; `? * # g* g#` |
| `5c2c0c5` | Milestone 6: `VimRegex` (our own Vim-syntax engine), ranges, `:'<,'>`, `:N`, replacement specials, `:s///c` |
| `5a3ae15` | Command-line cursor editing and history (Up/Down, prefix filter) |
| `be152ce` | Search jumps centre an off-screen match; `zz zt zb z. z-` |
| `d0dbe77` | `W B E ge gE ^ _ % { } H M L`, `Ctrl+D/U/E/Y`, `>> <<`, `~ gu gU g~`, `Ctrl+A/X`, `ip/ap`; `G`/`gg`/`dd` keep the column (Neovim's `nostartofline`) |
| `7e8b030` | `Ctrl+O`/`Ctrl+I` through the editor's history; `Space /` opens the Search panel with its query selected; Vim's Ctrl keys taken ahead of menu shortcuts |
| `bcdbe5b` | Milestone 8: marks that follow edits, `''`, mark ranges, `gj/gk`, `:q :wq :x :e :bn :bp :noh :sort`, search highlight kept until `:noh` |

Tests: 735 LavaText + LavaUI tests pass. The Neovim fixture holds 334 cases.
The WASI guest check passes; its 14 frames are identical to native.

LavaEditor uses one set of window-wide marks, `ma`–`mz` and `m0`–`m9` (Doom Emacs's digit marks; Vim reserves digits for its history). A capital is the lowercase mark (`VimEditing.markName`). Use `'a` for the
first nonblank character on the marked line or backtick followed by `a`
for the exact position. A jump can reopen a closed file and centers its
destination when the row is outside the viewport. Mark addresses in Ex
ranges and operator motions apply within the current buffer.

## Next time

Roughly in the order the user is likely to want them:

1. **Milestone 9 — registers and customisation.**
   - Registers are done (2026-12-07): `VimRegisters.record` applies Vim's rules for which register a yank or delete fills, `contents(of:)` reads one, and `VimRegister.appending` is `"A`. Also done: Visual `p`/`P`, `:registers`/`:display` (`VimAction.registers`, drawn by the app's `VimRegisterListView`), `:d x` / `:y x` / `:put x` / `:g/…/d x`, `".`, `"%` (`VimEditing.fileName`), Insert-mode `Ctrl+R` (`beginInsertRegister` / `insertRegister`). Ex names resolve through `VimExName`, a table of each command and its shortest form — add new commands there.
   - Macros are done (2026-12-07): `VimEditing.play`. Recording happens at the public entry points only (`input`, `escape`, `submit`, `redo`; `entryDepth == 1`, no macro running), so what a command plays on the user's behalf is not recorded twice. A prompt is recorded whole on submit, Insert mode as the text it left on Escape. While a macro runs, `.setMark` is held in `macroMarks` and returned at the end in a `.sequence`; any other host action ends the macro. Not recorded: the leaf's own scrolling keys and `Ctrl+O`/`Ctrl+I`.
   - User Normal-mode mappings, scoped to the focused editor. Define how incomplete and recursive mappings end.
2. **`R` replace mode.** It needs the leaf's native insert to overwrite, and Backspace to restore what was overwritten.
3. **Text objects `it`/`at` (tags) and `is`/`as` (sentences).**
4. **Known gaps in what shipped:**
   - On a soft-wrapped line, a longer `:s` replacement can run past the wrap edge and be clipped. Rows are not re-wrapped for the preview.
   - A selection on a previewed row is measured without the inserted text.
   - Regex matching runs on the input path. Typical patterns take 26–57 ms over 4.9 MB in release; unanchored group patterns take about 0.5 s.
   - `:4,2s` (a backwards range) is refused rather than offered a swap.
   - `'<`/`'>` do not move with edits. Lowercase marks do.
   - There is no `ignorecase`/`smartcase` setting.
   - `&`/`:&&` (repeat `:s`) and `.` repeating Ex commands are not supported.
   - A remote-backed buffer has not been tried with the preview.
   - In `:s///c`, Ctrl keys fall through to native editing.

## How to work on it

- **Interpreter.** `Sources/LavaText/VimEditing.swift`: keys, motions, operators, prompts, marks, `:sort`. Helpers for the later additions are in `extension VimEditing` at the end of the file.
- **Parsing, ranges and the preview type.** `VimSubstitute.swift`, which holds `VimSubstitution`, `VimLineRange`, `VimExCommand` and `VimPreview`.
- **Regex engine.** `VimRegex.swift`.
- **Editor side.**
  - `Sources/LavaUI/TextField.swift`, the `LeafNode` Vim extension: key routing, `performVimInput`, scrolling, prompt editing, `placeCaretRow`, and the `screenRows` snapshot.
  - `DrawList.swift`: preview drawing.
  - `EditorView.swift`: `EditorController.vimPrompt`/`vimPromptHint`.
  - The app's `VimAction` handling and command line: `Sources/LavaEditorApp/LavaEditorView.swift` (`documentVim`, `vimCommandLine`).
  - Which Ctrl keys Vim takes ahead of the menus: `LavaEditorApp.vimTakes`.
- **The spec is Neovim 0.11.5.** Add cases to `scripts/gen-vim-fixtures.lua`, regenerate `Tests/LavaTextTests/Fixtures/vim-0.11.5.json`, and read the new rows before implementing.
  - Neovim is not installed. The user approved downloading `nvim-linux-x86_64.tar.gz` v0.11.5 from GitHub releases into the session scratchpad. Ask again in a new session.
  - Run it as `nvim --headless -u NONE -i NONE -n -l scripts/gen-vim-fixtures.lua`.
  - Fixtures use `tabstop=4 shiftwidth=4 expandtab`, the editor's default indent.
  - In a key string, `|` starts a new undo step and `<Bar>` is a literal `|`. The Swift harness understands `<Esc> <CR> <C-v> <C-r> <C-a> <C-x> <Bar>`.
  - A case starts at a column on line 1 only; move with `j` in the keys.
  - Probe an ambiguous behaviour with a small Lua script before guessing. Several "obvious" answers were wrong this session: `startofline`, `;` after `t`, empty matches, confirm cursor placement.
- **Editor-level tests.** Viewport, prompt and Ctrl-key behaviour live in `Tests/LavaUITests/VimInputTests.swift`. They send keys straight to `FocusManager`, which skips the app's menu shortcuts. A key the menus also bind must be checked in the running editor.
- **Running it headless.**
  - Use a scratch `XDG_CONFIG_HOME` with `{"editor":{"vimMode":true}}` in `LavaEditor/editor.json`, plus scratch `XDG_DATA_HOME` and `XDG_CACHE_HOME`.
  - Start a compositor with `XDG_RUNTIME_DIR=/tmp/lvim`. Wait for its `.ior` before starting the editor: it sometimes takes about 6 s, and an editor started early exits with "no compositor".
  - Drive it with `tools/lava_agent_cli.py --port …`; agent keys do go through the menus.
  - Kill only processes whose environ contains the scratch runtime dir.

## Traps met this session

- **Reading leaf state from a callback during `performVimInput` crashes.** `editing` is borrowed `inout` for the whole input, so the access is a conflict. Hand the interpreter a snapshot taken before the input, as `screenRows` and `visibleLines` do.
- **A Ctrl key Vim handles must also be listed in `LavaEditorApp.vimTakes`.** Otherwise the menu shortcut wins in the real editor: `Ctrl+O` opened the Open Files chooser, and `Ctrl+A` ran Select All.
- **`scripts/test-wasm-guest.sh` can fail with "cannot find type …" after a new LavaText file.** It is a stale SwiftPM native-build source list. Run each of its two `swift build` commands once more.
- **`swift build --target` does not relink.** Use `./build-debug.sh` (see AGENTS.md).

## Outside Vim

The WASM-extension track is still where it was left: retire the native extension host next, with Markdown rendering staying built in. See the user's memory `wasm-extensions-roadmap`.
