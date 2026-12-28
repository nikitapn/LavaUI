# LavaEditor settings

Edit **Open User Settings** or **Open Folder Settings** from the Editor menu. Both
open ordinary tabs. The user file is `$XDG_CONFIG_HOME/LavaEditor/editor.json`
(`~/.config/LavaEditor/editor.json` by default). The folder file is
`.lava/settings.json` under the open project's root. In a workspace, use its
project root, or the directory containing the workspace file if it has no project
root. LavaEditor creates a missing file when you open it from the menu.

On the first launch after upgrading, LavaEditor copies any legacy View
preferences into a missing user file and records the migration in app state.

LavaEditor starts with built-in defaults, applies the user file, then applies the
folder file. Objects merge key by key and arrays replace earlier arrays. Changes
load automatically after a save. Files can contain `//` line comments and
trailing commas.

The notice bar displays errors and warnings with the file, line, and column.
A file with invalid syntax keeps its last successfully parsed values. Invalid
setting values use their built-in defaults.

The View menu toggles write to the user file. When the folder supplies the same
setting, the notice bar explains that the folder value still applies. **Toggling
rewrites the user file** as sorted, indented JSON. It preserves other keys and
values and removes comments and trailing commas.

## Profiles

**Editor → Profile** shows the selected profile for this window. At startup LavaEditor matches the current compositor workspace name to a profile name, ignoring case and surrounding whitespace. An unnamed or unmatched workspace uses the last manually selected profile, or the first configured profile on first launch. Switching desktop workspaces leaves running windows on their selected profiles.

**Configure Profiles…** opens a dialog for the selected profile. Edit its name or notes folder and choose **Save**, or choose **New profile…** to create and select another profile. A name is enough to create one. The dialog shows the existing notes folder when editing, so renaming a profile keeps its collection. Clear the folder field to use the default for the new name.

The editor saves changes in `profiles.json` in its user configuration directory. The defaults are:

```json
["Home", "Work", "Game"]
```

Org notes use the active profile to choose a collection. An entry can include an explicit `notesFolder`, for example `{"name":"Work","notesFolder":"~/team-notes"}`. If `profiles.json` is absent, the editor uses the built-in profiles.

## Editor preferences

| Key under `editor` | Type | Default |
| --- | --- | --- |
| `cursorBlink` | Boolean | `true` |
| `vimMode` | Boolean | `false` |
| `fontFamily` | String | `Noto Sans Mono` (`Menlo` on macOS) |
| `fontSize` | Number in pixels, 1–256 | `14` |
| `lineHeight` | Positive font-size multiple up to 10 | `1.5` |
| `wordWrap` | Boolean | `false` |
| `lineNumbers` | Boolean | `true` |
| `eldocMode` | Boolean | `true` |
| `highlightChangedLines` | Boolean | `true` |
| `tabSize` | Integer from 1 to 32 | `4` |
| `insertSpaces` | Boolean | `true` |
| `detectIndentation` | Boolean | `true` |
| `warmSemanticTokens` | Boolean | `true` |
| `languages` | Object keyed by language ID | `{}` |
| `fileAssociations` | Object of file-name pattern → language ID | `{}` |

Font settings apply to the document. If fontconfig can't locate the requested
family, LavaEditor tries the default family, then bundled Figtree.

`eldocMode` shows language-server documentation after a pause under the mouse
or after a Vim Normal-mode motion. Toggle it with `SPC t e` or **Toggle Eldoc
Mode** in the View menu and command palette.

`tabSize` sets the width of a tab and the number of spaces in one indentation
level. `insertSpaces` controls what Tab inserts and the level Enter adds after
an opening brace or colon. The whitespace Enter carries over from the line
above is kept exactly as it is, so a tab-indented line continues with a tab
whatever `insertSpaces` says.

With `detectIndentation`, a file's own indentation outranks both settings:
when it is read, whichever of tabs or spaces more of its lines begin with
wins, and for spaces the most common step between indented lines becomes the
level width. A tab-indented file keeps the configured `tabSize` for display,
since the bytes say nothing about how wide a tab is. A file with no indented
lines yet uses the settings. Makefiles (`Makefile`, `GNUmakefile`, `*.mk`)
always insert tabs, since make requires them.

Use `editor.languages` in either settings file to override either field for
one language. A folder value replaces the user value for the same language
and field. A field omitted by both layers inherits the general `editor`
setting. Use `c` for C and `cpp` for C++ and shared `.h` headers.

