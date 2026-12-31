# xisback protocol

One daemon per session, listening on a Unix socket:

```
$XDG_RUNTIME_DIR/xisback.sock   (fallback: /tmp/xisback.sock)
```

Single-instance coordination via flock on `$XDG_RUNTIME_DIR/xisback.lock`.
No need to probe whether the daemon is already running: just try to connect
to the socket. If the connection fails, start `xisback` (with no arguments
it comes up as an empty daemon waiting for commands) and retry with a short
backoff (the binary itself already does this when invoked from the command
line).

## Format

Each command is **one connection**: connect, write a line terminated with
`\n`, `shutdown(SHUT_WR)` (or just close after writing), read the response
until EOF, close. Fields are separated by `\t` (tab).

### Commands

```
SET\t<output>\t<desktop>\t<mode>\t<interval>\t<shuffle>\t<fade_ms>\t<path>\t<color>\n
CLEAR\t<output>\t<desktop>\n
CLEARALL\n
LIST\n
NEXT\t<output>\t<desktop>\n
ACTIONS\n
SETACTIONS\t<left>\t<right>\t<middle>\t<double>\t<scroll_up>\t<scroll_down>\n
LAZY\n
SETLAZY\t<0|1>\n
PING\n
QUIT\n
```

- `<output>`: `*` (spans the whole virtual screen), the name of an xrandr
  output (e.g. `HDMI-1`, `DP-1`) or a stable `edid:...` id. One that isn't
  connected is drawn on another screen or not at all, see "Screens that
  don't match" below.
- `<desktop>`: `*` (sticky, shown on every virtual desktop) or a 0-based
  integer (KWin/NETWM desktop index).
- `<mode>`: `fill` (fills the window, cropping the excess, keeps aspect
  ratio) or `stretch` (stretches without keeping aspect ratio).
- `<interval>`: seconds between slideshow switches. Only matters when
  `<path>` is a folder with more than one image; ignored for a single file.
- `<shuffle>`: `0` (alphabetical order, default) or `1` (random order,
  reshuffled every time it completes a full pass through the folder). Only
  matters for slideshows.
- `<fade_ms>`: crossfade duration on image switch, in milliseconds, from `0`
  (instant swap) to `5000` (5s). Out-of-range values are clamped by the
  daemon. See "Crossfade" below for how it's implemented.
- `<path>`: path to an image file, or to a folder (in which case every file
  with an image extension inside it becomes a slide, in alphabetical or
  random order per `<shuffle>`). May be empty for a solid-color layer with
  no image at all.
- `<color>` (optional, may be omitted entirely for a legacy 8-field `SET` --
  the daemon then treats it as unset): `#RRGGBB` (the `#` is optional). Used
  as the layer's fill whenever there's no image to show it instead --
  `<path>` empty, not found, or failing to decode -- so the daemon logs a
  warning to stderr in that case but never leaves the layer showing
  garbage. An empty/omitted/malformed `<color>` itself falls back to plain
  black. This is what makes xisback never come up (or end up, mid-session)
  without *something* painted for every layer.

`(output, desktop)` is the key: a repeated `SET` with the same
`(output, desktop)` pair **replaces** the existing layer (swaps
image/folder, repositions if needed) instead of creating a new one.

`NEXT` advances that exact layer's slideshow immediately (same effect as
its interval timer firing right now, including a crossfade if configured)
and resets the timer; it's a no-op (still `OK`) if the layer is a single
image or `interval` is `0` — there's nothing to advance to. `ACTIONS` and
`SETACTIONS` read/write the six click/scroll-action commands described in
"Click and scroll actions" below; they're global, not per-layer, so they
take no `output`/`desktop` arguments. `SETACTIONS` accepts a legacy 5-field
line (`SETACTIONS\t<left>\t<right>\t<middle>\t<double>\n`, no scroll
fields) for older callers -- the daemon leaves whatever scroll bindings it
already had untouched in that case rather than clearing them.

