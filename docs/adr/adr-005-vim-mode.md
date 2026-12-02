# ADR 005. Implement Vim editing in Swift and use Neovim for compatibility tests

**Status** Accepted. The first five milestones are implemented. The [settings guide](../lavaeditor-settings.md#vim-editing) lists the supported commands. The [Vim roadmap](../lavaeditor-vim-roadmap.md) covers the live substitution preview and the proposed milestones that follow.

## Context

A LavaEditor user should be able to open a file, type `3dw` to delete three
words, undo the change with `u`, and continue working with the same tabs,
completion, and navigation history. The target is a documented subset of Vim
editing. Loading a user's Vimscript, Lua configuration, or plugins would be a
different compatibility goal.

Lava already owns the buffer. Each edit goes through `TextEditingState`,
which records a reversible splice, advances the revision, and updates the
change log. Each document keeps its own editing state across tab switches.
Introducing another live buffer would make typing, undo, mouse selection,
and edits from language servers synchronization problems. [Text mutation
path](../../Sources/LavaText/TextEditingState.swift) · [Per-document editing
state](../../Sources/LavaUI/EditorView.swift)

## Decision

Implement the command interpreter in Swift. Keep it local to the editor for
both local and remote workspaces. Use a separate headless Neovim process to
generate compatibility fixtures. The shipped editor and the ordinary Swift
test suite run on machines without Neovim.

| Owner | Responsibility |
| --- | --- |
| `LavaText` | Parse counts, operators, and motions. Resolve a motion against the current buffer to a characterwise or linewise range. Apply changes through the existing mutation path and undo history. |
| `LavaUI.EditorView` | Route input from the focused document, translate between Vim cursor positions and Lava selections, draw the caret, and reveal its position using the editor's layout. |
| `LavaEditorApp` | Enable the mode through editor settings, show the current mode, keep the unnamed register available across tabs, and route commands such as save or go to definition to existing session actions. |

Keep a partial command with the active editing context. For example, `2d3w`
has an operator count of two and a motion count of three. Resolve six word
motions, then perform one delete. Escape cancels a pending operator. Changing
tabs or moving focus to a prompt clears the pending command so a later
keystroke cannot complete a delete in a different document.

### Input and cursor semantics

The window delivers key events and committed text separately. Use committed
characters for printable Normal-mode commands, so punctuation and shifted
letters respect the keyboard layout. Handle Escape, arrows, and control chords
on the key path. Consume each input once. In `ihello<Esc>`, the character
`i` enters Insert mode and the next five characters go through Lava's native
insertion path. The focused document needs a chance to claim Normal-mode
chords such as `Ctrl+r` before menu shortcuts. Completion, terminal tabs,
search fields, and modal dialogs each need a focus-routing test. [Window input
dispatch](../../Sources/LavaUI/Native/LavaWindow.swift) · [Focused text
input](../../Sources/LavaUI/TextField.swift)

A Normal-mode cursor rests on a character. Lava's insertion caret can also
rest after the last character of a line. Make that conversion explicit when
entering or leaving Insert mode, including on empty lines. Give motions a
direction, endpoint rule, and range kind so an operator and a Visual
selection can use the same motion correctly. Preserve Lava's grapheme
boundaries. Use logical lines for `j` and `k`; the existing vertical arrow
movement follows visual rows and is a fit for a later `gj` and `gk`.

### Space as the Normal-mode leader

When the document has focus and Normal mode is waiting for a command, Space
starts a Doom-style leader sequence. Bind sequences to LavaEditor command IDs
so the menu, command palette, and leader keys invoke the same action.
The first bindings are `SPC f f` for **Find File…** (`file.find-file`) and
`SPC p f` for **Find File in Project…** (`file.find-project-file`). Additional
bindings can share a prefix. Escape, a mode change, or a focus change clears
a partial sequence. [Existing file commands](../../Sources/LavaEditorApp/LavaEditorApp.swift)

## Implementation plan

| Milestone | Deliverable | Acceptance check |
| --- | --- | --- |
| 1. Input and focus | Add an opt-in `editor.vimMode` setting, defaulting to false. Implement Normal and Insert modes, `i`, `a`, Escape, a block caret in Normal mode, and a status label. Wire the two file-picker leader bindings and add the first reference fixtures. | `ihello<Esc>` inserts exactly `hello` and leaves the cursor on its final character. The search field and terminal accept ordinary text while Vim mode is enabled. |
| 2. First usable editing loop | Implement `h j k l`, `w b e`, `0 $`, counts, `x`, delete and yank with a motion, `dd`, `yy`, `p`, `u`, and `Ctrl+r`. Add explicit undo grouping for a Vim change. | `3dw` undoes in one step. `yyp` pastes a whole line. Undo after `ihello world<Esc>` removes the insertion as a unit. Exercise empty lines, punctuation, and end-of-file. |
| 3. Visual editing and repeat | Add characterwise and linewise Visual modes, change operators, inner-word and around-word text objects, and dot-repeat. Store the last completed change with its operator, motion or text object, and inserted text. | Run `ciwhello<Esc>`, move to a word of a different length, then press `.`. The second edit resolves the word at the new caret, and one `u` reverses that edit. |
| 4. Editor integration | Add `gg`, `G`, forward search and repeat, `gd`, and a small documented Ex command list beginning with `:w`. Route saves, definition jumps, and history through the editor session. | `gd` opens a definition and Alt+Left restores the source caret and viewport. `:w` uses the workspace's save path on both local and remote files. |

Milestone 2 is the first release candidate. At that point, publish the actual
command list alongside the setting. Use feedback from that release to order
later additions such as named registers, mappings, and macros.

## Verification

- **Reference fixtures.** Pin the Neovim version used for generation and run
  it with a clean configuration. Give both implementations the same initial
  text, cursor, mode, and input sequence. Compare resulting text, mode,
  cursor, selection, and relevant register contents and type. Compare undo
  and redo by issuing the commands. Normalize Neovim's byte columns and
  Lava's character offsets in the fixture adapter. Include combining
  characters, emoji, trailing newlines, and backwards selections. Check the
  fixtures into the repository so a reference-version update produces a
  reviewable diff. The [fixture generator](../../scripts/gen-vim-fixtures.lua)
  runs under Neovim 0.11.5. The [reference tests](../../Tests/LavaTextTests/VimReferenceTests.swift)
  read its checked-in output. Zed uses a similar reference-test approach.
  [Zed's Vim implementation and test strategy](https://zed.dev/blog/zed-decoded-vim)
- **Rendered editor tests.** Exercise physical keys and committed text
  through the normal input routes. Check the block caret at an empty line and
  on a wide glyph, logical-line movement through wrapped text, selection
  after a mouse click, read-only documents, tab switches, and returning
  from the command palette. Verify that each leader binding opens its picker
  exactly once with an empty query, that Escape cancels after `SPC f`, and
  that Space inserts a space in Insert mode. These behaviors depend on Lava's focus and
  rendering and need tests beyond the reference fixtures.
- **Performance.** Compare input-to-present timings and body, layout, and
  emit counts on the same release build with Vim mode on and off. Use native
  Insert typing and repeated horizontal movements deep in a large document
  as the baseline. A pending count or operator must not copy the document,
  reparse it, or rebuild its layout. Feed repeated cursor movement into the
  existing history coalescing and record explicit jumps as single departures.
  [Editor performance probe](../../Sources/LavaUI/EditorProbe.swift) ·
  [Navigation history](../../Sources/LavaEditorApp/EditorSession.swift)

## Consequences and alternatives

Lava gains a single undo history and immediate local input. The maintenance
cost is making each advertised command behave consistently at boundaries.
Undo grouping deserves early attention. The current stack coalesces adjacent
typing at word boundaries; a Vim insertion can span several words, and a
change operator can combine a deletion and an insertion. Keep the existing
coalescing policy for ordinary editing and add explicit transaction
boundaries for Vim commands. [Undo implementation](../../Sources/LavaText/TextEdit.swift)

An embedded Neovim process is worth revisiting if user configuration and
plugin compatibility become product requirements. VSCode-Neovim demonstrates
what that entails: it mirrors documents into Neovim buffers and coordinates
document changes, cursor updates, and transitions between input modes.
An in-process C alternative, libvim, exposes synchronous input and buffer
callbacks but also owns buffers. Either approach would require an explicit
decision about who owns edits and undo. [VSCode-Neovim integration
design](https://github.com/vscode-neovim/vscode-neovim/blob/master/CONTRIBUTING.md)
· [libvim design](https://github.com/onivim/libvim)
