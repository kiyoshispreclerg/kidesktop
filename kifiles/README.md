# kifiles

File manager for KiDesktop: GTK2 + GIO (no other dependencies; GVfs and udisks2
are used when installed).

- Icon and list views (symlinks show an italic name, as in Dolphin), zoom slider (16-256 px) or Ctrl+mouse wheel, sort by name / size / modified /
  type / extension / created / accessed / owner (ascending or descending,
  folders first optional); in the list the column headers sort too.
  Which columns the list shows (size, modified, type, extension, created,
  accessed, owner, permissions, link target) is chosen in View > List
  Columns or by right-clicking a column header; View > Icon Details picks
  which of the same details appear as smaller, fainter lines under the
  name in icon view, as in XP's Explorer. Both are saved in the config
  (`list_columns=`, `icon_details=`)
- Breadcrumb location bar (click the empty part, or `Ctrl+L`, to type a path;
  folders complete as you type), back / forward / up (history remembers
  each folder's selection and scroll position), mouse buttons 8 and 9
- Tabs (`Ctrl+T` new, `Ctrl+W` close, `Ctrl+Tab` / `Ctrl+PgDn` and
  `Ctrl+Shift+Tab` / `Ctrl+PgUp` to switch), between the menu bar and the
  toolbar. Drag to reorder; middle click closes. The tab menu has new tab,
  detach (closes it and opens its folder in a new window), close the others
  and close. Middle click on a folder, or "Open in New Tab", opens it in a
  background tab. Each tab has its own panes and split view; the toolbar and
  places sidebar are shared and follow the current tab. Closing the last tab
  closes the window. Tabs whose folders share a name show the part of the
  path that tells them apart under the name, small and faint, as in kipad
- Split view (`F3`): two folders side by side, drag between them
- Places sidebar (resizable, up to half the window): standard folders, bookmarks (shared with GTK3's
  `~/.config/gtk-3.0/bookmarks`) and devices with a thin usage bar under the name. Their context menu
  unmounts, or powers the drive off when it can ("Safely Remove") and says when
  it is safe to unplug. Unmounted volumes are listed; a click mounts them
- Copy / cut / paste / duplicate (`Ctrl+Shift+D` copies next to the
  originals as "name (copy)"; interoperable with GNOME/KDE/Thunar file
  managers; pasting plain text asks a name and creates a text file with it),
  drag and drop (also to and from other applications, onto the sidebar and
  onto the Trash), move to trash, restore, delete, rename, new folder / file,
  **undo** (`Ctrl+Z`: move, copy, rename, trash, create)
- Name conflicts: replace / merge / keep both / skip, with "apply to all"
- Copy and move run in a worker thread, with pause and cancel. Progress goes
  to the desktop's job server (`org.kde.JobViewServerV2`: xispanel's toast,
  or Plasma's) like Dolphin's; kifiles' own dialog is the fallback when
  there's none. Closing the window lets running operations finish, and a
  copy that may not fit asks first
- Hover highlight: the item under the pointer gets a translucent box in the
  GTK theme's selection color, without selecting it (View menu toggle,
  `hover_highlight=` in the config). GTK2 views have no such thing, so it is
  drawn by `kf_hover.c`; the xisserve launcher's hover *selects* instead