`LAZY` reads and `SETLAZY` writes the global lazy setting (see "Hidden
layers" below); it is saved as a `LAZY\t1` line in the config file.

### Responses

- `OK\n` — success, no extra body.
- `ERR <message>\n` — failure, human-readable message in English.
- `PONG\n` — response to `PING`.
- For `LIST`: zero or more lines, one per active layer, same field format
  as `SET` (without the leading `SET\t`):
  `output\tdesktop\tmode\tinterval\tshuffle\tfade_ms\tpath\tcolor\n`.
  Connection closes (EOF) at the end of the list.
- For `LAZY`: one line, `0\n` or `1\n`.
- For `ACTIONS`: one line,
  `left\tright\tmiddle\tdouble\tscroll_up\tscroll_down\n` — the six
  command strings currently bound (empty string for an unbound slot). A
  daemon predating scroll actions would only send the first four; this
  daemon always sends all six.

## Crossfade

When `<fade_ms>` is greater than 0 and the layer's window is on screen
showing something, the switch to the new image is animated instead of
instant: over `<fade_ms>` milliseconds (~30 steps/second) the daemon has
the X server blend the new image over the old one (XRender, a solid alpha
mask going from 0 to 1) into a frame pixmap that is the window's background
meanwhile, then makes the new image the background and frees the frame.
Everything happens in the layer's one window, so it does not depend on how
the WM stacks windows or on a compositor being present; with glamor the
blend runs on the GPU. A hidden layer switches instantly.
A geometry change forced by a monitor
reconfiguration (RandR) snaps any in-flight crossfade to its final state
immediately rather than animating, since there's no "old" content to fade
from in that case. `<fade_ms>` is clamped to `[0, 5000]` by the daemon
regardless of what a client sends.

## Hidden layers

A layer whose desktop is not being shown is unmapped by the window
manager, but its image stays in the X server so showing it again is
instant. When a compositor publishes its own kept picture of such a
window as `_KICOMP_STOWED_PIXMAP` (kicomp's `keep_hidden_contents`), the
daemon makes that picture the window's background and frees its own
pixmap -- the server keeps a background pixmap alive after its creator
frees it, so this survives the compositor exiting. A picture is only taken
if it matches the window's size and depth and was taken after the layer's
current image was last shown; otherwise the daemon keeps its own.

With `SETLAZY\t1`, a hidden layer that has no such picture also drops its
image (the window falls back to the layer's color) and is rendered again
when the window manager maps it. Slideshow ticks and resizes of hidden
layers are deferred the same way.

## Click and scroll actions

Each layer's window accepts left/right/middle clicks, double-clicks (any
button), and scroll-wheel up/down. What happens is **global** to the
daemon, not per-layer: six shell command strings (`left`, `right`,
`middle`, `double`, `scroll_up`, `scroll_down`), run via `sh -c "<cmd>"`
when the corresponding click/scroll lands on *any* layer's window. An
empty string means no action for that slot. On a fresh install (no
config yet, or a config with no `ACTIONS` line) `left` starts as
`kiconf --tab Paineis` and `right` as `kifiles --desktop-menu`, and
those defaults are persisted into the config right away; once an
`ACTIONS` line exists it is the whole truth, so clearing a slot to
empty really disables it and no default returns.

The command runs detached (the daemon doesn't wait for it) with five
environment variables set to identify what was actually clicked/scrolled:

- `XISBACK_OUTPUT` / `XISBACK_DESKTOP` — that layer's `<output>`/
  `<desktop>`. This is what makes a *generic* "next wallpaper" binding
  work without the daemon needing a special built-in for it — bind
  `xisback --next` as the command, and since `--next` falls back to
  `$XISBACK_OUTPUT`/`$XISBACK_DESKTOP` when `--output`/`--desktop` aren't
  passed explicitly, it advances whichever layer was clicked.
- `XISBACK_IMAGE` — the path of the image that layer is currently
  showing (the exact file, even mid-slideshow; empty if the layer
  somehow has none). Lets a command act on "the picture on screen right
  now" -- e.g. copy it somewhere, open it in a viewer, or feed it to
  some other tool -- without querying `LIST` first.
- `XISBACK_CLICK_X` / `XISBACK_CLICK_Y` — the click's root-relative
  pointer position (screen coordinates). Meant for a command that pops
  its own menu or popup and needs to know where to put it — e.g.
  `xisserve --applications`, which reads these to open right where the
  desktop was clicked (see xisserve's PROTOCOL.md). For a scroll event
  these are the pointer position at the time of the scroll, same as a
  click would report.

Double-click detection needs to briefly hold back the single-click action
to see if a second click of the same button arrives within 400ms — but
only when a `double` command is actually configured; with no double-click
binding, single clicks fire the instant the button goes down, no delay.
Scroll (`scroll_up`/`scroll_down`) never goes through this: there's no
"double-scroll" concept, and scrolling doesn't take keyboard focus either
(only a left click does).

Command strings must not contain literal tab or newline characters (they're
flattened to spaces if you try) since they travel as tab-separated protocol
fields and newline-terminated config lines; point a command at a script if
you need something more elaborate than a one-liner.

## Persistence

On every successful `SET`, `CLEAR`, `CLEARALL`, or `SETACTIONS`, the daemon
rewrites `$XDG_CONFIG_HOME/xisback.conf` (fallback `~/.config/xisback.conf`)
with one `LAYER\t...` line per active layer (same fields as `SET`, plus the
leading tag) and one `ACTIONS\t...` line for the click/scroll bindings. On
startup, before processing command-line arguments, the daemon reads that
file and replays each line (`SET` for `LAYER` lines, `SETACTIONS` for the
`ACTIONS` line), restoring the previous session's state — so a plain
`xisback` invoked with no arguments (e.g. from a login autostart entry)
comes back up with the last configured wallpaper/slideshow and click/
scroll bindings instead of a blank desktop until someone reconfigures it.
Pre-0.4 config files (unprefixed layer lines, no click actions) are still
read on first load for a smooth upgrade; they get rewritten in the new
tagged format on the next change. Likewise, a pre-scroll-actions
`ACTIONS` line (5 fields: tag + left/right/middle/double, no scroll_up/
scroll_down) loads fine, just with both scroll bindings starting empty. A
pre-0.5 `LAYER` line (8 fields, no trailing `<color>`) loads fine too, with
`<color>` starting unset (black fallback).

### First run / empty config

If the config file doesn't exist yet, or exists but has no `LAYER` lines at
all (nothing to restore), the daemon auto-provisions one black,
all-desktops (`desktop=*`) layer per currently connected output (by stable
EDID id when the monitor has one, else its connector name; see
`../shared/xis_outputs.h`) instead of coming up with a blank desktop, and
immediately persists that as the new config. If RandR reports no connected
outputs at all, it falls back to a single `(output=*, desktop=*)` layer.
This only ever happens on an empty config -- a config with layers that
merely fail to apply (e.g. a saved output that's no longer connected) is
left as-is, not replaced.

### Screens that don't match

Each layer's `<output>` is paired with a connected screen
(`xis_match_outputs()` in `../shared/xis_outputs.h`): exact matches (name
or EDID id) first, then the remaining saved outputs with the remaining
screens, in order (saved outputs in the order their layers were created,
screens in RandR's order). With fewer screens than saved outputs, the
extra outputs' layers get no window; with more, each extra screen gets an
automatic black, all-desktops layer, which `LIST` doesn't show, the
config doesn't keep, and any `SET` for that screen replaces. No extra
screen gets one while a `*` layer exists. The pairing is redone on every
RandR change and every `SET`/`CLEAR`, and never written to the config, so
the original screens get their own layers back as soon as they return.

## Python example

```python
import socket, os

def send(cmd: str) -> str:
    path = os.path.join(os.environ.get("XDG_RUNTIME_DIR", "/tmp"), "xisback.sock")
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
        s.connect(path)
        s.sendall(cmd.encode() + b"\n")
        s.shutdown(socket.SHUT_WR)
        return b"".join(iter(lambda: s.recv(4096), b"")).decode()

# single wallpaper for everything, default 1s crossfade
send("SET\t*\t*\tfill\t300\t0\t1000\t/home/kiyoshi/Pictures/wall.jpg")

# solid color, no image at all
send("SET\tDP-1\t*\tfill\t300\t0\t0\t\t#204060")

# one per output, instant switch (no crossfade)
send("SET\tDP-1\t*\tfill\t300\t0\t0\t/home/kiyoshi/Pictures/dp1.jpg")
send("SET\tHDMI-1\t*\tfill\t300\t0\t0\t/home/kiyoshi/Pictures/hdmi1.jpg")

# slideshow only on desktop 2, output DP-1, switching every 10 minutes,
# in random order, with a slow 3s crossfade
send("SET\tDP-1\t2\tfill\t600\t1\t3000\t/home/kiyoshi/Pictures/slideshow/")

# remove a specific layer
send("CLEAR\tHDMI-1\t*")

# go back to "one wallpaper for everything": clear before recreating the global layer
send("CLEARALL")
send("SET\t*\t*\tfill\t300\t0\t1000\t/home/kiyoshi/Pictures/wall.jpg")

print(send("LIST"))

# left-click advances whatever layer was clicked; double-click shows a
# notification with which output/desktop/image it was; right/middle left
# unbound; scroll up/down also advance the slideshow one step at a time
send("SETACTIONS\txisback --next\t\t\t"
     "notify-send \"clicked $XISBACK_OUTPUT / $XISBACK_DESKTOP\" \"$XISBACK_IMAGE\""
     "\txisback --next\txisback --next")

print(send("ACTIONS"))
```

## Important rule: don't overlap layers

The program **does not validate overlap**. `(output=*, desktop=*)` covering
the whole screen at the same time as `(output=DP-1, desktop=*)` covering
part of it is an inconsistent configuration (the two windows will compete
for the same region, stacking order between them is not guaranteed). When
switching from "one global wallpaper" to "one per output" (or per desktop),
the UI should send `CLEARALL` before recreating the layers under the new
scheme, to make sure every point of the screen, on every desktop, is
covered by at most one layer.

That said, two layers pinned to two *different* named outputs should never
overlap on their own -- each is sized/positioned to exactly its own CRTC's
geometry, and CRTCs don't overlap. As a belt-and-suspenders check for that
specific case (a missed/racy RandR event, stale cached geometry, ...), the
daemon compares every pair of named-output layers' on-screen rectangles
every 10 seconds and, if any two intersect, re-resolves every layer's
geometry fresh from live RandR state (the same thing an actual RandR event
already triggers). This check deliberately ignores `(output=*)` layers and
same-output pairs (different desktops of one output are expected to share
geometry) -- it only ever reacts to the specific "two different real
outputs' windows shouldn't be touching" case, and can only fix it when the
cause is stale xisback-side geometry; if the window manager itself isn't
honoring a window's geometry, there's nothing further xisback can do about
it.

## Multi-monitor and KWin's render loop

Each layer with a specific `output` becomes a window sized exactly to that
CRTC's geometry (via `XRRGetCrtcInfo`), so when there's different content
per monitor the natural split is already "one window per output" — they
never overlap spatially, so stacking order between them doesn't matter.
This doesn't interfere with KWin's per-output render loop: the compositor
decides what to composite for each screen based on each window's geometry,
not the number of windows — one big window covering two monitors or two
small windows each covering its own monitor cost, in practice, the same
total VRAM texture area (the sum of the areas is the same); the only
difference is that without a specific `output` you can't show different
images per screen.
