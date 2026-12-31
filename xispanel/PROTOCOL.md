# xispanel protocol

One daemon per session, listening on a Unix socket:

```
$XDG_RUNTIME_DIR/xispanel-ctl.sock   (fallback: /tmp/xispanel-ctl.sock)
```

Single-instance coordination via flock on `$XDG_RUNTIME_DIR/xispanel.lock`.
No need to probe whether the daemon is already running: just try to connect
to the socket. If the connection fails, start `xispanel` (with no arguments
it comes up as the daemon, loading whatever panels/widgets/theme are in the
config file) and retry with a short backoff.

The socket is created mode `0600` (session-local only).

## Format

Each command is **one connection**: connect, write a single line of flat
JSON terminated with `\n`, read the response line, close. Unlike xisback's
tab-separated fixed-arity lines, xispanel's config objects are inherently
nested/variable-arity (a panel has an ordered list of widgets, each with
its own arbitrary key=value option set) -- line-JSON handles that shape
better, following the precedent set by xisguard's `xisguard-ctl` control
socket rather than xisback's `SET`-style protocol.

### Commands (current)

```
{"cmd":"PING"}
{"cmd":"GET_STATUS"}
{"cmd":"RELOAD"}
{"cmd":"OSD","summary":"Volume","level":65,"icon":"volume-high"}
{"cmd":"GET_NOTIFICATIONS"}
{"cmd":"DELETE_NOTIFICATION","id":<id>}
{"cmd":"INVOKE_NOTIFICATION_ACTION","id":<id>,"key":"<action key>"}
{"cmd":"CLEAR_NOTIFICATIONS"}
{"cmd":"GET_JOBS"}
{"cmd":"JOB_ACTION","id":<id>,"action":"cancel"|"suspend"|"resume"}
{"cmd":"FOCUS"}
{"cmd":"EDIT_MODE"}
{"cmd":"QUIT"}
```

- `PING` -> `{"ok":true,"pong":true}`
- `GET_STATUS` -> `{"ok":true,"version":"0.1.0","panels":N}`
- `EDIT_MODE` -> enters panel edit mode, the same state the panel
  menu's edit entry reaches; `xispanel --edit-mode` sends it. Already
  editing answers `{"ok":true}` without resetting anything; with no
  panel to originate from (empty config) it answers `{"ok":false}` so
  the caller can fall back (kifiles' desktop menu opens kiconf's
  panels tab then).
- `RELOAD` -> tears down every panel/widget and reloads
  `$XDG_CONFIG_HOME/xispanel.conf` from scratch, then reactivates every
  panel found in it. `{"ok":true}` on success.