- Sounds through the KiDesktop sound theme (`shared/xis_sound.h`, set up in
  kiconf's Sons tab): `folder-open`, `folder-back`, `folder-forward`,
  `folder-up`, `file-trash`, `trash-empty`, `complete` (a copy/move that was
  long enough to show a progress dialog), `dialog-error`, `device-removed`.
  Whether anything is heard depends on the theme; no theme, no sound
- Thumbnails (see below), quick filter (`Ctrl+I`), type-to-select, find files with kifind (`Ctrl+F`), hidden files (`Ctrl+H`)
- Properties: general information, folder size counted off-thread,
  editable permissions, and for a single file the default application
  ("Opens with") with a Change button that sets it for that file type
- Status bar: folder / file counts and total size (of the selection when there
  is one), with symlink counts in parentheses when there are links -- "3 folders
  (1 symlink), 5 files (2 symlinks)" -- and, for a single selected symlink, its
  target; free space of the current device with a bar

- Ephemeral modes for the desktop layer, no window and no session:
  `--context-menu X Y PATH...` (the file menu, used by xisdesk),
  `--trash PATH...`, `--thumbnail PATH...` (generate the freedesktop
  thumbnails for PATH... into the cache and exit; types switched off
  in `ki-thumbnails.conf`, unsupported types and missing paths are
  skipped), and `--desktop-menu [X Y]` (the empty-desktop
  right-click menu xisback runs by default: open/new folder/paste for
  the folder xisdesk shows on the clicked output, next wallpaper,
  configure desktop/panels; generic items only on outputs without
  desktop icons)

## Thumbnails

Freedesktop thumbnail cache (`~/.cache/thumbnails/{normal,large}`), shared with
other file managers. Images are made with gdk-pixbuf; every other format goes
through the external thumbnailers listed in `thumbnailers/*.thumbnailer` under
`$XDG_DATA_DIRS` and `~/.local/share` (the same files GNOME and Tumbler use:
ffmpegthumbnailer, evince, librsvg...). To thumbnail a new format, install a
`.thumbnailer` file for it. Only the rows near the visible area are requested,
and only local files are thumbnailed.

## Service menus

Programs add their own entries to the right-click menu of selected items by
installing a `.desktop` file in KDE's service-menu format (KDE's own work
unchanged), e.g. in `~/.local/share/kifiles/actions/`. Nothing is loaded into
kifiles; see [SERVICEMENUS.md](SERVICEMENUS.md) and [examples/](examples/).

## Settings

`~/.config/kifiles.conf` (flat `key=value`, written on exit; `view` is the default view mode for every folder): `view`, `zoom`,
`sort`, `sort_desc`, `folders_first`, `show_hidden`, `thumbnails`, `split`,
`show_places`, `drop_menu`, `per_folder`, `window_width`, `window_height`,
`places_width`.

`per_folder` (default off, View > Save View Settings per Folder): each folder
remembers its own view mode, zoom, sorting, columns/details, hidden files and
thumbnails in a hidden `.kf.conf` inside it. A folder starts from the global
settings above and the file is only written when something is changed in that
folder -- merely visiting creates nothing. With the option off, changes update
the global settings as before.

`drop_menu` (default on, View menu): after a drag and drop kifiles asks Move /
Copy / Create Link / Cancel, as Dolphin does. Holding Ctrl/Shift skips the menu
and acts at once; with it off every drop acts at once. Drops on the trash never ask.

kifiles reopens the tabs it had (and the two folders of each split tab) and
goes back to the tab that was showing; folders given on the command line are
added as tabs after them. While kifiles is running, a plain `kifiles FOLDER`
opens FOLDER as a new tab of that window (a plain `kifiles` just raises it);
`kifiles --new-window FOLDER` (`-n`) always opens a window of its own, as do
New Window and Detach. A socket in `$XDG_RUNTIME_DIR` does the hand-over, one
per display. The saved tabs are the repeated `tab=URI` / `tab=URI URI` lines
plus `current_tab`. The file is also written on SIGTERM/SIGHUP and when the X
connection drops, so logging out keeps it. A `--new-window` window leaves the
saved tabs alone.

## Using it as the default

```sh
xdg-mime default kifiles.desktop inode/directory
```

"Open terminal here" (`F4`) starts `kiterm` when installed, else
`x-terminal-emulator`.

## Not in 0.1.0

An editable permissions dialog, folder sizes in Properties, a places
entry for network locations, `udisksctl` fallback when GVfs is missing,
X-DENSITY scaling, a kiconf tab.
