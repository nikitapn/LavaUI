# Org notes in LavaEditor

The **Notes** menu works with UTF-8 `.org` files in the selected profile’s folder in a local editor window. Its commands are also available through **Alt+X**. Notes open in ordinary editor tabs, with the usual Save, Undo and navigation history.

Choose **Editor → Profile** to switch collections for this window. Home uses `~/orgnotes`, Work uses `~/orgnotes-work`, and Game uses `~/orgnotes-game`. A notes folder is created when you create its first note. To use a different location, set the profile’s `notesFolder` to an absolute path or a path starting with `~/`. Keep collection folders separate because indexing is recursive.

Find, search, capture, visit and random use the selected profile. For a note in a configured folder, follow, insert link and backlinks use the source note’s own collection, even if you switch profiles with that tab open. The picker title shows which collection it is using. See [editor profiles](lavaeditor-settings.md#profiles) for startup matching and configuration.

- **Find or Create Note** searches file titles. Type a title and choose the Create row to write a new file with a UUID in its top-level Org property drawer. Existing files keep their names and IDs.
- **Insert Note Link** uses the same title picker. Choosing a target inserts an Org ID link at the caret or replaces the selection. Save the source document to make the new backlink searchable.
- **Follow Note Link** opens the target of the ID link under the caret. Ctrl+click also follows an ID link in an Org file. Alt+Left returns to the previous document.
- **Show Backlinks** lists saved lines linking to the current file’s ID. Choose one to jump to its source.
- **Search Note Text** finds literal, case-insensitive text across saved lines. The picker shows up to 200 results.

In any local document, Vim Normal mode accepts these Doom leader keys. Press Space, then `r`, then the final key.

| Keys | Action |
| --- | --- |
| `SPC r /` | Search saved lines in the selected profile as you type. Enter jumps to the selected line. The query is a literal substring and punctuation is matched literally. |
| `SPC r f` | Find a note by title or create one. |
| `SPC r i` | Insert an ID link to a note. |
| `SPC r c` | Pick or create a note and move to the end to capture text. |
| `SPC r b` | Show backlinks. Repeat the chord or press Escape to close the list. |
| `SPC r r` | Open a random file-level node. |
| `SPC r v` | Visit an existing note by title. |

Each command refreshes the SQLite index on a worker. It walks the notes directory recursively, skips hidden entries and symbolic links, and reparses files whose size or modification time changed. A rename preserves links because they refer to the in-file ID. A missing or duplicated target ID produces a message. Files without an ID can still be found by title or text. This version indexes file-level nodes and single-line bracketed ID links.

Each profile has a cache at `$XDG_CACHE_HOME/LavaEditor/orgnotes/<lowercase-profile-name>/v1.sqlite`. With no cache override, the base directory is `~/.cache`. It contains note text as well as link metadata. With the editor closed, you can delete it and the next Notes command will rebuild it from the files.
