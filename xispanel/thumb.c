/*
 * thumb.c - live window thumbnails for tasklist's tooltip (show_thumbs=
 * yes), via the XComposite + XDamage extensions. Gated only on, per the
 * Makefile, whether libXcomposite/libXdamage were available at build time
 * at all -- see thumb_stub.c for the build-time fallback. No longer also
 * gated on an active compositor: earlier versions checked for an owner of
 * the _NET_WM_CM_S<screen> selection (the usual EWMH convention for
 * detecting one) on the theory that only a compositor keeps every
 * top-level window redirected to an offscreen pixmap. That's true of
 * *automatic* redirection generally, but nothing about it requires the
 * redirecting client to *be* a compositor -- any client, including this
 * one, can call XCompositeRedirectWindow(win, CompositeRedirectAutomatic)
 * on a window itself, and Automatic mode is specifically the one where
 * the X server keeps compositing the window back to the screen exactly
 * as if it were never redirected, so doing this has no visible effect
 * and needs no present/copy-back logic of its own. try_name_window_
 * pixmap() does exactly that as a fallback when NameWindowPixmap first
 * BadMatches -- i.e. when nothing has redirected the window yet, which
 * without a compositor is simply *every* window, not a reason to give up.
 * Confirmed working live on kiwm with no compositor running at all, at
 * the same low cost as with one -- see ThumbWatch::self_redirected for
 * how the redirect this adds gets released again.
 *
 * With a compositor running, every top-level window is already
 * automatically redirected to an offscreen pixmap (that's what
 * "compositing" means), so the very first XCompositeNameWindowPixmap()
 * attempt just succeeds and the self-redirect fallback above never even
 * runs -- this path costs nothing extra in that case. Either way, that
 * pixmap, and the cairo surface wrapping it, are then held for as long as
 * the window is watched (see ThumbWatch::pix) rather than re-named per
 * frame: a composite pixmap updates in place as the window redraws, so
 * the only thing per-frame re-naming ever bought was papering over the
 * classic stale-composite-pixmap pitfall (the pixmap ID silently stops
 * updating across unmap/map or resize) at the cost of a round-trip and
 * two allocations on every single repaint. Those specific transitions are
 * caught directly instead, via StructureNotify on the target window --
 * see note_structure_event(). *When* it's painted is driven by XDamage,
 * not a blind timer: thumb_watch()/thumb_handle_event()/thumb_take_
 * dirty() (below) let tooltip.c repaint the popup exactly when the
 * watched window's content actually changed (server-side damage
 * tracking), which is what makes it look genuinely live -- the earlier
 * fixed-interval-repaint approach looked like a slideshow of periodic
 * screenshots instead, since it repainted at some arbitrary rate
 * regardless of whether anything had actually changed.
 *
 * The catch: on a reparenting WM, the window `_NET_CLIENT_LIST` reports
 * is not necessarily the one that's actually redirected -- some WMs
 * (confirmed on this repo's own KWin fork) wrap the client in one or
 * more of their own frame windows, and it's an *ancestor* frame that's
 * redirected, not the raw client window, which fails with a `BadMatch`.
 * `thumb_paint()` retries up the `XQueryTree()` parent chain (capped at
 * 4 hops) until one succeeds or it hits the root, rather than assuming
 * either "always the client" or "always the immediate parent".
 *
 * XCompositeNameWindowPixmap can also raise a BadMatch for an entirely
 * unrelated reason -- the window closed between the tasklist poll that
 * found it and this paint -- so every call here runs under a temporary,
 * deliberately-permissive XErrorHandler regardless. (xispanel.c also
 * installs a permanent permissive handler for the whole process, since
 * this general "window disappeared mid-query" race isn't unique to
 * thumbnails -- see x_error_handler() there.)
 */
#include "xispanel.h"

#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/extensions/Xcomposite.h>
#include <X11/extensions/Xdamage.h>
#include <cairo/cairo-xlib.h>

#include <signal.h>
#include <stdio.h>
#include <string.h>

static int g_composite_checked = 0;
static int g_composite_ext_present = 0;

static int g_damage_checked = 0;
static int g_damage_ext_present = 0;
static int g_damage_event_base = 0;
static int g_damage_error_base = 0;

static volatile sig_atomic_t g_thumb_had_error;

static Window resolve_composited_window(Window win, XWindowAttributes *out_wa, Pixmap *out_pix,
                                         int *out_self_redirected);
typedef struct {
    double x, y, w, h; /* where paint_scaled() put the image */
} ThumbRect;

static void paint_scaled(cairo_t *cr, cairo_surface_t *surf, int sw, int sh, double x, double y, double max_w,
                          double max_h, ThumbRect *out);

static int thumb_error_handler(Display *dpy, XErrorEvent *ev)
{
    (void)dpy;
    (void)ev;
    g_thumb_had_error = 1;
    return 0;
}

/* No longer gated on an active compositor (no more `_NET_WM_CM_S<screen>`
 * selection check) -- see the file comment's "Without a compositor"
 * paragraph for why that gate was never actually load-bearing. Only what
 * genuinely has to be true unconditionally remains: the extension exists
 * on this server, and (per the Makefile) xispanel was built with
 * libXcomposite at all. */
int thumb_available(void)
{
    if (!g_composite_checked) {
        g_composite_checked = 1;
        int event_base, error_base;
        g_composite_ext_present = XCompositeQueryExtension(g_dpy, &event_base, &error_base);
    }
    return g_composite_ext_present;
}

/* ------------------------------------------------------------------ */
/* windows that are on another desktop                                  */
/* ------------------------------------------------------------------ */

/* A window the window manager has put away with its desktop is not on
 * screen, and X keeps no contents for a window that is not on screen:
 * there is nothing to name a pixmap from, which is why a tasklist
 * tooltip for a window on another desktop has always come up blank.
 *
 * kiwm can put one back on screen for a moment, on request, precisely so
 * that someone can take its picture -- _KIWM_HOLD_WINDOW, see
 * kiwm/PROTOCOL.md. The window is not moved, not restacked, not told
 * anything, and the window manager itself puts it away again when the
 * time asked for runs out, so nothing here has to (or can) leave the
 * session in a state it wouldn't be in otherwise.
 *
 * Only ever asked for while a compositor is running, and that is the one
 * gate that matters. A compositor knows what a held window is (it is
 * marked _KIWM_HELD) and deliberately doesn't draw it: the window comes
 * back to life offscreen, feeds this thumbnail, and disappears again
 * with nothing having appeared on screen. Without a compositor there is
 * no such distinction -- X would simply draw it wherever it sits -- and
 * a tooltip that flashes a window from another desktop over the one you
 * are using is worse than a tooltip with no picture in it. */
#define HOLD_MS        1200
#define HOLD_RENEW_MS  400
#define HOLD_MAX_TRACK 8

/* Is anyone compositing this screen? The EWMH convention: the owner of
 * _NET_WM_CM_S<screen>. Re-asked at most once a second, since it can
 * change at any time -- kicomp is a toggle on a hotkey. */
static int compositor_active(void)
{
    static uint64_t checked_at;
    static int active;
    static Atom cm_atom;

    uint64_t now = now_ms();
    if (checked_at != 0 && now - checked_at < 1000) {
        return active;
    }
    checked_at = now;

    if (cm_atom == None) {
        char name[32];
        snprintf(name, sizeof(name), "_NET_WM_CM_S%d", DefaultScreen(g_dpy));
        cm_atom = XInternAtom(g_dpy, name, False);
    }
    active = XGetSelectionOwner(g_dpy, cm_atom) != None;
    return active;
}

