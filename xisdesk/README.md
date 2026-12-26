# xisdesk

Desktop-icon layer for KiDesktop. Draws the contents of the user's
Desktop folder as icons over the wallpaper, in a separate program
from xisback so the wallpaper daemon stays a wallpaper daemon and
either layer can be restarted without the other.

One transparent, sticky `_NET_WM_WINDOW_TYPE_DESKTOP` window over the
primary output (icons are not duplicated per monitor; hotplug or a
primary change moves the window). The grid flows top-to-bottom in
columns from the left, with kifiles' icon-view metrics: 48px icons,
cell width icon+40, labels wrapped to two lines, white with shadow.
The grid area respects `_NET_WORKAREA`, so a panel strut keeps icons
out from under the panel.

Stacking needs no logic here: xisback lowers every wallpaper layer
right after mapping it, so a restarted xisback lands under the icons
on its own, and a restarted xisdesk is stacked by the WM above the
desktop layer already there.

Clicks only land on the icons. The window's input shape is exactly
the union of the icon cells, so clicking empty desktop passes
through to xisback and its click actions keep working. There is
consequently no rubber-band selection and no empty-area menu.

Transparency is a 32-bit ARGB window and needs a compositor
(kicomp). Without one, the window's bounding shape is cut to the
drawn pixels instead, so the wallpaper still shows around icons and
labels; semi-transparent edges fringe slightly in that mode.

## Usage

```
xisdesk [--desktop-dir PATH] [--icon-size N]
xisdesk --dump-items   # label<TAB>icon<TAB>path per item, then exit
xisdesk --help | --version
```

Single click selects, double click (or Enter after selecting, arrow
keys move the selection, Esc clears) opens: folders in kifiles,
`.desktop` entries by their `Exec=` (`Type=Link` by URL), everything
else through `xdg-open`. The Desktop folder is watched with inotify
and reloaded on change, keeping the selection by filename. Only one
instance runs per session (flock under `XDG_RUNTIME_DIR`).

Icons resolve through the same themed lookup xispanel uses
(`shared/xis_icon`); which icon a file gets is a small heuristic
(folder, `.desktop` `Icon=`, extension table, executable bit,
`text-x-generic` fallback), not a mime database. Symlinks get the
target's icon plus a link emblem.

## Config

`~/.config/xisdesk.conf`, plain `key=value`:

```
icon_size=48        # 16..128
icon_theme=         # theme name searched first; empty = defaults only
desktop_dir=        # overrides XDG_DESKTOP_DIR / ~/Desktop
```

Without `desktop_dir`, the folder is `XDG_DESKTOP_DIR` from
`~/.config/user-dirs.dirs`, falling back to `~/Desktop`.

## Not in 0.0.1

Drag/repositioning (the grid is the layout), context menu,
thumbnails, XDND, rename/delete, kisession autostart wiring, a
kiconf tab, and debian packaging. `.desktop` files launch on double
click regardless of the executable bit; whether to require it (the
GNOME "trusted" model) is still an open decision.