```json
{
  "editor": {
    "languages": {
      "swift": { "tabSize": 4, "insertSpaces": true },
      "cpp": { "tabSize": 2, "insertSpaces": true },
      "c": { "tabSize": 4, "insertSpaces": false }
    }
  }
}
```

Use `editor.fileAssociations` to say which language files are when their
names alone would get it wrong: templates that are nearly HTML, a build file
with no suffix. A pattern matches the whole file name, case ignored, with `*`
for any run of characters and `?` for one; where several match, the longest
pattern wins. An association comes before the file's suffix and before any
language an extension declares. It is usually a folder's: put it in
`.lava/settings.json` beside the folder or the workspace file, and it is merged
pattern by pattern over the user's.

```json
{
  "editor": {
    "fileAssociations": {
      "*.mustache": "html",
      "*.hbs": "html",
      "Justfile": "shell"
    }
  }
}
```

The value is a language ID: the editor's own (`plain`, `swift`, `c`, `python`,
`javascript`, `json`, `html`, `css`, `markdown`, `org`, `shell`, `yaml`,
`toml`, `ini`), a common alias for one (`cpp`, `typescript`, `bash`, …), or one
an extension declares. A language server is told the ID as written, so an ID
only a configured server lists under `languages` still reaches that server; an
ID neither knows is warned about and the files open as plain text. Changes
apply to open tabs as soon as the file is saved.

Language-server colours are cached per file, so a file opened again is
coloured at once rather than when its server has warmed up.
`warmSemanticTokens` also fills that cache for files not yet opened, while the
editor is idle: one file at a time, through the servers already running, the
tabs of the session first, then their folders, then the rest of the project as
ripgrep lists it. It pauses while you type, while a server reports its own
progress (indexing), and on battery.

## Language servers

`lsp.servers` maps a server name to `command` (an array containing the executable
and its arguments), `languages` and `rootMarkers` (arrays of strings), `enabled`
(Boolean), and optional `initializationOptions` and `settings` (JSON values).
The built-ins start enabled, with optional JSON fields unset. A new user server
defaults to enabled with empty language and root-marker lists, and needs a command.

| Server | Command | Languages | Root markers |
| --- | --- | --- | --- |
| `sourcekit-lsp` | `["sourcekit-lsp"]` | `swift` | `Package.swift`, `.git` |
| `clangd` | `["clangd"]` | `c`, `cpp`, `objective-c` | `compile_commands.json`, `compile_flags.txt`, `.git` |
| `pylsp` | `["pylsp"]` | `python` | `pyproject.toml`, `setup.py`, `setup.cfg`, `requirements.txt`, `.git` |

`pylsp` is python-lsp-server. Hover, go to definition and completion come from
its jedi plugin; problems need pyflakes (undefined names, unused imports) or
pycodestyle (style) installed beside it — `python-pyflakes` and
`python-pycodestyle` on Arch, `python3-pyflakes` on Debian.

Define commands and new servers in the user file. A folder can change
`enabled`, `initializationOptions`, and `settings` for a server defined by the
defaults or user file. Other folder server fields are ignored with a warning.
Language-server support here consists of loading and validating the settings.

## Vim editing

Choose **View → Toggle Vim Mode** or press **Alt+X** and run **Toggle Vim Mode**.
The command saves your user preference. A folder-level `editor.vimMode`
setting takes precedence. The status bar shows the mode of the focused document
or diff pane. In Vim mode a command line sits under a shorter status bar, as in
Vim. It shows a `/` or `:` prompt while you type it, followed by a note such as
`[3/7]`, `[5 substitutions]`, `[No match]` or `[Unknown command]`. An
unfinished command, such as `2d` or `SPC f`, appears at its right. Vim's last
message, such as `Pattern not found`, stays on that line until your next command. In
the prompt, Left, Right, Home and End move the cursor, and typing inserts at it.
Backspace and Delete remove a character, Ctrl+W the previous word, and Ctrl+U
everything before the cursor. Up and Down, or Ctrl+P and Ctrl+N, recall earlier
commands. `:` commands and searches keep separate histories of 100 entries
each. What you typed before pressing Up filters the history by prefix, and
moving past the newest entry gives it back. In an editable pane, press `i` to insert before the cursor,
`a` to append after it, and Escape to return to Normal mode. Search fields,
file pickers, and terminals keep their ordinary keyboard input.

