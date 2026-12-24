# kicomp

kiwm's optional compositor. Every feature it's meant to have is
implemented: real transparency (32-bit windows' alpha and
`_NET_WM_WINDOW_OPACITY`), plus:

- window shapes applied while compositing (rounded corners, shaped clients);
- configurable shadows, different for focused and unfocused windows;
- an effect interface: *geometry change*, *fade in/out*, *scale in/out*,
  *slide in/out* (for popups), *shade/unshade*, *minimize/restore*, the
  *magic lamp* (the genie-style alternative to minimize), *desktop wall*,
  *dodge*, *smooth move*, *wobbly* (a dragged window bends like cloth),
  *visual bell*, *zoom* (a magnifying lens under the pointer), *show
  windows* — every window at once, in a grid to pick one from — *expo*,
  every desktop at once, *cover switch*, the window list as a row of
  covers for the WM's own Alt+Tab, the *cube*, the desktops as the faces
  of a turning prism, and *stats*, an on-screen instrument panel;
- a per-output frame clock driving the animations;
- configuration in `kicomp.conf`.

Three renderers behind one scene: **EGL** and **GLX**, the GL pair, for
what XRender's affine transform and rectangle clip cannot express — the
cube, the magic lamp, wobbly — and **XRender**, complete and needing
nothing but the server. `auto`, the default, probes them in that order
and takes the first that starts; naming one (`renderer = egl` and
friends) tries it alone, with XRender as the fallback. The full
configuration reference — every key, every effect — is in
[CONFIGURATION.md](CONFIGURATION.md).

**Status:** every effect and renderer described here and in
CONFIGURATION.md is implemented; current work is bug-fixing.

```sh
make
./kicomp
```

Options:

| option | effect |
|---|---|
| `--replace` | take over from a running compositor |
| `--toggle` | turn compositing **off** if a compositor is running, **on** if none is |
| `--single-drawable` | legacy mode: **one** drawable for the whole screen instead of one per output |
| `--skip-wm-layers` | don't composite kiwm's own layers (`_KIWM_LAYER`: the alt-tab OSD, the move/resize wireframe) |
| `--effects`, `--no-effects` | turn animations on/off |
| `--anim-ms=N` | global animation unit, in ms |
| `--renderer=NAME` | `auto` \| `xrender` \| `glx` \| `egl` |
| `--presenter=NAME` | `auto` \| `present` \| `copy` |
| `-v`, `--verbose` | detailed log (events, windows, layers, frames) |

Every option has an equivalent key in `kicomp.conf`
([CONFIGURATION.md](CONFIGURATION.md)); the command
line always wins over the file — except `--toggle`, which is not a
setting but an action.

`--toggle` is meant to be one key binding, the way every desktop has one:
it asks whoever owns `_NET_WM_CM_Sn` to shut down (a `_KICOMP_QUIT`
client message, answered by leaving the loop, so the redirection, the
overlay and any scanout sources are given back properly), and starts
normally when nobody owns it. An instance that doesn't answer within a
second has its connection closed instead, which the server unwinds into
the same uncomposited session. In kiwm's config:

In `~/.config/xiskeys.conf` (tab-separated), which is where a global
action like this belongs:

```
BIND	compositing-toggle	Alt+Shift+F12	kicomp --toggle
```

Without `-v` it still prints the essentials: the render and presentation
backends, the detected capabilities, and how many drawables there are and
why — reprinted on every output change:

```
kicomp: kicomp 0.4.16 on :0 screen 0 (3840x1080)
kicomp: renderer=xrender presenter=copy
kicomp: capabilities: composite=1 overlay=1 damage=1 xfixes=1 render=1 randr=1 present=0 dri3=0 x-scale=0 flip-per-crtc=0
kicomp: 2 drawables (one per output)
kicomp:   [0] DP-1         1920x1080+0+0 @ 143.98 Hz
kicomp:   [1] HDMI-1       1920x1080+1920+0 @ 60.00 Hz
kicomp: shadows: radius 14/10, opacity 0.45/0.25, offset +0+6/+0+3 (focused/unfocused)
kicomp: effects on, animation unit 160 ms
kicomp:   geometry     on   160 ms out     on: maximize,unmaximize,fullscreen,unfullscreen,move  for: unknown,normal,dialog,utility,toolbar
kicomp:   fade-in      on   160 ms out     on: open,restore,desktop-enter  for: all
kicomp:   fade-out     on   160 ms out     on: close  for: ...
kicomp:   scale-in     off  160 ms out     on: open,restore,desktop-enter  for: ...
kicomp:   scale-out    off  160 ms out     on: close  for: ...
```

