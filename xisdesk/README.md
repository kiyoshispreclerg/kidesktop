# xisdesk

Desktop-icon layer for KiDesktop. Draws the contents of a folder as
icons over the wallpaper, in a separate program from xisback so the
wallpaper daemon stays a wallpaper daemon and either layer can be
restarted without the other.

One transparent, sticky `_NET_WM_WINDOW_TYPE_DESKTOP` window per
enabled output. By default only the primary output shows the XDG
Desktop folder; `outputs` and `[output:<id>]` config sections (below)
turn other monitors on, each optionally with its own folder and icon
size. The grid flows top-to-bottom in columns from the left, with
kifiles' icon-view metrics: 48px icons, cell width icon+40, labels
wrapped to two lines, white with shadow (the selected label in
kitheme's `selection_fg`).

The grid keeps out from under panels and docks. `_NET_WORKAREA` is
not enough for that on multi-monitor — it is one rectangle for the
whole screen (kiwm publishes the bounding box of every output's
usable area, which contains the strip under another output's panel)
— so xisdesk reads the dock windows themselves
(`_NET_WM_WINDOW_TYPE_DOCK` + `_NET_WM_STRUT_PARTIAL`, falling back
to `_NET_WM_STRUT`), attributes each dock to the output it sits on,
and subtracts only that output's reserved edges, honoring the
partial-strut ranges. Dock mapping/unmapping (autohide), moving,
resizing and strut changes are subscribed, so moving a panel
reorganizes the icons live. `_NET_WORKAREA` is only consulted when
there are no dock windows and a single output, the one case where
the published rectangle is exact.

Stacking needs no logic here: xisback lowers every wallpaper layer
right after mapping it, so a restarted xisback lands under the icons
on its own, and a restarted xisdesk is stacked by the WM above the
desktop layer already there.

Clicks only land on the icons. Each window's input shape is exactly
the union of its icon cells, so clicking empty desktop passes
through to xisback and its click actions keep working. There is
consequently no rubber-band selection and no empty-area menu.

Transparency is a 32-bit ARGB window and needs a compositor
(kicomp). Without one, the bounding shape is cut to the drawn
pixels instead, so the wallpaper still shows around icons and
labels; semi-transparent edges fringe slightly in that mode.

## Usage

```
xisdesk [--desktop-dir PATH] [--icon-size N] [--replace]
xisdesk --dump-items   # output<TAB>label<TAB>icon<TAB>path per item, then exit
xisdesk --help | --version
```

`--desktop-dir`/`--icon-size` override the global config values;
per-output sections still win for their output. `--dump-items`
lists every enabled output (without a display, outputs are named as
the config names them, the primary as `primary`).

`--replace` restarts the daemon: it SIGTERMs the running instance
(verified through the pid in the lock file — a lock held by
anything that is not a xisdesk is refused, never signalled), waits
for the lock, and takes its place in the foreground. With nothing
running it just starts. There is no SIGKILL escalation if the old
instance does not exit. Under kisession, the replacement is adopted
as the supervised service (the same adoption an external
`some-wm --replace` gets), so the session does not respawn a second
instance against it; when the replacement exits, kisession starts
its own again.

Single click selects, double click opens: folders in kifiles,
`.desktop` entries by their `Exec=` (`Type=Link` by URL), everything
else through `xdg-open`. Selection is a set on one output at a
time: **Ctrl+click** toggles an icon in or out, **Shift+click**
selects the range from the anchor, **Ctrl+Shift+click** adds a
range, **Ctrl+A** selects every visible icon, **Ctrl+arrows** move
the cursor without touching the set and **Ctrl+Space** toggles the
cursor icon; plain arrows move a single selection, Shift+arrows
extend the range, Esc clears. **Enter** opens every selected icon.
Losing keyboard focus clears the selection on every output (the
context menu and the trash confirmation keep it).

Thumbnails are read from the freedesktop cache, never generated
here: when the shared `ki-thumbnails.conf` (kiconf's Miniaturas tab,
the same file kifiles applies — categories plus
`allow_mime`/`deny_mime`) allows a file's type and a valid thumbnail
sits in `~/.cache/thumbnails/normal`, it is drawn instead of the
theme icon. Cache misses are delegated to kifiles in one batch
(`kifiles --thumbnail`, kifiles 0.1.50+; older or absent kifiles
means cache-only), so a photo copied to the desktop gains its
thumbnail on its own while the generation cost stays in a
short-lived process. A stale thumbnail (source mtime moved on), a
type turned off, or a file kifiles already failed to thumbnail all
show the icon. The config and the cache directory are watched, so
toggling a type in kiconf and thumbnails generated later both
apply live.

Right-clicking an icon (or Menu/Shift+F10) opens a context menu —
**Open** and **Move to trash**, counted ("Open (3 items)") when
more than one icon is selected — drawn with kitheme's menu colors
and the theme font, clamped inside the output, driven by hover,
arrow keys and Enter, closed by Esc or a click outside.
Right-clicking a selected icon keeps the whole set; right-clicking
an unselected one selects just it. The **Delete** key trashes the
selection the same way, under one confirmation naming the count;
items that fail to trash stay selected, and when all of them go
the icon sliding into the selection's first place is selected. Trashing is
the freedesktop trash done by hand (no GIO): the item moves to
`$XDG_DATA_HOME/Trash/files` (default `~/.local/share/Trash`) with a
`.trashinfo` beside it (percent-encoded `Path=`, `DeletionDate=`);
name collisions get `.2`, `.3`, ... appended, directories move whole,
symlinks move as links, and a cross-filesystem move falls back to a
recursive copy. It only happens after confirmation through
`xisserve --question` — dismissing the dialog, cancelling, or
xisserve being unavailable deletes nothing. One confirmation at a
time; further Delete/menu requests while one is up are ignored.

kisession starts xisdesk as a supervised service by default, after
xisback and xispanel; `SERVICE xisdesk 0` in `kisession.conf` (or the
kiconf autostart tab) turns it off. Each output's folder is watched with
inotify and reloaded on change, keeping the selection by filename.
Hotplug and primary changes rebuild the output set, preserving
selection per output. Only one instance runs per session (flock
under `XDG_RUNTIME_DIR`, with the holder's pid in the lock file). A missing or empty folder is reported on
stderr, naming the folder, instead of showing a silently empty
desktop.

Icons resolve through the same themed lookup xispanel uses
(`shared/xis_icon`); which icon a file gets is a small heuristic
(folder, `.desktop` `Icon=`, extension table, executable bit,
`text-x-generic` fallback), not a mime database. Symlinks get the
target's icon plus a link emblem.

## Theme

Colors and font follow the session theme, and reload live — changing
the theme in kiconf repaints the desktop without restarting xisdesk.
`kitheme.conf`, `kiconfd.conf` and the central theme's `colors` file
are watched with inotify (through their parent directories, so
atomic saves and files appearing/disappearing are handled), debounced
150ms; selection and windows are preserved across a reload.

The selection is kitheme's (`libkitheme` compiled in, like kiconf):
`selection_bg` at 0.55 alpha so the wallpaper reads through it, a 1px
`accent` border, corner radius from the theme (`classic` stays
square), label in `selection_fg`. No `kitheme.conf` means the
oxygen/claro defaults.

The label font, by precedence:

1. `font=` in `xisdesk.conf` (per-output section wins over global) —
   a Pango description, e.g. `font=DejaVu Serif Bold 12`.
2. The central KiDesktop theme: `kiconfd.conf`'s `theme=` resolved
   the way kiwm/xispanel resolve it (`/usr/share/kidesktop/themes`,
   `~/.local/share/kidesktop/themes`, then the source-tree `themes/`
   fallbacks), reading `font=`/`font_size=`/`font_weight=`/
   `font_style=` from its `colors` file — the same keys kiwm
   titlebars use. `font_size=` there is pixels.
3. `kiconfd.conf`'s `font_general=` (kiconf's Aparência "Fonte
   geral"), a Pango description.
4. `Sans`, sized from the icon size.

A description size is points, converted at 96dpi (so the default
`Sans 10` is the 13px labels always had at 48px icons) and clamped
to 9–20px; with no explicit size the label size derives from the
icon size as before. Cell height recomputes when the font changes.
An unset `icon_theme=` likewise falls back to `kiconfd.conf`'s
`icon_theme=`; changing it live clears the icon cache and
re-resolves.

## Config

`~/.config/xisdesk.conf`, plain `key=value` plus per-output
sections:

```
icon_size=48        # 16..128
spacing=            # grid spacing both axes, 0..128 (default x 2, y 4)
spacing_x=          # between columns; wins over spacing
spacing_y=          # between rows; wins over spacing
margin=6            # grid inset from the usable-area edges, 0..256
icon_theme=         # theme name searched first; empty = kiconfd.conf's,
                    # then the hardcoded roots
desktop_dir=        # overrides XDG_DESKTOP_DIR / ~/Desktop; ~/ expands
font=               # Pango description; empty = session theme font
outputs=primary     # primary (default) | all | HDMI-1,DP-1,...

[output:DP-1]
enabled=1           # 1 turns this output on even under outputs=primary;
                    # 0 keeps it off even under outputs=all
desktop_dir=~/Projetos
icon_size=64
spacing=16
margin=12
font=DejaVu Serif Bold 12
```

The file is watched and reloaded live (parent-directory inotify,
150ms debounce, like the theme files): editing it by hand or saving
from kiconf's desktop-icons frame applies without a restart --
outputs, folders, sizes and spacing rebuild in place, selection is
kept by filename, and deleting the file falls back to defaults.
`--desktop-dir`/`--icon-size` keep winning over the file across
reloads.

`spacing`/`spacing_x`/`spacing_y`/`margin` work globally and per
output. Per axis the most specific key wins: `[output:] spacing_x` >
`[output:] spacing` > global `spacing_x` > global `spacing` > the
default (2 between columns, 4 between rows); `margin` is
`[output:]` > global > 6. Values clamp to 0..128 (spacing) and
0..256 (margin); a value with no number in it is ignored.

Output ids are connector names or the stable `edid:...` identity
(`shared/xis_outputs`, the same ids xisback/xispanel configs carry),
so a section can follow a physical monitor across connector renames.
Without `desktop_dir`, the folder is `XDG_DESKTOP_DIR` from
`~/.config/user-dirs.dirs`, falling back to `~/Desktop`. With no
`outputs`/sections at all, behavior is exactly 0.0.1's: primary
output only, XDG Desktop folder.

## Not yet

Drag/repositioning (the grid is the layout), thumbnails, XDND,
rename, a kiconf tab, and debian packaging.
`.desktop` files launch on double click regardless of the
executable bit; whether to require it (the GNOME "trusted" model)
is still an open decision.
