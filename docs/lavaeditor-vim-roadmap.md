# LavaEditor Vim roadmap

**Milestone 5 shipped: substitute in the current document with a live inline preview.** Typing `:%s/int/void/g` strikes through each affected `int` with `void` beside it, including both in `int main(int argc)`. Enter applies exactly those edits and Escape dismisses them. A `/` search highlights its matches live as well. The next proposed milestone is 6, below. [Architecture decision](adr/adr-005-vim-mode.md)

## Where Vim mode stands

ADR 005 milestones 1–8 shipped. Lava has Normal, Insert and three Visual modes, counts, basic motions, delete/change/yank, word objects, paste, undo/redo and dot-repeat for supported changes. Subsequent work added full-page movement, mouse-to-Visual selection, a block caret and document leader commands. The literal forward search highlights matches while it is typed and runs on Enter, with `n` and `N` to repeat. The Ex prompt recognizes `:w`, `:s` with ranges and regular expressions, and `:N`. Everyday keys outside the milestones are in too: `W B E ge`, `^ _ % { } H M L`, `Ctrl+D/U/E/Y`, `>> <<`, `~ gu gU g~`, `Ctrl+A/X`, `ip/ap` and `zz zt zb`. [Supported keys](lavaeditor-settings.md#vim-editing) · [Vim interpreter](../Sources/LavaText/VimEditing.swift) · [Editor replacement path](../Sources/LavaUI/EditorView.swift)

## 5. Substitute and preview (shipped)

**Where it landed.**

- **Parser and plan.** `VimSubstitution` in [`VimSubstitute.swift`](../Sources/LavaText/VimSubstitute.swift) parses both the partly typed prompt and the submitted one.
- **Preview.** `VimEditing.preview` holds the matches and replacements for the current revision.
- **Commit.** `TextEditingState.replaceEach` applies the edits as one undo step. It begins the recorded edit at the first changed line's start, so `u` and `Ctrl+r` leave the cursor where Neovim does.
- **Drawing.** The editor draws the preview in `DrawList`'s row pass. A row is shaped with its replacements inserted, and every buffer column is mapped past them.
- **Tests.** The committed results come from Neovim 0.11.5 fixtures (`scripts/gen-vim-fixtures.lua`). Typing, refusal, read-only, CRLF and a changed buffer are covered in `VimSubstituteTests`, and the editor's behaviour in `VimInputTests`.

**Measured** in a debug build on 4.9 MB with 200,000 matches:

- about 33 ms a keystroke while typing, because a replacement-only change reuses the matches;
- 0.4 s to commit.

Matching still runs on the input path. Moving it off the frame loop is open.

**Known gaps.**

- On a soft-wrapped line, a longer replacement can run past the wrap edge, where it is clipped. Rows are not re-wrapped for the preview.
- A selection on a previewed row is measured without the inserted text.
- `\r`, `~`, regex and `c` wait for milestone 6.

**The original plan follows.**


Start with single-line literal patterns and replacements. Support the current logical line (`:s`), the whole buffer (`:%s`), and the `g` flag. A soft-wrapped line still counts as one line. Without `g`, select the first match **on each addressed line**. For two lines containing `aa aa` and `aa`, the acceptance cases are:

| Command, starting on line one | Result on line one | Result on line two |
| --- | --- | --- |
| `:s/aa/bb/` | `bb aa` | `aa` |
| `:s/aa/bb/g` | `bb bb` | `aa` |
| `:%s/aa/bb/` | `bb aa` | `bb` |
| `:%s/aa/bb/g` | `bb bb` | `bb` |

The same parser must handle both a partially typed command and submission. Include an empty replacement for deletion, escaped delimiters, and the optional closing delimiter. Until regex support lands, report unsupported pattern or replacement syntax at submission so a command cannot silently act on different text than its author intended. Look up ambiguous cases against the same Neovim release used by the fixtures. [Neovim 0.11.5 substitute semantics](https://github.com/neovim/neovim/blob/v0.11.5/runtime/doc/change.txt#L564-L582) · [Global flag](https://github.com/neovim/neovim/blob/v0.11.5/runtime/doc/change.txt#L649-L653)

| While the user types | What the editor should show |
| --- | --- |
| `:%s/aa` | Highlight matching source text as the pattern becomes usable. Keep the caret and selection in the document intact. |
| `:%s/aa/b` | Strike through the affected old text and draw the proposed `b` inline. Typing the next `b` updates it immediately. |
| Append or remove `g` | Add or remove the later matches on each line from the preview. Scrolling reveals previews on newly visible rows. |
| Backspace, Escape, switch tabs, or leave the prompt | Recompute on Backspace. On cancellation clear every decoration and preserve the original text, dirty state, undo history and document position. |
| Enter | Commit to the editable target in one undo step. A read-only target, invalid command or unmatched pattern produces a message and zero edits. |

**Implementation order**

1. **Parse and plan in LavaText.** Produce ordered source ranges and replacement strings for a specific document revision, using character offsets at the editor boundary. Start with the existing literal search and grouped replacement machinery. Keep the plan independent of the command prompt so native Replace can consume it later. [Literal matcher](../Sources/LavaText/TextSearch.swift)
2. **Render the plan in the focused editor pane.** Draw removal and insertion styles over visible rows. Reserve visual space for the replacement so a longer string cannot cover the next token. Account for wrapping, tabs, selection, horizontal scrolling and grapheme widths. Preview characters have no document offsets. Clipboard, save, LSP and the diff model must continue to see the underlying buffer.
3. **Commit the same plan.** Recheck document identity, revision, prompt and editability at Enter. If the buffer changed, invalidate the preview and calculate a fresh one before allowing submission. Route the change through the mounted editor controller, including the editable side of a diff. Verify one `u` reverses the entire substitution and one `Ctrl+r` restores it.
4. **Verify latency and behavior.** Changing only the replacement should reuse the match ranges. Cancel superseded searches and discard late results. Measure typing, Backspace, scrolling and commit on a multi-megabyte document with thousands of hits. Compare frame timings with plain Find and keep matching off the frame loop when it exceeds the input budget. Cover equal, longer, shorter and empty replacements, Unicode, CRLF, wrapped rows and a remote-backed buffer. Use checked-in Neovim fixtures for committed results, cursor and undo, and rendered tests for the preview. [Reference tests](../Tests/LavaTextTests/VimReferenceTests.swift) · [Input tests](../Tests/LavaUITests/VimInputTests.swift) · [Neovim incremental preview](https://github.com/neovim/neovim/blob/v0.11.5/runtime/doc/options.txt#L3049-L3063)

## Follow-on milestones

| Priority | Work still open | Acceptance example |
| --- | --- | --- |
| 6. Search, ranges and regex (shipped) | `?`, `*`, `#`, `g*`, `g#`, line ranges (`:2,4s`, `:.,+2s`, `:'<,'>s`, `:N`), and a Vim regex engine of our own (`VimRegex`: magic levels, groups, lazy counts, `\zs`/`\ze`, case flags). Patterns cross lines only through `\n`, `\_x`, `\_.` and `\_[…]` (`:%s/^$\n//`); the buffer's final break is kept, as Vim keeps the file's last end-of-line. Replacements take `&`, `\1`–`\9`, `\u \l \U \L \e`, `\r` and `~`. `c` confirms each match. In an optimised build one pass over 4.9 MB takes 26–57 ms for typical patterns, about ten times faster than Swift's `Regex`. Unanchored group patterns such as `\(\w\+\) = …` take about 0.5 s, as Swift's `Regex` does. | `:2,4s/foo/bar/g` touches only lines 2–4. `:%s/\(foo\)/[\1]/gc` previews each expansion, and accepting or skipping a match edits only the accepted occurrences. |
| 7. Everyday Normal-mode editing (shipped) | Quote and bracket text objects; `I A o O`, `P`, `r`, `J`, `D C` (with `X s S Y`), and `f/F/t/T` with `;` and `,`. All are checked against Neovim 0.11.5 fixtures, including counts and `.`. | `ci"` replaces a quoted value, and `.` on a different quoted value resolves its new bounds. `o` inserts a line with the document’s indentation and undoes cleanly. |
| 8. Navigation and command-line use (shipped) | Prompt editing and history; marks `a`–`z` that follow edits, `'`/`` ` `` jumps, `''`, mark ranges; `Ctrl+O`/`Ctrl+I` through the editor's history; `gj`/`gk`; `:q :wq :x :e :bn :bp :noh :sort :N`; `:g`, `:g!` and `:v` with `d` or `s` (whole buffer unless a range is given, one undo step, previewed as typed); the search highlight kept until `:noh`. Marks are per document; Vim's file marks (`'A`) are not global yet. | Recall the last substitution, edit the replacement, inspect the new preview and execute. A mark jump records one navigation departure. |
| 9. Registers and customization | Registers shipped: `"a`–`"z` with `"A` appending, `"0`, `"1`–`"9`, `"-`, `"_`, `"+`/`"*`, read-only `"/` and `":`, window-wide, by Vim's rules for which delete fills what (`VimRegisterTests`). Macros shipped: `q`, `@`, `@@`, `@:`, kept as plain keys; a failing key ends the run (`VimMacroTests`). Still to do: user-defined Normal-mode mappings. Keep mappings scoped to the focused editor and define how incomplete or recursive mappings terminate. | `"ayy` followed by `"ap` works across tabs without losing the named register. A recorded edit replays through the same undo and read-only checks as typed input. |

The native Replace bar can adopt the same preview after milestone 5. That lets a user see the next replacement or all replacements even with Vim mode disabled. A project-wide replacement would need its own multi-file review and commit workflow. Here `%` always addresses the active document. Full Vimscript, Lua configuration and plugin compatibility remain outside ADR 005’s documented subset.
