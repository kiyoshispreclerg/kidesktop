# xisserve launch contract

This is the contract `xispanel`'s `xisserve` widget
(`../xispanel/widgets/xisserve.c`) already implements and relies on.
Read this before writing any real UI code here -- it's the one thing a
future xisserve session must not silently drift away from, since the
widget side is already shipped and won't be revisited just because
xisserve's own argument parsing changes shape.

## How xispanel invokes xisserve

On every click of the `xisserve` widget -- and of any other widget that
opens xisserve anchored to itself, see `--calendar` below -- xispanel runs
(detached and reparented away from the panel entirely, see
`shared/xis_spawn.h`; `cmd=` config key overrides the binary name/path,
default `xisserve` resolved through `$PATH`):

```
xisserve --anchor-x=<px> --anchor-y=<px> --anchor-w=<px> --anchor-h=<px> \
         --edge=top|bottom|left|right \
         --output-x=<px> --output-y=<px> --output-w=<px> --output-h=<px> \
         --bg=#RRGGBBAA --fg=#RRGGBBAA \
         --font=<family name> --font-size=<px> --font-weight=<100-1000> \
         --title-shadow=#RRGGBBAA|none --title-shadow-offset=<dx,dy> \
         --title-outline=#RRGGBBAA|none --title-outline-width=<px> \
         [--power-buttons=icons|text] --watch-pid=<pid>
```

All coordinates are root-window pixels (not relative to the panel or to
any output). All flags are always present, in this order, every time --
no flag is ever omitted, so a simple positional or `getopt_long` parser
is enough; nothing needs `--flag=value` split-on-`=` beyond what
`getopt_long` already gives you.