- `OSD` -> shows a toast popup directly (`toast_show_osd()`, see
  `xispanel.h`), entirely independent of the DBus notification pipeline
  (`notifd.c`/`org.freedesktop.Notifications`) -- for a process outside
  xispanel (`xiskeys`'s hotkey actions; `kiconfd`'s night-light schedule)
  to show one-off feedback about a change *it* just made, without linking
  against xispanel or reimplementing the popup. Fields, all but
  `summary` optional: `icon` (a themed icon name, resolved against the
  first live panel's theme), `body`, `level` (0-100, draws a bar under
  the text -- omit for a plain text toast), `urgency` (`"low"`,
  `"normal"` (default), or `"critical"` -- stored for a later pass that
  colors/sounds differently per level, no visible effect yet), and
  `timeout_ms` (omit for toast.c's own shorter OSD default), and `tag` --
  an arbitrary short string opting into coalescing: a second `OSD` with
  the same `tag` while the first is still showing updates that toast's
  content and restarts its countdown *in place* instead of stacking a
  new one (omit `tag`, or send `""`, for the old "always a new toast"
  behavior). `{"ok":true}` on success; malformed/missing fields degrade
  rather than error (an empty `summary`, no icon, etc.), same "never
  just fail to show something" spirit as the rest of this protocol.
- `GET_NOTIFICATIONS` -> the whole notification history held by `notifd.c`
  (see `xispanel.h`'s `NotifEntry`), newest first -- `{"ok":true,
  "count":N,"notifications":[{"id":1,"app_name":"...","summary":"...",
  "body":"...","received_ms":1234567890,"read":false,"closed":false,
  "actions":[{"key":"default","label":"..."}, ...]}, ...]}`. `closed` is
  true once `NotificationClosed` went out for it -- its `actions` are then
  dead (the sender stopped listening). An entry whose toast merely timed
  out keeps `closed:false` while it has actions (see `notifd_closed()`). Exists for
  `xisserve`'s `--notifications` page (see `../xisserve/PROTOCOL.md`):
  the ring buffer lives here, in xispanel's process (it's the
  `org.freedesktop.Notifications` DBus service itself), not in
  xisserve's, so this is how that page reads it. No paging -- `notifd.c`
  caps the buffer at 50 entries, small enough that one response always
  covers it (this is the one command whose response can run well past
  `OSD`/`GET_STATUS`-sized replies).
- `DELETE_NOTIFICATION` -> removes one entry by `id` (no-op if it isn't
  currently held). `{"ok":true}`
- `INVOKE_NOTIFICATION_ACTION` -> emits `ActionInvoked(id, key)` for an
  open entry (`"default"` for a body click), then closes it -- unless the
  sender set the `resident` hint. `{"ok":false}` if the entry is closed,
  gone, or has no such action. `key` is matched verbatim (no JSON
  unescaping), so a key containing `"` or `\` can't be invoked this way.
- `CLEAR_NOTIFICATIONS` -> drops every held entry. `{"ok":true}`
- `GET_JOBS` -> the operations currently running that apps reported over
  `org.kde.JobViewServerV2` (`jobviewd.c`; see `xispanel.h`'s `JobEntry`)
  -- `{"ok":true,"count":N,"jobs":[{"id":1,"app_name":"...","app_icon":
  "...","title":"Copying","info":"...","label1":"Source","value1":"...",
  "label2":"Destination","value2":"...","percent":40,"speed":1048576,
  "processed_bytes":0,"total_bytes":0,"processed_files":0,"total_files":0,
  "killable":true,"suspendable":true,"suspended":false}, ...]}`.
  `percent` is -1 until the app sends one, `speed` 0 when unknown. Empty
  when xispanel doesn't own `org.kde.JobViewServer` (plasmashell or
  kuiserver does). Separate from `GET_NOTIFICATIONS`: jobs are live state,
  not history, and a client polls this one quickly only while it's
  non-empty.
- `JOB_ACTION` -> asks the job's app to cancel, suspend or resume it (the
  job's `cancelRequested`/`suspendRequested`/`resumeRequested` signal).
  `{"ok":false}` if there's no such job or it doesn't support that action
  (`killable`/`suspendable`). A cancelled job that its app doesn't end
  within 2 s is dropped anyway.
- `FOCUS` -> starts keyboard navigation on the bar under the pointer, as
  `focus_key=` does (see "Keyboard navigation"); `xispanel --focus` sends
  it. `{"ok":true}` if navigation is now active, `{"ok":false}` if the
  keyboard could not be grabbed.
- `QUIT` -> stops the daemon. `{"ok":true}`

Unknown commands get `{"ok":false,"error":"unknown command"}`.

### Commands (planned, not yet implemented)

Panel/widget/theme mutation over the socket (`ADD_PANEL`, `REMOVE_PANEL`,
`LIST_PANELS`, `LIST_WIDGETS`, `SET_WIDGET`, `REMOVE_WIDGET`, `SET_THEME`)
is a later phase, once there is something that actually persists a live
mutation back to the config file. Until then, panels/widgets/theme are
configured by editing the config file directly and sending `RELOAD`.

## Config file

`$XDG_CONFIG_HOME/xispanel.conf` (fallback `~/.config/xispanel.conf`),
read at startup and on `RELOAD`. Not otherwise written by the daemon
itself -- hand-edit it (or generate it from a future `xisconf` tab) --
except once, on first run: if the file doesn't exist yet at all, the
daemon writes a minimal default (rather than silently starting with zero
panels, which looks exactly like it isn't working) -- one panel at the
bottom edge of the RandR primary output (or `*`, the whole virtual
screen, if no primary is set -- equivalent on a single-monitor session
anyway), with `launcher`+`tasklist` on the left and `tray`+`clock` pushed
to the right by a `spacer` in between. Deliberately no `THEME` line in
that generated file: without one, the built-in defaults (dark colors,
fontconfig's default font) apply -- see "This file is the only source of
truth" below.

Three record types, one per line, fields separated by any run of spaces
and/or tabs (mix freely, including within the same line -- there's no
semantic difference, so hand-editing with a normal spacebar works just as
well as tabs). Blank lines and lines starting with `#` are ignored.

```
PANEL	<name>	<output>	<key>=<value> ...
WIDGET	<panel>	<order>	<type>	<key>=<value> ...
THEME	<panel>	<key>=<value> ...
```

### `PANEL`

```
PANEL	top	*	edge=top	pct=100	thickness=32	mode=dock
```

- `<name>`: arbitrary identifier, referenced by `WIDGET`/`THEME` lines for
  this panel. Must be unique.
- `<output>`: `*` (falls back to the whole virtual screen bounding box) or
  an XRandR output name (e.g. `HDMI-1`, `DP-1`), same convention as
  xisback's `--output`.
- `edge`: `top` | `bottom` | `left` | `right` (default `top`).
- `pct`: 1-100, percentage of that edge's length the panel occupies
  (default `100`).
- `min_pct`: 0-100 (default `0`, off). Set below `pct`, the panel
  autosizes: its length follows its real widgets, with spacers squeezed
  out (they only get whatever is left), never shorter than `min_pct` nor
  longer than `pct`. Rounded up to whole multiples of `thickness` so small
  text changes don't resize it. `align` places it as usual; a dock's
  strut keeps the full `pct` extent.
- `align`: `start` | `center` | `end` -- where a `pct` below 100 places
  the panel along its edge: `start` is the left end of a top/bottom edge
  and the top end of a left/right one (default `center`).
- `thickness`: panel thickness in pixels along the cross axis (default
  `32`).
- `follow_wm_gap`: `0` | `1` (default `0`). `1` floats the panel kiwm's
  `window_gap=` away from its screen edge and from both ends of it (read
  from `_KIWM_WINDOW_GAP`, see kiwm/PROTOCOL.md), so it gets the same
  spacing as maximized and tiled windows; `pct`/`align` divide what's left.
  A dock's strut includes the offset. The panel follows the value for
  its own output as kiwm changes it (kiwm's `gap_off_when_maximized=`
  flattens it while a window is maximized there), and moves by itself
  when kiwm starts or quits; `0`, or no kiwm, keeps the panel flush. Pair it
  with the theme's `border_radius=` for the rounded floating look.
- `mode`: `dock` (reserves screen space via `_NET_WM_STRUT_PARTIAL`) |
  `overlay` (floats on top, no reserved space) | `autohide` (overlay,
  slides in on hover over a thin edge sensor and back out shortly after
  the pointer leaves) | `container` (not a screen-edge bar at all: the
  popup a `container` widget on another panel opens -- see "Container
  popups" below; `edge`/`pct` are ignored, the popup follows its owner
  widget). Default `dock`.
- `layout`: `row` | `grid`, `mode=container` only (default `row`). `row`
  lays the popup's widgets out in one line along the owner panel's own
  axis, like a bar; `grid` wraps that line into rows (columns, for a
  vertical owner) so the popup comes out roughly square.
- `rotate`: `0` | `90` | `180` | `270` (default `0`). Rotates every
  widget's content as a rigid whole around the center of its on-panel
  slot -- works on *any* edge, not just left/right: `180` on a top panel
  just flips its content upside down; `90`/`270` on a top panel turns its
  (normally wide/short) content sideways to fit the same footprint. Most
  useful case: by default a `left`/`right` panel's widgets render upright
  and stacked (readable head-on, but text gets cramped into the panel's
  thickness -- fine for icon-only/compact widgets, poor for `clock`'s or
  `tasklist`'s wide-mode text); `rotate=90` or `rotate=270` turns that
  content sideways to read along the panel instead, same content a
  horizontal panel would draw, just rotated a quarter turn. Popups
  (context menu, tooltip) are never rotated -- they render normally just
  outside the panel either way.
- `tooltip_delay`: milliseconds of hover over a widget before its tooltip
  appears (default `500`). `0` makes it instant. Only matters for widgets
  that implement a tooltip at all -- see "Hover tooltips" below.
- `tooltip_close_delay`: milliseconds of grace after the pointer leaves the
  widget or the tooltip popup before it actually closes (default `300`,
  a bit less than the open delay). `0` closes instantly. Lets the pointer
  cross from the widget into the popup itself (e.g. to click something in
  it) without the popup vanishing out from under it.
- `tooltip_reuse`: `1` (default) or `0`. When `1`, moving the pointer from
  one tooltip-bearing widget straight to another reuses the same X window
  (`XMoveResizeWindow` + `cairo_xlib_surface_set_size`, then a full
  repaint) instead of destroying and recreating it. The window is still
  destroyed for real once the tooltip actually closes (pointer leaves the
  panel/popup for `tooltip_close_delay`), so this doesn't change memory
  behavior over time -- it only avoids a create/destroy pair on every
  widget-to-widget hover. The point is compositor-visual: a same-window
  move/resize lets effects like KWin's "Geometry Change" animate the
  transition smoothly, instead of the flicker a window create+destroy
  causes. `tooltip_reuse=0` opts back out to a plain destroy/recreate per
  item, e.g. for a compositor without that effect where a briefly-reused
  window keeping the previous item's content on screen during the new
  item's `tooltip_delay` would just look like a stale tooltip instead.
- `padding_extra`: pixels (default `0`, minimum `0`), added only to
  tooltip/toast popups on top of their own normal built-in padding --
  separate from `spacing` above, so a panel can stay packed tight while
  its tooltips/toasts get more breathing room from their own edges.
- `square_when_maximized`: `0` (default) or `1`. While `1`, any window on
  this panel's own current output+desktop being maximized forces *only
  the panel bar's own* corners square, overriding the theme's
  `border_radius=` (see `colors` under "Theming" below) for the bar
  itself; tooltips, toasts and menus keep rounding to the theme's radius
  as normal either way. Re-checked live on every relevant window-manager
  property change (maximize/minimize, client list, active window,
  current desktop) -- same events `tasklist`/`winctl` already re-poll on.
- `max_when_maximized`: `0` (default) or `1`. On a `min_pct=` (autosize)
  bar, keeps it at its full `pct=` length while a window is maximized on
  its own output+desktop, instead of shrinking to its content. Same
  live re-check as `square_when_maximized`.

- `focus_key`: keyboard-navigation hotkey, same `<spec>` grammar as
  widget `hotkey=` (see "Global hotkeys"). One binding for the whole
  daemon -- the first PANEL line that sets it wins -- default
  `Ctrl+Alt+Tab`, `none` turns it off. See "Keyboard navigation".

### `WIDGET`

```
WIDGET	top	0	spacer
WIDGET	top	1	clock	format=%H:%M	tz=America/Sao_Paulo
```

- `<panel>`: the `PANEL` name this widget belongs to.
- `<order>`: currently informational only -- widgets are laid out in the
  order their `WIDGET` lines appear in the file, left-to-right (or
  top-to-bottom for a vertical panel).
- `<type>`: one of the registered widget types (see below).
- remaining fields: widget-specific `key=value` options. A value may be
  wrapped in double quotes to embed spaces, e.g. `launcher`'s
  `cmd="xterm -e htop"` -- there's no escaping inside the quotes (a value
  can't contain a literal `"`), which nothing needs so far.

Widget types implemented so far:

- `spacer`: `size=<px>` for a fixed-width spacer, or omit `size` for a
  greedy spacer that fills whatever space is left, split evenly among
  every greedy spacer on the panel. A greedy spacer before a fixed-size
  widget right-aligns everything after it.
- `clock`: `format=<strftime format>` (default `%H:%M`). Updates once a
  second. The format may span more than one line -- write either
  strftime's own `%n` or a literal `\n` (the config file is line-based,
  so a value can't contain a real newline); each line is centered in its
  own horizontal band of the widget, at a text size shrunk to fit them
  all. `format="%H:%M\n%a. %d %b"` gives the usual time-over-date clock
  ("14:30" / "Sáb. 29 ago"), where `%a`/`%b` are the locale's abbreviated
  weekday/month (`%A`/`%B` for the full names). Up to 4 lines.
  `capitalize=yes|no` (default `yes`) uppercases each line's first
  letter, since strftime's locale names come out lowercase in pt_BR and
  most other locales ("sáb. 29 ago" -> "Sáb. 29 ago"); a line starting
  with a digit is unaffected either way. `font_size=<px>` overrides the
  panel's text size for this widget alone -- without it, a multi-line
  clock shrinks its text to fit the panel thickness, while an explicit
  size is used exactly as given (and will overflow a panel too thin for
  it, rather than being silently ignored). Clicking the clock launches
  `xisserve` (or `cmd=<binary>`) with `--calendar`, plus the same anchor
  rectangle/edge/output/theme flags the `xisserve` widget passes, so the
  calendar can open as if it popped out of the clock -- the calendar mode
  itself is still to be implemented on the xisserve side. `tz=<IANA zone, e.g. America/Sao_Paulo>` (default: empty, meaning
  the system's own configured zone) overrides just this widget's displayed
  time -- e.g. a second panel/output showing a different zone. There's no
  portable `localtime_r()`-in-an-arbitrary-zone call, so this uses the
  standard workaround of pointing `TZ` at the target zone, calling
  `tzset()`, reading the time, then restoring `TZ` exactly as it was.
  `tooltip_tz=<zone1,zone2,...>` lists additional zones to show in the
  tooltip, each as its own date+time block separated by a blank line;
  without it the tooltip just shows one weekday/date/time block for the
  widget's own zone (`tz=` or system default).
- `tasklist`: `mode=wide|compact` (default `wide`). One button per
  top-level window from `_NET_CLIENT_LIST`, refreshed by polling every
  ~800ms. `wide` draws icon+title (Windows XP style, titles truncated
  with an ellipsis and capped at 180px); `compact` draws icon only
  (Windows 7 style). `show_desktop_badge=yes|no` (default `no`) draws a
  small desktop-number badge on a task's icon when the session has more
  than one virtual desktop; off by default to keep icons uncluttered.
  `running_indicator=none|dot|line` (default `none`) draws a small mark on
  every *real, running* task's icon -- a pinned-but-not-running launcher
  placeholder never gets one. Mainly useful in `compact` mode, where a
  running-but-unfocused-and-unminimized window and a launcher placeholder
  otherwise look identical (the focused-task tint and the minimized-task
  dim each cover only their own state). `running_indicator_size=<px>`
  (default `3`) sets the dot's diameter or the line's thickness. With
  `dot`, a grouped button (`group=yes`) gets one dot per window in its
  group, capped at however many fit across the icon (`icon_px / (2 * size)`).
  `running_indicator_side=near|far` (default `near`) picks which side of
  the icon it hugs: `near` the panel's own screen edge (e.g. the bottom of
  the icon on a `bottom` panel), `far` the opposite side, facing the
  desktop.
  Every visible
  task's on-screen button rectangle is also written to its window's
  `_NET_WM_ICON_GEOMETRY` on every repaint -- the same property KWin/
  Compiz/etc. read to decide where a minimize/unminimize animation should
  end/start, instead of defaulting to the pointer position (exact for
  `rotate=0/180`; an approximation at `90/270` since content is
  transposed there, acceptable for what's only an animation-endpoint
  hint). Left-click
  activates a window (or minimizes it if it's already the active one,
  clicking again restores it); middle-click launches another instance of
  that program, whether or not it's pinned (the same action as the
  context menu's "Abrir nova instância"). It resolves what to run in this
  order: the pinned entry's `Exec`; the `.desktop` entry matching the
  window's `WM_CLASS`; the same lookup on just the class's first word (a
  class like `VirtualBox Manager` matches no file whole, but
  `VirtualBox` finds `virtualbox.desktop`); the window's own executable
  via `_NET_WM_PID` + `/proc/<pid>/exe`; and finally the class name
  lowercased as a command, if `$PATH` has an executable by that name.
  Nothing happens if none of those turns up something to run.
  Right-click opens a context menu
  (Minimizar/Maximizar/Mover/Fechar, plus Fixar/Desafixar and Abrir nova
  instância). "Fixar" is
  currently a visual-only toggle for the running session -- a pinned
  entry does not yet survive its window closing and relaunch on click,
  since that needs `.desktop`-file lookup by `WM_CLASS`, which is
  launcher-phase territory. Windows of type `_NET_WM_WINDOW_TYPE_DESKTOP`/
  `_NET_WM_WINDOW_TYPE_DOCK` or carrying `_NET_WM_STATE_SKIP_TASKBAR` are
  never listed (desktop containment layers, other panels, xispanel's own
  panel windows). If the widget doesn't have room for every open window's
  button, it shrinks to as little as one button wide and shows a small
  arrow at each end instead of overflowing the panel -- the leading one
  scrolls back a task at a time, the trailing one forward. Each only
  reserves its own space and gets drawn at all while there's actually
  something left to scroll to in that direction, so scrolling all the
  way to either end lets the button row reclaim that end's now-unneeded
  slot instead of leaving it permanently blank. The scroll wheel pages
  the same way from anywhere over the widget, including straight over
  the task buttons between the two arrows, not just over an arrow itself
  -- see "Widget sizing" below. In `mode=wide`, `auto_compact=1|0`
  (default `1`) first tries the row icon-only, as `mode=compact` would
  draw it, once it doesn't fit even with every title shrunk; the arrows
  only appear if even that overflows, and the titles come back as soon as
  there is room for them again. `same_desktop=yes|no` (default
  `no`) restricts the list to windows on the current `_NET_CURRENT_DESKTOP`
  (ignored if the WM never sets that property). `same_output=yes|no`
  (default `no`) restricts the list to windows whose center falls on this
  panel's own resolved output rectangle (`Panel::out_x/y/w/h`) -- useful
  in multi-monitor setups so a per-output panel only lists that monitor's
  windows; a no-op for `output=*` panels, since every window's center is
  necessarily inside the full virtual screen. `minimized_only=yes|no`
  (default `no`) restricts it to only minimized windows. All three filters
  apply independently and can be combined; each just narrows the same
  `_NET_CLIENT_LIST` polling tasklist already does, not a different data
  source. `icon_padding=<px>` (default `0`) shrinks each task's icon by
  that many pixels on every side instead of it always filling the whole
  button height. `show_thumbs=yes|no` (default `no`) adds a live
  thumbnail of the hovered task's window to its tooltip (see "Window
  thumbnails" below); clicking the thumbnail activates the window, same
  as clicking anywhere else in a closable tooltip. `thumb_w=<px>`/
  `thumb_h=<px>` (`show_thumbs=yes` only, default `0` = tooltip.c's own
  200x130) override the thumbnail's bounding box -- the window's own
  aspect ratio still decides which axis actually constrains the drawn
  size (it's fit inside the box without ever being upscaled), so one box
  already serves both a wide and a tall window; bump `thumb_w` for
  mostly-landscape windows, `thumb_h` for mostly-portrait ones, or both
  for an overall bigger (or smaller, or square) preview. Setting only one
  leaves the other at its own 200/130 default. Also sizes the thumbnail
  row of a `group=yes` button's tooltip, since both use the same box.
  `live_thumbs=yes|no` (default `no`) picks what a thumbnail of a window
  that is **not on screen** -- minimized, or away with its desktop --
  is made of: `no` draws the last picture the compositor kept of it
  (kicomp's `_KICOMP_STOWED_PIXMAP`) and never asks for a hold; `yes`
  asks the window manager to hold the window up for a moment so a live
  picture can be taken instead (kiwm's `_KIWM_HOLD_WINDOW`). See "Window
  thumbnails" below for which to want. No effect on a window that *is* on
  screen: that one has live contents either way.
  `group=yes|no` (default
  `no`) collapses windows sharing the same `WM_CLASS` (the general
  "which application" half of it, `res_class` -- not the per-instance
  name) into a single button, with a small count badge (bottom-left of
  the icon, the one corner the pin dot and desktop badge never use).
  Grouping is applied *after* `same_desktop`/`same_output`/
  `minimized_only` already narrowed the list down, so it only ever
  collapses buttons that would otherwise already sit side by side on this
  panel -- never reaches across a filter to pull in a window this panel
  wouldn't otherwise show. This is the same signal simple non-Plasma
  taskbars (xfce4-panel, tint2) group by; KWin itself doesn't group
  windows -- that's Plasma's Task Manager applet, which prefers a
  window's `.desktop`-file match (`StartupWMClass`) over raw `WM_CLASS`
  when one's known. xispanel has no `.desktop`-matching yet (launcher-
  phase territory), so `WM_CLASS` is the whole story for now. The button
  shown for a group displays whichever member is currently active (or the
  first member found, if none is); left/right-click always act on that
  representative window, same as an ungrouped button -- picking a
  *different* member is done via the tooltip (see below), not a separate
  click target. Hovering a grouped button shows every member: a row of
  live thumbnails with title + close icon under each if a compositor is
  running, or a stacked list of title + close icon per row otherwise
  (wraps into more columns rather than growing past the output's height);
  either way every entry activates its window on click and closes it via
  its own close icon, independent of the others. If there isn't room for
  every member even after wrapping, the grid caps out with a trailing
  "+N mais" cell rather than silently dropping members with no
  indication more exist.
  `pinned=<wm_class1>,<wm_class2>,...` hand-edits pins that should already
  be there on startup -- pins added later via the right-click "Fixar"
  menu persist on their own (see `fixed_list=` next) so this is only
  useful for seeding pins before ever using that menu, or ones you'd
  rather keep spelled out in the config itself. `fixed_list=<file>` is
  the sidecar xispanel writes and maintains itself: the first "Fixar"
  writes this key (a `xispanel-pinned-<panel>-<order>.list` file next to
  `xispanel.conf`, or a chosen relative/absolute path if it's hand-set
  first) and keeps its wm_class list, one per line, in sync with every
  later pin/unpin -- this is what makes "Fixar" survive a restart. Losing
  this key (e.g. by hand-editing the WIDGET line back out) leaves the
  file on disk but forgets which pins it holds; xispanel does not delete
  it. `fixed_first=yes|no` (default `yes`) puts the pinned block before
  the regular-windows block; `no` swaps the order instead, without
  otherwise mixing pinned and regular buttons together.
  Buttons can be reordered by dragging them with the left button, within
  their own block and only over the tasklist itself (no drag window).
  Moving a pinned button rewrites the order in `fixed_list` when the drag
  ends; the order of regular windows is kept in memory only.
  `launch_feedback=yes|no` (default `no`) zooms+fades a pinned
  placeholder's icon when clicking it launches the app, so there's some
  visual acknowledgement while the real window hasn't appeared yet. The
  animation's zoom and duration are global, not per widget: `zoom=` and
  `duration_ms=` in `launchfx.conf` (shared/xis_launchfx_conf.h), set in
  kiconf's compositor tab. Older `launch_feedback_zoom=`/`_ms=` keys on a
  tasklist line are ignored.
  `recent_max=<n>` (default `5`) caps how many of an app's own
  `recently-used.xbel` entries show in its jumplist section (right-click
  menu / pinned-placeholder context menu); `0` omits the section
  entirely.
- `pager`: a grid of desktop squares, current desktop highlighted, click
  to switch. Reads kiwm's per-output desktops (`_KIWM_OUTPUTS`) when kiwm
  is running, otherwise plain
  `_NET_NUMBER_OF_DESKTOPS`/`_NET_CURRENT_DESKTOP`; grid shape comes from
  `_NET_DESKTOP_LAYOUT` (single row if unset), and each square's aspect
  ratio from the real pixel resolution it represents. Scrolling anywhere
  over the widget switches to the previous/next desktop of the group
  under the pointer, wrapping at both ends -- through the same call a
  click makes, so kiwm shows its usual desktop-switch OSD for it.
  Hovering a square shows a tooltip listing that desktop's open windows.
  `same_output_only=yes|no` (default `yes`, kiwm mode only): show only
  this panel's own output's desktops, instead of every output's side by
  side (a panel on `output=*` shows all of them regardless).
  `show_windows=yes|no` (default `no`): draw each desktop's windows as
  small outlines inside its square, positioned and sized proportionally
  to where they really are on that output -- outlines only, not live
  contents (that's what `tasklist`'s `show_thumbs=` is for). Minimized
  windows aren't drawn; sticky ones appear on every desktop.
- `monitor`: one system reading, as a number or a bar. One instance shows
  exactly one thing -- put several `monitor` lines side by side to build a
  row of readings, each with its own metric, style, width, color and
  interval. Every source is a plain read of a small `/proc` or `/sys`
  file: no sampling thread, no external process, no libraries. The two
  multi-value files (`/proc/stat`, `/proc/meminfo`) are parsed once per
  refresh into a snapshot shared by every `monitor` widget on every
  panel, so ten CPU-core widgets read `/proc/stat` once, not ten times;
  sensor paths under `/sys/class/hwmon` and `/sys/class/drm` are resolved
  once at startup, not scanned per tick; and a tick only repaints when
  the drawn text (or the bar's filled length, in whole pixels) actually
  changed. Measured idle cost with eight of them at `interval=1000`:
  about 0.1% of one core.
  - `metric=cpu|ram|swap|gpu|vram|cpu_temp|gpu_temp` (default `cpu`).
  - `index=<n>`: which core (`cpu`), which card (`gpu`/`vram`/
    `gpu_temp`), or which `temp<n>_input` of the hwmon chip
    (`cpu_temp`/`gpu_temp`). Unset means the whole-machine total for
    `cpu`, and the average across the chip's inputs (or the first card
    that exposes the reading) for the rest.
  - `style=text|bar|both` (default `text`),
    `orientation=vertical|horizontal` for the bar (default `vertical`,
    filling upward).
  - `width=<px>`: length along the panel. Default: enough for the widest
    reading ("100%"/"100°C") for `text`/`both`, `8` for a vertical bar,
    3x the panel thickness for a horizontal one. Text widgets are
    measured off that full-width sample rather than the live value, so
    the panel doesn't shift every time a reading crosses 9 -> 10 -> 100.
  - `interval=<ms>` (default `1000`, floor `100`).
  - `color=`, `track_color=`, `high_color=` (`#RRGGBB` or `#RRGGBBAA`):
    bar fill, bar background, and the color used once the reading reaches
    `high=<value>` (percent for the `%` metrics, degrees for the
    temperatures). Without `high=`, nothing switches color. A bar for a
    temperature is scaled to `high=` when set, otherwise to 100°C.
  - `label=<text>`: short prefix drawn before the value ("CPU 42%").
  - `font_size=<px>`: text size for this widget alone.
  - `hwmon=<chip name>`: override the hwmon chip for the temperature
    metrics; by default the first of `k10temp`/`zenpower`/`coretemp`/
    `cpu_thermal`/`acpitz` (CPU) or `amdgpu`/`radeon`/`i915`/`nouveau`
    (GPU) that's present is used.
  - NVIDIA GPUs are not covered by `gpu`/`vram`/`gpu_temp`: they expose
    no sysfs interface of this shape, only NVML or an `nvidia-smi` process
    per tick, which is exactly what this widget is designed to avoid.
    A metric with no usable source draws `n/d` instead of failing.
- `winctl`: active-window icon + title, plus configurable window-control
  buttons -- similar to KDE's "Active Window Control" plasmoid. Options:
  `buttons=<comma-list>` (any of `min`, `max`, `close`, in the order given
  -- default `min,max,close`), `show=maximized|always` (only show the
  buttons while the active window is maximized, or always -- default
  `maximized`), `side=start|end` (buttons before or after the icon/title,
  *within this widget* -- default `end`). The maximize button draws as a
  single square when the active window isn't maximized and as two
  overlapping squares (restore) when it is. `same_desktop=yes|no` and
  `same_output=yes|no` (both default `no`, same semantics as `tasklist`'s
  filters above) make the whole widget render as empty (or `fallback=`
  content, see below) whenever the active window doesn't match -- e.g.
  `same_output=yes` on a per-output panel hides icon/title/buttons while
  focus is on another monitor, instead of showing controls for a window
  this panel doesn't "own". `_NET_ACTIVE_WINDOW` pointing at a desktop/
  dock/skip-taskbar window (same categories `tasklist` already excludes
  from its own list -- e.g. clicking the desktop itself) never applies
  either. `width=<px>` or `width=<pct>%` (default unset -- auto width,
  the widget grows with the title's length up to 220px, then grows again
  when the buttons become visible) pins the widget to always exactly
  that wide instead, in raw pixels or as a percentage of the panel's own
  main-axis length (re-resolved against the panel's *current* size on
  every `measure()`, so it tracks RandR/output geometry changes rather
  than freezing at whatever it resolved to at startup): the title is
  ellipsized into whatever room icon+buttons leave, and shows nothing at
  all if there's no room left, rather than ever resizing the widget
  itself -- keeps whatever's drawn after `winctl` in the panel from
  shifting position every time the active window or its maximized state
  changes. When `width=`/`width=NN%` is set *and* there's no applicable
  active window, the widget keeps reserving that same space (instead of
  collapsing to zero, which is what it still does without a fixed width)
  and renders `fallback=<mode>` into it: `clock` (current time, format
  from `fallback_format=<strftime format>`, default `%H:%M`), `username`
  (`$USER`, falling back to the passwd entry), `os` (`/etc/os-release`'s
  `NAME=`, e.g. "Ubuntu"), `os_version` (`PRETTY_NAME=` instead, e.g.
  "Ubuntu 22.04.3 LTS" -- already includes the version, no separate
  concatenation needed), or `text` (literal `fallback_text=<string>`,
  quote it if it needs spaces). Default `fallback` is unset, meaning
  nothing is drawn in the reserved space. `collapse_buttons=yes` (default
  `no`) folds every button away except the *last* one `buttons=` lists
  (close, under the default order) whenever the pointer isn't over the
  widget at all -- hovering anywhere on it (icon, title, a button) brings
  the rest back. Every button slot still reserves its space regardless of
  which are currently drawn, so hovering in/out never reflows anything
  else in the panel. Right-click anywhere on the widget (icon, title, a
  button slot, or a slot `collapse_buttons=yes` is currently hiding) opens
  a context menu with the common actions -- minimize/restore, maximize/
  restore, toggle sticky (shown on every virtual desktop), close --
  regardless of what `buttons=` itself lists, same "always reachable, not
  just whatever's configured as a dedicated button" idea `tasklist`'s own
  per-task context menu already offers. Double-clicking the icon/title
  area (not a button slot) toggles maximize, same as double-clicking a
  real titlebar. Polls `_NET_ACTIVE_WINDOW` every ~300ms, same tradeoff as
  `tasklist`'s polling.
- `tray`: one square icon button per active StatusNotifierItem (the
  `org.kde.StatusNotifierItem`/`org.freedesktop.StatusNotifierItem`
  DBus protocol used by every modern tray -- KDE, GNOME's legacy
  extension, XFCE, etc.). `icon_padding=<px>` (default `0`, same
  semantics as `tasklist`'s) shrinks each icon by that many pixels;
  applied as a single shared margin around the *whole row* rather than
  per-icon, so the gap between two adjacent icons ends up the same width
  as the gap from an icon to the widget's own edge, not double that (a
  naive per-icon-slot padding would count both icons' padding at every
  internal boundary). `rows=<N>` (default `1`) lays icons out in an
  N-row grid instead of one ever-growing single-row strip -- useful on a
  wide panel to keep the icons a sensible size instead of tracking the
  panel's own thickness. Fills column by column (the first `N` icons
  become column 0 top-to-bottom, the next `N` column 1, and so on);
  `icon_padding=` is reused as the gap between rows too, the same value
  already used between columns and around the grid's own edge, so the
  whole thing reads as one evenly-spaced grid. Left-click sends `Activate(x,y)`, middle-click
  `SecondaryActivate(x,y)`, right-click `ContextMenu(x,y)` (the item's
  own process pops up its own menu near that point -- xispanel doesn't
  render it). Hovering shows the item's `Title` (or, if empty, its
  `IconName`, or its `ToolTip` property's own title/text) as a plain
  tooltip. See "System tray
  (StatusNotifierItem)" below for how registration/hosting works. No
  dependency on `libdbus-1` at build *link* time -- see MPRIS's note on
  optional runtime deps, same mechanism (`sni.c`).
- `launcher`: a single generic clickable icon -- `icon=<path>` (any
  format Imlib2 can decode; falls back to a single-letter placeholder
  derived from `name` if missing or it fails to load), `name=<text>`
  (hover tooltip, and the fallback placeholder's letter), `cmd=<command>`
  (run via `sh -c` on left-click, detached -- quote it if it needs
  spaces, e.g. `cmd="xterm -e htop"`). `cmd_middle=`/`cmd_right=`/
  `cmd_scroll_up=`/`cmd_scroll_down=` are the same shape of option for
  middle-click, right-click, and the scroll wheel (X11 delivers wheel
  motion as a button 4/5 press, so it's the same dispatch path as a
  click) -- any left unset is simply a no-op for that button/direction.
  This makes one `launcher` usable as a small multi-action control (e.g.
  scroll to adjust something, click to open a full app for it) without a
  dedicated widget type. Deliberately not a full `.desktop`-aware
  application launcher (no parsing, no icon-theme lookup, no search) --
  multiple `launcher` widgets is how the user pins individual shortcuts
  today; that's future launcher-phase territory.

  Icon, text and tooltip can also come from commands, which turns a
  `launcher` into a live status indicator driven by a script:
  `cmd_icon=<cmd>` (first stdout line, an icon theme name or a path;
  empty output keeps `icon=`), `cmd_text=<cmd>` (first stdout line, drawn
  to the right of the icon -- or alone when there is no icon; horizontal
  panels only) and `cmd_tooltip=<cmd>` (all of stdout, empty keeps
  `name=`). `interval=<ms>` (default `5000`, minimum `500`) is how often
  they re-run. They go through the non-blocking `asyncmd` runner, so a
  slow script never stalls the panel, and identical command strings share
  one child. With none of the three set the widget never polls.
- `volume`: a speaker icon reflecting the default PulseAudio/PipeWire
  sink's level/mute state, backed by shelling out to `pactl` (see
  "Volume control" below) -- no libpulse linked, and no dependency at
  all (build or runtime) if `pactl` isn't installed. Scroll up/down on
  the icon adjusts the default sink's volume by `step=<pct>` (default
  `5`) per notch; left-click opens `xisserve --audio` (the device list
  plus what's playing/recording) anchored to the icon, with `cmd=`
  choosing the binary as in the `xisserve` widget; middle-click toggles
  mute; right-click runs `cmd_edit=<command>` (default `pavucontrol`)
  for a full mixer. Left = page, middle = mute follows plasmashell's own
  volume-icon convention. The `--audio` page doesn't exist on the
  xisserve side yet. Hovering
  shows a read-only tooltip with the default output's and input's
  level/mute state (`Saída: NN%` / `Entrada: NN%`) -- individually
  adjustable per-device scrollbars in the tooltip are a known gap against
  the original ask, not yet implemented; `cmd_edit`'s external mixer
  covers that need for now.
- `energy`: battery/power icon reading `/sys/class/power_supply` on a
  timer -- see "Energy" below for the full behavior (icon states,
  low-battery toasts, `interval=`). `cmd=` overrides the binary launched
  on click (default `xisserve`), same as `volume`/`network`/`storage`.
- `lockkeys`: one small keycap per watched lock key (`A` = Caps Lock,
  `1` = Num Lock), filled while locked and outlined/dimmed while not.
  `keys=caps,num` (default) picks which keycaps are drawn; `urgent=caps`
  (default) lists the keys whose being locked counts as urgent, i.e.
  what `inline=urgent` inside a `container` reacts to (`urgent=none`
  never surfaces on its own; keys in `urgent=` are always drawn).
  `interval=<ms>` (default `250`) is the poll rate. Meant for a
  container so it only shows on the bar while e.g. Caps Lock is on.
- `network`: single icon reflecting connectivity, backed by shelling out
  to `nmcli` (see `../network.c`) -- no toasts of its own, since
  NetworkManager's own DBus notifications already flow through
  `notifd.c`/the toast pipeline. Draws a wifi-signal glyph (0-3 bars,
  from signal strength), an ethernet-plug glyph, or a "no connection"
  dot, falling back to a themed `network-offline`/`network-wired`/
  `network-wireless-signal-<weak|ok|excellent>` icon when the icon theme
  has one. Left-click opens `xisserve --network` (device list, wifi
  scan/connect) anchored to the icon; `cmd=` overrides the binary
  (default `xisserve`), same as the other icon-opens-a-xisserve-page
  widgets. Hovering shows the connection name plus type/signal ("Rede:
  *name* · Wi-Fi · NN%", "Rede: *name* · Cabo", or "Sem conexão de
  rede"). Polls every 3s in the background (`asyncmd.c`), never blocking
  the panel on `nmcli`.
- `storage`: single icon reflecting whether any removable device is
  currently attached, backed by shelling out to `lsblk` (see
  `../storage.c`) -- a USB-stick glyph, filled when something's plugged
  in and outlined when not, falling back to a themed
  `drive-removable-media[-symbolic]` icon when the icon theme has one.
  Left-click opens `xisserve --storage` (mount/unmount/eject) anchored to
  the icon; `cmd=` overrides the binary (default `xisserve`). Hovering
  lists up to 4 attached devices (label or device name, plus mountpoint
  or "não montado"), with a "... e mais N" line if more are attached, or
  "Nenhum dispositivo removível" when none are. Polls every 3s in the
  background, same as `network`. Hotplug/mount toasts are a separate
  concern handled by `storage_events.c` regardless of how many `storage`
  widgets exist (same split `audio_events.c` makes from `volume`), not
  this widget itself.
- `clipboard`: icon for kimemoryd's clipboard history (`../kimemory/`),
  themed `edit-paste` or a drawn clipboard glyph, dimmed while
  kimemoryd's control socket doesn't exist. Left-click opens
  `xisserve --clipboard` anchored to the icon; the window active at the
  click (the panel never takes focus) is xisserve's paste target.
  `for_active=yes` adds `--for-active`, opening the list filtered to that
  window's app; `cmd=` overrides the binary (default `xisserve`).
  Hovering asks kimemoryd for the newest item (preview, source app) and
  the history size, with 150 ms socket timeouts so a stuck daemon can't
  stall the panel.

- `notif`: bell icon with an unread-count badge over the built-in
  notification server (`notifd.c`'s ring buffer). Left-click opens
  `xisserve --notifications` (the history page) anchored to the icon,
  `cmd=` choosing the binary; right-click opens the same history inline
  as a panel menu, which needs no second process and is the only view
  that works until the xisserve page exists. Either one marks everything
  currently held as read, clearing the badge. `corner=` (default
  `bottom-right`; also `bottom-left`, `bottom-center`, `top-right`,
  `top-left`, `top-center`, `center-left`, `center-right`) and
  `timeout=<ms>` (default `5000`) configure the *toast* popups rather
  than this widget: there's a single global toast stack no matter how
  many `notif` widgets exist, so the last one to load wins for both, and
  `timeout=` only applies to senders that didn't request their own
  expire timeout. The toasts are confined to this widget's own panel's
  output minus every `mode=dock` bar's strip on it and, while one is
  open, minus the container popup hanging off any of those bars (so a
  toast in the same corner as an open drawer stacks past it instead of
  over it -- they re-place live as the popup opens/closes), and painted
  in that panel's `bg`/`fg`. Inside a container popup, "own panel" is
  the owner bar for both. Hovering shows the same unread count the badge
  already draws, spelled out ("3 notificações não lidas", "1 notificação
  não lida", or "Sem notificações não lidas") as a plain tooltip.
- `globalmenu`: renders the active window's exported application menu
  (File/Edit/View/...), when it has one -- see "Global menu (appmenu)"
  below for the underlying mechanism. `mode=open|closed` (default
  `closed`): `open` draws the top-level menu names inline in the widget,
  like a normal window's own menu bar (or macOS's global menu bar);
  `closed` draws a single hamburger icon instead. In `open` mode,
  hovering (or clicking) a top-level name (e.g. "File") opens *that
  item's own* subtree as a real cascading submenu (see "Context menus"
  above) anchored under the label; once one top-level menu is open,
  moving the pointer to a *different* top-level label switches to that
  one too, no click needed -- same behavior as a normal application's
  menu bar. In `closed` mode, clicking the hamburger opens the *entire*
  menu tree as a cascade instead, rooted at the top rather than one
  top-level item. Collapses to zero width whenever the active window has
  no exported menu (same "just don't render" fallback `tray` uses when
  empty) -- unless `keep=yes` (default `no`), which instead keeps the
  widget at the hamburger icon's own width and keeps drawing that icon
  (regardless of `mode=`, since there's no top-level label data without
  a real menu), so the panel's layout doesn't shift every time focus
  moves between a menu-having and a menu-less window. Clicking it while
  there's no menu still does nothing either way -- `keep=` only changes
  whether the icon and its space stay put, not whether there's anything
  to open. Hovering shows "Menu de \<programa\>" or "Sem menu de
  \<programa\>" (the tracked window's `WM_CLASS`, falling back to its
  title, or just "Sem menu" with neither available) as a plain tooltip --
  the only way to tell an empty `keep=yes` icon apart from one that
  genuinely has something to show without opening it first. Polls
  `_NET_ACTIVE_WINDOW` every ~300ms, same tradeoff as
  `tasklist`/`winctl`'s polling; only re-fetches the top-level item list
  when the tracked window (or its menu's busname/objpath) actually
  changes, not on every poll tick -- each submenu's own contents are
  fetched fresh (one `GetLayout` call) whenever it's actually opened.
  `same_desktop=`/`same_output=`/`focused_only=` (all off by default) and
  `hotkey=<spec>` -- see "Global menu (appmenu)" below.
- `folder`: a single folder icon (`path=<dir>`, required) that, on click,
  shows that folder's contents as a real cascading menu (see "Context
  menus" above) -- every directory level gets "Abrir esta pasta"/"Abrir
  terminal aqui" (shelling out to `xdg-open`/a terminal, see below) ahead
  of its entries; a subfolder entry opens its own contents as a nested
  submenu, and so on. `icon=<path>` overrides the icon (any format Imlib2
  decodes); without it, resolves the theme's own "folder" icon (breeze/
  Adwaita/hicolor, same lookup `tray` uses for a themed `IconName`),
  falling back to the single-letter placeholder if that fails too.
  `name=<text>` overrides the hover-tooltip text and fallback-placeholder
  letter (default: the path's basename). Rebuilt fresh on every click of
  the icon (not cached), reading *one directory level at a time* -- unlike
  a DBusMenu tree (bounded by however deep an app's own menu structure
  goes, fetched whole in one `GetLayout(-1)` call), a filesystem tree has
  no natural bound, so a subfolder's contents are only ever read when its
  submenu is actually opened (`menu.c`'s lazy-expand mechanism, see
  "Context menus" above), not recursively up front. Each directory lists
  at most 100 entries (with a "... mais itens" note if truncated), the
  overall item count across every level opened so far shares `menu.c`'s
  own cap, symlinks are never followed (rules out a symlink loop), and
  hidden entries (leading `.`) are skipped. Clicking a file runs
  `xdg-open` on it directly; a directory always opens its own submenu
  instead (never fires `xdg-open` directly -- use that submenu's own
  "Abrir esta pasta" if that's what you want). `hotkey=<spec>` (optional)
  binds a global keyboard shortcut that opens the same menu the icon's
  click does -- see "Global hotkeys" below.
- `xisserve`: a single button that launches the separate `xisserve`
  process (`../xisserve/`, a GTK2 krunner/kickoff-style application
  launcher kept out-of-process -- see `xisserve/README.md`'s "Why a
  separate process"). `cmd=<path>` overrides the binary (default
  `xisserve`, resolved via `$PATH`); `icon=`/`name=` are the same
  icon-or-fallback-letter/tooltip-text options every other icon widget
  here uses (default name `Applications`). On every left-click, runs
  `cmd` detached with this button's own on-screen anchor rectangle, the
  panel's edge and resolved output rectangle, and the panel's own theme
  (bg/fg color, system font family + resolved text size) as command-line
  flags -- see `../xisserve/PROTOCOL.md` for the exact flag set. xisserve
  is expected to be a singleton that treats a second invocation as
  "reposition/retheme and toggle visibility" (same `flock` pattern
  `xisback`/`xisguard` use), so this widget never tracks any PID or
  socket state itself -- every click just runs the same command.
  `power_buttons=icons|text` (default `icons`) chooses how the
  launcher's power/session footer buttons look, passed through as
  `--power-buttons=`; other widgets opening a xisserve page don't
  pass it, so they never reset the launcher's mode.
  `hotkey=<spec>` (optional) binds a global keyboard shortcut that runs
  this exact same launch action -- see "Global hotkeys" below. Needs a
  real trailing key (e.g. `Meta+Space`); a bare modifier like `Meta`
  alone isn't accepted (`XGrabKey` has no notion of "this modifier
  released without any other key pressed in between" -- a naive grab on
  just the modifier's own keycode would fire on every press of it,
  including as the first half of any other Meta+something combo already
  bound elsewhere, e.g. `folder`'s own `hotkey=Meta+D`). For a real "tap
  Meta alone" key, remap a tap into a synthetic keysym upstream with a
  tool like `xcape` and point `hotkey=` at that synthetic key instead.

- `container`: `name=<panel>` (required) names the `mode=container`
  `PANEL` this widget opens as a popup beside itself -- see "Container
  popups" below. Draws only the small chevron a combobox uses to say
  "this opens" (pointing away from the bar, flipping back while the popup
  is up), or `icon=<path>` instead; its hover tooltip reads "Container"
  plus the type name of every widget inside, so the arrow alone tells
  what it hides. `hotkey=<spec>` (optional) toggles the popup from the
  keyboard, same syntax as `folder`'s. `padding=<px>` spaces the popup's
  own widgets apart, and pads its outer edge by the same amount --
  overrides the popup panel's own THEME `spacing=` when set (unset keeps
  using that, default `4`). Left-click toggles; any other button does
  nothing. A `container` can't itself be placed inside a container.
  Widgets *inside* the popup take an extra `inline=no|urgent|yes` key
  (default `no`) -- see "Container popups".

### Global hotkeys

Any widget can offer its own `hotkey=<spec>`-style config option(s) bound
to one of that widget's own built-in actions -- currently a single
`hotkey=<spec>` each on `folder` (opens its menu), `xisserve` (runs its
launch action), `container` (toggles its popup), and `globalmenu` (opens
its whole menu tree as a cascade), but the mechanism (`hotkey.c`) is
generic: a future `volume` could add `hotkey_up=`/`hotkey_down=`/
`hotkey_mute=`, each bound to its own action, independently of every
other widget's bindings. There is deliberately no user-programmable "run
this shell command" binding -- only *which* already-coded action a given
hotkey triggers is configurable, not the action itself.

`<spec>` is `<Mod>+<Mod>+...+<Key>`, modifiers in any order and
case-insensitive (`Ctrl`/`Control`, `Alt`, `Shift`, `Meta`/`Super`/`Win`
all map to the expected X modifier mask -- `Meta`/`Super`/`Win` are
synonyms for the same "Windows key" modifier, `Mod4Mask`), the last
`+`-separated token is a plain X keysym name (`d`, `F5`, `space`, ...
anything `XStringToKeysym()` accepts). `hotkey=Meta+D` grabs Super+D.

Registered via `XGrabKey()` on the root window as soon as the owning
widget initializes (so it works even while every panel is autohidden --
these are true global shortcuts, not panel-local), in all four Lock/
NumLock modifier-state combinations so Caps Lock/Num Lock being on
doesn't matter. A spec that fails to parse, or a key already grabbed by
something else on the display (WM, another app), is logged to stderr and
otherwise ignored -- it never stops the rest of that widget (or the panel)
from working. Ungrabbed and forgotten on panel reload/widget teardown, so
`RELOAD` (IPC) or a RandR hotplug reload never leaks a stale grab.

### Keyboard navigation

`focus_key=` (default `Ctrl+Alt+Tab`) or `xispanel --focus` grabs the
keyboard on the bar on the output under the pointer (showing it if it
autohides) and puts a focus outline on its first item. An item is a whole
widget, or one of a widget's sub-items: task buttons and scroll arrows
(`tasklist`), icons (`tray`), desktop cells (`pager`), the title and each
button (`winctl`). Spacers and widgets with neither clicks nor tooltips
are skipped. The focused item gets the widget's own hover highlight and
its tooltip, shown immediately.

| key | action |
|---|---|
| Left/Right (Up/Down on a vertical bar) | previous/next item, in screen order (no wrap) |
| Up/Down (Left/Right on a vertical bar) | item above/below, in a two-row tray or pager |
| Tab / Shift+Tab | next/previous widget |
| Home / End | first/last item |
| Enter, space | click; Shift+Enter middle-clicks |
| Menu, Shift+F10 | right click (context menu) |
| Ctrl+Tab, F6 | next bar |
| Escape | close the container popup focus is in, else leave |

Enter does exactly what a click there does. A menu it opens is navigated
with its own keys (see "Context menus"); Escape in it returns to the bar,
choosing an item ends navigation. A container popup takes the focus into
its widgets until Escape. Anything else (activating a window, launching
xisserve, switching desktop) ends navigation, as does any mouse click,
so a window that opened gets the keyboard. Navigation starts on the
rightmost item under RTL (`../shared/xis_direction.c`).

A widget lists its sub-items through the optional
`PanelWidgetOps.key_item`; without it the whole widget is one item.

#### Screen readers

With accessibility on in the session (kisession's `a11y` service, which
sets `QT_ACCESSIBILITY=1` and loads `atk-bridge`; or `XISPANEL_A11Y=1`,
and `XISPANEL_A11Y=0` to force it off) `a11y.c` publishes the panels on
the AT-SPI bus: application `xispanel` -> one window per mapped panel
("Painel <name>") -> one push button per keyboard-navigation item, each
with a "click" action and screen extents. Moving the keyboard focus emits
window activate/deactivate and `state-changed:focused`, which is what
Orca speaks. An item is named by the widget's optional
`PanelWidgetOps.key_item_label` (winctl's buttons, tasklist's scroll
arrows), else its tooltip text, else the kind of widget. Built only when
`atk` and `atk-bridge-2.0` are found (`a11y_stub.c` otherwise).

### Widget sizing

Every widget reports both a desired length and a minimum length from
`measure()`. `panel_layout()` gives each widget its desired length as long
as everything fits; once it doesn't, it shrinks widgets proportionally to
how much slack (desired minus minimum) each one has, never below any
widget's minimum. Widgets that can't meaningfully shrink (`clock`) report
`min == desired`; `spacer`'s minimum is always `0`, so it's the first
thing squeezed away. `tasklist`'s minimum is one button plus room for
both end arrow slots described above -- if it's given less than its
natural width, it shows as many buttons as fit starting from its current
scroll position rather than clipping or overflowing.

### `THEME`

```
THEME	top	bg=#202020cc	fg=#eeeeee	spacing=6
```

- `bg`, `fg`: `#RRGGBB` or `#RRGGBBAA` (alpha only has a visible effect if
  the X server has a 32-bit ARGB visual available, i.e. a compositor is
  running -- otherwise the background renders fully opaque). Also used
  for the context menu and hover tooltip popups (see below) -- there's
  one color scheme per panel, not a separate one for its popups.
- `spacing`: pixels of gap between adjacent widgets (default `4`).
- `font`: UI font family name, e.g. `font="Noto Sans"`. Resolved through
  Fontconfig, so any name Fontconfig knows (including its generic aliases)
  works; unset means Fontconfig's own `sans-serif` default.
- `font_size`: text size in **pixels** for labels, tooltips and menus.
  Unset means each widget keeps its own size (usually proportional to
  panel thickness). Note this is px, not the points KDE/GTK config uses --
  multiply points by `96/72` for the equivalent.
- `icon_theme`: icon theme name, e.g. `icon_theme=breeze`. Searched in
  `/usr/share/icons/<name>`, `~/.local/share/icons/<name>` and
  `~/.icons/<name>` ahead of the built-in breeze/Adwaita/hicolor fallback
  roots. Unset means only those fallbacks are searched.
- `h_color`: `#RRGGBBAA` for the hover highlight; unset uses `fg` at a
  low alpha.

`font` and `icon_theme` are process-global (one font face, one icon
search path for the whole daemon), even though they're written on a
per-panel `THEME` line like the rest of the appearance keys: the first
`THEME` line that sets each one wins, and both are read once at startup.
- `force_shape_corners`: `1` to always round corners (the panel bar,
  toast/tooltip/menu popups, and any X-DENSITY dense pixmap) with a plain
  XShape mask instead of clipping real per-pixel alpha, even where a
  compositor and an ARGB visual would otherwise make the alpha-clip path
  available. XShape costs the rounded-off corner pixels their
  clickability for good (fine for the small ephemeral popups, not
  something you'd normally want on the panel bar itself) in exchange for
  a slightly cheaper repaint -- real savings on something that repaints
  often (the panel bar, a live tasklist), negligible on a popup that
  doesn't. Same process-global, first-`THEME`-line-wins rule as `font`/
  `icon_theme` above. Unset (or `0`) picks alpha-clip whenever it's
  available, same as before this key existed.
- `theme`: path to a *folder* of bitmap theme files, replacing the solid
  `bg` color (and winctl's vector button glyphs) with themed art -- see
  "Bitmap themes" below. `bg`/`fg` are never overridden by this: they stay
  the fallback whenever the theme folder is missing, or doesn't ship a
  particular file, or that file fails to decode -- a broken/incomplete
  theme is never a startup-blocking error, and `bg`/`fg` are always what
  ordinary text/fallback icons draw with regardless of whether a theme
  loaded.

### This file is the only source of truth

xispanel reads no other program's configuration. It does not look at
`~/.config/kdeglobals`, `~/.config/gtk-3.0/settings.ini`, Xresources or
anything else to guess a font, color scheme or icon theme -- everything it
draws with comes from a `THEME` line here, or from the built-in defaults
when a key (or the whole line) is absent: dark gray background, near-white
foreground, Fontconfig's `sans-serif`, and the breeze/Adwaita/hicolor icon
roots.

That means a fresh config on a system with an existing KDE/GTK desktop
setup will *not* match it until the `THEME` keys are filled in. Doing that
match -- reading the user's existing font/colors/icon theme/cursor once, at
first login, and writing them into each daemon's own config -- is
`kiconfd`'s job, not something every daemon in the session re-implements
and re-reads forever.

## Bitmap themes

`theme=<folder>` (the `THEME` line's key, see above) points at a folder of
fixed-named files, all optional and independent -- a theme missing some of
them just falls back to the plain `bg`/`fg`/vector-glyph look for whatever
it's missing, same "degrade gracefully, never a hard error" rule as the
rest of this program's config. **The folder is shared with
[kiwm](../kiwm/README.md#theming)** -- same file names, same formats, on
purpose, so one theme folder themes both the panel and kiwm's window
decorations/buttons at once (point kiwm's own `theme=` in `kiwm.conf` and
xispanel's `theme=` here at the same path).

Every file below is looked up **per file**, not per theme: whatever `theme=`
here doesn't provide (or a missing `theme=` altogether) falls back to
KiDesktop's central theme -- kiconf's Aparencia tab, saved as `theme=` in
kiconfd.conf, resolved against `/usr/share/kidesktop/themes`,
`~/.local/share/kidesktop/themes` and the source-tree `themes/` folder --
and only once that also has nothing does the plain `bg=`/`fg=`/vector-glyph
look kick in. Read once at panel activation, so switching the central theme
in kiconf takes effect on the next `RELOAD` (same as any other config
change).

- **`bg.png`** + **`bg.slice`** -- the panel's background, drawn as a 9-slice
  to fit any panel thickness/length without looking stretched-blurry at
  the corners: the image's four corners (sized by `bg.slice`'s `left`/`top`/
  `right`/`bottom`, in source-image pixels) are copied unscaled, the four
  edge strips between them stretch along one axis each, and the middle
  stretches on both -- standard border-image technique, also used by
  tint2, GTK, and CSS `border-image`. Real per-pixel alpha in the PNG
  works exactly like `bg`'s `#RRGGBBAA` does: visible transparency
  wherever a compositor is running, fully opaque otherwise. `bg.slice` is a
  tiny standalone text file living next to `bg.png` in the theme folder
  (not part of `xispanel.conf`):
  ```
  left=12
  top=12
  right=12
  bottom=12
  ```
  Any key can be omitted (defaults to `0`, meaning that side has no fixed
  corner/edge -- a 0-everywhere file is equivalent to a plain stretch, no
  9-slicing at all). Unknown lines are ignored.
- **`btns.png`** + **`btns.slice`** -- `winctl`'s minimize/maximize/close
  button sprites, a fixed grid (not a 9-slice, no stretching): every cell
  is `cell_width`x`cell_height` pixels (`btns.slice`, same tiny `key=value`
  format as `bg.slice`; defaults to 24x24 if the file's missing or a key's
  left out). Columns, left to right, fixed order (matches kiwm's
  `wm.h` `BTNCOL_*`, so a shared `btns.png` lines up for both): close,
  maximize, restore, minimize, shade, keep_above, keep_all_desktops --
  `winctl` only ever draws the first four (it has no button for the
  window states the last three represent, those columns exist purely so a
  theme author can share one `btns.png` with kiwm, which does use them).
  "restore" is only ever drawn in place of "maximize" once the active
  window is already maximized -- same button slot, different icon,
  exactly like kiwm's own titlebar. Rows, top to bottom: normal, hover,
  clicked -- `winctl` only draws the first two (no separate press-and-hold
  visual yet, same as kiwm).
- **Skin files** -- `tasks.png`, `button.png`, `menu.png`, `menuitem.png`,
  `pager.png`, `bar.png`, each with a matching `.slice` sidecar. They all
  share one format: a **vertical strip of 9-slice frames**, one row per
  state, every row `cell_width` x `cell_height` and 9-sliced with the
  *same* `left`/`top`/`right`/`bottom` insets, so one small image covers
  any button size. The sidecar carries all six keys; `cell_width`/
  `cell_height` default to the image's own full width/height, so a
  single-state skin needs only the insets, and the row count is the image
  height divided by `cell_height`. A skin with fewer rows than a caller
  asks for falls back to the last row it has. Each file is independent
  and optional -- **without it, that element draws exactly as it did
  before any of this existed** (translucent `fg` washes, vector glyphs),
  so a colors-only theme, or no theme at all, is a complete and supported
  way to run xispanel.
  - `tasks.png` -- the `tasklist`'s per-task buttons. Rows: normal,
    hover, active (the focused window), attention
    (`_NET_WM_STATE_DEMANDS_ATTENTION`, still blinked at 2fps).
  - `button.png` -- the generic hover feedback every icon widget shares
    (launcher, folder, clock, volume, notif, xisserve, tray). Rows:
    normal, hover, active; only the hover row is drawn today, since
    those widgets have no persistent pressed state.
  - `menu.png` -- the frame behind context menus, tooltips and toasts.
    Row 0 only. Drawn over the panel's `bg` fill, so a frame with
    transparent edges still has something behind it. Without this file,
    popups keep using the panel's own `bg.png`/`bg` as before.
  - `menuitem.png` -- one menu row. Rows: normal, hover, disabled.
  - `pager.png` -- one `pager` desktop cell. Rows: normal, hover,
    current desktop. Replaces the cell's wash and thin outline; the
    desktop number and the `show_windows=` outlines still draw on top.
  - `bar.png` -- the `monitor` widget's bar. Rows: track, fill. The
    widget's own `color=`/`track_color=`/`high_color=` apply only when
    this file is absent.
- **`icons/`** -- a folder of PNGs replacing widgets' built-in vector
  glyphs, one file per name: `volume-muted`, `volume-low`,
  `volume-medium`, `volume-high` (the speaker, picked by level/mute
  state), `bell` and `bell-unread` (the `notif` icon), `scroll-back` and
  `scroll-forward` (the tasklist's overflow arrows -- back = the leading,
  earlier-tasks one; forward = the trailing, later-tasks one). Any name the theme
  doesn't ship falls back to the Cairo drawing for that one glyph alone,
  so a partial icon set is fine. Each (name, size) is decoded once and
  cached on the panel -- including misses, so an unthemed name costs one
  failed open at first paint and nothing afterwards.
- **`colors`** -- the same plain `key=value` file kiwm reads for its
  titlebars; xispanel takes the four keys that mean something for a
  panel, and ignores the rest (title shadows, per-button tints, ... are
  kiwm's business):
  - `bg_active` / `fg_active` -> the panel's background/foreground,
  - `font_size` -> the panel's text size,
  - `font` -> the UI font family (process-global, so the *first* panel's
    theme wins),
  - `border_radius` -> rounded panel corners, applied with the SHAPE
    extension (no compositor needed, same as kiwm's frames). kiwm's 1/2/4
    number forms all parse; only the first number is used, since a panel
    is one bar against a screen edge.

  All of these are **defaults, not overrides**: an explicit `bg=`, `fg=`,
  `font=` or `font_size=` on the `THEME` line always wins. Without a
  `colors` file (or without those keys), nothing changes -- the built-in
  dark colors and Fontconfig's default font apply as before.

[`../themes/template/bg.png`](../themes/template/bg.png) +
[`../themes/template/bg.slice`](../themes/template/bg.slice) are a starting point for
the background half: a 48x48 image with clearly color-coded,
semi-transparent corner/edge/center regions and thin red guide lines
exactly on the slice boundaries, so the 9 regions are visible at a glance.
Paint over it (or start fresh at whatever resolution you like) and delete
the guide lines once you have a real theme -- `bg.slice`'s numbers, not the
image's actual size, are what xispanel goes by, so the source image can be
any resolution/aspect ratio.

No theme folder ships as xispanel's *default* -- `theme=` is entirely
opt-in, pointed at whatever folder you want (this machine's own dev setup
happens to keep one outside the repo, that's not a bundled default to
document here). Leaving `theme=` unset, or pointing it at a folder missing
some/all of these files, is a fully supported, ordinary way to run
xispanel: it just falls back to `bg=`/`fg=` (or, absent those too, the
built-in defaults -- see "This file is the only source of truth" above)
and winctl's vector button glyphs, same as always.

Still not themeable as bitmaps: the `winctl`/`globalmenu` text, the
tasklist's own labels and badges, the `tray` icons (those come from the
applications themselves), and the notification toasts' contents. Those
draw with Cairo from the panel's `fg`/`bg` as always.

Every skin and icon is looked up once when a panel activates (and again
on `RELOAD`), never per frame: a theme that ships none of these files
costs one failed `open()` per name at startup and a NULL check per draw
afterwards, which is why a colors-only theme performs exactly like no
theme at all.

## Container popups

A `container` widget is a single slot on a normal panel that opens a
whole second panel as a popup beside it -- a system-tray-style "more
things live in here" drawer. The popup is a real `PANEL` line with
`mode=container`, named by the widget's `name=`, with its own `WIDGET`
and `THEME` lines:

```
PANEL	top	*	edge=top	thickness=32	mode=dock
WIDGET	top	0	tasklist
WIDGET	top	1	container	name=sys
WIDGET	top	2	clock
PANEL	sys	*	mode=container	thickness=32	layout=grid
WIDGET	sys	0	tray
WIDGET	sys	1	volume
WIDGET	sys	2	notif
THEME	sys	bg=#303030ee	spacing=6
```

Because it *is* a panel, everything a bar can do the popup can do too:
the same widget types (laid out, painted, hovered, clicked, tooltipped
and context-menued by the exact same code), the same `THEME` keys (its
own bg/fg, spacing, bitmap theme, `border_radius` from the theme's
`colors`), `rotate=`. What differs:

- **No screen space.** It isn't a dock: no strut, no edge, mapped only
  while open. `edge`/`pct` on its `PANEL` line are ignored; it takes the
  owner panel's edge so its widgets run along the same axis as the bar.
- **Sized by content**, not by the output: `thickness` is the row
  height (column width, for a vertical owner), the length is whatever
  its widgets measure to. A widget appearing or growing (a new tray
  icon) resizes the popup in place. `layout=grid` wraps the widgets into
  rows aiming for a square (the target row length is the side of a
  square with the same area as the one-row strip, never shorter than
  the widest single widget); `layout=row` (default) is a single line.
  `spacing` doubles as the outer margin.
- **Positioned like a menu**: glued to the owner panel's outer edge,
  centered on the `container` widget, clamped onto the output.
- **Dismissal**: click anywhere outside it (a pointer grab, like a
  menu's -- but with `owner_events`, so the popup's own widgets, every
  panel and any toast keep receiving their clicks normally while it's
  open), Escape, or the owner icon again. Clicking another widget on any
  bar closes it *and* still goes through to that widget. A menu opened
  by a widget inside the popup (a tray item's, `folder`'s) takes the
  grab over for as long as it's up and hands it back on close. An
  autohide owner bar stays out while its popup is open.
- **Only embeddable widgets** may live inside: `monitor`, `tray`,
  `volume`, `notif`, `folder`, `launcher`, `energy`, `lockkeys` (types marked
  `embeddable` in their `PanelWidgetOps`). Anything else on a
  `mode=container` panel is logged and ignored -- including `container`
  itself, so containers never nest.
- One popup is open at a time; opening another closes the first.
- **Surfacing onto the bar**: a popup widget's `WIDGET` line may carry
  `inline=yes` (always shown on the owner bar, just before the
  container's chevron, instead of in the popup) or `inline=urgent`
  (shown there only while the widget reports something worth seeing:
  `notif` with unread notifications, `monitor` at or over its `high=`,
  `energy` discharging at 20% or below, `lockkeys` with a key from its `urgent=` locked -- the same conditions their own
  badge/color/toast already react to; `tray`, `volume`, `folder`,
  `launcher` have no such state and never surface on their own). While
  inlined the widget is laid out, painted and clicked on the bar, in the
  bar's own theme, and the popup drops it (and shrinks). The default,
  `inline=no`, keeps it in the popup only. This is what keeps the bar
  down to the chevron most of the time while still pushing the one
  thing that needs attention out where it's seen.

A `mode=container` panel that no `container` widget's `name=` links to
can never open. Rather than exist invisibly it falls back to a plain
`overlay` bar (logged), so the mistake is visible and fixable in the
config -- placed on its own `edge=` unless another bar on the same
output already occupies it, in which case the first free edge (top,
bottom, left, right) is used instead.

## Context menus

Any widget can pop up a context menu for itself or one of its own
sub-items (e.g. `tasklist`'s per-window menu) via a generic popup system
shared by every widget type -- the menu code itself doesn't know or care
what the items mean, only how to draw/position/dismiss the popup(s). It's
`override-redirect` window(s) with an exclusive pointer+keyboard grab
(held by only the first/root window) while open: a click outside every
open frame's bounds, or Escape, dismisses the whole thing (a click
outside is *not* re-delivered to whatever was actually underneath it --
a known, accepted simplification; click again to interact with that).

The root frame is positioned glued to the panel's outer edge (below a top
panel, above a bottom one, beside a left/right one) with its leading edge
aligned to whichever sub-item triggered it -- e.g. right-clicking a task
button opens the menu directly under *that button*, not at the raw click
coordinates -- same convention plasmashell's taskbar context menus use.

Menus with nested items (currently: the tray's/`globalmenu`'s DBusMenu
popups, and `folder`'s directory listings) render as real **cascading
submenus** -- a separate popup window per open nesting level, positioned
beside its parent frame at the row that spawned it, classic Windows/GTK/Qt
style -- rather than one long flattened+indented list. Hovering an item
with children opens its own submenu frame after `tooltip_delay` (the same
open-delay hover tooltips use); clicking such an item opens it
immediately. Moving the pointer to a different item in an already-open
parent frame closes whatever deeper frames no longer apply; moving it off
of every open frame for `tooltip_close_delay` closes the whole menu (same
grace-period idea hover tooltips use, see below) -- clicking a leaf item,
or Escape, close it immediately as always. A small right-pointing arrow
at an item's trailing edge indicates it has a submenu.

Any open menu is fully keyboard-navigable, no mouse required, while it
holds the keyboard grab: `Up`/`Down` move the highlight within the
deepest open frame (wrapping around, paging automatically, skipping
separators); `Right`/`Enter` open the highlighted item's submenu if it
has one (`Enter` on a leaf item activates it instead); `Left` steps back
out of a submenu one level (a no-op at the root frame -- `Escape` is
still what closes the whole menu). A freshly opened submenu starts with
its own first selectable item already highlighted, so `Down`/`Up` work
immediately without an extra keypress to "arrive" somewhere first. This
is what `globalmenu`'s `hotkey=` option (see below) opens into.

A submenu's children can either be supplied up front (DBusMenu's
`GetLayout(-1)` already returns a whole bounded subtree in one call) or
fetched **lazily**, the first time that item's submenu is actually opened
-- `folder` uses this so opening the icon only ever reads *that*
directory's own entries, not the whole tree underneath it; a subfolder's
contents aren't read from disk until you actually open *its* submenu in
turn, however deep you go.

Any frame with more items than fit the output vertically **pages**
instead of overflowing off-screen (or silently truncating): its height is
capped to the output's own height, with a small up/down arrow row
reserved at the top and bottom (dim when there's no previous/next page,
same look `tasklist`'s own task-overflow arrows use) -- clicking a bright
arrow jumps a whole page at once, not a continuous scroll. A frame's width
still spans every item across every page, so paging never resizes it
mid-browse.

## Hover tooltips

Any widget can opt into a hover tooltip by implementing
`PanelWidgetOps.get_tooltip()` (optional -- widgets that don't are
unaffected, `spacer` doesn't implement it). After the pointer sits over a
widget (or one of its sub-items, e.g. one `tasklist` button) for the
panel's `tooltip_delay` (default 500ms, `0` = instant -- see `PANEL`
above), a small popup appears with whatever text the widget reports --
glued to the panel's outer edge and aligned with that specific item, the
same plasmashell-style positioning context menus use, so it never
overlaps the panel itself, and painted with the panel's own `bg`/`fg`
theme colors (same as the context menu -- one color scheme per panel, not
a separate one for its popups). Content refreshes about once a second
while shown, so e.g. `clock`'s tooltip keeps ticking even if the pointer
doesn't move.

Unlike the context menu, the tooltip takes no pointer/keyboard grab --
it's meant to coexist with normal desktop interaction, not take it over.
Every tooltip (whether interactive or not) shares one hover-intent
dismissal rule: leaving the source widget starts a grace period (the
panel's `tooltip_close_delay`, default 300ms, `0` = instant -- see `PANEL`
above) before it actually closes, cancelled if the pointer enters the popup
itself (there's no gap between panel and popup, so that's one continuous
motion) -- this lets an interactive tooltip's contents actually be
reachable with the mouse instead of vanishing the instant the pointer
leaves the panel.

A widget can additionally make its tooltip clickable by reporting
`*out_closable = 1` (+ an opaque `*out_ctx`) from `get_tooltip()` and
implementing `tooltip_activate()`/`tooltip_close_item()`: clicking the
popup's body then calls `tooltip_activate()` (e.g. focus the window it
describes), and a small close icon drawn in its corner calls
`tooltip_close_item()` (e.g. close that window) -- both close the popup
right after, mirroring `menu.c`'s select-and-close pattern. Widgets that
never touch `*out_closable` just get a plain read-only tooltip with no
close icon.

Currently implemented:

- `clock`: full weekday + date + seconds (`strftime("%A, %d de %B de
  %Y")` + `"%H:%M:%S"`), locale-aware (`setlocale(LC_TIME, "")` at
  startup) -- unlike the panel's short, locale-independent `format=`. Not
  clickable.
- `winctl`: the active window's full, untruncated title. Not clickable
  (the panel itself already has minimize/maximize/close buttons).
- `tasklist`: the hovered task's full, untruncated title, anchored to
  that specific button (not the whole widget, and never over the
  scroll-arrow pair). Clickable: clicking the tooltip body activates that
  window (`ewmh_activate`), the close icon closes it (`ewmh_close`) --
  same actions the button's own click/context-menu already expose, just
  reachable from the tooltip too, like plasmashell's taskbar tooltips.
  If the hovered task's window also owns an active MPRIS2 player (see
  below), its tooltip additionally shows previous/play-pause/next
  buttons.

### MPRIS media controls

`tasklist`'s tooltip shows previous/play-pause/next buttons when the
hovered window's PID (`_NET_WM_PID`) matches an active
`org.mpris.MediaPlayer2.*` player on the session bus (matched via
`org.freedesktop.DBus.GetConnectionUnixProcessID`) -- same idea as
plasmashell's taskbar tooltips showing media controls for whichever app
happens to be playing something. Clicking previous/play-pause/next only
performs that action and repaints the popup (to reflect a play<->pause
icon flip right away) -- unlike clicking the thumbnail (activates the
window) or its close icon (closes it), a media-control click does *not*
dismiss the tooltip, so the buttons stay reachable for repeated clicks.

This is fully **optional at both build time and runtime**. At build
time, the Makefile checks `pkg-config --exists dbus-1`; if it's missing,
`mpris_stub.c` (identical function signatures, every one a no-op) is
compiled and linked instead of `mpris.c`, so `libdbus-1-dev` isn't even
needed to build xispanel in that case -- `<dbus/dbus.h>` is never
`#include`'d. When `mpris.c` *is* built (dbus-1-dev was present), it's
still an optional *runtime* dependency: it `dlopen()`s `libdbus-1.so.3`
and resolves every symbol it needs via `dlsym()`, never linked at build
time (`ldd xispanel` shows no `libdbus` either way). A system with the
dev headers at build time but no `libdbus-1.so.3` installed at runtime
just runs fine with MPRIS support silently unavailable -- no crash, no
startup failure, `tasklist`'s tooltip simply never shows the extra
buttons. Volume/mute control (PulseAudio/PipeWire) is a separate,
heavier dependency decision, deliberately not part of this -- see the
project notes.

Player discovery polls the bus every ~1.5s (`mpris_poll()`, called from
the main loop) rather than subscribing to DBus signals or folding
libdbus-1's file descriptor into the `select()` loop -- simpler, and a
media-control button doesn't need sub-second freshness. Every DBus call
uses a short (200ms) blocking timeout; this is a deliberate tradeoff
(documented in `mpris.c`) to avoid the far larger complexity of a real
async DBus main-loop integration for a best-effort feature.

Window thumbnails are a planned follow-up, gated on an active compositor
-- not implemented yet.

### System tray (StatusNotifierItem)

The `tray` widget implements the `org.freedesktop.StatusNotifierItem`
protocol (aka "SNI", aka KDE's tray spec -- what every modern tray icon
speaks today, including apps that only know the older `org.kde.*` names,
which are interface-compatible aliases of the same protocol). Same
optional-at-build-and-runtime mechanism as MPRIS above: no `dbus-1`
pkg-config at build time links `sni_stub.c` instead of `sni.c` (no tray
items, ever, but the widget still builds/registers normally); when
`sni.c` is built, it `dlopen()`s `libdbus-1.so.3` and never links it
(`ldd xispanel` shows no `libdbus` either way) -- no libdbus-1 at runtime
just means an empty tray, not a crash or startup failure.

Unlike MPRIS (a pure DBus *client*), a tray also has to act as a DBus
*service*: other processes' tray icons call `RegisterStatusNotifierItem`
on whichever process owns the well-known watcher name. Two such names
exist for the exact same protocol in practice --
`org.freedesktop.StatusNotifierWatcher` (what the spec document actually
says) and `org.kde.StatusNotifierWatcher` (the original pre-freedesktop.org
name, still what KDE's `kded5`/`kded6` registers, and still what most
tray items' client libraries check first or exclusively -- confirmed
against a real Plasma session: `kded5` owns `org.kde.StatusNotifierWatcher`
and nothing owns the freedesktop.org name at all). On startup xispanel
checks both via `dbus_bus_name_has_owner()` and logs which role it ended
up in:

- **No other watcher running** (e.g. replacing plasmashell/liquidshell
  entirely on a bare X session): xispanel becomes the watcher itself
  under *both* names at once (`DBUS_NAME_FLAG_DO_NOT_QUEUE` on each --
  fail immediately rather than silently becoming a backup owner), so it
  answers to whichever name a given item's library happens to probe. It
  then has to *receive* `RegisterStatusNotifierItem` calls from other
  processes, which -- rather than pulling `libdbus-1`'s watch/timeout
  objects into xispanel's `select()` loop (flagged as the fiddliest part
  of DBus integration in the original phased plan) -- is handled by
  polling too: every `sni_poll()` tick (~1.5s, same cadence as MPRIS)
  drains any pending incoming messages with a zero-timeout
  `dbus_connection_read_write()` + `dbus_connection_pop_message()` loop
  and answers whatever's there by hand (no
  `dbus_connection_register_object_path()`/vtable machinery needed for
  the handful of methods anything actually calls on us: mainly
  `RegisterStatusNotifierItem`, plus best-effort stubs for
  `Properties.Get(All)`/`Introspect` so a strict client doesn't hang
  waiting on a reply that never comes).
- **Another watcher already running** (the common case on an existing
  Plasma/KDE session, or any other DE already running its own tray host):
  xispanel doesn't fight over either name -- it just becomes a second
  host, polling *that* watcher's `RegisteredStatusNotifierItems` property
  instead of tracking registrations itself.

Either way, once an item is known, xispanel re-fetches its `Title`
(targeted `org.freedesktop.DBus.Properties.Get`, not `GetAll`) every
~1.5s poll -- cheap, a small string. `IconPixmap` is *not* re-fetched on
that same schedule: an early implementation did (`GetAll` on the whole
`org.kde.StatusNotifierItem` interface, dragging along `IconPixmap` and
`ToolTip` -- both potentially tens of KB of raw pixel data -- every
1.5s regardless of whether anything changed) and it measurably cost
~4-5% sustained CPU with just 2-3 real tray items registered. Instead,
xispanel adds a bus match rule for
`type='signal',interface='org.kde.StatusNotifierItem'` at connect time
(still no per-item `dbus_connection_add_filter()`/watch-object
machinery -- these signals just show up in the same
`dbus_connection_pop_message()` drain everything else uses) and only
re-fetches `IconPixmap` (via a targeted `Properties.Get`, not `GetAll`)
for all known items when a `NewIcon`/`NewAttentionIcon`/`NewOverlayIcon`/
`NewStatus`/`NewTitle`/`NewToolTip` signal was seen from *any* item since
the last poll, plus a 60s fallback in case some item's client library
doesn't emit those signals reliably. `IconPixmap` is an `a(iiay)` array
of `(width, height, ARGB32-network-byte-order bytes)` structs; the
largest available is picked and converted to a premultiplied Cairo
surface the same way `_NET_WM_ICON` already is in `ewmh.c`. Items that
never set `IconPixmap` fall back to the same single-letter placeholder
tasklist/winctl use, keyed off `Title`/`IconName`.

Left-click always sends `Activate(root_x, root_y)` -- the item's primary
action, same convention plasmashell follows (e.g. left-click on
OpenSnitch's tray icon opens its UI, not a menu). Middle-click always
sends `SecondaryActivate(root_x, root_y)` (both fire-and-forget, per
spec -- DBusMenu below has no equivalent for either). Only right-click
first tries rendering the item's own **DBusMenu** (`Menu` property): a
real object path there means the item expects *that* to be its
right-click interaction, not `ContextMenu()` -- confirmed against
fcitx5's real SNI item, whose introspection doesn't even list a
`ContextMenu` method (only `Activate`/`Scroll`/`SecondaryActivate`),
while `Menu` points at a working `com.canonical.dbusmenu` object serving
its input-method switcher. xispanel fetches it with a single
`GetLayout(0, -1, [])` call (depth `-1` returns the *entire* tree
recursively -- fcitx5's real menu nests the actual input-method list one
level under a "Group" container, so this avoids a follow-up round-trip
per level) and opens it as a real cascading submenu popup via
`dbusmenu.c`/`menu.c`'s `panel_menu_open_tree()` (see "Context menus"
above) rather than one flattened list. Clicking a leaf entry sends
`Event(id, "clicked", <int32 0>, 0)` fire-and-forget, same convention
DBusMenu clients use. `menu.c`'s per-fetch item cap is 24 for the tray
(`DBUSMENU_MAX_ITEMS`), enough to fit menus like fcitx5's (5 input
methods + separator + Configure/Restart/Exit = 9 entries) -- larger than
that silently truncates rather than crashing (`dbusmenu_fetch()` just
stops filling its output arrays at `max_items`). Only when the `Menu`
property is empty/absent (the spec's "no menu" convention, object path
`/` or unset) does right-click fall back to plain
`ContextMenu(root_x, root_y)`. Tested end-to-end against a throwaway
Python (`dbus-python`) fake tray item: registration, icon fetch,
left/middle/right click dispatch, and tooltip all confirmed working
(before the DBusMenu client existed -- that part's been exercised
against fcitx5's real menu directly, `ldd`/`strings` still confirm no
build-time link to `libdbus`).

### Global menu (appmenu)

`globalmenu` reads whichever application menu the *active* window
exported, using the same mechanism a working reference implementation
already relies on (a KRunner plugin the tool's author uses day to day):
Qt/KF5 apps set two X11 window properties directly on their own
top-level window, no registrar service involved --

- `_KDE_NET_WM_APPMENU_SERVICE_NAME` (type `STRING`): the DBus bus name
  hosting the menu.
- `_KDE_NET_WM_APPMENU_OBJECT_PATH` (type `STRING`): the
  `com.canonical.dbusmenu` object path on that bus name.

Despite the name, no `com.canonical.AppMenu.Registrar` service is needed
just to *read* an already-exported menu -- that registrar only matters
for the (different) job of being the thing apps register a window with in
the first place, which `xispanel` doesn't need to be here. `globalmenu`
just tracks `_NET_ACTIVE_WINDOW` (polled every ~300ms, same tradeoff as
`tasklist`/`winctl`) and reads both properties straight off whatever
window that points at; a window with neither property set (most GTK apps,
apps with no menu at all) makes the widget collapse to zero width, same
as `tray` when there are no items.

Coverage is inherently partial, same caveat as the tray's `Menu`-property
handling: this only works for apps that actually export
`_KDE_NET_WM_APPMENU_*` (Qt/KF5 apps, and GTK apps running the
`appmenu-gtk-module` shim) -- a GTK app with a headerbar and no exported
menu at all just has nothing to show, and `globalmenu` reports that as
"no menu" rather than an error.

The actual `GetLayout`/`Event` protocol work is shared with the tray's
`Menu`-property handling via `dbusmenu.c` (see "System tray" above) --
`globalmenu` is only the EWMH property lookup, active-window tracking,
and open/closed-mode layout on top of it.

Three optional filters, all off by default (`no`/unset), useful once more
than one panel/output is showing a `globalmenu` and each should stick to
windows it actually "owns" instead of every instance mirroring whatever's
globally active:

- `same_desktop=yes`: only show a menu if the active window's
  `_NET_WM_DESKTOP` matches the root's `_NET_CURRENT_DESKTOP`. Silently
  doesn't filter if either is unavailable (no WM support), same fallback
  `tasklist`'s own `same_desktop` uses.
- `same_output=yes`: only show a menu if the active window's center falls
  on this panel's own resolved output rectangle (`Panel::out_x/y/w/h`) --
  same `ewmh_window_in_rect()` helper `tasklist`'s `same_output` uses.
- `focused_only=yes`: only show a menu if the active window actually holds
  real X input focus right now (`XGetInputFocus()`, walking up to
  parents), not just whatever `_NET_ACTIVE_WINDOW` last pointed at -- some
  WMs leave that EWMH hint stuck on the last client after focus moves to
  the root window/desktop (e.g. after clicking empty desktop space).

`hotkey=<spec>` (optional, see "Global hotkeys" above) opens the entire
menu tree as one cascade -- the same call `closed` mode's hamburger click
makes -- regardless of which `mode` is actually configured, giving a
keyboard user one reliable entry point into the menu without a mouse.
Once open, the cascade's own `Up`/`Down`/`Left`/`Right`/`Enter`/`Escape`
keyboard navigation (see "Context menus" above) reaches every item.

### Volume control

The `volume` widget shells out to the `pactl` command-line tool
(`pulse.c`) instead of linking `libpulse`/`libpipewire` directly. This is
a different shape of "optional dependency" than MPRIS/tray's dlopen'd
libdbus-1: PulseAudio's (and PipeWire's pulse-compat) client library is
built around a persistent async connection + callback mainloop, not
simple one-shot synchronous calls the way libdbus-1's blocking-call API
is -- wrapping it properly would mean folding a real chunk of that
mainloop into xispanel's own `select()` loop for not much benefit over
just running `pactl`, which is bundled with `pulseaudio-utils` and also
provided by `pipewire-pulse`'s compatibility layer, so it's present on
both actual PulseAudio and PipeWire-with-pulse-compat systems. This means
`pulse.c` has **no build-time dependency whatsoever** (no headers, no
library, nothing in the Makefile's `pkg-config` list) -- it compiles
unconditionally, and `pulse_available()` is a runtime-only check (a
cached `pactl --version` run through `popen()`) for whether the binary
exists in `$PATH`; every function reports "no audio" instead of failing
if it doesn't.

Every `pactl` invocation is prefixed with `LC_ALL=C` so its output is
locale-independent to parse -- verified against a real pt_BR session
where `pactl get-sink-mute` would otherwise print `Mute: não` instead of
`Mute: no`. The device names passed around are always the literal
`@DEFAULT_SINK@`/`@DEFAULT_SOURCE@` (PulseAudio's own aliases for
"whatever the current default is"), not resolved device names -- no
separate "get default device" call needed. Verified live: scroll
up/down changed the real system volume (confirmed against `pactl
get-sink-volume` before/after), click toggled real mute state, and the
tooltip reflected both sink and source levels correctly.

### Energy

The `energy` widget's icon reads `/sys/class/power_supply` directly
(no subprocess, unlike `volume`'s `pactl` or xisserve's own `--energy`
page's `upower`) on a timer, `interval=` ms apart (default 10000 --
configurable since, unlike volume, a battery percentage has no reason to
be checked every second; `kiconf`'s Paineis tab exposes this same key).
The widget only ever needs one battery's percentage and status word, not
the richer per-device breakdown xisserve's page shows. Click opens
`xisserve --energy` (battery/AC, other UPower devices' batteries,
brightness, night light), same `xisserve_spawn_for_widget()` pattern as
`volume`'s click opening `--audio`; `cmd=` overrides the binary launched
(default `xisserve`), same as every other widget in this "icon opens a
xisserve page" family.

On a system with a battery, the icon is a battery outline filled to the
charge percentage (a lightning bolt overlays it while charging), falling
back to a themed `battery-<full|good|low|caution|empty>[-charging]` icon
when the theme ships one. On a system with none at all (most desktops
and VMs) there's nothing to show as a charge level, so the icon becomes
a plain sun/brightness glyph instead -- the page behind the click still
has brightness and night light controls either way.

The same `interval=`-paced read also drives a low-battery warning: a
toast (`toast_show_osd()`, called in-process -- no control-socket round
trip needed, the widget already lives inside xispanel) fires once each
time the charge crosses 20%, 10%, and 5% while discharging, `urgency`
`critical` at 10% and below. Crossing back out of "discharging"
(charging, full, or the battery disappearing) re-arms every threshold,
so unplugging again below the same level warns again rather than staying
silent for the rest of the session.

### Window thumbnails

`tasklist`'s `show_thumbs=yes` draws a live thumbnail of the hovered
task's window into its tooltip (`thumb.c`), via the XComposite
extension. Two independent gates, both fail open (no thumbnail, not a
crash) if unmet:

- **Build time**: `libxcomposite-dev` availability, checked via
  `pkg-config --exists xcomposite` in the Makefile. Unlike `dbus-1`
  there's no dlopen-equivalent trick here (XComposite is used over the
  already-open X connection, not a separate shared library you could
  choose not to link), so this is a normal optional *link-time*
  dependency: `thumb_stub.c` (always reports no thumbnail support) is
  linked instead of `thumb.c` when the headers aren't found.
- **Runtime**: an active compositor, detected the same way every
  EWMH-aware compositing check does -- looking for an owner of the
  `_NET_WM_CM_S<screen>` selection. Without a compositor, no window is
  redirected to an offscreen pixmap at all, so there's nothing to
  capture.

Once both gate checks pass, `thumb_paint()` calls
`XCompositeNameWindowPixmap()` on the window and wraps the result as a
`cairo_xlib_surface`, scaled to fit a fixed-size box (200x130) preserving
aspect ratio, never upscaled past the window's real size. Re-fetched
fresh on every call rather than cached, avoiding the classic
stale-composite-pixmap pitfall where the pixmap ID silently stops
updating across an unmap/map or resize.

**Real-world gotcha #1, worth remembering if this is touched again:** on
a reparenting WM, the window `_NET_CLIENT_LIST` reports is not
necessarily the one that's actually composite-redirected -- confirmed on
this repo's own KWin fork, where `XCompositeNameWindowPixmap()` on the
raw client window fails with `BadMatch`, and an ancestor frame (walked
via `XQueryTree()`, capped at 4 hops) is what's actually redirected.
`resolve_composited_window()` tries `win` itself first, then each
ancestor in turn, until one succeeds or it hits the root.

**A window that isn't on screen (`live_thumbs=`)**: X frees the contents
of a window that is not on screen, so there is nothing to name a pixmap
from -- which is why a tooltip for a minimized window, or one on another
desktop, used to come up blank. Two ways out, and the option picks:

- `live_thumbs=no` (default) draws the picture kicomp already keeps of
  every window it has put away (its `keep_hidden_contents`, the same
  store its expo grid draws from), published as `_KICOMP_STOWED_PIXMAP`
  on the window -- read fresh per paint, drawn from, never freed (the
  pixmap is the compositor's). Frozen at the moment the window went
  away, and nothing at all without a compositor keeping one.
- `live_thumbs=yes` asks kiwm to map the window's frame for a moment so a
  live picture can be taken instead -- `_KIWM_HOLD_WINDOW`, see
  kiwm/PROTOCOL.md. The window is not moved, not restacked and not told
  anything; kiwm puts it back itself when the time runs out, and a
  compositor knows not to draw a window marked `_KIWM_HELD`, so nothing
  appears on screen. Asking again renews it, which is what a tooltip that
  stays open does by repainting. Only ever asked for while a compositor
  is running, since without one X would simply draw the held window over
  the desktop you are looking at.

Why `no` is the default: a hold only produces a picture if the
application answers the Expose that comes with it, and a *minimized*
window is one case where some of them deliberately don't. Firefox
suspends its rendering the moment GTK reports the window iconified, so a
held librewolf window comes back mapped, marked, and completely black --
measured at zero CPU across all its processes for three seconds of
continuous hold, while kate and smplayer beside it repaint in full. The
hold also destroys the compositor's kept picture on the way, since
mapping the window names a fresh pixmap for it -- so `yes` can turn a
window that had a perfectly good frozen thumbnail into one with none at
all. `yes` is still worth reaching for on a window merely away with its
desktop, where the application is never told anything happened and there
is no such failure mode -- a live picture there is strictly better, just
not worth it as the default for every window alike.

**Real-world gotcha #2, live tracking:** `tasklist`'s `show_thumbs=yes`
tooltip repaints on two independent tracks, not one:

- **XDamage** (`thumb_watch()`/`thumb_handle_event()`/`thumb_take_dirty()`
  in `thumb.c`): the tooltip subscribes to damage notifications on
  whichever window `resolve_composited_window()` resolved to (same
  ancestor-walk as above -- watching the *raw* client window here would
  silently never fire, since it's typically not the drawable that's
  actually redirected), and `tooltip_tick()` repaints the instant one
  arrives. Zero-latency when it works.
- **A ~30fps poll** (`THUMB_FALLBACK_MS` in `tooltip.c`, currently 33ms):
  runs regardless of whether any damage event arrived. This isn't a rare
  safety net -- confirmed via timestamped logging on a real desktop, a
  GPU-presented (video player) window's damage notifications stopped
  arriving entirely a few frames after the tooltip opened, while the real
  window kept rendering fine. That's a server/compositor-side limitation
  (likely Present+Composite propagation through the redirected ancestor
  frame) outside this file's control to fix directly. Since a plain
  re-fetch via `thumb_paint()` is *always* correct when it runs (verified
  live), the fix was to just run that fetch on a real video-framerate
  cadence instead of leaning on damage delivery being reliable.

The poll only stayed affordable at that rate because of a second fix:
`thumb_paint()` originally re-ran the *entire* ancestor-walk-plus-`XSync`
dance from scratch on every single call, which is a synchronous
round-trip-heavy operation (`XSync` blocks until the server's replied to
everything queued) -- fine at the old ~1/s cadence, but the actual
bottleneck once called every frame: it alone capped the achievable
repaint rate at roughly 2/s regardless of how fast damage (or the poll)
tried to drive it. Fixed by having `thumb_watch()` cache the resolved
ancestor window (`ThumbWatch::target`) the one time it does the full
walk, so `thumb_paint()` can skip straight to a single, non-`XSync`'d
`XGetWindowAttributes` + `XCompositeNameWindowPixmap` call on every
subsequent frame for a window that's currently being watched -- falling
back to the full (slower, one-off) resolve only for the very first frame
of a tooltip, painted before `thumb_watch()` has run yet.

Also discovered while building this: xispanel had **no global
`XErrorHandler`** anywhere -- since it continuously queries arbitrary
other processes' window properties (`tasklist`/`winctl` polling every
open window's title/icon/state), any window closing between being listed
and being queried raises a protocol error that Xlib's default handler
turns into `exit()`, taking down the whole daemon over a routine,
expected race. This surfaced as a real crash during thumbnail testing
(`X_GetProperty`/`BadWindow` from ordinary `ewmh.c` polling, unrelated to
`thumb.c` itself) and is now fixed process-wide: `xispanel.c` installs a
permissive `x_error_handler()` right after `XOpenDisplay()` that logs and
continues instead of exiting. `thumb.c` additionally swaps in its own
temporary handler around composite-specific calls (to detect *its own*
failures without the generic log line firing for the very common
"window isn't the redirected one" case), always restoring the process
handler afterward.

## Widget modules: installable widget types

Widgets of programs outside kidesktop-core (kiremote, third-party apps)
ship as a shared object named after their type: `kiremote.so` answers
`WIDGET <panel> <order> kiremote key=value ...`. Directories, first match
wins:

1. `$XISPANEL_WIDGET_PATH` (colon-separated; for testing from a build tree)
2. `~/.local/lib/xispanel/widgets`
3. `$(LIBDIR)/xispanel/widgets` (`/usr/lib/xispanel/widgets` in the .deb)

The built-in widgets above are compiled in and always win over a module of
the same name; a module name is `[a-z0-9_-]`, up to 31 characters. xispanel
only lists the directories (no `dlopen`) and loads a `.so` the first time a
panel uses its type, so an installed module nobody uses costs nothing. A
type it doesn't know rescans the directories before giving up, so a module
installed while xispanel runs is picked up by the next config reload. One
that fails to load or was built for another ABI is logged once and its
`WIDGET` lines are skipped like any unknown type.

A module includes `xispanel_widget.h` (installed to
`$(PREFIX)/include/xispanel/`), builds with `-fPIC -shared` against
`cairo`, and exports `xispanel_widget_entry()` returning a static
`XispanelWidgetModule`: `abi = XISPANEL_WIDGET_ABI`, an optional
`priv_size` and `embeddable`, and optional `init`/`destroy`/`measure`/
`paint`/`on_button`/`on_tick`/`is_urgent`/`get_tooltip`. It sees none of
xispanel's own structs, only the `xpw_*()` functions that header declares
(options of its `WIDGET` line, geometry, colors, text and icon drawing,
tick scheduling, running a command, opening an xisserve page anchored to
itself, and `xpw_async()` for anything that waits on another program --
modules run in xispanel's single event loop and must never block). The
binary exports exactly those through `widgets-api.sym`. Tooltips, hover,
inline-in-container and the context menu work as for built-ins; keyboard
navigation of the bar and drag-and-drop do not.

A module runs inside the panel's process: a crash in it takes the panel
down. For a status indicator that only needs an icon, a text and a
tooltip, the `launcher` widget's `cmd_icon=`/`cmd_text=`/`cmd_tooltip=`
(a separate process, no ABI) is the safer choice.

```c
#include <xispanel/xispanel_widget.h>

static void paint(XpwWidget *w, cairo_t *cr)
{
    int x, y, width, height;
    xpw_geometry(w, &x, &y, &width, &height);
    xpw_paint_hover_bg(w, cr);
    xpw_draw_fallback_icon(w, cr, x + 4, y + 4, height - 8, "R");
}

static int on_button(XpwWidget *w, int button, int lx, int ly)
{
    if (button != 1) return 0;
    xpw_open_xisserve(w, NULL, "--kiremote");
    return 1;
}

static const XispanelWidgetModule mod = {
    .abi = XISPANEL_WIDGET_ABI, .embeddable = 1, .paint = paint, .on_button = on_button,
};
const XispanelWidgetModule *xispanel_widget_entry(void) { return &mod; }
```

For kiconf's Paineis tab to offer the type and its options, install a
`kiremote.widget` next to the `.so` -- a key file neither reader opens
the `.so` for (`Embeddable` must agree with the module's own flag).
xispanel's edit-mode add-widget list reads the same file: the type
appears after the built-ins, born with the field defaults below, so a
module installed while xispanel runs shows up the next time the list
opens. A `.so` without a `.widget` still runs from a hand-written
`WIDGET` line but is offered by neither.

```
[Widget]
Name=Remote control
Name[pt_BR]=Controle remoto
Embeddable=true

[Field cmd]
Type=string
Name=Command
Name[pt_BR]=Comando
Default=kiremote

[Field interval]
Type=int
Name=Interval (s)
Default=30
Min=5
Max=3600
```

Field `Type` is `string`, `int`, `bool` (`yes`/`no`) or `enum` (with
`Options=a;b;c`); `Name` localizes the usual `Name[xx]` way. The
`[Widget]` `Name` is optional: the friendly name the add-widget list
shows (kiconf's combo shows the type name either way); without it the
list shows the type name too. A `.widget` file without its `.so`
beside it is ignored.

## Source layout

Following the plan's "widgets can be added/removed/reordered, each is its
own file" structure:

- `xispanel.c`: main, config parsing, IPC, the select() event loop, panel
  geometry/window/rendering/autohide/lifecycle, and the compile-time
  widget registry (an array of externs pointing at each widget's
  `PanelWidgetOps`).
- `xispanel.h`: shared `Panel`/`PanelWidget`/`PanelWidgetOps` types and
  the core API a widget file is built against (`now_ms`, `kv_get`,
  `widget_get_rect`, the `ewmh_*` helpers, `panel_menu_open`, ...).
- `keynav.c`: keyboard navigation (see "Keyboard navigation").
- `a11y.c`: the panels as an ATK tree for screen readers (see "Screen readers").
- `ewmh.c`: EWMH/ICCCM client-list reading and window-control actions
  (activate/close/minimize/maximize/move), plus `_NET_WM_ICON` decoding
  and the icon/text drawing helpers built on top of it. Themed-icon
  resolution by name (e.g. `folder` or a tray item's `IconName`) is
  `xis_icon_resolve_theme()` in `shared/xis_icon.c`, shared with xisdesk.
- `widgets/container.c`: the `container` widget -- just the icon and the
  click; the popup itself is a Panel driven by xispanel.c's "container
  popups" section (open/close/place/grab, `link_containers()`).
- `menu.c`: the generic context-menu popup described above.
- `tooltip.c`: the generic hover-tooltip popup described above.
- `hotkey.c`: the global-hotkey grab table described in "Global hotkeys"
  above.
- `mpris.c`: the optional (dlopen'd libdbus-1) MPRIS2 client described
  above; `mpris_stub.c` is its build-time fallback (identical API,
  every function a no-op) when `dbus-1` isn't found via pkg-config --
  the Makefile links exactly one of the two.
- `sni.c`: the optional (dlopen'd libdbus-1) StatusNotifierItem tray
  client+host described above; `sni_stub.c` is its equivalent build-time
  fallback.
- `dbusmenu.c`: the generic (dlopen'd libdbus-1, own independent session-bus
  connection) `com.canonical.dbusmenu` client -- `GetLayout`/`Event`,
  shared by `sni.c` (a tray item's `Menu` property) and the `globalmenu`
  widget (a window's `_KDE_NET_WM_APPMENU_*` properties). `dbusmenu_stub.c`
  is its build-time fallback (identical API, every function a no-op) when
  `dbus-1` isn't found via pkg-config.
- `widgets/globalmenu.c`: renders the active window's exported application
  menu, described in its own section above.
- `pulse.c`: the `pactl`-shelling volume control backend described
  above. Unconditionally compiled -- no stub pair needed, since it has no
  build-time dependency to begin with.
- `thumb.c`: the XComposite-based window-thumbnail capture described
  above; `thumb_stub.c` is its build-time fallback when `xcomposite`
  isn't found via pkg-config.
- `widgets/spacer.c`, `widgets/clock.c`, `widgets/tasklist.c`,
  `widgets/winctl.c`, `widgets/tray.c`, `widgets/launcher.c`,
  `widgets/volume.c`, `widgets/folder.c`, `widgets/xisserve.c`: one file
  per widget type. Adding a new type is
  "write `widgets/foo.c` defining a `PanelWidgetOps foo_ops`, declare it
  `extern` in `xispanel.h`, add it to
  the registry array in `xispanel.c`" -- no other file needs to change.

## Design notes

- The font family comes from `THEME`'s `font=` and nothing else --
  `config_scan_globals()` in `xispanel.c` pre-scans `xispanel.conf` for it
  (and for `icon_theme=`) before any panel exists, since the FreeType face
  has to be resolved before widgets can measure their text. Unset means
  Fontconfig's `sans-serif`. Read once at startup, not re-read on
  `RELOAD` -- font changes are rare enough that restarting xispanel is an
  acceptable way to pick up a new one for now. Without `font_size=`, panel
  text is sized off panel thickness (`p->thickness * 0.45`, see
  `panel_repaint()`) rather than a fixed point size, so it always fits
  whatever `thickness=` the panel is configured with.
- `overlay`/`autohide` panel windows are `override-redirect`: xispanel
  manages their own position/stacking rather than asking a window manager
  to, which is what makes the autohide slide animation reliable. `dock`
  mode panels are *not* override-redirect, on purpose: at least one
  real-world WM (this repo's KWin fork) only walks its list of managed
  clients when recomputing `_NET_WORKAREA`, so an override-redirect
  window's `_NET_WM_STRUT_PARTIAL` is set but silently never honored --
  reserving screen space requires being a real, WM-managed client. A dock
  panel sets `_NET_WM_WINDOW_TYPE_DOCK` (which every WM that matters here
  auto-disables decoration for), `WM_HINTS.input = False` (never wants
  keyboard focus, so click-to-focus can't steal it), and initial
  `_NET_WM_STATE_SKIP_TASKBAR`/`_NET_WM_STATE_SKIP_PAGER` +
  `_NET_WM_DESKTOP = -1` (all desktops) before the first map, same as any
  other well-behaved managed dock/panel application (plasmashell, tint2,
  polybar's `dock` mode) does.
- `autohide` panels start hidden (unmapped) and stay that way until the
  pointer enters a permanently-mapped, always-raised 1px sensor strip
  running the length of the configured edge. The full panel window then
  slides in over ~150ms, stays shown, and slides back out ~400ms after
  the pointer leaves it.
- Monitor hotplug (`RRScreenChangeNotify`) tears down and recreates every
  panel from the current config, same as a manual `RELOAD` -- simple and
  robust, at the cost of losing any in-flight autohide animation state
  across a hotplug (hotplug is rare enough that this doesn't matter in
  practice).
- Every panel's `cairo_t` is created once and reused across every
  repaint, not recreated per frame. Cairo hard-fails (and stays failed --
  `cairo_save`/`cairo_restore` become no-ops too) on invalid UTF-8 passed
  to text functions, and window-supplied text (titles, `WM_CLASS`, ...)
  is not guaranteed to be well-formed even where the spec says it should
  be. `ewmh_get_title()` sanitizes to valid UTF-8, `trim_to_width()` never
  truncates mid-codepoint, and `panel_repaint()` recreates the `cairo_t`
  outright if it ever ends up in an error state anyway -- defense in
  depth, since a single bad frame blanking a panel forever would be a
  much worse failure mode than one widget occasionally not repainting.
- `widget_get_rect()` always returns a *local*, `(0,0)`-anchored
  rectangle -- a widget never knows its own on-panel position, the
  panel's edge, or its `rotate` angle. `panel_repaint()` computes each
  widget's real physical on-panel rectangle, then does
  `cairo_translate` (to its center) + `cairo_rotate(rotate degrees)` +
  `cairo_translate` (back by half the *possibly-transposed* content
  size) around its `paint()` call -- rotating about the rect's own
  center is what makes one formula handle every edge/angle combination
  without special-casing any of the four angles. This is also why
  `rotate` needs zero per-widget code: at 90/270 `widget_get_rect()`
  reports that physical rectangle transposed (width/height swapped), so
  every widget (text, icons, `tasklist`'s scroll arrows, `winctl`'s
  buttons) paints exactly as it always does into what it thinks is an
  ordinary axis-aligned strip -- the rotation is a rigid transform of
  that same drawing, applied once, outside any widget's knowledge.
  Hit-testing (`dispatch_button`'s `local_x`, `tasklist`'s per-button
  indices) is computed from the panel's real, physical, *unrotated*
  main-axis extent and is therefore completely unaffected by this --
  rotation is a rendering-only transform.
- Every panel repaints into an offscreen `cairo_image_surface_t` first
  (`Panel::buf_surface`/`buf_cr`), then blits the finished frame onto the
  real, on-screen `cairo_xlib_surface_t` with a single `cairo_paint()`.
  Painting widgets directly onto the on-screen surface sent each widget's
  fills/strokes as its own X request, which a compositor could pick up
  mid-repaint -- visible as flicker, worst on `tasklist` since it repaints
  on every ~800ms poll tick even when nothing actually changed.