| In the document | Keys |
| --- | --- |
| Move by character, logical line, word or WORD | `h j k l`, `w b e ge`, `W B E gE`, `0 ^ $ _` |
| Jump to the matching bracket, a paragraph, or the screen's top, middle or bottom | `%` (`50%` goes halfway down), `{ }`, `H M L` |
| Scroll half a screen or one line | `Ctrl+D Ctrl+U`, `Ctrl+E Ctrl+Y` |
| Move to a character on the line, repeat forward or back | `f F t T` then the character, `;`, `,` |
| Page backward or forward | `Ctrl+b`, `Ctrl+f` |
| Jump to the first, last, or numbered line | `gg`, `G`, `42G` |
| Edit | `x`, `d` / `c` / `y` followed by a motion, `dd`, `cc`, `yy`, `p` |
| Insert at the line's start or end, or on a new line below or above | `I`, `A`, `o`, `O` |
| Paste before, replace characters, join lines | `P`, `r` then a character, `J` |
| Use a register for the next yank, delete or paste | `"a` before the command: `"ayy`, `"ap`, `"a2dd`; `"A` appends to `a`; `"0` the last yank, `"1`–`"9` the last line deletes, `"-` the last smaller one, `"_` keeps nothing, `"+` / `"*` the clipboard, `"/` the last search, `":` the last command, `".` the last insert, `"%` the file |
| Replace a Visual selection with a register | `p` (what it replaced goes to the unnamed register), `P` (it does not), `"ap` |
| Type a register's contents in Insert mode | `Ctrl+R` then the register: `Ctrl+R a`, `Ctrl+R "` |
| Run one Normal-mode command from Insert mode, then keep typing | `Ctrl+O` then the command: `Ctrl+O zz`, `Ctrl+O dd`, `Ctrl+O $`; the status shows `(INSERT)` meanwhile, and Escape goes back without one |
| List the registers | `:reg` / `:registers` (`:reg ab` for some), `:di`; Enter closes the list |
| Delete, yank or put whole lines through a register | `:2,8d a`, `:y a`, `:d 3` (three lines), `:pu a` below the line, `:pu! a` above, `:0pu` at the top, `:g/x/d a` |
| Shorthands | `D` (`d$`), `C` (`c$`), `X` (`dh`), `s` (`cl`), `S` (`cc`), `Y` (`yy`) |
| Indent and outdent | `>>`, `<<`, `>` / `<` with a motion or object (`>ip`), or on a Visual selection |
| Change case | `~`, `gu` `gU` `g~` with a motion (`gUiw`, `guu`), Visual `u` `U` `~` |
| Add to or subtract from the number at or after the cursor | `Ctrl+A`, `Ctrl+X` (decimal, negative, `0x` hex; `5 Ctrl+A`) |
| Choose a range | `v` for characters, `V` for lines, `Ctrl+v` for a block, `iw` / `aw` for a word |
| Act on a paragraph | `ip`, `ap` |
| Act inside or around brackets and quotes | `ci(` `di{` `ya[` `da<` (also `ib` `iB` and the closing bracket), `ci"` `di'` ``ci` `` |
| Undo, redo, repeat the last change | `u`, `Ctrl+r`, `.` |
| Search forward or backward, repeat in the same or the other direction | `/pattern` or `?pattern` then Enter, `n`, `N` |
| Find the word under the cursor, forward or backward | `*`, `#` (whole words), `g*`, `g#` (any text) |
| Substitute on this line, a range, the selection or the whole document | `:s/old/new/`, `:2,8s/…`, `:'<,'>s/…`, `:%s/old/new/g` then Enter |
| Go to a line | `:42`, `:$`, `:.+3` then Enter |
| Scroll the cursor's line to the middle, top or bottom | `zz`, `zt`, `zb` (`z.` and `z-` also go to the first non-blank; `42zz` goes to line 42 first) |
| Go to definition, back and forward through editor history | `gd`, `Ctrl+O` / `Ctrl+I` (or `Alt+Left` / `Alt+Right`) |
| Save the active document | `:w` then Enter |
| Close the tab: as is, saving first, saving if modified, or discarding changes | `:q`, `:wq`, `:x`, `:q!` |
| Open a file (relative to the current file's folder), read it again, or revert it | `:e path`, `:e`, `:e!` |
| Next or previous tab | `:bn`, `:bp` (in the focused pane, while split) |
| Split the editor, side by side or one above the other | `Ctrl+W v` / `:vs [file]`, `Ctrl+W s` / `:sp [file]`, `Ctrl+W n` / `:new` / `:vne` for an empty file; View → Split Right / Split Down |
| Move between panes | `Ctrl+W w` (next), `Ctrl+W W` (previous), `Ctrl+W h j k l` or the arrows; or click in one |
| Into the sidebar and back | `Ctrl+W ←` (or `h`) from the leftmost pane, when the sidebar is open; from the file tree or the Source Control list, `Ctrl+W →` (or `l`, `w`) back to the editor |
| From the file tree up to the sidebar's row of views | `Ctrl+↑` (in or out of Vim mode); there `←` `→` pick a view and `↓` or Enter goes into it |
| Close a pane, or every other pane | `Ctrl+W q` / `Ctrl+W c` / `:clo` / `:q`, `Ctrl+W o` / `:on`; its tabs join the pane that takes its place, nothing is closed |
| Record keys into a register, stop, play them, play the last again | `qa` … `q`, `@a` (`5@a` five times), `@@`; `@:` repeats the last `:` command; `qA` appends |
| Run a command on every line that matches, or does not | `:g/pattern/d`, `:g/pattern/s/old/new/`, `:v/pattern/d` (`:g!` is `:v`), `:2,8g/…` for a range |
| Sort lines (whole buffer, a range or the selection) | `:sort`, with `!` reversed, `i` ignore case, `n` by number, `u` unique |
| Set a mark, go to its line or its exact place, go back to before the last jump | `ma`, `'a`, `` `a ``, `''` or ``` `` ```; `m1`–`m9` too, as in Doom Emacs, and `mA` is `ma` (every mark is window-wide) |
| Move by screen row on a wrapped line | `gj`, `gk` |
| Hide the search highlight until the next search | `:noh` |
| Open Find File or Find File in Project | `Space f f`, `Space p f` |
| Search the project (the Search panel, its query selected) | `Space /` |

While you type `/text`, every match is highlighted and the one Enter would
reach is brighter. While you type a substitution, each affected match is struck
through with its replacement drawn beside it. Without `g` that is the first match
on each line. The caret stays put, and a match off screen is scrolled into view.
Escape returns the view to where it was and changes nothing. Enter applies
exactly what is shown as one undo step. `u` restores everything, and `Ctrl+r`
reapplies it. With the `c` flag the command line asks about each match in turn.
`y` replaces it, `n` skips it, `a` replaces it and all the rest, and `l`
replaces it and stops. `q` or Escape stops and keeps what was already accepted.
Everything accepted is one undo step.

Patterns are Vim regular expressions in `/`, `?` and `:s`. The supported subset:

- `.` and `*`, with `\+`, `\=`, `\?` and the counts `\{n,m}`. The lazy form is `\{-n,m}`.
- The anchors `^`, `$`, `\<` and `\>`, plus `\zs` and `\ze` to set where a match starts and ends.
- `[...]`, including ranges, `[^...]` and `[:alpha:]`-style classes.
- The classes `\s \d \w \a \l \u \x \o \h \k` and their capitals.
- Groups `\(\)`, non-capturing groups `\%(\)` and alternatives `\|`.
- `\c` and `\C` to ignore or match case.
- The magic levels `\v`, `\m`, `\M` and `\V`.

Matches stay within one line. `\n`, `\_x`, look-around, back-references inside a
pattern and expressions are refused with a message.

In the replacement:

- `&` and `\0` stand for the match, and `\1` to `\9` for its groups.
- `\u` and `\l` change the case of the next character. `\U` and `\L` change it until `\e`.
- `\r` breaks the line, and `\t` inserts a tab.
- `~` repeats the previous replacement.

The preview shows a line break as `⏎`. An empty pattern reuses the last search.
`:s/old` with no replacement deletes the matches. The flags are `g`, `c`, `i`, `I`
and `e`.

A range is a line number, `.` for the current line, `$` for the last, `'<` and
`'>` for the last Visual selection's first and last lines, or `%` for all lines.
Each can take a `+n` or `-n` offset, and two are joined with a comma. Pressing
`:` in Visual mode starts the prompt with `'<,'>`. A line number alone moves the
cursor to that line and keeps its column, as in Neovim.

A bracket object takes the pair around the cursor. With a count it takes an
outer pair, so `2di(` empties the parentheses one level out. With no pair around
the cursor it takes the next pair that opens on the same line. A `{` that ends
its line and a `}` alone on its own line make `di{` delete the lines between them
whole, and `ci{` keeps their indent. A quote object stays on the cursor's line
and skips quotes escaped with `\`. `a"` takes the space after the string, or
the space before it when there is none after. `cc` keeps the line's indent, as
Neovim does by default.

`o` and `O` start the new line with the current line's indent, as Neovim does by
default. Pressing Escape on it with nothing typed removes the indent again. `J`
replaces each joined line's indent with one space. It adds none after a line
that ends in a blank, before a `)`, or when joining onto an empty line. `;`
after a `t` skips a target right next to the cursor rather than staying put.
After a search, its matches stay highlighted, as Neovim's `hlsearch` does, until
`:noh`. The next search or `n` shows them again. Marks follow the edits made
around them. They work in ranges too, as in `:'a,'bs/x/y/`. A jump (`G`, `gg`,
`%`, `{`, `}`, `H`, `M`, `L`, `n`, `*`, a mark, a search, `:42`) remembers where it
left from, and `''` goes back there. `Ctrl+O` and `Ctrl+I` walk the editor's own
history across files.

A search jump (`n`, `N`, `*`, `#`, a submitted `/` or `?`, `:42`, and each match
`:s///c` asks about) centres the line in the view when it was off screen, and
leaves the view alone when it was already showing. `*` uses the word under the cursor, or the next word on the line. An empty
`:s//new/` after `*` keeps its whole-word match.

`>>` and `<<` move by one level of the editor's indentation (its tab size, in
spaces or tabs as configured) and leave empty lines alone. As in Neovim, where
'startofline' is off, these keep the cursor's column: `G`, `gg`, `42G`, `H`, `M`, `L`,
`Ctrl+D`, `Ctrl+U`, `dd`, `>>` and `<<`.