with `--single-drawable`:

```
kicomp: 1 drawable (legacy single-screen mode)
kicomp:   [0] screen       3840x1080+0+0 @ 60.00 Hz
```

Legacy mode is the one place where the "one drawable per output" rule is
deliberately switched off — scene, renderer, presenter and dirty state
don't change, they simply get a single screen-sized output.

`kicomp` is optional in every sense: `kiwm` doesn't know it exists, needs
no changes to be composited, and killing `kicomp` returns the session to
the uncomposited path.

## Configuration

`$XDG_CONFIG_HOME/kicomp.conf`, or `~/.config/kicomp.conf`. The file is
optional — every key has a working default, and with no file at all
kicomp probes for the best renderer the machine can run. Effects are
the one thing with no implicit default: none is on unless its section
says `enabled = 1`, so what animates is always what the file shows.
kiconf's effects tab edits the same file.
Every key, section and effect is documented in
[CONFIGURATION.md](CONFIGURATION.md).

## Per-output scaling (HiDPI)

An output is scaled the ordinary RandR way: a **CRTC transform** — what
`xrandr --output DP-1 --scale-from 1280x720` sets — gives it a logical box
in the root smaller than its mode. Everything else follows from that by
itself, on any X server: the root, the WM's idea of the monitor, window
geometry, input, and the pointer crossing to the next output all live in
one contiguous logical space, with the outputs edge to edge.

kicomp reads each output's box from RandR's monitors, so `rect` (`comp.h`)
is always that logical box. What it adds is **sharpness**:

| | |
|---|---|
| `rect` | the **logical** box: where windows live, in root coordinates. The scene, the effects, the damage and the WM work in these and nothing else |
| `physical` | what the output is drawn at: its mode size when it is *sourced* (below), otherwise the same as `rect` |
| `scale` | `physical / logical`; `1.0` for every output that isn't sourced |

**Sourced outputs.** A transform alone is blurry: the server fills the
CRTC by magnifying the logical root. The XiS server's **X-SCALE** extension
lets a compositor hand the CRTC a *scanout source* instead — a drawable at
the CRTC's physical size, which the server watches with Damage and copies
onto the CRTC by itself. When the server has it and says a CRTC can take
one, kicomp draws that output's logical scene **magnified into a
physical-sized target** and hands it over: the GLX backend through a
top-level window of its own (a swap lands whole), XRender through a pixmap
the finished frame is composited into (so a half-drawn frame is never what
gets copied). Shadow radii, shapes and X-DENSITY (below) all work at the
physical size. The startup line says which outputs are sourced:

```
kicomp:   [0] DP-1         1280x720+0+0 @ 60.00 Hz  scale 1.50x, drawn at 1920x1080 (scanout source)
kicomp:   [1] HDMI-1       1440x900+1280+0 @ 59.89 Hz
```

**Presented frames.** With the EGL backend and the Present presenter
(`renderer = egl`, `presenter = auto`), on a server with X-SCALE, a scaled
output has no source drawable at all: each finished frame —
one of the backend's own GBM buffers, allocated for scanout — is handed to
the CRTC as it is (`XScalePresentCrtcScanout`). Where the server can, it
page-flips the buffer onto the CRTC: no copy by kicomp, none by the
server, and no source pixmap or window to keep, so the output costs its
three swapchain buffers and nothing else. Where it can't (TearFree off,
`PerCRTCFlip` off, a buffer the display can't read), the server copies
the frame once. The log says which (`HDMI-1: frames flipped onto the
CRTC by the server`, or `copied`) once the first frame lands and whenever
it changes, and the stats effect shows `flip`/`copy` per frame. GLX and
XRender keep the source of the paragraph above.