/* Asks for `win` to be held up, at most once every HOLD_RENEW_MS per
 * window: the request is a duration rather than a lock, so asking again
 * before the last one expires simply extends it, and a tooltip that
 * stays open keeps the window alive by repainting. When the tooltip
 * closes the asking stops and the window goes back on its own. */
static struct { Window win; uint64_t at; } g_asked[HOLD_MAX_TRACK];

static void ask_hold(Window win)
{
    static Atom hold_atom;

    if (win == None || !compositor_active()) {
        return;
    }

    uint64_t now = now_ms();
    int slot = -1, oldest = 0;
    for (int i = 0; i < HOLD_MAX_TRACK; i++) {
        if (g_asked[i].win == win) {
            if (now - g_asked[i].at < HOLD_RENEW_MS) {
                return;
            }
            slot = i;
            break;
        }
        if (g_asked[i].win == None) {
            slot = i;
            break;
        }
        if (g_asked[i].at < g_asked[oldest].at) {
            oldest = i;
        }
    }
    if (slot < 0) {
        slot = oldest;
    }
    g_asked[slot].win = win;
    g_asked[slot].at = now;

    if (hold_atom == None) {
        hold_atom = XInternAtom(g_dpy, "_KIWM_HOLD_WINDOW", False);
    }

    XEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.xclient.type = ClientMessage;
    ev.xclient.window = DefaultRootWindow(g_dpy);
    ev.xclient.message_type = hold_atom;
    ev.xclient.format = 32;
    ev.xclient.data.l[0] = (long)win;
    ev.xclient.data.l[1] = HOLD_MS;
    /* Redirect only: see desktop_request_hold() in kicomp -- Notify
     * copies would wake every root-structure watcher (ourselves). */
    XSendEvent(g_dpy, DefaultRootWindow(g_dpy), False, SubstructureRedirectMask, &ev);
    XFlush(g_dpy);
    /* No reply, and none wanted: the window mapping is the answer, and it
     * arrives as the MapNotify note_structure_event() already watches
     * for. A window manager that doesn't answer to this leaves the
     * tooltip exactly as it was before -- blank. */
}

/* Keeps up a window we are already holding. Called from the painting
 * path, which is what makes the picture live: the request expires by
 * itself, so a tooltip that stays open holds the window by repainting,
 * and one that closes stops repainting and lets it go. A window that was
 * on screen by itself has no entry here and is never asked about --
 * nobody's window should start being held because someone looked at
 * it. */
static void renew_hold(Window win)
{
    for (int i = 0; i < HOLD_MAX_TRACK; i++) {
        if (g_asked[i].win == win) {
            ask_hold(win);
            return;
        }
    }
}

/* ------------------------------------------------------------------ */
/* the other answer: the compositor's kept picture (live_thumbs=no)     */
/* ------------------------------------------------------------------ */

/* The hold above buys a *live* picture of a window that isn't on screen,
 * and for a window merely away with its desktop it works: the
 * application is never told anything happened and repaints on the Expose
 * the window manager sends it. For a *minimized* window it can't be made
 * to work, because the application is told -- Firefox suspends its
 * rendering the moment GTK reports the window iconified, so the frame is
 * mapped, marked and drawn by nobody, and the tooltip shows a black
 * rectangle. Measured: zero CPU across every librewolf process for three
 * seconds of continuous hold, while kate and smplayer next to it repaint
 * in full.
 *
 * Nobody but the compositor can help there. X frees the contents of a
 * window that is not on screen, so the pixmap the compositor already
 * holds is the only copy of that window's last picture there will ever
 * be -- and kicomp, which keeps exactly that for its expo grid, offers
 * the XID as `_KICOMP_STOWED_PIXMAP` on the window (see its README). The
 * picture is frozen at the moment the window went away, which is what
 * every task manager has always shown.
 *
 * Nothing here may free that pixmap: it belongs to the compositor, and
 * an XFreePixmap from this side would destroy it for everyone, X having
 * no ownership to appeal to. The property is read afresh per paint and
 * never cached, since the compositor withdraws it the instant the
 * picture stops being valid -- and the race that leaves (the window came
 * back between the read and the draw) ends in an X error the permissive
 * handler over every paint here already absorbs. */
static int g_live_thumbs = 1;

void thumb_set_live(int live)
{
    g_live_thumbs = live ? 1 : 0;
}

/* The pixmap kicomp published for `win`, or for whichever ancestor frame
 * actually carries it -- same "the WM wraps the client in frames" walk as
 * resolve_composited_window(), and for the same reason: the compositor
 * knows the frame, `_NET_CLIENT_LIST` names the client. */
static Pixmap stowed_pixmap(Window win, Window *out_holder)
{
    static Atom prop;

    if (prop == None) {
        prop = XInternAtom(g_dpy, "_KICOMP_STOWED_PIXMAP", False);
    }

    Window probe = win;
    for (int hops = 0; hops < 5; hops++) {
        Atom type = None;
        int fmt = 0;
        unsigned long n = 0, after = 0;
        unsigned char *data = NULL;

        g_thumb_had_error = 0;
        if (XGetWindowProperty(g_dpy, probe, prop, 0, 1, False, XA_PIXMAP, &type, &fmt, &n, &after, &data) ==
                Success &&
            !g_thumb_had_error && data != NULL) {
            Pixmap pix = None;
            if (type == XA_PIXMAP && fmt == 32 && n >= 1) {
                pix = (Pixmap)((const unsigned long *)(const void *)data)[0];
            }
            XFree(data);
            if (pix != None) {
                *out_holder = probe;
                return pix;
            }
        }

        Window root_ret, parent, *kids = NULL;
        unsigned int n_kids = 0;
        g_thumb_had_error = 0;
        if (!XQueryTree(g_dpy, probe, &root_ret, &parent, &kids, &n_kids) || g_thumb_had_error) {
            break;
        }
        if (kids) {
            XFree(kids);
        }
        if (parent == None || parent == root_ret) {
            break;
        }
        probe = parent;
    }
    return None;
}

/* Draws that kept picture, if there is one. Returns 0 -- "nothing
 * painted", the same graceful outcome as a failed live thumbnail -- when
 * no compositor is keeping one: no kicomp, keep_hidden_contents off, or
 * a window that went away before it was ever painted. Must be called
 * with the permissive thumb_error_handler installed. */
static int paint_stowed(cairo_t *cr, Window win, double x, double y, double max_w, double max_h)
{
    Window holder = None;
    Pixmap pix = stowed_pixmap(win, &holder);
    if (pix == None) {
        return 0;
    }

    /* The visual is the *window's* -- a pixmap has only a depth, and
     * cairo needs to know how to read the bits, which for an ARGB window
     * (kiwm's own layers, a client with a 32-bit visual) is not what the
     * root visual would say. The size is the pixmap's own: it covers the
     * frame and its border, which is not the client window's geometry. */
    XWindowAttributes wa;
    g_thumb_had_error = 0;
    if (!XGetWindowAttributes(g_dpy, holder, &wa) || g_thumb_had_error) {
        return 0;
    }

    Window root_ret;
    int gx = 0, gy = 0;
    unsigned int gw = 0, gh = 0, gborder = 0, gdepth = 0;
    g_thumb_had_error = 0;
    if (!XGetGeometry(g_dpy, pix, &root_ret, &gx, &gy, &gw, &gh, &gborder, &gdepth) || g_thumb_had_error) {
        return 0; /* withdrawn between the read and here -- the race above */
    }
    if (gw == 0 || gh == 0 || (int)gdepth != wa.depth) {
        return 0;
    }

    cairo_surface_t *surf = cairo_xlib_surface_create(g_dpy, pix, wa.visual, (int)gw, (int)gh);
    if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(surf);
        return 0;
    }
    paint_scaled(cr, surf, (int)gw, (int)gh, x, y, max_w, max_h, NULL);
    cairo_surface_destroy(surf);
    /* And emphatically no XFreePixmap: see the file's note above. */
    return 1;
}