- `--anchor-x/-y/-w/-h`: the exact on-screen rectangle of the panel
  button that was clicked. Position xisserve's window glued to the
  panel's outer edge, aligned to this rectangle's leading edge -- the
  same convention `xispanel`'s own tooltips and context menus already
  use (see `xispanel/menu.c`'s `panel_menu_open_tree_lazy()`): open below
  the anchor when `--edge=top`, above it when `--edge=bottom`, to the
  right when `--edge=left`, to the left when `--edge=right`.
- `--output-x/-y/-w/-h`: the geometry of the RandR output the panel
  lives on. Clamp xisserve's window to stay fully inside this rectangle
  (same "never render off the actual screen" rule the menu/tooltip code
  applies) -- relevant on multi-monitor setups where the anchor sits
  near an output's edge.
- `--bg`/`--fg`: the owning panel's own theme colors, `#RRGGBBAA` hex
  (alpha included, always 9 characters). Use these for xisserve's
  window background/text instead of (or blended with) GTK2's own theme,
  so the popup doesn't look like a foreign app dropped on top of the
  panel. Exactly matching plasmashell/kickoff's chrome isn't the goal --
  just not clashing.
- `--font`/`--font-size`: the UI font from xispanel's own config
  (`THEME`'s `font=`, or Fontconfig's default when unset) and the panel's
  resolved text size in pixels. `--font` is a bare family name
  (e.g. `Comic Relief`), never pre-quoted -- your argv parser gets it
  as one whole string already, no shell-unescaping needed on your end.
- `--font-weight`/`--title-shadow`/`--title-shadow-offset`/
  `--title-outline`/`--title-outline-width`: the theme's text look
  (`font_weight=`/`title_shadow=`/`title_outline=` in the theme's
  `colors` file, the same keys kiwm's titlebar reads), so the popup's
  header matches the panel's text. Weight is a PangoWeight number
  (400 = normal, 700 = bold); shadow/outline are `#RRGGBBAA` or
  `none` for no effect; the offset is `dx,dy` in pixels (the theme
  file's `dx dy` with a comma, so no shell quoting is needed). Always
  present from xispanel, `none` included, so a retheme clears a
  previous panel's effect; a caller that omits them gets plain text.
- `--power-buttons=icons|text`: how the launcher footer's
  power/session buttons look -- icon-only grouped at the right end
  (`icons`, the default), or text labels expanding across the full
  width (`text`). Only the `xisserve` widget passes it (its
  `power_buttons=` config key, set in kiconf); widgets opening a page
  omit it, and an invocation that omits it leaves the running
  daemon's current mode alone instead of resetting it. Carried over
  the control socket as `"power_buttons"` like the theme fields, so
  changing the option and reopening the launcher switches live.
- `--watch-pid`: the PID of the xispanel process that opened this popup.
  Close (exit) when that process is gone -- the popup belongs to a panel
  and must not outlive it as an orphan window. It is passed explicitly
  because xisserve cannot infer it: the launch path deliberately makes
  xisserve nobody's child (double fork, own systemd scope), so its
  `getppid()` is init/systemd, not xispanel. A xisserve started without
  this flag -- by hand, or from a WM keybinding -- simply watches
  nothing, which is the right answer there.

A mode flag may follow the ones above, selecting which page/tab xisserve
opens instead of its default launcher view. An xisserve that doesn't know
a flag must ignore it and open normally rather than fail to start -- the
widget side ships before the page does, every time. (This is enforced in
`parse_argv()` via `opterr = 0` plus an ignore-by-default switch.
`--notifications`, `--network`, `--storage` and `--clipboard` are all
implemented pages now, see below.)

- `--calendar`: passed by xispanel's `clock` widget when its clock is
  clicked, anchored to the clock's own rectangle. Opens a navigable
  GtkCalendar (month view, current month, today highlighted, prev/next
  month and direct year entry built into the widget itself) instead of
  the launcher's search/list view. Implemented as its own window size
  (no forced minimum -- the popup shrinks to the calendar's own natural
  size) and its own reposition pass, so it still clamps fully inside
  `--output-*` on outputs much smaller than the launcher's own fixed
  size. A second invocation toggles/repositions/retheme exactly like the
  launcher view (see "Singleton / toggle behavior" below) -- and since
  the toggle is per mode, asking for the calendar while the launcher (or
  any other page) is open switches to it right there rather than closing
  what's up.

- `--audio`: passed by xispanel's `volume` widget on left click,
  anchored to the volume icon. Shows the streams currently playing or
  recording (each with its own level and mute -- the per-application
  mixer view plasmashell's volume applet has) plus the output and input
  devices, each with level, mute, which one is default, and whether it's
  active. xispanel's own volume widget deliberately covers none of that:
  it only touches `@DEFAULT_SINK@` (scroll = level, middle click =
  mute), and its `cmd_edit=` still shells out to a full mixer on right
  click.

  State comes from `pactl`, not a linked libpulse/libpipewire -- so one
  code path covers PulseAudio and PipeWire, with no build-time
  dependency and nothing to ifdef (see `pages/pulse.h`). With no sound
  server answering, the page renders an explanatory placeholder rather
  than failing: xisserve still starts and every other view keeps
  working. ALSA-only systems land there too, and are told why -- bare
  ALSA has no per-application streams at all, that concept being
  precisely what a sound server introduces.
- `--energy`: AC/battery status, other UPower devices' batteries
  (wireless mouse/keyboard, etc.), a screen brightness slider, and night
  light (checkbox + color-temperature slider). State comes from `upower`,
  `brightnessctl` and `xsct` (https://github.com/faf0/sct), each shelled
  out to rather than linked -- see `pages/power.h`. Each section only
  shows when its own tool is available, so a system missing one of the
  three still gets a useful page for the other two.

  Night light's checkbox switches between "kiconfd applies it on the
  schedule set in kiconf's Energia tab" and manual: unchecked, dragging
  the slider calls `xsct` directly and immediately, and also saves the
  temperature into `kiconfd-nightlight.conf`'s `temp` field -- kiconfd
  reapplies that same value at the start of the next session (gamma
  doesn't survive a logout/login any more than xrandr's layout does), so
  whichever tint was last set here is what a fresh session comes up
  with. Both this page and kiconf write the same `kiconfd-nightlight.conf`;
  kiconfd is the only one that reads the schedule (start/end) out of it
  -- see kiconfd.c's own doc comment.
- `--notifications`: passed by xispanel's `notif` widget on left click,
  anchored to the bell icon. Shows the notification history: every held
  entry newest-first (app name, date/time, summary/body), each with its
  own "Remover" button plus a "Limpar tudo" (with a Yes/No confirmation)
  for the whole list. An entry the sender still considers open (its toast
  timed out but it had actions) keeps its action buttons, and a click on
  its text runs `"default"` -- both through `INVOKE_NOTIFICATION_ACTION`,
  after which the popup hides. **Implemented in `pages/notifications.c`.**

  Storage stays where it already was: xispanel is the
  `org.freedesktop.Notifications` DBus service itself (`notifd.c`'s ring
  buffer), so it's the only process a `Notify()` call ever reaches -- an
  independent DBus listener on the xisserve side would see nothing, since
  the spec has exactly one owner of that well-known name and nothing to
  poll from a non-owner. So this page is a plain client of xispanel's
  existing control socket (`$XDG_RUNTIME_DIR/xispanel-ctl.sock`, see
  `../xispanel/PROTOCOL.md`): `GET_NOTIFICATIONS` on every show/poll,
  `DELETE_NOTIFICATION`/`CLEAR_NOTIFICATIONS` from the per-row/"Limpar
  tudo" buttons -- xispanel grew those three commands for exactly this.
  Running jobs (file copies reported over `org.kde.JobViewServerV2`) get
  an "Em andamento" section above the history, from `GET_JOBS` (every
  500 ms while there are any, 2 s otherwise) with pause/cancel through
  `JOB_ACTION`; a job ending refreshes the history at once, since its
  "Concluído" lands there.
  The widget's right click still opens the same history inline as a
  panel menu too, which needs no second process at all.
- `--network`: passed by xispanel's `network` widget on left click,
  anchored to the network icon. Shows device status (wifi/ethernet,
  up/down) plus a wifi scan/connect list. **Implemented in
  `pages/network.c`**, driven by `nmcli -t` (shelled out to, same as
  `pages/pulse.c`/`pages/power.c`) rather than a linked libnm/D-Bus
  client. The widget itself covers none of this -- it only shows the
  current connection's icon/tooltip and relies on NetworkManager's own
  DBus notifications for connect/disconnect toasts.
- `--xisguard`: passed by xispanel's `xisguard` widget on left click.
  Programs that reported using protected things lately (the guard's
  `LIST_ACTIVE`, memory only), grouped by program, with a "Remover acesso"
  button per action (`REVOKE_ACCESS`: a permanent DENY rule placed first)
  and the guard's ignored programs dimmed at the end. **Implemented in
  `pages/xisguard.c`**, a client of xisguard's control socket.
- `--storage`: passed by xispanel's `storage` widget on left click,
  anchored to the storage icon. Shows removable block devices (USB
  sticks, SD cards, external drives) with mount/unmount/eject.
  **Implemented in `pages/storage.c`**, using `lsblk -P` for listing and
  `udisksctl` for the actual mount/unmount/power-off (through udisks2's
  own polkit rules, so no setuid helper is needed). Hotplug/mount toasts
  are a separate mechanism (`xispanel/storage_events.c`, polling
  `lsblk`), not this page's job.

- `--clipboard [--for-active | --for-window=<id>] [--filter=<f>]`: kimemoryd's clipboard
  history (`../kimemory/`). **Implemented in `pages/clipboard.c`**, a
  client of kimemoryd's control socket
  (`$XDG_RUNTIME_DIR/kimemory-ctl.<display>.sock`); with no kimemoryd
  running the page just says so. Not passed by any panel widget yet:
  meant for an xiskeys binding, and works with or without the anchor
  flags above.

  The **target window** is `--for-window=<id>`, else whatever was active
  when xisserve was invoked (read before the popup can take focus, and
  never another xisserve page). `--for-active`/`--for-window` open the
  page **for that window**: only items copied from or pasted into it,
  with Janela/Documento/App tabs (no "Tudo"; "Documento" only when its
  title names one), starting on its program. Plain `--clipboard` (the
  panel widget, a plain hotkey) has no tabs at all: the whole history
  and the search entry. The target is still where Enter pastes, either
  way. Without anchor flags the popup is placed in the target's
  top-right corner, clamped to the target's monitor (centered on the
  active monitor when there is no target). Both fields travel in the
  control-socket JSON as `target_window` (a decimal string) and
  `target_filter`, optional so older callers are unaffected.
  `--filter=window|doc|app|auto` picks the starting tab instead
  (`target_scope` in the JSON); `auto` takes the first one with items
  for the target -- the window itself, then its document, then its
  program (whose list may then be empty; "all" is never picked for a
  window). kiwm's `clipboard` titlebar button uses
  `--for-window=%w --filter=auto` anchored under the button
  (`--anchor-*` without `--output-*`: the output is then the monitor
  under the anchor point, not the 1920x1080 default).

  Enter/double click pastes: kimemoryd puts the item back on the
  clipboard (and, as its owner, records the target as the paste
  destination), the popup closes, and once the target has focus again
  it gets Ctrl+V through XTest -- Ctrl+Shift+V for terminals that paste
  that way, nothing for xterm/urxvt, whose keyboard paste isn't
  CLIPBOARD. Shift+Enter only copies; Escape closes, handing focus back
  to the target if nothing else took it. Ctrl+D (un)favourites, Delete
  (with an empty search) removes; the same actions are on the right
  click menu, plus "Limpar" for everything but favourites.
  `xisserve.conf`: `CLIPBOARD\tautopaste\t0` leaves the Ctrl+V to the
  user, `CLIPBOARD\tmax_items\t<n>` caps the list (default 200). The
  XTest paste needs xisguard's `INPUT_INJECT` for xisserve.

## `--menu`: an application menu popup for a window manager

`--menu` is the one mode that is **not** part of the xispanel contract
above and **not** subject to the singleton behavior below. It exists for
a window manager that wants an application-menu button in its decoration
without becoming a DBus client itself -- kiwm's `appmenu` titlebar
element does exactly that, running `kiwm.conf`'s `appmenu_command=` on
each click:

```
xisserve --menu <window> <x> <y>
xisserve --menu --window=<id> --menu-x=<px> --menu-y=<px>
```

Both spellings are accepted (and can be mixed; a flag wins over the
positional in its slot). `<window>` is an X window id, decimal or
`0x`-prefixed -- `0`, or no window at all, means whatever
`_NET_ACTIVE_WINDOW` points at, since a decoration click doesn't
necessarily make that window active first. `<x>`/`<y>` are root
coordinates for the menu's top-left corner; GTK still keeps the menu on
screen if that would run it off an edge.

xisserve reads `_KDE_NET_WM_APPMENU_SERVICE_NAME`/`_OBJECT_PATH` off the
window (the same pair the `globalmenu` search plugin reads off the active
one), fetches the whole tree with one DBusMenu `GetLayout(0, -1)`, pops
it as a real cascading GTK menu, and exits when the menu is dismissed or
an item is chosen -- an activation goes back to the application as a
DBusMenu `Event`, exactly as choosing it in the app's own menu bar would.
The process lives for as long as the menu is on screen and no longer.

It deliberately takes **no** singleton lock and opens no control socket:
a menu popup is per-click and transient, and relaying it into a running
launcher would leave that instance's window fighting for the position and
the input grab. Exit status is non-zero (with a message on stderr) when
the window exports no menu or the menu comes back empty -- kiwm hides the
button for such windows anyway, so this is the belt to that suspenders.

## `--applications`: a cascading menu of every installed app

`--applications` is, like `--menu`, **not** part of the xispanel contract
above and **not** subject to the singleton behavior below. It exists to be
bound as an xisback click or scroll action (see xisback's `PROTOCOL.md`,
"Click and scroll actions"), so right-clicking bare desktop space can pop
an "Applications" list the way Plasma/kickoff-style shells do:

```
xisserve --applications [<x> <y>]
xisserve --applications --apps-x=<px> --apps-y=<px>
```

Both spellings are accepted (and can be mixed; a flag wins over the
positional in its slot), same as `--menu`'s `<window> <x> <y>`. When
neither a flag nor a positional argument gives `<x>`/`<y>`, they default
to the `XISBACK_CLICK_X`/`XISBACK_CLICK_Y` environment variables xisback's
`run_action()` sets on the child it execs -- so `xisback --on-right-click
'xisserve --applications'` needs no argument wiring at all, the popup just
appears where the click landed.

Every `.desktop` file xisserve would otherwise list in its own launcher
window is scanned fresh (independent of any running launcher instance),
bucketed into the same freedesktop categories the launcher's category
pane uses, and shown as a real cascading GTK menu: top level one item per
category in use, each opening a submenu of that category's apps
(alphabetical, with icons). Choosing an app launches it exactly like
clicking it in the launcher would; dismissing the menu (Escape, a click
outside) exits with no side effect. Like `--menu`, it takes no singleton
lock and opens no control socket -- one process per popup, living only as
long as the menu is on screen.

## `--question`: a Zenity-style question popup

`--question` is, like `--menu`, **not** part of the xispanel contract
above and **not** subject to the singleton behavior below -- any number
of `--question` instances can be up at once, each its own process:

```
xisserve --question --text=<pergunta> --button=<rotulo>:<valor> [--button=<rotulo>:<valor> ...] [--title=<nome>]
```

`--text` is the question shown in the popup; `--title` sets the window
title (default `xisserve`); each `--button` (1-8 of
them, repeatable) adds one plain GTK2 button labeled `<rotulo>` that
closes the dialog and answers with the int `<valor>` -- split on the
*last* `:` in the argument, so a label is free to contain its own colons.
Example:

```
xisserve --question --text="Fechar sem salvar?" --button="Cancelar:0" --button="Fechar:1"
```

The chosen value is printed to stdout and also used as the process exit
code (low byte only -- an answer outside 0-255 still prints correctly on
stdout, but a caller reading only the exit status needs to keep its
values in that range). Dismissing the dialog with no button clicked (the
WM's close button, or Escape) exits 1 with no stdout; a usage error
(missing `--text` or no `--button`) exits 2.

It takes no singleton lock and opens no control socket, the same
reasoning as `--menu`: a question is a one-shot, per-call thing, and
relaying it into an already-running instance would mean fighting that
instance's window for the position and the input grab -- worse, here it
would also make two unrelated callers' questions collide into one popup.
The dialog carries no `--bg`/`--fg`/`--font` theming either; it's a plain
GTK2 window matching whatever GTK2 theme is already active on the
session.

## `--keyboard`: an on-screen QWERTY keyboard

```
xisserve --keyboard
xisserve --keyboard --output-x=<px> --output-y=<px> --output-w=<px> --output-h=<px>
```

Also outside the xispanel contract and the launcher's own singleton
below, but not a one-shot popup either: it opens a mouse-driven on-screen
keyboard docked to the bottom of the given output rectangle and stays up
until closed. `--output-*` is normally left out entirely -- unlike the
launcher's other pages, nothing anchors `--keyboard` to a specific panel
button, so on a multi-monitor session it instead looks up which RandR
monitor the currently focused window (falling back to the pointer) is
actually on and docks there, rather than trusting parse_argv()'s
"0,0,1920,1080" fallback default and risking landing on a screen the
user isn't even looking at -- this detection runs unconditionally and
overrides whatever `--output-*` gave (or defaulted to); an explicit
`--output-*` only actually takes effect if the lookup itself fails (no
RandR, nothing focused and no pointer either, ...).
Every key is a real button; clicking one synthesizes the actual keycode
via XTest, so whatever window currently has input focus receives it --
this window itself never takes focus (`WM_HINTS` input=False) and is
never a click-to-focus target, the same contract xispanel's own dock
windows use. Shift/Ctrl/Alt/Super are one-shot latches (click one, click
a key, the chord fires and every latch clears); Caps Lock is a real
toggle of the server's own lock state, reflected in a lamp alongside Num
Lock/Scroll Lock.

The board itself is swappable, Android-keyboard-style: a "Layout" key
cycles through every registered layout (QWERTY, QWERTY ABNT2 with a Ç
key, and an Emoji grid ship today), each one just a data table in
keyboard.c -- adding one (AZERTY, a 12-key kana board, a math-symbol
board, ...) needs no change anywhere else in the file. A layout entry
that needs a character the loaded X keymap has no key for at all (ABNT2's
Ç, every emoji) gets it by briefly remapping one otherwise-unused keycode
to that exact Unicode codepoint and sending that -- the same trick
`xdotool type` uses, since core X11/XTest has no "just send this
codepoint" call.

It keeps a *small* singleton of its own, entirely separate from the
launcher's (`$XDG_RUNTIME_DIR/xisserve-keyboard.lock`, not
`xisserve.lock`): the first invocation opens the keyboard and blocks
until it's closed (its own close button, or `SIGTERM`); a second
invocation while one is already up reads that instance's PID from the
lock file and signals it instead of opening a second keyboard -- run the
same command again to toggle it off, which is what a hotkey binding
wants. See keyboard.c.

## `--session`: a "what do you want to do" picker

```
xisserve --session
```

Also outside the xispanel contract and the launcher's own singleton, and
a one-shot popup like `--menu`/`--question` rather than something that
stays up (like `--keyboard`). It shows a small always-on-top window,
centered on whichever RandR monitor the focused window (falling back to
the pointer) is actually on -- the same lookup `--keyboard` uses to dock
itself, see that section above -- with one button per power action the
launcher's own footer already offers: Desligar, Reiniciar, Suspender,
Sair, Trocar usuario (only shown if `dm-tool` is installed), Bloquear
tela. Clicking one shows the exact same Yes/No confirmation the footer
button does and, on Yes, runs the exact same command -- both draw from
one shared table (see xisserve.h's `xisserve_power_action_*` functions)
so there is exactly one place each command lives. Escape, its own "X" or
"Cancelar" button, or the WM's close button dismiss it with no action
taken and no side effect; picking "No" on a confirmation leaves the
picker open so another action can still be chosen.

Meant to be what a power/session hotkey calls instead of the raw command
directly -- xiskeys' shipped defaults point `Ctrl+Alt+Delete`,
`Ctrl+Alt+End`, `XF86Sleep`, `Meta+Shift+L` and `Meta+Shift+U` at
`xisserve --session` rather than each running its own
`systemctl reboot`/`poweroff`/`suspend`/logout/switch-user command
straight away, so a stray tap always asks first through one shared
picker.

## Page modules: installable pages

Pages outside kidesktop-core (kiremote, third-party apps) ship as a
shared object named after their mode flag -- `kiremote.so` answers
`xisserve --kiremote`. Directories, first match wins:

1. `$XISSERVE_PAGE_PATH` (colon-separated; for testing from a build tree)
2. `~/.local/lib/xisserve/pages`
3. `$(LIBDIR)/xisserve/pages` (`/usr/local/lib/xisserve/pages` by default)

A built-in page always wins over a module of the same name, and a name
that is already a flag (`menu`, `session`, ...) or isn't `[a-z0-9-]`,
up to 31 characters, is ignored. xisserve only lists these directories
at startup; a module is `dlopen()`ed the first time its page opens, and
a running daemon asked for an unknown flag rescans them, so installing
a module needs no restart. Module pages share the pages singleton like
the built-in ones.

A module includes `xisserve_page.h` (installed to
`$(PREFIX)/include/xisserve/`), builds with `-fPIC -shared` against
`gtk+-2.0`, and exports `xisserve_page_entry()` returning a static
`XisservePageModule` with `abi = XISSERVE_PAGE_ABI`. It may call the
functions that header declares (exported by the binary through
`pages-api.sym`) and nothing else of xisserve's. A module that fails to
load, or was built for another ABI, opens as a page saying why.

```c
#include <xisserve/xisserve_page.h>

static GtkWidget *build(void) { return gtk_label_new("..."); }

static const XisservePageModule mod = {
    .abi = XISSERVE_PAGE_ABI, .title = "Remoto", .gettext_domain = "kiremote",
    .min_width = 380, .min_height = 480, .build = build,
};
const XisservePageModule *xisserve_page_entry(void) { return &mod; }
```

## Singleton / toggle behavior (xisserve's own responsibility)

xispanel does **not** track whether xisserve is already running, hold a
PID, or speak to any control socket -- it fires the exact command above,
unconditionally, on every single click, the same way clicking a taskbar
icon for a possibly-already-open app works. This means:

- xisserve **must** be a singleton, using the same `flock` pattern
  `xisback`/`xisguard` already use -- a second invocation asking for the
  same kind (see below) while one is already running must not open a
  second window.
- **Two singletons, not one:** the default launcher view (no mode flag,
  or any flag this table doesn't list as a page) has its own lock/socket
  (`$XDG_RUNTIME_DIR/xisserve-launcher.lock`/`.sock`), separate from
  every page's (`--audio`, `--calendar`, ... -- these all still share one
  lock/socket, `$XDG_RUNTIME_DIR/xisserve.lock`/`.sock`, unchanged from
  before this split). Same trick `--keyboard` already uses for its own
  separate singleton (`xisserve-keyboard.lock`, see above) applied one
  level up: launcher and pages are different tools used for different
  things (a quick app search vs. a panel widget's popup), so opening one
  no longer closes or replaces the other -- both can be up on screen at
  once, in two separate windows. A page opening while another page is
  already up still behaves exactly as below (same window, swapped
  content); it's specifically the launcher that got its own window.
- A second invocation of the **same kind** should be treated as
  "reposition + retheme using the new argv, then toggle visibility" --
  i.e. if that kind's window is currently hidden, show it (repositioned/
  rethemed per the new anchor); if it's currently shown, hide it. This
  gives the widget click a natural open/close toggle for free, without
  xispanel needing to know xisserve's visibility state at all.
- Within the pages singleton, the toggle is per *mode*, not per window: a
  second invocation asking for a **different** page than the one on
  screen (`--audio` while `--calendar` is up, say) switches to it **in
  the same window**, which stays mapped the whole time -- only its
  content and geometry change, the same smooth resize a page-to-page
  switch already gets. Only asking again for the mode already showing
  closes it. Two panel widgets are two different buttons, and making the
  user dismiss one popup before the other button would do anything cost
  a click for nothing -- see xisserve.c's `toggle_visibility()`. (The
  launcher singleton never sees this branch at all: it only ever
  receives launcher-mode requests, since anything else is routed to the
  pages singleton's socket instead.)
- While a popup is up xisserve holds an input grab, so the click that
  dismisses it never reaches the panel. If that click landed on a panel
  (an EWMH `_NET_WM_WINDOW_TYPE_DOCK` window, which is what xispanel
  marks its panels as) xisserve drops the grab and re-delivers the click
  with XTest once the user's button is back up, so the widget under the
  pointer sees a normal click and does whatever it does -- which, with
  the per-mode toggle above, is what makes switching popups a single
  click *and* keeps it one continuous window the whole time: the popup
  is deliberately left mapped and showing its current page/content
  through the whole replay, and it's the widget's own resulting request
  that decides its fate (same page = close, different page = swap in
  place) exactly like any other second invocation. Widgets need no code
  for this and can't tell such a click apart from any other. If the
  click misses every xisserve-spawning widget (a panel button that
  doesn't open xisserve, or blank panel space), a short fallback timer
  closes the now-ownerless popup instead of leaving it stuck open. A
  click on anything that isn't a dock stays swallowed, as before, and
  closes immediately -- no grab-drop, no replay.
- The simplest way to hand the new argv to an already-running instance:
  have the second invocation connect to a small control socket the first
  instance opened (line-JSON, same shape as `xisguard-ctl`/
  `xisback`'s control sockets elsewhere in this repo) and send the parsed
  flags across, then exit immediately itself. Not mandated by this
  contract -- any mechanism that achieves the same observable behavior
  (second click while open = closes; second click while closed = opens
  at the new position) is fine.

## Out of scope for this contract

- No environment variables are used for any of this -- argv only (an
  earlier design considered envvars for position/theme, but argv keeps
  a `ps`/`ps -ef` listing self-documenting and matches the precedent
  already set for `launcher`'s `cmd=`/`folder`'s open-terminal actions
  in xispanel, which all shell out with the relevant values inline
  rather than through the environment).
- Matching KDE Plasma's actual color *scheme* (not just the panel's own
  bg/fg) in GTK2 -- see `README.md`'s "Matching the system theme" for
  what theming xisserve does apply.