**Rotated outputs.** The same holds for an output that is rotated or
reflected (`xrandr --rotate`), scaled or not: the EGL backend draws its
frames already turned into the CRTC's scanout orientation (the GL
projection and scissor do the turn; damage, captures and effects stay
upright), and the server flips them onto the CRTC instead of turning the
root into it. A rotated output needs the same scale on both axes; GLX and
XRender leave it to the server as before.

**Everywhere else it is just correct and blurry**, never broken: a stock
server, an XiS server without the extension, a DDX that performs the
transform on its own buffers (amdgpu with TearFree), or the EGL backend
with another presenter —
kicomp draws the output at its logical size like any other and the server
magnifies it. `x-scale=0` in the startup line means no output will be
sourced on this machine. If kicomp exits or crashes, the server drops the
source with the connection and goes back to magnifying: the output keeps
working.

**Where the scale comes from.** The scale is the transform: kiconf's Telas
tab sets it (by default following the output's DPI, 96/DPI), and so does
`xrandr --scale`. kicomp follows it and doesn't read the fork's per-output
`DPI` property, which is information for clients
(`TESTS/DPI-PER-OUTPUT.md`). With `apply_scale = 1` (the default),
`[output:NAME]` `scale = 2.0` in the config sets the transform from the
file and moves the outputs after it to its new logical edge, so the row
stays edge to edge; an output without one keeps whatever transform is set.
With `apply_scale = 0` kicomp never touches the layout. A server that
can't do CRTC transforms (Xvfb) refuses the scale, and the layout is left
exactly as it was.

**Unredirected fullscreen windows** draw into the root, which a sourced
CRTC doesn't show: while one holds a sourced output, kicomp gives the CRTC
back to the server (magnified, like any game at logical resolution) and
takes it again with the next frame afterwards.

**Before X-SCALE**, an experiment called X-INPUT-SCALE confined the
pointer to the logical box of an *untransformed* output instead, and kicomp
published those boxes as `_XIS_CONFINED_AREA`. That leaves a dead band
between a scaled output and its neighbour, which no pointer trick can fix
(a window dragged across loses its middle), so it is gone: kicomp speaks
X-SCALE only and deletes a leftover `_XIS_CONFINED_AREA` at startup.

### X-DENSITY: the sharp half

Scaling alone magnifies what the client drew at logical size, which is
exactly as sharp as it sounds. X-DENSITY is how it stops being blurry:
kicomp asks a window to redraw its contents at the output's scale into an
auxiliary pixmap of its own, and samples that instead
(`TESTS/X-DENSITY.md`). The window's geometry never changes — same size in
the WM's layout, same decoration, same focus, same everything. Only the
pixels are denser.

Three ordinary properties, no extension needed:

| | | |
|---|---|---|
| `_X_DENSITY_REQUESTED` | kicomp → client | `[num, den]`; deleted means 1/1 |
| `_X_DENSITY_SCALE` | client → kicomp | what it is *actually* drawing at — believed over what was asked |
| `_X_DENSITY_PIXMAP` | client → kicomp | the auxiliary pixmap, logical size × density |

plus the `_X_DENSITY_MANAGER_S<screen>` selection, owned exactly like
`_NET_WM_CM_S<screen>`: a well-behaved client only picks a density other
than 1 while somebody holds it, so killing the compositor leaves every
window drawing itself normally instead of frozen at a density nothing is
sampling. kicomp deletes its requests on the way out as well.

A pixmap raises no Damage of its own, so "I drew a new frame" is the
client rewriting `_X_DENSITY_PIXMAP` with the same XID — every property
change here is therefore also a repaint.

The dense contents are composited *over* the window after it is drawn,
covering the client's rectangle inside the frame: the first pass paints
the frame (decoration, plus a magnified copy of the client area), the
second replaces that middle part with pixels the client really drew at
that size. When the density matches the output scale the second composite
is a 1:1 copy, which is the whole point of rendering into a physical-sized
target.

**Holes for native children.** A native child window (a video player's
`--wid`) draws in its own window, never into the dense pixmap, so the
pixmap has nothing there. Two optional properties on the client say where:

| | | |
|---|---|---|
| `_X_DENSITY_PASSTHROUGH` | toolkit → kicomp | `[x, y, w, h]…`: show the window's own pixels there, magnified |
| `_X_DENSITY_SOURCES` | app → kicomp | `[x, y, w, h, window]…`: show that window there instead, one texel per dense pixel |

A source is a window the app redirects itself and renders at
`_X_DENSITY_SCALE` (kiplay's video window at the density), so the video
comes out sharp. kicomp names its pixmap and follows its Damage and
resizes. The dense layer leaves the holes out instead of painting black
first, the window's damage inside a source is dropped (it is the app's 1x
copy for recorders, which isn't on screen), and a window that publishes
neither pays nothing beyond a count of zero. Tested on XRender and GLX in
Xvfb with a client that publishes all of them.

Verified against the protocol's own reference client
(`TESTS/x-density-client-v2`): it detects the manager selection, gets
`2/1`, redraws 400×300 → 800×600 into its pixmap, and the grid it draws
comes out one pixel wide on screen instead of two soft ones. Killing
kicomp puts it back to 1/1 and leaves no property behind.

**The decoration is dense too**, because kiwm answers the same protocol
for its frames (`kiwm/PROTOCOL.md`). kicomp writes the request on *both*
windows — the client for its contents, the frame for the decoration around
them — and draws two layers over the window: the frame's pixmap, which is
transparent everywhere kiwm didn't paint, and then the client's inside it.
Two drawables published by two programs, each dense on its own account.
Measured on the titlebar of the reference client at 2x: 2.5x the edge
energy of the magnified version.

## The GLX renderer

`renderer = glx` draws the same scene with the GPU. Not for speed —
XRender composites a desktop perfectly well — but for **what can be
expressed**: XRender's picture transform is affine and its clip is a set
of rectangles, which is why a window being animated loses its rounded
corners today, and why the cube and the two mesh effects (the magic
lamp, wobbly) are not merely slow there but impossible. A shader has none of those limits.

It follows the same architecture as everything else: **one drawable per
output**. Each output gets its own GLX window, a child of the Composite
overlay covering exactly that output's scanout, and its own swap — so
outputs still never wait for each other and the per-output frame clock
still drives them independently. `presenter-glx.c` is the other half:
with GL, presenting *is* the buffer swap, so renderer and presenter come
as a pair (`presenter=` is ignored when the GLX renderer is chosen).

Windows arrive as textures through `GLX_EXT_texture_from_pixmap` — the
pixmap the compositor already names for each window, bound directly as a
texture with no copy and no readback. That extension is checked for at
startup rather than assumed; without it this backend declines to start.

GLX needs an Xlib `Display` and kicomp is an XCB program, so the backend
opens a second, independent connection used for nothing but GLX. Mixing
the two event queues is a known way to end up with an unexplainable spin;
X resources are server-side and their ids are global, so the windows and
pixmaps the XCB connection owns are perfectly usable from it.

**The effects did not change.** Not one line of `effects/` was touched for
this backend to exist: a scene node is a rectangle, a 4×4 transform and an
opacity (`scene.h`), and those map onto a shader as directly as they map
onto XRender. That was the point of the abstraction, and this is the first
evidence that it holds.

### Partial repaint

The GL backend redraws only what changed, the same as the XRender one --
but knowing what "changed" means for a *back buffer* takes an extension.

`GLX_EXT_buffer_age` answers the one question that makes it safe: how
many swaps ago this buffer was last shown. Age 1 is the frame before
last; age *n* means the union of the last *n* frames' damage is exactly
what has happened since. Age 0 means the driver is not saying -- a fresh
drawable, a resized one, a driver that discards -- and the honest answer
to that is to redraw everything, which is also what happens with no
extension at all. Getting this wrong doesn't look like a small mistake:
it is the black-and-red flashing and the misplaced pieces of window this
backend had before the region was honoured at all.

So each output keeps the last four frames' **damage** (not what those
frames drew -- a frame that redrew more than changed would otherwise
poison every frame after it, forcing a full repaint that records
"everything" again, for ever). Everything is then drawn scissored, one
damage rectangle at a time, with a full repaint simply being one
rectangle the size of the output -- one code path, and the one that runs
every frame is the one that gets tested.

Both the client and the server have to advertise the extension: the age
comes from the client's own buffer bookkeeping, but `glXQueryDrawable` is
answered by the server, and one that doesn't know the attribute (Xephyr,
for one) has nothing useful to say about it. The startup line says which
you got:

