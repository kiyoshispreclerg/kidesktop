# xisserve

GTK2 application launcher (kickoff/krunner-style), companion to
`xispanel`'s `xisserve` widget.

**Start here if you're picking up xisserve itself: read `PROTOCOL.md`
first.** It documents the exact argv contract the `xispanel` widget side
already implements and ships with -- xisserve's own argument parsing
must match it, not the other way around.

## Status

Implemented: argv-driven positioning/theming, flock singleton with a
control-socket relay for reposition+retheme+toggle on a second
invocation, quits itself if the xispanel that launched it dies, a
categories pane (left) + results pane (right) split that collapses to a
flat full-width search across every app while typing, favorites
(right-click a result), icons (app icons plus a plugin's own), a footer
of confirm-before-running power actions (icon-only and
right-aligned by default, or text labels with `--power-buttons=text`)
(shutdown/reboot/suspend/logout/switch-user/lock, named in each
button's tooltip) each shown only if its backend is actually installed,
and a results view that toggles between list and icon-grid ("Grade"/
"Lista" button in the header; the last choice is remembered in
`xisserve-state.conf`, `LAUNCHER grid` in `xisserve.conf` is only the
default before the first toggle, and `LAUNCHER grid_columns` sets the
column count, see "Search plugins" below for the config file's shape).
`LAUNCHER	launch_feedback	no` turns off the zoom+fade over the icon of a
launched entry (on by default; its zoom and duration are global, in
`launchfx.conf`).
Favorites are listed in the user's own order: right-click one under
"Favoritos" for "Mover para cima/baixo/...", or Alt+arrows on the
selected one; `xisserve-favorites.conf` keeps that order.

## Why a separate process

A real search-as-you-type popup with icon-grid/list results (and, for
the same reason, the calendar/audio/energy/notifications pages it also
hosts -- see `xisserve.h`'s "pages" section) is GTK-shaped UI work that
doesn't fit `xispanel`'s "no toolkit, plain Cairo" philosophy.
`xispanel`'s own `launcher` widget (`../xispanel/widgets/launcher.c`)
stays a simple pin-a-shortcut icon; `xisserve` is where full application
search (and every other page needing real list-widget UI) lives.

## Positioning

`xispanel`'s `xisserve` widget (`../xispanel/widgets/xisserve.c`)
invokes `xisserve` with its own on-screen anchor coordinates, panel
edge/output geometry, and theme (colors/font) as argv flags, not
embedding/reparenting -- reparenting would make `xispanel` an
XEmbed-style host for a second toolkit, real complexity for something
that's a floating popup on top of everything anyway, not literally
inside the panel bar. **See `PROTOCOL.md` for the exact flag set and the
singleton/toggle behavior xisserve implements.**

## Search plugins

Typing in the search box searches every installed app by name *and*
runs every enabled plugin against the same query -- a plugin is just a
function (see `xisserve.h`'s `SearchPluginFn`) that gets the query text
and can append its own results, each with its own icon, subtitle
("which plugin"), and click/Enter action. Plugin sources live under
`plugins/`:

- **terminal** (`plugins/terminal.c`) -- if the query's first word
  resolves via `$PATH`, offers "Executar: `<query>`", running it in the
  session's terminal (left open afterwards so a one-off command's output
  doesn't just flash and vanish).
- **globalmenu** (`plugins/globalmenu.c` + `plugins/dbusmenu.c`) -- finds
  the active window's exported application menu (same
  `_KDE_NET_WM_APPMENU_SERVICE_NAME`/`_OBJECT_PATH` mechanism
  `xispanel`'s own `globalmenu` widget uses) and matches every item's
  label against the query, across every submenu depth at once --
  Ubuntu Unity HUD-style ("export" finds Gimp's File > Export As...
  directly, no need to know which submenu it's under). Activating a
  result sends that item's own DBusMenu event, same as clicking it for
  real. Needs `libdbus-1-dev` at build time (falls back to a no-op stub
  otherwise, see the Makefile's `HAVE_DBUS` block) and a session bus at
  runtime.
- **recent** (`plugins/recent.c`) -- matches the query against the XDG
  "recent files" list (`recently-used.xbel`) by filename or full path,
  across every app, and opens a match with `xdg-open`.
- **kistory** (`plugins/kistory.c`) -- matches the query (3+ chars)
  against kistoryd's activity log (`../kistory/`, last
  `KISTORY search_days` days, default 30): files opened (only ones that
  still exist; opened with `xdg-open`) and window titles focused, newest
  first. A title whose window is still open ("· aberta") activates it;
  otherwise its program is started again. Reads the day files directly,
  cached in memory until one changes; `KISTORY search_max` (default 6)
  caps the results. Names longer than `KISTORY name_max` characters
  (default 48) lose their middle, keeping the start and the extension.
- **process** (`plugins/process.c`) -- if the query (2+ chars) names a
  running process owned by the current user, offers Finalizar (SIGTERM),
  Matar (SIGKILL), and Matar forcado/arvore (SIGKILL to the whole process
  group) as separate results.
- **calculator** (`plugins/calculator.c`) -- if the whole query parses as
  an arithmetic expression (+ - * / ^, `sqrt(...)`, parentheses), shows
  the result as one entry; clicking/Enter copies it to the clipboard
  instead of launching anything.
- **openwith** (`plugins/openwith.c`) -- if the whole query is the name of a
  file or folder, lists the programs associated with it, the same as
  kifiles' "Open With" (default program first, then the others registered
  for its content type), and opening a result runs that program on the
  item. The name is resolved with a few stats, not a search: the query as
  a path (`/abs`, `~/x`, `file://`, or relative to `$HOME`), then the bare
  name inside `$HOME` and the Desktop/Documents/Downloads/Music/Pictures/
  Videos folders, then an exact match on a recent file's name. `OPENWITH
  max_files` (default 3) caps how many items a name can resolve to and
  `OPENWITH max_apps` (default 6) how many programs are listed for each.

Any plugin can be disabled via `$XDG_CONFIG_HOME/xisserve.conf` (falls
back to `~/.config/xisserve.conf`), one line per plugin to turn off:

```
PLUGIN	terminal	no
```

(fields are tab-separated, matching `xisback.conf`'s own line shape).
Every plugin not mentioned stays enabled, so a fresh install needs no
config file at all. Reloaded on every open, so an edit takes effect on
the next toggle without restarting the daemon.

## Pages

Besides the launcher view, xisserve opens a specific page when given
that page's mode flag (see `PROTOCOL.md` for who passes what). Sources
live under `pages/`, one file per page, plugged in through a single
table in `xisserve.c`:

- **`--calendar`** (`pages/calendar.c` + `pages/clock.c`) -- tabs:
  Calendário (month view, local time, other zones, the day's events),
  Alarmes (one-time or per-weekday, with snooze), Cronômetro (with laps)
  and Temporizador (several countdowns at once). Opened by xispanel's
  `clock` widget.

  Alarms, timers and the stopwatch live in `ki-clock.conf` as absolute
  timestamps (format in `../shared/xis_clock.h`), so they keep counting
  with the page or xisserve closed. **kiconfd** rings them: it starts
  `xisserve --ring alarm|timer <id>` (`ring.c`), a popup that loops the
  freedesktop alarm sound (paplay/pw-play/ogg123/mpv, else the X bell)
  with Parar and Soneca / +1 min. The tabs warn when kiconfd isn't
  running. `CLOCK snooze_minutes` (10) and `CLOCK ring_minutes` (5) in
  `xisserve.conf`.
- **`--audio`** (`pages/audio.c` + `pages/pulse.c`) -- a mixer: the
  streams currently playing/recording with per-application level and
  mute, plus output and input devices with level, mute, default, and
  active. Opened by xispanel's `volume` widget.

  Making a device the default also **moves everything currently playing
  or recording onto it**. Setting the default alone only decides where
  *future* streams go -- PulseAudio and PipeWire deliberately leave
  running streams where they are -- so without the move, picking a new
  output appears to do nothing while the audio you can actually hear
  keeps coming out of the old device.
- **`--energy`** (`pages/energy.c` + `pages/power.c`) -- AC/battery
  status, other UPower devices' batteries, a screen brightness slider,
  and night light (shared schedule config with kiconf's Energia tab).
  Opened by xispanel's `energy` widget.
- **`--notifications`** (`pages/notifications.c`) -- the notification
  history: every held entry newest-first (app name, date/time, summary/
  body), each with its own "Remover" button plus a "Limpar tudo" for the
  whole list; entries still open keep their action buttons (and a click
  on the text runs the default action), like the toast. Opened by xispanel's `notif` widget on left click (right
  click still opens the same history inline as a panel menu).

  The ring buffer itself lives in xispanel's process, not here --
  xispanel is the `org.freedesktop.Notifications` DBus service itself
  (`notifd.c`), the only process a `Notify()` call ever reaches, so this
  page is a plain client of xispanel's control socket
  (`GET_NOTIFICATIONS`/`DELETE_NOTIFICATION`/`CLEAR_NOTIFICATIONS`, see
  `../xispanel/PROTOCOL.md`) rather than a second notification store.
  Running jobs (file copies) show above the history with progress and
  pause/cancel buttons (`GET_JOBS`/`JOB_ACTION`).
- **`--network`** (`pages/network.c`) -- device status (wifi/ethernet,
  up/down) plus a wifi scan/connect list, driven by `nmcli -t` rather
  than a linked libnm/D-Bus client. Opened by xispanel's `network`
  widget.
- **`--storage`** (`pages/storage.c`) -- removable block devices (USB
  sticks, SD cards, external drives) with mount/unmount/eject, driven by
  `lsblk -P` for listing and `udisksctl` for the actual actions (through
  udisks2's polkit rules, so no setuid helper of our own). Opened by
  xispanel's `storage` widget.
- **`--xisguard`** (`pages/xisguard.c`) -- which programs are using what
  (xisguard's `LIST_ACTIVE`), with a "Remover acesso" button per program
  and action (a permanent DENY rule). Opened by xispanel's `xisguard`
  widget.
- **`--clipboard`** (`pages/clipboard.c`) -- kimemoryd's clipboard
  history (search, filter by the target window's app/window/document,
  paste, copy, favourite, remove), as a client of its control socket.
  Meant for a hotkey: `xisserve --clipboard [--for-active]` opens in the
  corner of the window that was active, and Enter pastes into it.

Pages of programs outside kidesktop-core are installed as modules
instead (`<flag>.so`, built against `xisserve_page.h`, loaded only when
first opened) -- see `PROTOCOL.md`'s "Page modules".

## `--menu`: the decoration's application menu

`appmenu.c` is a mode rather than a page: no launcher window, no
singleton lock, no control socket. `xisserve --menu <window> <x> <y>`
pops that window's exported application menu (File/Edit/View...) as a
real cascading GTK menu at those root coordinates, sends a DBusMenu
`Event` for whatever is chosen, and exits when the menu goes away.

It exists so a window manager can put an application-menu button in its
decoration without becoming a DBus client: [kiwm](../kiwm)'s `appmenu`
titlebar element draws the button, checks only that the window carries
the `_KDE_NET_WM_APPMENU_*` properties, and runs `appmenu_command=`
(`xisserve --menu %w %x %y`) on a click. Bus round-trips in a
compositing WM's own process are exactly what that avoids -- see
`PROTOCOL.md` for the full contract.

The whole tree comes back in one `GetLayout(0, -1)`, the same call the
`globalmenu` search plugin makes, so submenus are populated before they
open. An application that only fills a submenu on `AboutToShow` would
show it empty; nothing tested does, and neither this nor xispanel's own
cascading menus send that call yet.

## Keeping the window open (the pin)

Every view shares one header strip, and the pin toggle in its top-right
corner is the whole mechanism -- there is no per-page copy. Unpressed
(outline pin, the default) xisserve behaves as a popup: it holds an
input grab and the first click anywhere else dismisses it. Pressed
(filled, upright pin), it drops the grab, stops auto-dismissing, and
stays put while other applications are used normally; pressing it again
closes the window outright rather than returning to popup mode. The
button is icon-only, with the action in its tooltip/accessible name.
Every close resets the toggle, so each open starts as a plain popup
again.

Staying on top is done with standard EWMH rather than by re-raising over
everyone: while pinned the window is handed to the window manager as a
real `_NET_WM_WINDOW_TYPE_DOCK` (plus `_NET_WM_STATE_ABOVE` and
skip-taskbar/skip-pager), which is the same mechanism that keeps
xispanel's panel -- and plasmashell's panel and kickoff under kwin --
above ordinary windows. That handover is why the window is
override-redirect only when *not* pinned: a WM cannot layer a window it
does not manage, and kiwm for one skips override-redirect windows
outright (`client.c`'s `manage()`), so an unmanaged pinned window gets
covered as soon as anything else is restacked.

### Audio: no libpulse/libpipewire dependency

`pages/pulse.c` shells out to `pactl` rather than linking a sound
server's client library -- the same call `xispanel/pulse.c` already
made. `pactl` ships with `pulseaudio-utils` and is also provided by
`pipewire-pulse`, so one code path covers both; there is nothing to
detect at build time and nothing to `ifdef`. libpulse is built around a
persistent async connection with its own callback mainloop rather than
one-shot calls, so linking it would mean folding part of that mainloop
into GTK's for no gain here.

With `pactl` missing, or present with no server answering, the page
shows an explanatory placeholder and everything else keeps working.

**ALSA-only systems** land on that placeholder, and are told why. It
isn't an oversight: without a sound server there are no per-application
streams to mix at all (that concept is exactly what a sound server
adds), and ALSA's "default device" is a config-file matter rather than
something switchable at runtime -- so the mixer, the default switching,
and the enable/disable controls all have nothing to act on. A limited
`amixer`-based fallback (card list + master/capture level and mute)
would be possible, but it would cover only the parts this page is least
about, for a niche that keeps shrinking as distributions default to
PipeWire.

Per-page settings live in the same `xisserve.conf`, under the page's own
section:

```
AUDIO	scroll_step	5
```

`scroll_step` is how many percent one scroll notch (and one arrow-key
press) moves a volume slider. Default 5.

## Icons

Both app icons (`.desktop` `Icon=`, resolved via `GtkIconTheme` for a
themed name or loaded directly for an absolute path) and a plugin's own
per-result icon are resolved through `xisserve_resolve_icon()`
(`icons.c`), cached process-wide by icon spec so repeat lookups
(every rescan, every keystroke) are cheap.

Resolving is also, by a wide margin, the most expensive thing xisserve
does: on a desktop with ~550 apps it measures 570-950 ms, against 7 ms
to start GTK, 2 ms to read every `.desktop` file, and 7 ms to build the
whole `--applications` menu. So nothing resolves an icon while scanning
or while loading the apps cache -- only the `Icon=` spec is kept. A view
goes on screen with whatever is already cached and hands the rest to an
`XisserveIconJob`, which resolves a few milliseconds' worth per idle so
the icons appear in place over the next frames. Both the launcher's
results list and the `--applications` menu use that same job rather than
each inventing its own lazy scheme. Opening the launcher went from
~700 ms to 115 ms this way, and the `--applications` menu -- a fresh
process every time, so always resolving from cold -- from ~650 ms to
58 ms.

Icons that are expensive to make -- SVGs, and PNGs bigger than the size
they're drawn at -- are also kept shrunk on disk, in the same
`$XDG_CACHE_HOME/xispanel/icons/` cache xispanel uses
(`shared/xis_icon_cache.c`). With it warm, a fresh `--applications`
process reads small PNGs instead of rendering SVGs, never loads librsvg,
and uses about a third of the private memory (~8 MB instead of ~24 MB
with the menu open). Entries follow the source file's mtime and size;
deleting the directory is always safe.

## Matching the system theme

Unlike a bare standalone GTK2 process, xisserve never has to guess at the
system theme itself: every invocation already carries `--bg`/`--fg`/
`--font`/`--font-size` straight from the invoking panel's own resolved
theme (see `PROTOCOL.md`), applied in `apply_theme()`. A page that wants
finer control than the shared window-level colors gives it (per-row
colors, say) reads them back via `xisserve_get_fg_rgba()`/
`xisserve_get_bg_rgba()` (`xisserve.h`) rather than trusting GTK2's own
theme.

## Building

```
make
./xisserve
```

Needs `gtk+-2.0` and `x11` (`pkg-config --exists gtk+-2.0 x11`).
`libdbus-1-dev` is optional (see "Search plugins" above).