static int damage_available(void)
{
    if (!g_damage_checked) {
        g_damage_checked = 1;
        g_damage_ext_present = XDamageQueryExtension(g_dpy, &g_damage_event_base, &g_damage_error_base);
    }
    return g_damage_ext_present;
}

/* Live-thumbnail tracking: tooltip.c calls thumb_watch() for every window
 * a shown tooltip currently displays a thumbnail of (re-synced on every
 * show_popup(), see there), and thumb_unwatch_all() once that tooltip
 * closes or moves to different window(s). Each watched window gets an
 * XDamage handle (XDamageReportNonEmpty -- only care *that* something
 * changed, not the precise region); thumb_handle_event(), called from
 * xispanel.c's main event loop, sets g_thumb_dirty as notifications for a
 * watched window arrive, and tooltip_tick() polls/clears that flag once
 * per iteration via thumb_take_dirty() to decide whether to repaint.
 * This is what makes the thumbnail track the window's actual live
 * content (like plasmashell's/compiz's own live previews) instead of
 * being a single snapshot taken when the tooltip first opened, or --
 * worse -- looking like a slideshow of periodic screenshots if driven by
 * a blind timer instead of real damage events. */
#define THUMB_MAX_WATCHES 8
#define THUMB_MAX_HOLES 16
typedef struct {
    Window win; /* as passed by the caller (tooltip.c) -- only used for the idempotency check below */
    Damage damage;
    /* The ancestor thumb_watch() actually resolved `win` to (see
     * resolve_composited_window()) -- cached here so thumb_paint() can
     * skip straight to it on every subsequent frame instead of redoing
     * the whole "try the client window, fail, walk up to the parent"
     * dance (with its XSync round-trip) on every single repaint. At
     * video framerates that dance was the entire bottleneck: retried
     * every frame, it capped the achievable repaint rate at a couple of
     * frames a second regardless of how fast damage events arrived. */
    Window target;

    /* The composited pixmap for `target` and its cairo wrapper, both
     * held across frames. A window's composite pixmap keeps updating in
     * place as the window redraws -- that's the whole point of it -- so
     * re-naming it (and rebuilding a cairo surface around it) on every
     * repaint bought nothing and cost a round-trip plus two allocations
     * per frame, and defeated any caching cairo itself does per surface.
     * The one thing it *is* wrong across is the events that make the old
     * pixmap stale (resize, unmap/map, destroy) -- so instead of paying
     * that cost every frame to paper over a rare case, thumb_handle_
     * event() watches for exactly those (StructureNotify on `target`,
     * selected in thumb_watch()) and drops the cached pair, letting the
     * next thumb_paint() name a fresh one. `pix == None` simply means
     * "needs re-naming". */
    Pixmap pix;
    cairo_surface_t *surf;
    int w, h;        /* target's size as of when `pix` was named -- kept current by ConfigureNotify */
    Visual *visual;
    int mapped;      /* 0 while target is unmapped: nothing valid to draw, don't try */

    /* Set when thumb_watch() had to add StructureNotifyMask to `target`'s
     * event mask itself (it wasn't already selected) -- thumb_unwatch_
     * all() then takes it back off again, so a window we're no longer
     * watching stops feeding this process events. */
    int added_structure;

    /* Set when resolve_composited_window() had to redirect `target`
     * itself (see try_name_window_pixmap()'s doc comment) -- there being
     * no compositor to have already done it, most commonly. thumb_
     * unwatch_all() then calls XCompositeUnredirectWindow() to give the
     * reference back, mirroring added_structure just above. Automatic
     * mode means leaving it redirected would have no visible effect
     * either way (the server keeps compositing the window back exactly
     * as if unredirected) -- this is tidiness, not a correctness fix. */
    int self_redirected;

    /* X-DENSITY: while the client has a dense pixmap published
     * (_X_DENSITY_PIXMAP on `win`), it draws there and the window's own
     * contents -- hence the composite pixmap above -- stay frozen on the
     * last frame drawn before density was raised. The dense pixmap is
     * what is actually current, so it is what the thumbnail shows. It
     * belongs to the client: never freed here, only the cairo wrapper.
     * A Pixmap raises no Damage, and the protocol signals new contents by
     * rewriting the property, so thumb_handle_event() turns that
     * PropertyNotify into a repaint and flags the cache for a re-read.
     * dense_pix == None with dense_stale == 0 means "checked, none". */
    Pixmap dense_pix;
    cairo_surface_t *dense_surf;
    int dense_w, dense_h;
    int dense_stale;

    /* X-DENSITY holes (_X_DENSITY_PASSTHROUGH / _X_DENSITY_SOURCES): the
     * rectangles, in the client's logical pixels, where the dense pixmap
     * has nothing because a native child (a video) draws there. The
     * thumbnail fills them from the real window's composite pixmap --
     * live, at 1x, which is plenty at thumbnail size. hole_cw/ch is the
     * client's logical size and hole_ox/oy its offset inside `target` (a
     * WM frame has a titlebar and border the client does not). Re-read
     * together with the dense pixmap, on the same dense_stale flag. */
    int n_holes;
    int holes[THUMB_MAX_HOLES][4];
    int hole_cw, hole_ch, hole_ox, hole_oy;
} ThumbWatch;
static ThumbWatch g_watches[THUMB_MAX_WATCHES];
static int g_n_watches = 0;
static volatile sig_atomic_t g_thumb_dirty = 0;

/* Can anything a shown tooltip is drawing still change by itself?
 *
 * tooltip.c repaints a shown thumbnail on a timer as well as on damage
 * (its thumb_fallback_interval_ms(), roughly half the output's refresh
 * rate), because damage delivery for a GPU-presented window proved
 * unreliable -- see its doc comment. That backstop is only worth
 * anything for a picture that *moves*: a window on screen goes on
 * drawing into its pixmap, and a held one does too, which is also how
 * the hold gets renewed. The compositor's kept picture is the opposite
 * of that -- the window that drew it is not running, and the pixmap is
 * frozen until it comes back -- so polling it is round trips per second
 * for a picture that is the same every time.
 *
 * Only ever false with live_thumbs=no *and* nothing on screen being
 * watched: a hover over a window that is up draws live contents either
 * way, and wants the poll like it always did. */