```
kicomp: glx 1.4, direct, texture-from-pixmap per visual, partial repaint (buffer age)
```

Verified on a nested session (llvmpipe, GLX 1.4 direct): the desktop
composites correctly, damage updates reach the textures, windows open with
`fade-in` and `scale-in` running unmodified, and 122 frames of moving and
typing left the process's RSS unchanged with no X errors.

## The EGL renderer

`renderer = egl` is the same GL drawing (`renderer-gl.c` is shared with
GLX, shaders and damage history included) on a different footing, and the
footing is the point. It is **not** EGL on an X window — on Mesa that would
be GLX with different spelling, swapping through DRI3 and Present inside
the driver, in a drawable the driver owns, at a moment the driver picks.
Here the compositor owns both:

- **Frames are GBM buffers.** Each output draws into a buffer the
  compositor allocated with scanout in mind, through a framebuffer object
  on a surfaceless context (`EGL_KHR_surfaceless_context`) made on the
  device the server drives the screen with (`DRI3Open` — never a guess at
  `/dev/dri`). The buffer is named to the server as a pixmap
  (`PixmapFromBuffers`) and handed to the **Present presenter**, the one
  that already aims every output's frames at its own CRTC. An XRender
  pixmap on that path is copied at vblank; this pixmap, when the window
  covers exactly what one CRTC scans out, can be **flipped** onto it. A
  stock server flips only a window that covers the whole screen, so with
  two monitors the log says `mode copy` today; per-CRTC flipping is what
  XiS adds, and nothing in the compositor changes for it.
