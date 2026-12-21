# kipad

Simple tabbed text editor for KiDesktop (GTK2).

- Tabs: several files at once, drag to reorder, `Ctrl+PgUp/PgDn` to switch,
  `Ctrl+W` closes (asks to save changes)
- `Ctrl+Tab` / `Ctrl+Shift+Tab` cycle through the tabs, `F11` toggles full
  screen
- `Alt+Up` / `Alt+Down` move the current (or selected) lines; `Alt+Shift+Up` /
  `Alt+Shift+Down` copy them above/below, as in VS Code
- Double-click selects the whole identifier, underscores included:
  `um_teste` is one word, not two
- Selecting text highlights every occurrence of it in the document
  (around the visible lines, following the scroll); a selection with a
  line break in it does not count. While searching, the selection's
  highlight wins over the search text's, and clearing the selection
  brings the search highlight back
- `Shift+Tab` undoes a Tab at the cursor, deleting the tab or spaces right
  before it; at the start of a line it takes a level of indentation off,
  and with a selection it outdents every line the selection touches
- `Backspace` at the end of a line holding only tabs/spaces clears the
  whole line at once
- If a file changes on disk while it is open, kipad asks whether to reload
  it or keep the open copy (checked when the window or tab gains focus,
  not by polling)
- A file owned by another user (root's, say) is flagged in red in the
  status bar: *Owned by root*
- Tabs with the same file name show the part of the path that tells them
  apart under the name, small and faint
- Font and size from *View > Font...*; the size also changes with
  `Ctrl`+mouse wheel, `Ctrl+Plus` / `Ctrl+Minus`, and `Ctrl+0` resets it
- *View > Word wrap* wraps long lines to the window width
- *View > Line numbers* shows or hides the numbers beside the text
- `Ctrl+F` opens a search bar at the bottom: every occurrence of the
  search text is highlighted (around the visible lines, following the
  scroll), `Enter` goes to the next occurrence, `Ctrl+Enter` to the
  previous one, wrapping around the file; `Esc` closes it. The `+` button opens a dialog with *Match case*, *Search in
  all open files* and the list of occurrences per open file (click one to
  jump to it, double-click to jump and close the dialog)
- Single window: with *View > Open files in the same window* on (the
  default), `kipad FILE` while kipad is running opens FILE as a tab of that
  window (a plain `kipad` just raises it); `kipad --new-window FILE` (`-n`)
  always opens a window of its own. A socket in `$XDG_RUNTIME_DIR` does the
  hand-over, one per display
- Right-click on a tab: *Close*, *Reopen* (reload from disk), *Detach* (reopen
  the file in another window and close the tab) and *Copy path*; Reopen and
  Detach warn that unsaved changes are lost
- Autosave: while a file has unsaved changes (`*` in the tab and window
  title), a hidden copy `.NAME.EXT.backup` is kept beside it, rewritten every
  *View > Autosave...* seconds (default 20, 0 = off) and only if something
  changed. Opening a file that has a different backup (after a crash, or when
  the tab list reopens it) asks whether to open the saved file or the backup;
  the backup opens as the saved file with unsaved changes. Saving, closing
  without saving or reloading deletes the backup
- *File > Reopen file* closes the file (asking to save) and opens it again in
  the same tab
- Syntax highlighting comes from installable modules (`NAME.so`, see
  `kipad_syntax.h`) in `$KIPAD_SYNTAX_PATH`, `~/.local/lib/kipad/syntax` or
  `$LIBDIR/kipad/syntax`. The language is picked from the file name and first
  line and shown in the status bar. Only the lines on screen are coloured.
  *View > Syntax highlighting* turns it off and unloads every module. kipad
  ships `conf.so` (INI/.conf/.desktop, JSON, YAML), `sh.so` (shell),
  `clike.so` (C, C++, JavaScript/TypeScript, Java, Go, Rust), `python.so` and
  `markup.so` (XML/HTML, Markdown, LaTeX with its math)
- The status bar shows the cursor's line and column
- Open, save, save as, undo/redo (`Ctrl+Z`, `Ctrl+Shift+Z` or `Ctrl+Y`),
  cut/copy/paste, select all. Files are read as UTF-8 (ISO-8859-1 when they
  are not) and always saved as UTF-8

Cursor positions (last 200 files) and the open tabs are remembered in
`~/.local/state/kipad/state`: files reopen at the last cursor position, and
`kipad` reopens the tabs the last window had, adding any files given on the
command line to them (`--new-window` with files opens only those; closing the
last tab on purpose starts empty next time). With several windows, the last
one closed decides the tab list.

Settings (font, line numbers, word wrap, single window, autosave interval, syntax highlighting) are in `~/.config/kipad.conf`, written
whenever they change. Command line: `kipad [FILE...]`.

Not yet: replace.