int thumb_needs_poll(void)
{
    if (g_live_thumbs) {
        return 1;
    }
    for (int i = 0; i < g_n_watches; i++) {
        if (g_watches[i].mapped) {
            return 1;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* X-DENSITY: the client's dense pixmap                                 */
/* ------------------------------------------------------------------ */

static Atom density_pixmap_atom(void)
{
    static Atom a;
    if (a == None) {
        a = XInternAtom(g_dpy, "_X_DENSITY_PIXMAP", False);
    }
    return a;
}

/* Reads the pixmap `win` publishes, and the cairo-relevant facts about
 * it. Returns None when there isn't one, or when it can't be used (gone,
 * or a depth the window's visual wouldn't read correctly). Must be called
 * with the permissive thumb_error_handler installed. */
static Pixmap read_dense_pixmap(Window win, Visual **out_visual, int *out_w, int *out_h)
{
    Atom type = None;
    int fmt = 0;
    unsigned long n = 0, after = 0;
    unsigned char *data = NULL;

    g_thumb_had_error = 0;
    if (XGetWindowProperty(g_dpy, win, density_pixmap_atom(), 0, 1, False, AnyPropertyType, &type, &fmt, &n,
                           &after, &data) != Success ||
        g_thumb_had_error || data == NULL) {
        return None;
    }
    Pixmap pix = None;
    if (fmt == 32 && n >= 1) {
        pix = (Pixmap)((const unsigned long *)(const void *)data)[0];
    }
    XFree(data);
    if (pix == None) {
        return None;
    }

    XWindowAttributes wa;
    Window root_ret;
    int gx = 0, gy = 0;
    unsigned int gw = 0, gh = 0, gborder = 0, gdepth = 0;
    g_thumb_had_error = 0;
    if (!XGetWindowAttributes(g_dpy, win, &wa) || g_thumb_had_error) {
        return None;
    }
    if (!XGetGeometry(g_dpy, pix, &root_ret, &gx, &gy, &gw, &gh, &gborder, &gdepth) || g_thumb_had_error) {
        return None; /* the client freed it between the read and here */
    }
    if (gw == 0 || gh == 0 || (int)gdepth != wa.depth) {
        return None;
    }
    *out_visual = wa.visual;
    *out_w = (int)gw;
    *out_h = (int)gh;
    return pix;
}

static Atom density_atom(const char *name, Atom *cache)
{
    if (*cache == None) {
        *cache = XInternAtom(g_dpy, name, False);
    }
    return *cache;
}

static Atom passthrough_atom(void)
{
    static Atom a;
    return density_atom("_X_DENSITY_PASSTHROUGH", &a);
}

static Atom sources_atom(void)
{
    static Atom a;
    return density_atom("_X_DENSITY_SOURCES", &a);
}

/* Appends the rectangles `win` publishes in `atom` (`stride` values each:
 * 4 for passthrough, 5 for sources, whose trailing window id is of no use
 * to a thumbnail -- the real window shows the 1x copy of it anyway). */
static void read_hole_list(ThumbWatch *w, Atom atom, int stride)
{
    Atom type = None;
    int fmt = 0;
    unsigned long n = 0, after = 0;
    unsigned char *data = NULL;

    g_thumb_had_error = 0;
    if (XGetWindowProperty(g_dpy, w->win, atom, 0, THUMB_MAX_HOLES * 5, False, XA_CARDINAL, &type, &fmt, &n,
                           &after, &data) != Success ||
        g_thumb_had_error || data == NULL) {
        return;
    }
    if (fmt == 32) {
        const long *v = (const long *)(const void *)data;
        for (unsigned long i = 0; i + (unsigned long)stride <= n && w->n_holes < THUMB_MAX_HOLES;
             i += (unsigned long)stride) {
            if (v[i + 2] <= 0 || v[i + 3] <= 0) {
                continue;
            }
            for (int k = 0; k < 4; k++) {
                w->holes[w->n_holes][k] = (int)v[i + (unsigned long)k];
            }
            w->n_holes++;
        }
    }
    XFree(data);
}

/* Re-reads the holes and the geometry they are relative to. Only called
 * while a dense pixmap is in use, with the permissive error handler. */
static void watch_read_holes(ThumbWatch *w)
{
    w->n_holes = 0;
    read_hole_list(w, passthrough_atom(), 4);
    read_hole_list(w, sources_atom(), 5);
    if (w->n_holes == 0) {
        return;
    }
    XWindowAttributes wa;
    int ox = 0, oy = 0;
    Window child;
    g_thumb_had_error = 0;
    if (!XGetWindowAttributes(g_dpy, w->win, &wa) || g_thumb_had_error) {
        w->n_holes = 0;
        return;
    }
    if (w->target != w->win) {
        XTranslateCoordinates(g_dpy, w->win, w->target, 0, 0, &ox, &oy, &child);
    }
    if (g_thumb_had_error || wa.width <= 0 || wa.height <= 0) {
        w->n_holes = 0;
        return;
    }
    w->hole_cw = wa.width;
    w->hole_ch = wa.height;
    w->hole_ox = ox;
    w->hole_oy = oy;
}

static void watch_drop_dense(ThumbWatch *w)
{
    if (w->dense_surf) {
        cairo_surface_destroy(w->dense_surf);
        w->dense_surf = NULL;
    }
    w->dense_pix = None; /* the client's -- no XFreePixmap */
}

/* Brings the cached dense surface up to date. The same XID and size means
 * the same surface (the pixels changed behind it; paint_scaled() marks it
 * dirty). Returns 1 if there is a dense surface to draw from. */
static int watch_refresh_dense(ThumbWatch *w)
{
    if (w->dense_stale) {
        w->dense_stale = 0;
        Visual *vis = NULL;
        int dw = 0, dh = 0;
        Pixmap pix = read_dense_pixmap(w->win, &vis, &dw, &dh);
        if (pix == None) {
            watch_drop_dense(w);
        } else if (pix != w->dense_pix || dw != w->dense_w || dh != w->dense_h) {
            watch_drop_dense(w);
            cairo_surface_t *surf = cairo_xlib_surface_create(g_dpy, pix, vis, dw, dh);
            if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
                cairo_surface_destroy(surf);
            } else {
                w->dense_pix = pix;
                w->dense_surf = surf;
                w->dense_w = dw;
                w->dense_h = dh;
            }
        }
        if (w->dense_surf) {
            watch_read_holes(w);
        } else {
            w->n_holes = 0;
        }
    }
    return w->dense_surf != NULL;
}

/* Releases just the cached composited pixmap + cairo surface, leaving the
 * watch itself (damage handle, resolved target, event-mask change) in
 * place -- the next thumb_paint() re-names a fresh pixmap for the same
 * target. Freeing the pixmap is safe even once the window is gone: a
 * named composite pixmap outlives its window (it just stops updating),
 * which is exactly why it has to be explicitly dropped here rather than
 * relied on to go away on its own. */
static void watch_drop_pixmap(ThumbWatch *w)
{
    if (w->surf) {
        cairo_surface_destroy(w->surf);
        w->surf = NULL;
    }
    if (w->pix != None) {
        XFreePixmap(g_dpy, w->pix);
        w->pix = None;
    }
}

void thumb_watch(Window win)
{
    if (win == None || !thumb_available() || !damage_available()) {
        return;
    }
    for (int i = 0; i < g_n_watches; i++) {
        if (g_watches[i].win == win) {
            return; /* already watching */
        }
    }
    if (g_n_watches >= THUMB_MAX_WATCHES) {
        return; /* group tooltips stay well under this cap */
    }

    XErrorHandler prev = XSetErrorHandler(thumb_error_handler);

    /* Must create the Damage handle on the *same* window thumb_paint()
     * actually reads a composited pixmap from, not blindly on `win` --
     * on this KWin fork, `win` (the raw client window _NET_CLIENT_LIST
     * reports) very often isn't the one that's composite-redirected, an
     * ancestor frame is (see resolve_composited_window()'s doc comment).
     * Watching the wrong window silently never generates the damage
     * events this whole mechanism depends on -- it doesn't error, it
     * just never fires, which is much harder to notice than a crash. */
    XWindowAttributes wa;
    Pixmap pix = None;
    int self_redirected = 0;
    Window target = resolve_composited_window(win, &wa, &pix, &self_redirected);
    if (target == None) {
        /* Most often: the window is on a desktop that isn't showing, or
         * minimized, so there is nothing to name a pixmap from.
         *
         * live_thumbs=yes: ask for it to be put up (see ask_hold) and
         * let the next repaint try again -- by then it is on screen and
         * this resolves normally.
         *
         * live_thumbs=no: don't. thumb_paint()'s own slow path draws
         * kicomp's kept picture instead (paint_stowed()) on every call,
         * which is correct and cheap for a picture that doesn't change --
         * there is nothing here worth a continuous watch over, and
         * asking for a hold regardless of this setting was the bug: it
         * put the window back on screen and let it resume drawing (a
         * still-running application, unlike Firefox, just keeps
         * animating into that live pixmap once held), which is exactly
         * what live_thumbs=no promises not to do. Every call site in
         * thumb_paint() already makes this same choice -- this one, run
         * once up front by show_popup() before the first paint, was the
         * one left asking unconditionally. */
        if (g_live_thumbs) {
            ask_hold(win);
        }
        XSetErrorHandler(prev);
        return;
    }

    g_thumb_had_error = 0;
    Damage d = XDamageCreate(g_dpy, target, XDamageReportNonEmpty);
    XSync(g_dpy, False);
    if (g_thumb_had_error) {
        XFreePixmap(g_dpy, pix);
        XSetErrorHandler(prev);
        return; /* window closed between resolving `target` and here */
    }

    ThumbWatch *w = &g_watches[g_n_watches];
    w->win = win;
    w->damage = d;
    w->target = target;
    /* Keep the pixmap resolve_composited_window() already named instead
     * of freeing it and naming another one on the first paint -- it's the
     * same pixmap, and this is the cache thumb_paint() reads from. */
    w->pix = pix;
    w->surf = NULL;
    w->w = wa.width;
    w->h = wa.height;
    w->visual = wa.visual;
    w->mapped = 1; /* resolve_composited_window() only succeeds on an IsViewable window */
    w->self_redirected = self_redirected;
    w->dense_pix = None;
    w->dense_surf = NULL;
    w->dense_stale = 1; /* first paint looks */
    w->n_holes = 0;

    /* Invalidation signal for the cached pixmap above. Mostly redundant
     * -- ewmh_watch_init() already holds SubstructureNotifyMask on the
     * root, which delivers these for any *direct child of root*, and
     * `target` is normally either a client window or the WM frame around
     * it, both of which are. Selecting it here anyway covers the case
     * resolve_composited_window()'s multi-hop walk exists for in the
     * first place (a WM that nests frames more than one deep, where
     * `target` is not a root child and root's mask says nothing about
     * it). Preserves the existing mask rather than replacing it --
     * XSelectInput overwrites this client's whole mask on the window, and
     * xispanel holds PropertyChangeMask on client windows for the polling
     * widgets (see ewmh_watch_windows(), which ORs the same way). */
    w->added_structure = 0;
    if (!(wa.your_event_mask & StructureNotifyMask)) {
        XSelectInput(g_dpy, target, wa.your_event_mask | StructureNotifyMask);
        w->added_structure = 1;
    }

    XSetErrorHandler(prev);
    g_n_watches++;
}

void thumb_unwatch_all(void)
{
    if (g_n_watches == 0) {
        return;
    }
    XErrorHandler prev = XSetErrorHandler(thumb_error_handler);
    for (int i = 0; i < g_n_watches; i++) {
        g_thumb_had_error = 0;
        watch_drop_pixmap(&g_watches[i]);
        watch_drop_dense(&g_watches[i]);
        XDamageDestroy(g_dpy, g_watches[i].damage); /* BadDamage if the window already closed -- ignored, same as everywhere else */
        if (g_watches[i].self_redirected) {
            g_thumb_had_error = 0;
            XCompositeUnredirectWindow(g_dpy, g_watches[i].target, CompositeRedirectAutomatic);
            /* BadValue/BadMatch if the window already closed -- ignored, same tradeoff as XDamageDestroy above. */
        }
        if (g_watches[i].added_structure) {
            /* Re-read rather than restoring the mask thumb_watch() saw:
             * ewmh_watch_windows() may legitimately have added
             * PropertyChangeMask to this same window in between (it runs
             * on every _NET_CLIENT_LIST change), and writing back the
             * stale mask would silently drop it, leaving the tasklist
             * blind to that window's title changes. Clearing only the one
             * bit we added is correct regardless of what else happened.
             * The round-trip is affordable here -- this runs on tooltip
             * close, not per frame. */
            XWindowAttributes wa;
            g_thumb_had_error = 0;
            if (XGetWindowAttributes(g_dpy, g_watches[i].target, &wa) && !g_thumb_had_error) {
                XSelectInput(g_dpy, g_watches[i].target, wa.your_event_mask & ~StructureNotifyMask);
            }
        }
    }
    XSetErrorHandler(prev);
    g_n_watches = 0;
    g_thumb_dirty = 0;
}

/* Drops the cached composited pixmap of any watch whose `target` this
 * structure event refers to, and keeps its cached geometry/map state
 * current -- see ThumbWatch::pix's doc comment for why the cache is
 * invalidated by event instead of simply not existing.
 *
 * Deliberately does *not* report the event as consumed (thumb_handle_
 * event() returns 0 for these): xispanel.c's dispatch chain is a
 * `else if` ladder, and its own ConfigureNotify branch -- the only signal
 * it has for a window changing output -- comes after this one. Reporting
 * a ConfigureNotify as handled here would silently stop that re-poll for
 * as long as a thumbnail tooltip happens to be open. */
static void note_structure_event(const XEvent *ev)
{
    Window w = None;
    switch (ev->type) {
    case ConfigureNotify:
        w = ev->xconfigure.window;
        break;
    case MapNotify:
        w = ev->xmap.window;
        break;
    case UnmapNotify:
        w = ev->xunmap.window;
        break;
    case DestroyNotify:
        w = ev->xdestroywindow.window;
        break;
    default:
        return;
    }
    for (int i = 0; i < g_n_watches; i++) {
        if (g_watches[i].target != w) {
            continue;
        }
        watch_drop_pixmap(&g_watches[i]);
        g_watches[i].dense_stale = 1; /* the hole offsets inside the frame may have moved */
        if (ev->type == ConfigureNotify) {
            g_watches[i].w = ev->xconfigure.width;
            g_watches[i].h = ev->xconfigure.height;
        } else {
            g_watches[i].mapped = (ev->type == MapNotify);
        }
        /* Repaint on the next tick: the popup is currently showing pixels
         * from a pixmap that just went stale, and for a resize the frame
         * after this one is a different size. */
        g_thumb_dirty = 1;
        break;
    }
}

int thumb_handle_event(const XEvent *ev)
{
    if (g_n_watches > 0) {
        note_structure_event(ev); /* returns 0 below either way -- see its doc comment */
        if (ev->type == PropertyNotify &&
            (ev->xproperty.atom == density_pixmap_atom() || ev->xproperty.atom == passthrough_atom() ||
             ev->xproperty.atom == sources_atom())) {
            /* New dense frame (or density raised/dropped): no Damage for
             * a Pixmap, so this is the only signal. Not consumed -- other
             * widgets may care about the same window. */
            for (int i = 0; i < g_n_watches; i++) {
                if (g_watches[i].win == ev->xproperty.window) {
                    g_watches[i].dense_stale = 1;
                    g_thumb_dirty = 1;
                }
            }
        }
    }
    if (!damage_available() || ev->type != g_damage_event_base + XDamageNotify) {
        return 0;
    }
    const XDamageNotifyEvent *dev = (const XDamageNotifyEvent *)ev;
    /* Acknowledges the event and resets the reported region -- required
     * even for a damage handle we're no longer tracking (a stale event
     * for a just-unwatched window), otherwise the server keeps queuing
     * more for it. */
    XDamageSubtract(g_dpy, dev->damage, None, None);
    for (int i = 0; i < g_n_watches; i++) {
        if (g_watches[i].damage == dev->damage) {
            g_thumb_dirty = 1;
            break;
        }
    }
    return 1;
}

int thumb_take_dirty(void)
{
    if (!g_thumb_dirty) {
        return 0;
    }
    g_thumb_dirty = 0;
    return 1;
}

/* Tries to get a live composited pixmap for exactly `win`. Returns None
 * (leaving *out_wa / *out_self_redirected untouched) on any failure --
 * BadMatch is common here on a reparenting WM, where the *client* window
 * itself was never individually redirected, only its WM-added frame
 * around it (see thumb_paint()'s fallback below).
 *
 * `XCompositeNameWindowPixmap` only ever works on a window that's
 * actually redirected to offscreen storage. With a compositor running,
 * that's already true for every top-level window -- redirecting is what
 * "compositing" means -- so the first attempt below just succeeds and
 * this never touches the extension's write side at all. Without one,
 * nothing has redirected `win` yet, so the first attempt BadMatches; the
 * fallback redirects it *ourselves* (`CompositeRedirectAutomatic`, not
 * `Manual` -- Automatic is the mode where the X server keeps compositing
 * the window back to the screen exactly as if it were never redirected,
 * so self-redirecting here has no visible effect on the window and needs
 * no separate present/copy-back logic on our side) and retries once. Sets
 * *out_self_redirected on that path so the caller can drop the
 * redirection again once it's done with the window -- see
 * ThumbWatch::self_redirected. */
static Pixmap try_name_window_pixmap(Window win, XWindowAttributes *out_wa, int *out_self_redirected)
{
    if (!XGetWindowAttributes(g_dpy, win, out_wa) || g_thumb_had_error || out_wa->map_state != IsViewable ||
        out_wa->width <= 0 || out_wa->height <= 0) {
        return None;
    }
    Pixmap pix = XCompositeNameWindowPixmap(g_dpy, win);
    XSync(g_dpy, False);
    if (!g_thumb_had_error && pix != None) {
        return pix;
    }

    g_thumb_had_error = 0;
    XCompositeRedirectWindow(g_dpy, win, CompositeRedirectAutomatic);
    /* BadAccess here just means *this client* already redirected `win`
     * (a previous call on this same window, e.g. a still-open tooltip
     * that lost and re-gained the pixmap after a resize) -- harmless,
     * proceed to the retry either way. Any other error (BadWindow: win
     * closed mid-call) means the retry below fails too and we report
     * None, same as ever. */
    g_thumb_had_error = 0;
    pix = XCompositeNameWindowPixmap(g_dpy, win);
    XSync(g_dpy, False);
    if (g_thumb_had_error || pix == None) {
        return None;
    }
    if (out_self_redirected) {
        *out_self_redirected = 1;
    }
    return pix;
}

/* Walks from `win` up through its ancestors (capped at 4 hops) looking
 * for whichever one actually names a live composited pixmap --
 * reparenting WMs (KWin included) often only redirect the frame window
 * they wrap the client in, not the raw client window _NET_CLIENT_LIST
 * reports (see the file comment). Returns None (leaving out_wa/out_pix
 * untouched) if nothing up the chain works. Must be called with the
 * permissive thumb_error_handler already installed (both thumb_paint()
 * and thumb_watch() do this themselves) -- every X call here can fail on
 * an ordinary "window closed mid-query" race, not just the redirect
 * mismatch this is nominally for. */
static Window resolve_composited_window(Window win, XWindowAttributes *out_wa, Pixmap *out_pix,
                                         int *out_self_redirected)
{
    if (out_self_redirected) {
        *out_self_redirected = 0;
    }
    g_thumb_had_error = 0;
    Pixmap pix = try_name_window_pixmap(win, out_wa, out_self_redirected);
    if (pix != None) {
        *out_pix = pix;
        return win;
    }

    g_thumb_had_error = 0;
    Window root_ret, parent, *kids = NULL;
    unsigned int n_kids = 0;
    Window probe = win;
    for (int hops = 0; hops < 4; hops++) {
        g_thumb_had_error = 0; /* stale failure from the previous hop's try_name_window_pixmap()
                                 * would otherwise look like *this* hop's XQueryTree failed */
        if (!XQueryTree(g_dpy, probe, &root_ret, &parent, &kids, &n_kids) || g_thumb_had_error) {
            break;
        }
        if (kids) {
            XFree(kids);
            kids = NULL;
        }
        if (parent == None || parent == root_ret) {
            break;
        }
        pix = try_name_window_pixmap(parent, out_wa, out_self_redirected);
        if (pix != None) {
            *out_pix = pix;
            return parent;
        }
        probe = parent;
    }
    return None;
}

/* Draws `surf` (a `sw` x `sh` composited window surface) scaled to fit
 * inside [x,y,max_w,max_h], preserving aspect ratio, centered, never
 * upscaled. Both the caller's `cr` target and `surf` are X pixmaps, which
 * is what makes this one server-side XRender composite with a scaling
 * transform rather than a full download-scale-upload of the source window
 * -- see TooltipPopup::back_pix's doc comment in tooltip.c. */
static void paint_scaled(cairo_t *cr, cairo_surface_t *surf, int sw, int sh, double x, double y, double max_w,
                          double max_h, ThumbRect *out)
{
    double scale = max_w / sw < max_h / sh ? max_w / sw : max_h / sh;
    if (scale > 1.0) {
        scale = 1.0; /* never upscale a small window past its real size */
    }
    double draw_w = sw * scale;
    double draw_h = sh * scale;
    double dx = x + (max_w - draw_w) / 2.0;
    double dy = y + (max_h - draw_h) / 2.0;
    if (out) {
        out->x = dx;
        out->y = dy;
        out->w = draw_w;
        out->h = draw_h;
    }

    /* The composited pixmap's contents are rewritten by the X server as
     * the window redraws -- entirely behind cairo's back. Without this,
     * cairo is free to keep serving a representation it built earlier
     * (see the EXTEND_PAD note below for the one it actually builds), and
     * the thumbnail freezes on whichever frame it first drew while still
     * repainting at full rate. Only matters now that the surface is
     * cached across frames; when it was rebuilt per paint the question
     * never arose. */
    cairo_surface_mark_dirty(surf);

    cairo_save(cr);
    cairo_translate(cr, dx, dy);
    cairo_scale(cr, scale, scale);
    cairo_set_source_surface(cr, surf, 0, 0);

    /* EXTEND_PAD, not cairo's default EXTEND_NONE, is what keeps this a
     * genuine zero-copy server-side composite. XRender has no equivalent
     * of EXTEND_NONE, so cairo emulates it by copying the whole source
     * into a fresh pixmap with a 1px transparent border and compositing
     * from *that* -- for a 1080p window that's an 8 MB server-side copy
     * standing between us and the actual draw (and it's the copy cairo
     * was caching, i.e. the freeze above). EXTEND_PAD maps straight onto
     * RENDER's RepeatPad, so the live pixmap is used as the source
     * picture directly. The two modes only differ *outside* the source
     * rectangle, and the cairo_rectangle()/cairo_fill() below covers
     * exactly the source rectangle and nothing more -- cairo_paint()
     * would have filled the whole clip and let PAD smear the edge pixels
     * across it. */
    cairo_pattern_t *pat = cairo_get_source(cr);
    cairo_pattern_set_extend(pat, CAIRO_EXTEND_PAD);
    cairo_pattern_set_filter(pat, CAIRO_FILTER_BILINEAR);
    cairo_rectangle(cr, 0, 0, sw, sh);
    cairo_fill(cr);
    cairo_restore(cr);
}

/* _KIWM_CAPTURE_EXCLUDE (kiwm/PROTOCOL.md): a window the user keeps out of
 * screen captures must not be in a thumbnail either -- the thumbnail is
 * pixels of *this* window, the panel's, and the panel is on screen. Nothing
 * to configure: it is the same property the window menu's "Hide from screen
 * capture" check mark reads. Asked of the window and remembered for a moment,
 * so a thumbnail repainted at the window's damage rate is not a round trip
 * per frame. */
#define EXCL_CACHE 8
#define EXCL_TTL_MS 400
static struct { Window win; uint64_t until; int excluded, w, h; } g_excl[EXCL_CACHE];

static int thumb_excluded(Window win, int *out_w, int *out_h)
{
    uint64_t now = now_ms();
    int slot = -1, oldest = 0;
    for (int i = 0; i < EXCL_CACHE; i++) {
        if (g_excl[i].win == win && g_excl[i].until > now) {
            *out_w = g_excl[i].w;
            *out_h = g_excl[i].h;
            return g_excl[i].excluded;
        }
        if (g_excl[i].win == win) {
            slot = i;
        }
        if (g_excl[i].until < g_excl[oldest].until) {
            oldest = i;
        }
    }
    if (slot < 0) {
        slot = oldest;
    }

    static Atom atom;
    if (!atom) {
        atom = XInternAtom(g_dpy, "_KIWM_CAPTURE_EXCLUDE", False);
    }
    Atom type;
    int fmt;
    unsigned long n, after;
    unsigned char *data = NULL;
    int excluded = 0;
    /* The window being hovered can close between the tasklist listing it
     * and this paint -- a routine race, not worth a line in the log each
     * time the (400 ms) cache expires. Both requests are round trips, so
     * the error is delivered before they return. */
    XErrorHandler prev = XSetErrorHandler(thumb_error_handler);
    g_thumb_had_error = 0;
    if (XGetWindowProperty(g_dpy, win, atom, 0, 1, False, XA_CARDINAL, &type, &fmt, &n, &after, &data) == Success &&
        !g_thumb_had_error) {
        excluded = type == XA_CARDINAL && fmt == 32 && n > 0 && *(unsigned long *)data != 0;
        if (data) {
            XFree(data);
        }
    }
    XWindowAttributes wa = { 0 };
    if (excluded && !XGetWindowAttributes(g_dpy, win, &wa)) {
        wa.width = wa.height = 0;
    }
    XSetErrorHandler(prev);
    g_thumb_had_error = 0;
    g_excl[slot].win = win;
    g_excl[slot].until = now + EXCL_TTL_MS;
    g_excl[slot].excluded = excluded;
    g_excl[slot].w = *out_w = wa.width;
    g_excl[slot].h = *out_h = wa.height;
    return excluded;
}

/* What stands in for an excluded window's picture: the same box the picture
 * would have had (aspect ratio kept, never upscaled, centred), flat. */
static void paint_excluded(cairo_t *cr, int sw, int sh, double x, double y, double max_w, double max_h)
{
    if (sw <= 0 || sh <= 0) {
        sw = (int)max_w;
        sh = (int)max_h;
    }
    double scale = max_w / sw < max_h / sh ? max_w / sw : max_h / sh;
    if (scale > 1.0) {
        scale = 1.0;
    }
    double dw = sw * scale, dh = sh * scale;
    double dx = x + (max_w - dw) / 2.0, dy = y + (max_h - dh) / 2.0;
    cairo_save(cr);
    cairo_rectangle(cr, dx, dy, dw, dh);
    cairo_set_source_rgb(cr, 0.12, 0.12, 0.12);
    cairo_fill_preserve(cr);
    cairo_set_source_rgba(cr, 1, 1, 1, 0.25);
    cairo_set_line_width(cr, 1.0);
    cairo_stroke(cr);
    cairo_restore(cr);
}

/* The cached composite pixmap + cairo surface for a watch, named if an
 * invalidating event dropped them. 0 if it can't be had right now. Run
 * with thumb_error_handler installed. */
static int watch_ensure_surface(ThumbWatch *w)
{
    if (w->pix == None) {
        g_thumb_had_error = 0;
        Pixmap fresh = XCompositeNameWindowPixmap(g_dpy, w->target);
        XSync(g_dpy, False);
        if (g_thumb_had_error || fresh == None) {
            return 0;
        }
        w->pix = fresh;
    }
    if (!w->surf) {
        w->surf = cairo_xlib_surface_create(g_dpy, w->pix, w->visual, w->w, w->h);
        if (cairo_surface_status(w->surf) != CAIRO_STATUS_SUCCESS) {
            watch_drop_pixmap(w);
            return 0;
        }
    }
    return 1;
}

/* Fills the dense pixmap's holes (where a native child draws) from the
 * real window's composite pixmap, which has the child's live pixels. `r`
 * is where the dense image went; one hole is one XRender composite
 * reduced to thumbnail size, no copy. */
static void paint_holes(cairo_t *cr, ThumbWatch *w, const ThumbRect *r)
{
    if (w->n_holes == 0 || !watch_ensure_surface(w)) {
        return;
    }
    cairo_surface_mark_dirty(w->surf);
    cairo_save(cr);
    cairo_translate(cr, r->x, r->y);
    cairo_scale(cr, r->w / w->hole_cw, r->h / w->hole_ch);
    for (int i = 0; i < w->n_holes; i++) {
        cairo_save(cr);
        cairo_rectangle(cr, w->holes[i][0], w->holes[i][1], w->holes[i][2], w->holes[i][3]);
        cairo_clip(cr);
        cairo_set_source_surface(cr, w->surf, -w->hole_ox, -w->hole_oy);
        cairo_pattern_t *pat = cairo_get_source(cr);
        cairo_pattern_set_extend(pat, CAIRO_EXTEND_PAD);
        cairo_pattern_set_filter(pat, CAIRO_FILTER_BILINEAR);
        cairo_paint(cr);
        cairo_restore(cr);
    }
    cairo_restore(cr);
}

int thumb_has_picture(Window win)
{
    if (win == None || !thumb_available()) {
        return 0;
    }
    int ex_w, ex_h;
    if (thumb_excluded(win, &ex_w, &ex_h)) {
        return 1; /* the placeholder box is a picture, of a sort */
    }
    XErrorHandler prev = XSetErrorHandler(thumb_error_handler);
    XWindowAttributes wa;
    g_thumb_had_error = 0;
    int ok = XGetWindowAttributes(g_dpy, win, &wa) && !g_thumb_had_error;
    int has = 0;
    if (ok && wa.map_state == IsViewable) {
        has = 1; /* on screen: live contents to draw */
    } else if (ok && g_live_thumbs) {
        /* Off screen, but a hold can put it up for a live picture --
         * provided someone is compositing (ask_hold() itself refuses
         * otherwise, and without a compositor there is no kept
         * picture either). */
        has = compositor_active();
    } else if (ok) {
        Window holder = None;
        has = stowed_pixmap(win, &holder) != None;
    }
    XSetErrorHandler(prev);
    g_thumb_had_error = 0;
    return has;
}

int thumb_paint(cairo_t *cr, Window win, double x, double y, double max_w, double max_h)
{
    if (!thumb_available()) {
        return 0;
    }

    int ex_w = 0, ex_h = 0;
    if (thumb_excluded(win, &ex_w, &ex_h)) {
        paint_excluded(cr, ex_w, ex_h, x, y, max_w, max_h);
        return 1;
    }

    XErrorHandler prev = XSetErrorHandler(thumb_error_handler);
    g_thumb_had_error = 0;

    XWindowAttributes wa;
    Pixmap pix = None;

    /* Fast path: if `win` is currently being watched, everything this
     * paint needs is already cached -- which ancestor is actually
     * composite-redirected (ThumbWatch::target), that target's live
     * pixmap and cairo surface (ThumbWatch::pix/surf), and its geometry,
     * kept current by note_structure_event(). So the steady-state repaint
     * issues *no X requests of its own at all* beyond the one XRender
     * composite cairo emits: no round-trip, no XSync, no allocation.
     * That's what lets damage-driven repaints (many times a second for
     * video content) keep up -- redoing the full "try the client, fail,
     * walk up to the parent, XSync to confirm" dance from scratch on
     * every frame (the slow path below) was the original bottleneck,
     * capping the real-world repaint rate at a couple of frames a second
     * no matter how fast damage events arrived. Any async X error from a
     * since-closed window is silently absorbed by the process-wide
     * permissive handler once this function's own temporary one is
     * restored below -- same "log and continue" tradeoff already made
     * everywhere else here. */
    for (int i = 0; i < g_n_watches; i++) {
        if (g_watches[i].win != win) {
            continue;
        }
        ThumbWatch *w = &g_watches[i];
        if (w->mapped && watch_refresh_dense(w)) {
            ThumbRect r;
            paint_scaled(cr, w->dense_surf, w->dense_w, w->dense_h, x, y, max_w, max_h, &r);
            paint_holes(cr, w, &r);
            XSetErrorHandler(prev);
            return 1;
        }
        if (!w->mapped || w->w <= 0 || w->h <= 0) {
            /* Minimized/unmapped since the tooltip opened -- there is no
             * live content to show. Same graceful "leave the reserved
             * space blank" outcome the callers already handle.
             *
             * Unless it is merely away with its desktop, which is what
             * the hold is for: asking here is also what *renews* it, so
             * a tooltip that stays open keeps the window up simply by
             * repainting, and one that closes stops asking.
             *
             * Or, with live_thumbs=no, what the compositor kept of it --
             * no hold at all then, which is the point: see paint_stowed()
             * and thumb_set_live(). */
            int painted = 0;
            if (g_live_thumbs) {
                ask_hold(w->win);
            } else {
                painted = paint_stowed(cr, w->win, x, y, max_w, max_h);
            }
            XSetErrorHandler(prev);
            return painted;
        }
        /* First paint after an invalidating structure event (or after a
         * failed attempt) names a fresh pixmap for the same target. The
         * XSync inside is affordable *here* precisely because this is no
         * longer the per-frame path. On failure fall through to the slow
         * path rather than giving up: the cached `target` can genuinely
         * go stale if the WM re-parents the window while the tooltip is
         * open, and a full re-resolve finds the new frame. If the window
         * is simply gone, the slow path fails too and returns 0. */
        if (!watch_ensure_surface(w)) {
            break;
        }
        paint_scaled(cr, w->surf, w->w, w->h, x, y, max_w, max_h, NULL);
        renew_hold(w->win);
        XSetErrorHandler(prev);
        return 1;
    }

    if (pix == None) {
        /* Not watched, so nothing cached: ask once. A dense pixmap beats
         * the composite one for the reason given at ThumbWatch::dense_pix. */
        Visual *dvis = NULL;
        int dw = 0, dh = 0;
        Pixmap dense = read_dense_pixmap(win, &dvis, &dw, &dh);
        if (dense != None) {
            cairo_surface_t *dsurf = cairo_xlib_surface_create(g_dpy, dense, dvis, dw, dh);
            if (cairo_surface_status(dsurf) == CAIRO_STATUS_SUCCESS) {
                paint_scaled(cr, dsurf, dw, dh, x, y, max_w, max_h, NULL);
                cairo_surface_destroy(dsurf);
                XSetErrorHandler(prev);
                thumb_watch(win);
                return 1;
            }
            cairo_surface_destroy(dsurf);
        }
    }

    if (pix == None) {
        /* win isn't currently watched at all -- e.g. a grouped tooltip
         * past THUMB_MAX_WATCHES, or a caller that paints without ever
         * calling thumb_watch() -- fall back to the full resolve, a
         * one-off cost in that case. (show_popup() now calls thumb_
         * watch() before its first paint_popup(), so the common case
         * always hits the fast path above instead of here -- see its
         * call-order comment in tooltip.c.) Any redirect try_name_
         * window_pixmap() has to add here to succeed is deliberately not
         * tracked for later XCompositeUnredirectWindow -- there's no
         * ThumbWatch slot for this window to remember it in, and per the
         * XComposite spec the server drops it on its own once either the
         * window or this process goes away, so it's a one-off, bounded
         * cost rather than a real leak. */
        g_thumb_had_error = 0;
        if (resolve_composited_window(win, &wa, &pix, NULL) == None) {
            /* Same two answers for a window with no contents of its own
             * as on the watched path above. */
            int painted = 0;
            if (g_live_thumbs) {
                ask_hold(win);
            } else {
                painted = paint_stowed(cr, win, x, y, max_w, max_h);
            }
            XSetErrorHandler(prev);
            return painted;
        }
    }

    cairo_surface_t *surf = cairo_xlib_surface_create(g_dpy, pix, wa.visual, wa.width, wa.height);
    if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(surf);
        XFreePixmap(g_dpy, pix);
        XSetErrorHandler(prev);
        return 0;
    }

    paint_scaled(cr, surf, wa.width, wa.height, x, y, max_w, max_h, NULL);

    cairo_surface_destroy(surf);
    XFreePixmap(g_dpy, pix);
    XSetErrorHandler(prev);

    /* It draws now, so start watching it properly. The usual reason a
     * window reaches the slow path twice in a row is that it wasn't on
     * screen when show_popup() tried to watch it -- a window on another
     * desktop, now held up for its picture -- and without this the
     * tooltip would keep re-resolving it from scratch on every frame
     * instead of following its damage. Idempotent and capped, so a
     * grouped tooltip past THUMB_MAX_WATCHES simply stays on this
     * path. */
    thumb_watch(win);
    return 1;
}