- **Windows are sampled through their dma-bufs.** `BuffersFromPixmap` on
  the pixmap the compositor already names, imported once as an `EGLImage`
  (`EGL_EXT_image_dma_buf_import`) and read every frame — no fbconfig to
  match to the pixmap's visual and no per-frame rebind.
- **The swapchain is the compositor's own** — three buffers per output —
  so the buffer age that makes partial repaint safe is exact rather than
  a driver's answer. A buffer handed to the server is busy until Present
  says otherwise (`PresentIdleNotify`): a copied one comes back as soon
  as the copy is done, a flipped one only when the next flip has replaced
  it on the screen, and drawing into it before that would be drawing onto
  the monitor. Each frame takes the free buffer shown most recently, the
  one with the least to redraw.

`presenter=` works as it does for XRender: `present` (the default when
the server has it) or `copy`. Synchronisation with the server is implicit
for now — the frame is flushed and the kernel's per-buffer fence makes the
server's copy or flip wait for it — and explicit fences are a follow-up.

When it cannot start — a server without DRI3 (Xephyr never has it, so
this renderer is tested on the real server only), without GBM on its
device, or without the EGL extensions it needs — it says why and
declines, and the next backend takes over: GLX under `auto`, XRender
when EGL was named outright.

Verified on the session server (XLibre, DRI3 1.0, Present 1.2, Renoir):
two outputs compose correctly, windows the right way up with shadows and
rounded corners, partial repaints with no ghosts left behind a window
moved in steps, and frames landing as `copy` on both CRTCs.

## Occlusion

A window that something opaque completely covers is not drawn. Nothing
else about the compositor changes -- the renderers never learn that a
window was left out -- because the scene simply does not contain it
(`scene.c`, after the nodes are built, walking from the top down).

**What "opaque" means here is deliberately narrow**, because getting it
wrong makes a window disappear while getting it wrong the other way
merely costs what today already costs. A window contributes a covering
rectangle only when it is fully opaque, untransformed, and has an area
kicomp is *sure* about — and that area is the **client's** rectangle, not
the window's: a frame is usually not opaque at all. kiwm's are ARGB with
rounded corners and a translucent titlebar, while the application inside
is a plain 24-bit window, so the client is what covers things and the
corners — which are outside it — never hide anything.

Where the client is comes from the frame's own `SubstructureNotify`:
hearing the client's configures as events is the difference between
knowing where it is and asking the server once per frame of a resize
drag.

**And a covered window's damage is dropped**, which is the half that
actually saves power. A window nobody can see still reports damage, and
answering that damage repaints the area — the same cost as if it were
visible. The damage still has to be *taken* from the server, which stops
reporting until it is, but nothing is posted: whatever is drawn over that
window has not changed, and the moment something uncovers it, that
movement damages the area itself.