In Insert mode Vim takes `Ctrl+O` and `Ctrl+R` ahead of the menus, so there `Ctrl+O` is not Open.
In Normal and Visual mode, Vim takes these Ctrl keys ahead of the menus: `Ctrl+A`,
`Ctrl+X`, `Ctrl+D`, `Ctrl+U`, `Ctrl+E`, `Ctrl+Y`, `Ctrl+O`, `Ctrl+I`, `Ctrl+F`, `Ctrl+B`,
`Ctrl+V` and `Ctrl+R`. So there `Ctrl+O` is not Open, `Ctrl+A` is not Select All and
`Ctrl+I` is not the inline chat. Use the menus, `Alt+X`, or Insert mode, which keeps
the editor's shortcuts. While a `:` or search prompt is open, its editing keys
(`Ctrl+W`, `Ctrl+U` and the others) come before the menus too.

Counts combine across an operator and motion. For example, `2d3w` deletes
six words in one undo step. Registers are shared by every tab of a window, so
`"ayy` in one file and `"ap` in another work. Yanks and deletes with no register
named also go to the system clipboard, and `p` with none named pastes the clipboard,
as Vim's `clipboard=unnamedplus` does; a named register leaves the clipboard alone.
Pressing `.` after `"1p` pastes `"2`, then `"3`, walking back through deletes.
`:` commands take Vim's abbreviations: `:reg`, `:di`, `:sor`, `:noh`, `:pu`, `:d`, `:y`.

A macro is kept as the keys themselves, as in Vim: `"ap` shows it, and a line
yanked into a register runs with `@a`. "recording @a" shows in the status bar
while one is recorded, and recording carries on across tabs. A key that fails
stops the macro and every repetition, as a beep does in Vim: a search with no
match, `f` with nothing to find, or `h j k l` that cannot move. That is what ends
`100@a` and a macro that calls itself. Insert mode records the text it left
behind, as `.` repeats it, so arrow keys inside one insertion are not replayed.
Scrolling keys (`Ctrl+D`, `Ctrl+F` and the rest) and `Ctrl+O` / `Ctrl+I` are not
recorded.

Dragging across text enters characterwise Visual mode. The block cursor marks
the active character in all Visual modes. In Visual Block, motions extend the
rectangle across logical lines. Yank with `y`, delete with `d` or `x`, or
replace the selected columns with `c`. Use `I` or `A` to insert at the left or
right edge across the block. Press Escape to apply the typed text to the other rows.
Set `"editor": { "cursorBlink": false }` for a steady cursor in both Normal
and Insert mode, including the ordinary editor when Vim is disabled.
