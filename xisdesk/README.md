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
wrapped to two lines, white with shadow.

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
xisdesk [--desktop-dir PATH] [--icon-size N]
xisdesk --dump-items   # output<TAB>label<TAB>icon<TAB>path per item, then exit
xisdesk --help | --version
```

`--desktop-dir`/`--icon-size` override the global config values;
per-output sections still win for their output. `--dump-items`
lists every enabled output (without a display, outputs are named as
the config names them, the primary as `primary`).

Single click selects, double click (or Enter after selecting, arrow
keys move the selection, Esc clears) opens: folders in kifiles,
`.desktop` entries by their `Exec=` (`Type=Link` by URL), everything
else through `xdg-open`. Each output's folder is watched with
inotify and reloaded on change, keeping the selection by filename.
Hotplug and primary changes rebuild the output set, preserving
selection per output. Only one instance runs per session (flock
under `XDG_RUNTIME_DIR`). A missing or empty folder is reported on
stderr, naming the folder, instead of showing a silently empty
desktop.

Icons resolve through the same themed lookup xispanel uses
(`shared/xis_icon`); which icon a file gets is a small heuristic
(folder, `.desktop` `Icon=`, extension table, executable bit,
`text-x-generic` fallback), not a mime database. Symlinks get the
target's icon plus a link emblem.

## Config

`~/.config/xisdesk.conf`, plain `key=value` plus per-output
sections:

```
icon_size=48        # 16..128
icon_theme=         # theme name searched first; empty = defaults only
desktop_dir=        # overrides XDG_DESKTOP_DIR / ~/Desktop; ~/ expands
outputs=primary     # primary (default) | all | HDMI-1,DP-1,...

[output:DP-1]
enabled=1           # 1 turns this output on even under outputs=primary;
                    # 0 keeps it off even under outputs=all
desktop_dir=~/Projetos
icon_size=64
```

Output ids are connector names or the stable `edid:...` identity
(`shared/xis_outputs`, the same ids xisback/xispanel configs carry),
so a section can follow a physical monitor across connector renames.
Without `desktop_dir`, the folder is `XDG_DESKTOP_DIR` from
`~/.config/user-dirs.dirs`, falling back to `~/Desktop`. With no
`outputs`/sections at all, behavior is exactly 0.0.1's: primary
output only, XDG Desktop folder.

## Not yet

Drag/repositioning (the grid is the layout), context menu,
theme-following selection color, thumbnails, XDND, rename/delete,
kisession autostart wiring, a kiconf tab, and debian packaging.
`.desktop` files launch on double click regardless of the
executable bit; whether to require it (the GNOME "trusted" model)
is still an open decision.