Measured nested with a window repainting itself completely at 30 fps:
visible, kicomp paints 182 frames in six seconds; covered by an opaque
window, it paints **none**, and the X server's own work drops from 31
ticks to 5.

Culling is checked against **one** covering rectangle at a time rather
than the union of several: a window hidden by two overlapping ones stays
drawn. That is a real case left on the table on purpose — the union of
rectangles is where this kind of code goes wrong, and the case worth
having is one big window over the others.

## Damage

Two questions, and they have different answers: *which outputs* to repaint
(the `dirty` flag) and *which part* of each (the damage region).

The region is kept client-side, as a handful of rectangles per output
(`src/region.c`) — deliberately **not** an XFixes region. A region living
on the server is the natural thing for XRender, which can clip a Picture
with it and never needs a round trip, and exactly the wrong thing for
every other backend, which would have to read it back once per frame.
What both need is the answer, not the representation, so the core keeps
rectangles in plain memory and each renderer turns them into whatever its
API wants: an XFixes region here, scissor boxes in a GL backend. Effects
and events post into it through the same `output_damage_rect()` they
already used.

What it buys, measured on a nested 1000×700 session with shadows on and a
client damaging a small area continuously, over 10 seconds of that:

| | X server CPU | kicomp CPU |
|---|---|---|
| whole-output repaint | 670 ms | 20 ms |
| region repaint | 120 ms | 30 ms |

The server is where compositing actually happens, which is why that is
the column that matters; kicomp's own share goes slightly *up*, paying
for the region requests and one round trip per frame.

Three things make it correct rather than merely faster:

- **Collection is batched and lazy.** A `DamageNotify` is only noted;
  nothing is asked of the server until the frame is about to be painted,
  when every waiting window is subtracted and fetched in one go
  (`src/damage.c`). A window damaging itself five hundred times between
  two frames costs what one damaging itself once costs, and a frame costs
  one round trip no matter how many windows changed.
- **The shadow margin.** A shadow is drawn *outside* its window, so the
  area a window's change dirties is bigger than the window.
  `output_damage_rect()` grows every rectangle by the widest shadow reach,
  once, so no caller has to know shadows exist — without it a moved window
  leaves its old shadow behind.
- **Clips compose, they don't replace.** XFixes gives a Picture one clip
  region, so setting a window's shape as the clip would throw the damage
  clip away and repaint that window whole. The backend intersects the two
  (a copy, a translate and an intersect — no round trip), and the same for
  the shadow's own outline.

And one rule that keeps a bug from becoming an invisible one: an output
marked dirty with an *empty* region is repainted whole. Any path that says
"repaint this" without saying where gets a correct frame, never a frame
that quietly paints nothing.

Verified by taking the screen after a series of moves, raises, resizes, a
desktop switch and a window closing, then restarting the compositor for a
freshly composited frame of the same screen: zero differing pixels.

## Pacing and presentation

Each output has its own frame clock (`src/scheduler.c`), running at *its*
refresh rate: a 144 Hz monitor never waits for a 60 Hz one, and the
animation state comes from the shared monotonic clock while each output
merely samples it at its own rhythm. It collapses bursts of damage into
one frame, and an output whose deadline has already passed paints
immediately, so an isolated event never waits.

**The presenter** is how a finished output reaches the screen, and there
are two:

| | how | what it gives |
|---|---|---|
| `copy` | composites the output's target onto the Composite overlay | works on every server |
| `present` | `PresentPixmap` into a CRTC-covering child window of the overlay | the copy happens **at vblank**, and the server reports back *when* the frame landed (MSC + UST) |

`auto` takes `present` when the server has the extension. Each output gets
its own child window covering exactly it, and its frame is presented with
that output's `target_crtc` — so a frame for the 144 Hz monitor is timed
against *that* monitor's vblank, not against whichever CRTC the server
would pick for a screen-spanning window. One window per CRTC is also the
shape a per-CRTC page flip needs: a window covering exactly one CRTC can
have its buffer scanned out directly.

Frames do not flip yet, and the presenter is not why: an XRender pixmap is
not a scanout buffer, so the server copies it (`mode copy` in the `-v`
log) at the right moment instead of handing it to the display engine.
Flipping is what a GL/GBM renderer unlocks, with this presenter already in
place.

**Throttling.** An output with a frame still in flight is not painted
again — a second frame queued behind the first doesn't appear any sooner,
it just puts one more frame of latency between what the user did and what
they see. The output stays dirty and is painted the moment the completion
arrives, which makes the loop vblank-driven rather than timer-driven while
anything is animating. Measured on a nested session: MSC increments by
exactly 1 between consecutive frames of an animation.

Still missing is the other half: the frame clock's *period* still comes
from RandR's reported rate rather than from the UST timestamps now
arriving. Deriving it from those is a change to `scheduler.c` alone.

## Architecture summary

- Capability detection at runtime (Composite/Damage/XFixes/Render/RandR/
  Present/X-SCALE/X-DENSITY); nothing assumes a particular server.
- The output is the unit of presentation: one pixmap + picture per output,
  sized to it, with its own dirty state, damage region and frame clock —
  never one global surface. A window crossing two outputs is clipped into
  each output's scene separately (`window ∩ output`).
- Per-output scaling (HiDPI) and X-DENSITY: logical vs. physical box per
  output, from the RandR transform (set by kiconf or xrandr --scale),
  drawn magnified into a physical target and handed to the server as an
  X-SCALE scanout source where it can take one.
- Region repaint: only the part of an output that actually changed is
  redrawn — clips the background, the windows and their shadows, skips
  windows nothing touched, and bounds what the presenter copies.
- Scene graph (`CompScene`/`CompSceneNode`) between the window mirror and
  the renderer: effects never see X windows, only transform + opacity.
- Renderer (`CompRenderer` vtable: `xrender`, `glx`, `egl`) and presenter
  (`CompPresenter` vtable: `copy`, `present` — PresentPixmap per CRTC,
  vblank-timed, MSC/UST reported) are both swappable backends.
- Visual mirror: all state comes from X events; the WM stays the
  authority and kicomp never touches its logical state.
- Idle costs nothing: sleeps in `poll()`, no timers, no polling, no
  repainting just in case.
- Window shapes applied as a clip (rounded corners, clients with their
  own shape); real alpha (the client's and kiwm's frame in a 32-bit
  visual, plus `_NET_WM_WINDOW_OPACITY`).
- Effects as modules behind their own vtable — a new effect is one file
  plus one line in `effect.c`'s table — with time-based animation (a
  monotonic clock, duration as a multiple of a global unit), semantic
  events (open/close/minimize/maximize/shade/focus/...), a window-type
  filter, several instances of one effect each with its own parameters,
  and per-effect easing (spring included).
- Windows retained past their own end (`window_retain`), which is what
  makes animating a close possible, and the stash — contents a resize
  replaced, kept for an effect that still needs them (what shade rolls
  up).

## Not planned

- **A `kiwm` ⟷ `kicomp` IPC.** The two talk through X like any other
  window manager and compositor; the X-event classification in
  `window.c` is the design, not a stopgap.
- **A frame-clock period measured from UST.** The Present presenter
  already throttles the loop by the MSC/UST of each completed frame; the
  period itself comes from RandR's reported rate, which is enough.
- **The XiS FLIP presenter.** It depends on the fork offering it.
  `CompPresentMode` and `CompPresenter::get_msc` are ready for it, and
  `caps.flip_per_crtc` stays `false` so no code path can believe in it
  before then.

## Shape and kiwm's layers

**Shape.** Composited, the server clips nothing: `NameWindowPixmap` hands
over the window's whole rectangle, so applying the shape is the
compositor's job. `kicomp` reads the window's `BOUNDING` region
(`XFixesCreateRegionFromWindow`), caches it, and uses it as the target's
clip while that window is drawn, invalidating on `ShapeNotify`/resize. It
is what keeps kiwm's rounded corners round and a window with a shape of
its own (VirtualBox and the like) in the right silhouette.

This does **not** duplicate work with kiwm: kiwm *computes* the shape
(rounded corners, forwarding the client's shape onto the frame) and has
to keep doing it — that is what works with no compositor, and the *input*
shape (clicks) is the server's business either way. kicomp only *reads*
the finished region, once per change, and reuses it every frame.

**kiwm's layers.** kiwm marks its two overlay windows with `_KIWM_LAYER`
(`"osd"`, `"outline"` — see `kiwm/PROTOCOL.md`). With `--skip-wm-layers`
kicomp simply leaves them out of the scene, for when it draws those
transitions as effects itself. kiwm knows nothing about that and doesn't
change behaviour: what to show is the compositor's decision.

(There is no way to "not redirect" just those windows: `RedirectSubwindows`
on the root covers every child, and `UnredirectWindow` only undoes a
*per-window* redirect by the same client. Keeping them out of the scene
is the practical equivalent.)

## Testing

`tests/argb-window.c` is the acceptance client: a 32-bit window filled
with a half-transparent colour.

```sh
cc -o tests/argb-window tests/argb-window.c -lxcb -lxcb-render
./tests/argb-window 300 300 380 260 0.5 0x30a0ff
```

With no compositor the square is opaque; with `kicomp` it blends with
whatever is behind it.

Verified on a 1024x768 Xephyr with `kiwm` + `xterm` + `xclock`:

- the scene is identical to the uncomposited one (decoration, stacking,
  positions);
- `xprop -id <frame> -f _NET_WM_WINDOW_OPACITY 32c -set _NET_WM_WINDOW_OPACITY 2147483647`
  makes the window 50% translucent;
- `tests/argb-window` **decorated by kiwm** blends correctly with the
  white xterm behind it — that is the test for the ARGB frame on the WM
  side;
- `--override` blends the same way, without going through the WM;
- kiwm's rounded corners and the OSD's own are preserved;
- `xrandr --setmonitor` splitting the screen into two monitors: two
  independent targets, a window crossing the boundary seamlessly;
- `--single-drawable` goes back to a single screen-sized target;
- `--skip-wm-layers` makes the alt-tab OSD and the wireframe disappear
  from the scene (they still exist and work in kiwm);
- with no compositor, the same decorated ARGB window is opaque and
  intact — no regression on the uncomposited path;
- killing `kicomp` hands the screen back to the server with no residue.

## Layout

```
src/
  comp.h              types and global state (KiComp, CompOutput, CompWindow)
  main.c              caps, _NET_WM_CM_Sn selection, overlay, event loop, paint
  config.c/.h         kicomp.conf
  output.c/.h         RandR outputs, per-output targets and dirty state
  window.c/.h         mirror of the window stack (X events only)
  scene.c/.h          per-output scene assembly (window ∩ output clipping)
  transform.c/.h      4x4 matrix and the affine inverse XRender consumes
  animation.c/.h      monotonic clock, easing, the global duration unit
  scheduler.c/.h      per-output frame clock
  effect.c/.h         effect core: running effects + the module table
  shadow.c/.h         shadow configuration and per-window style
  desktop.c/.h        which desktop each output shows, and which way it
                      just moved (the wall's direction)
  xscale.c/.h         X-SCALE: handing a scaled output's
                      physical-size picture to the server (scanout source)
  density.c/.h        X-DENSITY: asking clients to redraw densely, and
                      sampling the pixmap they publish
  region.c/.h         the damage region: rectangles, client-side
  damage.c/.h         X Damage in, per-output regions out (batched)
  effects/            one file per effect: geometry, fade-in, fade-out,
                      scale-in, scale-out, slide-in, slide-out, shade,
                      minimize, magic-lamp, desktop-wall, smooth-move,
                      dodge, wobbly, show-windows, expo, cover-switch,
                      cube, visual-bell, peek, zoom, stats
  dri3.c              DRI3: dma-bufs behind pixmaps, both ways
  renderer.h          renderer vtable
  renderer.c          the core's side of it: one wrapper per backend hook
  renderer-xrender.c  XRender backend
  renderer-gl.c       the GL drawing shared by the GL platforms (shaders, damage history)
  renderer-glx.c      GLX platform (context, drawables, GLX_EXT_texture_from_pixmap)
  renderer-egl.c      EGL/GBM platform (frames in scanout buffers named through DRI3,
                      windows sampled through their dma-bufs; presented by Present)
  presenter.h         presenter vtable
  presenter-copy.c    COPY backend (overlay window)
  presenter-present.c PRESENT backend (per-CRTC, vblank-timed)
  presenter-glx.c     the GLX renderer's buffer swap
tests/
  argb-window.c       ARGB test client
```
