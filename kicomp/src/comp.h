/*
 * kicomp - shared types and global compositor state.
 *
 * Every other module includes this header. The global `comp` instance is
 * defined in main.c (same arrangement as kiwm's wm.h/main.c).
 *
 * Deliberately mirrors kiwm-kicomp-projeto.md's vocabulary: output is the
 * unit of presentation (section 4/18), the compositor keeps only a visual
 * mirror of the WM's logical state (section 33), and nothing here may be
 * required for kiwm to work on its own (section 31).
 */
#ifndef KICOMP_COMP_H
#define KICOMP_COMP_H

#include <xcb/xcb.h>
#include <xcb/composite.h>
#include <xcb/damage.h>
#include <xcb/xfixes.h>
#include <xcb/render.h>
#include <xcb/randr.h>

#include <stdbool.h>
#include <stdint.h>

#define MAX_OUTPUTS      16
#define MAX_SCENE_NODES 512

typedef struct CompRect {
    int x, y, w, h;
} CompRect;

/* What changed, as a handful of rectangles. The type lives here because
 * an output carries one; everything you can *do* with it is in region.h.
 * Deliberately client-side rather than an XFixes region -- see that
 * header for why. */
#define COMP_REGION_MAX 16
typedef struct CompRegion {
    CompRect rects[COMP_REGION_MAX];
    int count;
    bool full;     /* "everything": output_damage_all(), or an overflow */
} CompRegion;

/* Intersection in root coordinates. Returns false (and leaves *out
 * untouched) when the two rectangles don't overlap at all -- that's the
 * "is this window visible on this output" test of section 26. */
bool rect_intersect(const CompRect *a, const CompRect *b, CompRect *out);

/* Runtime capability detection (section 17/30). Never branch on "is this
 * XiS" -- branch on whether the specific capability answered. */
/* A 4x4 transform, defined here rather than in transform.h because an
 * output carries one (its lens, below) and transform.h is written in
 * terms of the types declared here -- the operations on it are still
 * that file's, and this is only where the shape of it lives. */
typedef struct CompTransform {
    float m[4][4];
} CompTransform;

/* X-DENSITY's holes in a dense pixmap (density.h, comp.h's
 * density_through/density_sources). A handful: an app has one video in a
 * window, not dozens, and anything past this is drawn as the hole it is.
 *
 * A source is a window of the client's own, redirected by it, that it
 * renders at the density: named here, its Damage followed, imported by
 * the renderer like any dense pixmap. */
#define DENSITY_MAX_AREAS 4

typedef struct CompDensitySource {
    CompRect rect;                  /* client-relative, logical */
    xcb_window_t window;
    xcb_pixmap_t pixmap;            /* NameWindowPixmap; 0 while unusable */
    xcb_damage_damage_t damage;

    int width, height;              /* the pixmap's */
    uint8_t depth;
    bool damage_pending;
    xcb_render_picture_t picture;   /* the XRender backend's, cached */
} CompDensitySource;

/* How many covering rectangles a window remembers, and how many opaque
 * windows a scene subtracts from the ones beneath. Small on purpose: past
 * a handful the rectangles cost more to carry than the pixels they save,
 * and a desktop rarely has more opaque windows than this stacked over
 * one spot. */
#define MAX_COVERS 8

typedef struct CompCaps {
    bool composite;      /* Composite extension present */
    bool overlay;        /* Composite >= 0.3, i.e. the overlay window exists */
    bool damage;
    bool xfixes;
    bool render;
    bool randr;
    bool shape;          /* SHAPE: non-rectangular windows, rounded corners */
    bool xkb;            /* XKB, for the one thing here that needs it: the
                          * bell. Which window rang is not in core X at
                          * all -- the core protocol's bell is a sound
                          * with no sender -- so a visual bell has to ask
                          * XKB for BellNotify. */
    bool present;        /* Present extension: vblank-timed presentation */
    bool dri3;           /* DRI3: dma-bufs behind pixmaps, both ways (dri3.h) */
    /* X-SCALE: per-CRTC scanout sources (xscale.h). What
     * makes a scaled output *sharp*: without it a scaled output (a RandR
     * transform) is drawn at its logical size and magnified by the
     * server, correct but blurry. It also takes whole frames presented
     * straight to a scaled CRTC (XScalePresentCrtcScanout), flipped onto
     * it where the server can, instead of a source the server copies
     * from (xscale.h). */
    bool xscale;
    bool flip_per_crtc;  /* XiS per-CRTC FLIP -- not probed yet (Fase 8) */
} CompCaps;

/* No output at all, where an output id is expected. */
#define COMP_NO_OUTPUT (-1)

/* How much of the desktops nobody is showing is kept live (the
 * live_windows= key below, and the effects' own, which share the scale).
 * Minus one is "not said": an effect whose section leaves it out follows
 * the global one. */
typedef enum {
    COMP_LIVE_INHERIT = -1,
    COMP_LIVE_DESKTOP = 0,   /* the desktop you are on; nothing is held */
    COMP_LIVE_ACTIVE,        /* ...and the last-used window of each other */
    COMP_LIVE_ALL,           /* every window of every desktop */
} CompLiveWindows;

/* Parses desktop | active | all (and the effects' older spellings of
 * the same three: none, active_only); -1 for anything else. */
int comp_live_windows_parse(const char *value);

/* The setting in force for an effect: its own, or the global one where
 * its section said nothing. */
CompLiveWindows comp_live_windows_resolve(CompLiveWindows own);

/* One output = one scene, one drawable, one clock, one presentation
 * (section 18). */
typedef struct CompOutput {
    int id;
    char name[32];

    /* Two rectangles, and the difference between them is this project's
     * whole HiDPI story (section 56).
     *
     *   rect      the *logical* box: where windows live, in root
     *             coordinates. Everything above the renderer -- the
     *             scene, the effects, damage, the WM itself -- works in
     *             these coordinates and nothing else.
     *   physical  what the target is drawn at: the CRTC's mode size when
     *             the output is scaled and sourced (below), at the logical
     *             box's origin; bigger than `rect` by `scale`.
     *
     * At scale 1.0 they are the same rectangle, which is the whole of
     * what every output was before scaling existed.
     *
     * The compositor draws the logical scene into a physical-sized
     * target, magnifying it. That is what makes a 4K monitor show a
     * 1920-wide desktop *sharply* -- with X-DENSITY (density.h) the
     * clients redraw their own contents at the same factor, so what gets
     * magnified is only the windows that didn't. */
    CompRect rect;       /* logical, root coordinates */
    CompRect physical;   /* what the CRTC actually scans out */
    float scale;         /* physical / logical; 1.0 = not scaled */

    /* A scaled output -- a RandR transform makes its footprint in the
     * root, `rect`, smaller than its mode -- whose CRTC takes an
     * X-SCALE scanout source (xscale.h): it is drawn at
     * `physical` size and handed to the server. A scaled output without
     * one is drawn at its logical size (scale 1) and magnified by the
     * server instead. `physical` keeps the logical box's origin either
     * way, so only its size tells the two apart. */
    bool sourced;
    bool source_set;          /* the server has it */
    bool source_suspended;    /* given back for now (unredirect, refusal) */
    /* Its frames go to the CRTC by X-SCALE presentation, buffer by
     * buffer, rather than through a source drawable (xscale.h). */
    bool source_presented;
    /* X-SCALE: a presented output whose CRTC is rotated or reflected
     * (RandR bits; 0 or 1 = upright) has its frames drawn in the CRTC's
     * scanout orientation, scanout_w x scanout_h, while `physical` stays
     * the upright picture everything else (damage, captures) works in. */
    uint16_t scanout_rotation;
    int scanout_w, scanout_h;
    xcb_pixmap_t source_pixmap;           /* XRender's finished frames */
    xcb_render_picture_t source_picture;

    double refresh_hz;   /* per-output, never a session-wide constant (section 46) */

    /* The RandR CRTC scanning this output out, when there is one. What
     * Present needs to be told so a frame is timed against *this*
     * monitor's vblank rather than against whichever one the server would
     * have picked -- and, later, what a per-CRTC flip is aimed at. */
    xcb_randr_crtc_t crtc;

    bool dirty;          /* section 39: never repaint an output "just in case" */

    /* Counts every post of real damage on this output (not the nudge
     * output_request_frame() gives a repaint). The capture protocol
     * answers a second REQUEST with UNCHANGED while this has not moved
     * since the last picture it made (capture.c). */
    uint64_t damage_serial;

    /* *What* changed on it, in root coordinates, since it was last
     * painted. `dirty` says whether to paint at all; this says how much
     * of it to paint. A dirty output whose region is empty is repainted
     * whole -- so any path that marks an output dirty without saying
     * where errs towards a correct frame rather than a missing one. */
    CompRegion damage;

    /* Where something opaque is drawn this frame, in root coordinates:
     * the opaque rectangles scene_cull_occluded() found, listed rather
     * than merged. Anything painted *under* the windows -- the wallpaper,
     * an effect's ground -- has no business touching these pixels, since
     * the window on top is about to replace every one of them. Rebuilt
     * with the scene, valid for the frame being drawn. */
    CompRegion covered;

    /* The lens this output is being looked at through, in root
     * coordinates: identity for every output that isn't zoomed, which is
     * every output almost all of the time.
     *
     * It lives on the output rather than on the scene because the one
     * thing that has to honour it is drawn before the scene exists --
     * the wallpaper, painted in the renderer's begin(). Effects set it
     * in apply(), which runs first (main.c's paint loop), and scene.c
     * resets it every frame so a stale lens cannot outlive the effect
     * that asked for it. */
    CompTransform view;

    /* Frames actually painted on this output in the last second, and the
     * bookkeeping behind it. Not a debugging leftover: an output has a
     * frame clock of its own and answers to its own damage, so "how many
     * frames is *this* monitor doing" is a question with a different
     * answer per output, and the only honest way to show it is to count
     * them where they happen (output_painted). */
    int fps;
    int frames_counted;
    double fps_since;

    /* This output's own frame clock (scheduler.c): when it may next be
     * painted, in monotonic ms. Zero means "immediately", which is what
     * a freshly created output wants. */
    double next_frame_ms;

    /* Render target for this output, owned by the renderer backend and
     * read by the presenter. A GL renderer would keep its FBO/context in
     * render_data and expose an equivalent handle here. */
    xcb_render_picture_t target;

    void *render_data;
    void *present_data;
} CompOutput;

/* EWMH/ICCCM states kicomp tracks, so that a bare X transition can be
 * told apart from what it *means*: an unmap is a close, a minimize or a
 * desktop leaving; a resize is a maximize, a shade, a fullscreen or just
 * a resize. Effects are configured in those terms, never in X's. */
typedef enum {
    COMP_STATE_MAXIMIZED  = 1 << 0,
    COMP_STATE_SHADED     = 1 << 1,
    COMP_STATE_FULLSCREEN = 1 << 2,
    COMP_STATE_MINIMIZED  = 1 << 3,   /* _NET_WM_STATE_HIDDEN or WM_STATE=Iconic */
    COMP_STATE_ABOVE      = 1 << 4,   /* _NET_WM_STATE_ABOVE: always on top */
    /* Maximized on *both* axes. COMP_STATE_MAXIMIZED is set by either one
     * (a panel that spans the output's width carries one of the two), so
     * "a window covering the work area" needs this one. */
    COMP_STATE_MAXIMIZED_BOTH = 1 << 5,
} CompWindowState;

/* Window types, straight from _NET_WM_WINDOW_TYPE and one per EWMH
 * value, so an effect can be pointed at exactly what its author (or the
 * user) means -- "tooltips but not menus" is a real preference, and a
 * coarser classification would have to guess for them.
 *
 * Keep in sync with window_type_names[] in effect.c. */
typedef enum {
    COMP_WINDOW_UNKNOWN = 0,   /* override-redirect with no type, or a type nobody here knows */
    COMP_WINDOW_NORMAL,
    COMP_WINDOW_DIALOG,
    COMP_WINDOW_UTILITY,
    COMP_WINDOW_TOOLBAR,
    COMP_WINDOW_SPLASH,
    COMP_WINDOW_MENU,
    COMP_WINDOW_DROPDOWN_MENU,
    COMP_WINDOW_POPUP_MENU,
    COMP_WINDOW_COMBO,
    COMP_WINDOW_TOOLTIP,
    COMP_WINDOW_NOTIFICATION,
    COMP_WINDOW_DND,
    COMP_WINDOW_DOCK,
    COMP_WINDOW_DESKTOP,
    /* Not an EWMH type: kiwm's own outline (its move/resize/switcher
     * preview, marked _KIWM_LAYER=outline), which under a compositor is
     * a real ARGB window per rectangle precisely so effects can be
     * pointed at it -- "windows=outline" in an effect's config. The only
     * WM layer effects ever touch; see effects_window_event(). */
    COMP_WINDOW_OUTLINE,
    COMP_WINDOW_TYPE_COUNT
} CompWindowType;

/* The compositor's mirror of one top-level (a direct child of root -- with
 * kiwm that means the frame window, whose backing pixmap already contains
 * the reparented client and the Cairo decoration). */
typedef struct CompWindow {
    struct CompWindow *next;   /* stacking order, bottom-most first */

    xcb_window_t id;

    int x, y, w, h;
    int border;

    bool mapped;
    bool input_only;           /* InputOnly windows have no contents to draw */
    bool override_redirect;    /* not managed by the WM: menus, tooltips, docks
                                * that place themselves -- and never framed, so
                                * such a window is its own client */

    uint8_t depth;
    xcb_visualid_t visual;
    bool argb;                 /* depth 32 visual -> its alpha channel is real */

    double opacity;            /* _NET_WM_WINDOW_OPACITY, 1.0 when unset */

    /* _NET_WM_BYPASS_COMPOSITOR on the client: 0 no preference, 1 asks to
     * be unredirected, 2 asks never to be (unredirect.c). A window can
     * cover its output and still be a poor fit for scanout -- a video
     * player whose video is a child window covering only part of it,
     * next to a panel it draws itself -- and only the client knows. */
    uint8_t bypass_compositor;

    /* _KIWM_LAYER: kiwm marks its own overlay windows ("osd", "outline")
     * so the compositor can recognize them. Empty for everything else.
     * Whether they get composited at all is kicomp's call
     * (--skip-wm-layers) -- kiwm draws them regardless. */
    char wm_layer[16];

    /* What kind of thing this is, and the client window inside the frame
     * that says so. A WM-framed window is a frame whose child carries all
     * the EWMH properties; an override-redirect menu is its own client.
     * Effects need this to be told apart -- "fade menus but not docks" is
     * a normal thing to want. */
    CompWindowType type;
    xcb_window_t client;       /* XCB_NONE until resolved */

    /* WM_CLASS of the client (class:NAME in a windows= filter), read with
     * the rest of its identity when it is resolved. Empty when the client
     * sets none. */
    char wm_class[48];
    char wm_instance[48];

    /* Who this window belongs with. An application is often several
     * windows -- a main window, its dialogs, a tool palette, VirtualBox's
     * detached mini-toolbar -- and an effect that moves windows out of
     * each other's way has no business making one of them dodge another.
     * Read once, when the client is resolved:
     *
     *   leader  WM_CLIENT_LEADER, the ICCCM group hint
     *   pid     _NET_WM_PID, the fallback for the many windows that
     *           publish no leader at all
     *   transient_for  a dialog's parent
     */
    xcb_window_t leader;
    xcb_window_t transient_for;
    uint32_t pid;

    /* The capture protocol (capture.h): the client carries
     * _KIWM_CAPTURE_EXCLUDE, and whether the window is excluded from
     * captures -- marked, or a popup of a marked window. */
    bool capture_marked;
    bool capture_excluded;

    /* desktop_of_window()'s answer (desktop.c), memoized: two GetProperty
     * round trips (_NET_WM_DESKTOP, _KIWM_WM_OUTPUT) is fine for the rare,
     * one-off callers it was written for, but an effect like the cube asks
     * it once per window per face per painted frame, and at that rate the
     * round trips are most of what a continuous turn cost, on both this
     * process and the X server answering them. Valid until a
     * PropertyNotify for either atom says otherwise (main.c). */
    bool desktop_cache_valid;
    int desktop_cache;         /* -1: desktop_of_window() would return false */
    int desktop_cache_output;

    /* When this window was last reconfigured, and how many configures
     * arrived back to back -- how window.c tells a drag (a stream) from
     * a maximize (one jump), which is the difference between an effect
     * that helps and one that lags behind the pointer. */
    double last_configure_ms;
    int fast_configures;

    /* An effect can ask for a window to stay in the scene after X has
     * taken it away -- closing, minimizing and leaving a desktop are all
     * "the window is gone before the animation is". The contents pixmap
     * we named stays valid for as long as we hold it, unmapped or
     * destroyed, so there is something real left to draw.
     *
     * retain_count > 0: at least one effect is still drawing it.
     * zombie: the X window itself is gone; only our pixmap remains, and
     * the mirror entry disappears when the last effect lets go. */
    int retain_count;
    bool zombie;

    /* On screen only because someone asked the WM for a live picture of
     * it: it belongs to a desktop nobody is showing, and the frame was
     * mapped again for a moment and marked _KIWM_HELD
     * (kiwm/PROTOCOL.md).
     *
     * What it changes here is what the map and the unmap *mean*. A
     * window arriving because its desktop arrived is an event the
     * desktop had -- something to animate. A window held up to be
     * photographed is not: nothing happened, and an effect answering to
     * it would be animating the compositor's own request. */
    bool held;

    /* Unmapped, but its last contents are being kept (comp.keep_stowed):
     * it is on another desktop or minimized, and an effect may want to
     * draw it. Holds one retain of its own, released when it comes back. */
    bool stowed;

    /* The pixmap that stow is published as, while it is (stowpix.h):
     * the XID written to _KICOMP_STOWED_PIXMAP on this window, kept
     * here so it can be withdrawn again before the pixmap is freed.
     * XCB_NONE when nothing is published. */
    xcb_pixmap_t stow_published;

    /* EWMH state (CompWindowState), and what it was before the batch of
     * events being processed -- the difference is what says "this resize
     * was a maximize". */
    uint32_t state;
    uint32_t state_before;

    bool focused;
    bool has_been_mapped;      /* distinguishes opening from coming back */

    /* When this window was last focused, as a counter rather than a
     * clock: "which was used more recently" is the only question asked
     * of it. X keeps no focus history -- EWMH stops at
     * _NET_CLIENT_LIST_STACKING, which is stacking order and only
     * resembles use order while click-to-focus raises everything -- so
     * this is the compositor's own record, kept the same way kiwm keeps
     * its own for the alt-tab OSD. */
    uint64_t focus_serial;

    /* Where this window sat in the stack at the end of the *previous*
     * batch of events -- 0 at the bottom, upwards. Not the current order,
     * which is in the list itself: this is the order from before whatever
     * just happened, and the difference is the only way to answer "was
     * this window covering that one a moment ago?". A raise and the focus
     * that comes with it arrive together, so by the time anything is
     * classified the raise has already happened and the current stacking
     * can no longer tell you what was on top of what. */
    int z_before;

    /* Deferred until the event queue is drained: at unmap time we don't
     * yet know whether the window was closed, minimized or left behind on
     * another desktop, and at configure time the state property saying
     * "maximized" may still be in flight. Classifying a beat later, with
     * the whole batch in hand, is what makes the semantic events honest.
     * See window.c's windows_flush_events(). */
    bool pending_appear;
    bool pending_disappear;
    /* Focus is deferred for a reason of its own: the WM publishes
     * _NET_ACTIVE_WINDOW and restacks the window as one gesture, in
     * either order, so an effect that wants to know what the newly
     * focused window is *in front of* has to be told once both have
     * arrived. */
    bool pending_focus;
    bool pending_unfocus;
    bool pending_geometry;
    bool pending_state;
    bool pending_interactive;
    CompRect pending_from;

    xcb_damage_damage_t damage;

    /* A second Damage, on the client inside the frame, when there is
     * one: the frame's own damage also fires for the decoration the
     * WM redraws at the new size, which says nothing about whether
     * the client has painted yet. Only this one ends a resize wait
     * (damage.c). */
    xcb_damage_damage_t client_damage;
    bool client_damage_pending;

    /* The server has damage waiting for this window, not yet collected.
     * Nothing is asked of the server when the event arrives: the Damage
     * object accumulates on its own, and one subtract per frame both
     * fetches everything since the last one and re-arms the reporting.
     * See damage.c. */
    bool damage_pending;

    /* Bumped on every DamageNotify. A backend that has to rebind a
     * window's pixmap to pick up new contents (GLX's texture-from-pixmap)
     * does it only when this moved since its last bind, not on every draw
     * of an unchanged window. */
    uint32_t damage_seq;

    /* False from the moment a resize changes this window's size until the
     * first real DamageNotify arrives afterwards (damage.c's
     * damage_window_reported). A resized window's new backing pixmap is
     * not painted the instant the geometry changes -- the client redraws
     * asynchronously, on its own schedule -- so binding it right away
     * means binding a pixmap with nothing in it yet, which reads back as
     * black or garbage.
     *
     * window.c's resize handling already sets the *old* contents aside in
     * the stash (renderer.h) for any effect that wants them; this is what
     * makes that picture available with nobody having to ask for it too.
     * While this is false, window.c holds the stash open (renderer_stash_
     * hold) so the flush doesn't drop it, and the GL drawing path
     * (draw_node, draw_mesh_node in renderer-gl.c) draws from the stash
     * instead of binding the live, still-unpainted pixmap -- stretched to
     * the new size, exactly like any texture whose pixel size doesn't
     * match its geometry. damage.c releases the hold the moment this
     * flips back true. */
    bool content_ready;

    /* When content_ready last went false: how long this window has
     * been waiting for its client to paint a resize. The scheduler
     * defers a paint whose only damage is that wait, up to a cap
     * measured from here. */
    double resize_wait_since;

    /* A DamageNotify for this window arrived while its resize was still
     * `pending_geometry` -- not yet classified into the event that says
     * what the resize *was* (window.c's windows_flush_events runs later
     * in the same frame, after every queued X event, DamageNotify
     * included, has already been drained: see main.c's poll loop).
     *
     * Releasing content_ready's hold right away, the way
     * damage_window_reported normally does, would let the flush's
     * classification -- shade.c asking to roll up a window, in
     * particular -- lose a race it cannot see coming: a client fast
     * enough to repaint before the flush runs would have the stash freed
     * out from under it before shade.c ever gets to hold its own share,
     * and a shade some of the time comes up with nothing to roll up and
     * silently declines instead of animating. Deferred here and applied
     * once windows_flush_events has had its turn (same function), so
     * whatever wanted the stash for its own reasons got there first. */
    bool content_ready_deferred;

    /* XRender backend state (renderer-xrender.c). A second renderer would
     * add its own fields here or hang them off a void *render_data. */
    xcb_pixmap_t pixmap;
    xcb_render_picture_t picture;
    xcb_render_picture_t alpha;
    float alpha_value;         /* what `alpha` currently holds */

    /* The contents the window had *before* the resize that just replaced
     * them. A window being rolled up has already collapsed to its
     * titlebar by the time the compositor is told it was a shade, and the
     * pixels that have to roll up are gone from the live pixmap -- but
     * not from this one, because a named pixmap stays ours until we free
     * it. Held by whichever effect is drawing it, freed as soon as
     * nothing is (renderer.h's stash calls). */
    xcb_pixmap_t prev_pixmap;
    xcb_render_picture_t prev_picture;
    CompRect prev_rect;
    int prev_holds;

    /* X-DENSITY (density.h): the client redrawing its own contents at a
     * multiple of its logical size, into a pixmap of its own. The window
     * keeps its geometry; only these pixels are denser.
     *
     *   density_requested  we asked (and must un-ask when we stop)
     *   density_num/den    what the client says it is *actually* drawing
     *                      at -- believed over what we asked for
     *   density_pixmap     the auxiliary pixmap it published
     *   density_picture    the renderer's cached Picture for it
     *   density_depth      that pixmap's depth (32 = it has alpha)
     *   client_rect        where the client sits inside its frame, since
     *                      that pixmap holds the client's content without
     *                      the decoration around it
     */
    bool density_requested;
    uint32_t density_num, density_den;
    xcb_pixmap_t density_pixmap;
    xcb_render_picture_t density_picture;
    uint8_t density_depth;

    /* Damage on the dense pixmaps themselves (density.c), content and
     * decoration: what the client drew into them, collected with the
     * windows' own (damage.c), so a new frame repaints what changed and
     * not the whole window.
     *
     *   *_damage          the Damage object on the published pixmap
     *   *_damage_pending  it reported, nothing collected yet
     *   *_damage_works    it has reported at least once for this pixmap:
     *                     the client draws with requests the server sees,
     *                     and the per-frame property rewrite older clients
     *                     still send (X-DENSITY.md section 4) says nothing
     *                     Damage hasn't already said
     */
    xcb_damage_damage_t density_damage, deco_density_damage;
    bool density_damage_pending, deco_density_damage_pending;
    bool density_damage_works, deco_density_damage_works;
    CompRect client_rect;

    /* client_rect may be out of date: the frame was resized or the client
     * was reconfigured since it was read. client_rect is only measured when
     * a dense pixmap is imported (renderer-gl.c's dense_layer(),
     * renderer-xrender.c's density_picture()), and nothing else refreshes
     * it -- so when the margins around the client change without a new
     * pixmap, e.g. kiwm taking the titlebar and borders off for fullscreen,
     * it keeps describing the framed window (5,26 557x330 for a client now
     * at 0,0 720x450). Where the client sits decides where a dense video
     * source (density.h) is drawn, so that showed up as the video enlarged
     * and shifted. Set by window_configure() and by the client's own
     * ConfigureNotify (main.c); cleared by density_refresh_client_rect(),
     * which asks the server, once per change and only for windows that
     * have dense sources. */
    bool client_rect_dirty;

    /* The holes in that pixmap (density.h): where it has nothing, because
     * a native child draws there in its own window (a video player's
     * --wid). Client-relative logical rectangles.
     *
     *   density_through   _X_DENSITY_PASSTHROUGH: the window's own
     *                     pixels show there, magnified
     *   density_sources   _X_DENSITY_SOURCES: a redirected window drawn
     *                     at the density shows there instead, sharp
     *
     * Both empty for every window that publishes neither, which is what
     * keeps them free: nothing below looks further than the count. */
    CompRect density_through[DENSITY_MAX_AREAS];
    int density_through_count;
    CompDensitySource density_sources[DENSITY_MAX_AREAS];
    int density_source_count;

    /* What of this window is *certainly* opaque, relative to its own
     * origin. Empty (w == 0) when nothing is: an ARGB client, a window
     * with _NET_WM_WINDOW_OPACITY, one we have not looked at yet.
     *
     * It exists so the compositor can skip what nobody can see. Drawing
     * a window that something opaque completely covers costs exactly as
     * much as drawing a visible one, and on a desktop where windows
     * overlap that is most of the work -- which is why every compositor
     * that cares about power does this, and why a window behind another
     * one visibly costs less on the desktops that do.
     *
     * The *client's* rectangle rather than the window's, because a frame
     * is usually not opaque at all: kiwm's are ARGB with rounded corners
     * and a translucent titlebar, while the application inside is a
     * plain 24-bit window. The corners are outside the client's
     * rectangle, so nothing that shows through them is ever culled. */
    CompRect opaque;
    bool opaque_known;
    uint8_t client_depth;      /* 0 = not asked yet; fixed for its life */

    /* Nothing of this window reached the screen last time it was
     * considered: something opaque covers all of it, on the one output
     * it is on (scene.c).
     *
     * Which is worth knowing beyond skipping the draw: a window nobody
     * can see still reports damage, and answering that damage is a
     * repaint of the area -- the same cost as if it were visible. A
     * video playing behind a maximized window should cost a compositor
     * nothing, and this is the flag that makes it cost nothing. */
    bool occluded;

    /* And the finer answer: the opaque rectangles that sit *above* this
     * window, from the last scene it was in.
     *
     * All-or-nothing occlusion is not enough on a real desktop. Two
     * maximized windows are the case: the one on top cannot cover the
     * one below completely, because its titlebar is translucent and what
     * is behind it genuinely shows through -- so the window below is
     * drawn, correctly, and everything it does costs full price,
     * including a video repainting a thousand times a minute behind an
     * opaque text editor.
     *
     * What is covered is the *client area*, and that is where the video
     * is. So damage is answered per rectangle: a damaged piece that
     * falls inside one of these is a piece nobody can see. */
    CompRect cover[MAX_COVERS];
    int cover_count;

    /* And the same again for the *frame*, which is a client of the
     * protocol too: the decoration's pixels are the WM's, drawn at
     * logical size into the frame, so the only way to have a sharp
     * titlebar on a scaled output is to ask the WM for one (kiwm's
     * density.c answers). Its pixmap covers the whole frame with the
     * client's area left transparent, so it composites straight over the
     * window and the client's own contents show through. */
    bool deco_density_requested;
    uint32_t deco_density_num, deco_density_den;
    xcb_pixmap_t deco_density_pixmap;
    xcb_render_picture_t deco_density_picture;

    /* The window's SHAPE bounding region, in window-relative coordinates.
     * Without it a shaped window comes out square: the server clips a
     * window to its shape when *it* paints, but NameWindowPixmap hands
     * over the full rectangle and the clipping has to be redone here --
     * which is exactly what kiwm's rounded corners are. */
    xcb_xfixes_region_t shape;

    /* The shape's own extents, in window coordinates, and whether the
     * window is shaped at all. A shaped window's *rectangle* can be far
     * bigger than the window you can see -- VirtualBox's mini-toolbar is
     * a full-screen window with a small bar carved out of it -- so
     * anything that reasons about where a window visually is (the shadow)
     * has to ask the shape, not the geometry. */
    bool shaped;
    CompRect shape_extents;

    /* The same shape as a picture: an A8 mask the size of the window's
     * pixmap, opaque inside the shape, holding the node's opacity as its
     * value. What the region cannot do is be scaled, and this can -- a
     * mask takes the same transform as the window, so a shaped window
     * keeps its silhouette through every effect that resizes it (expo,
     * scale, geometry). Built from the region on demand, refilled when
     * the opacity it holds changes, dropped with the region. */
    xcb_render_picture_t shape_mask;
    float shape_mask_alpha;

    /* _KIWM_CORNER_RADIUS (density.h/decoration.c on the kiwm side): the
     * frame's own corner radii, in the same logical pixels as its own
     * geometry. Lets a scaled decoration (X-DENSITY) be rounded
     * analytically instead of stretching a 1x rasterization of the shape
     * -- see renderer-gl.c's draw_dense(). corner_radii_known is false
     * until the property is read at least once (or the window is not
     * kiwm's), in which case every caller falls back to shape_mask
     * exactly as if this didn't exist. */
    bool corner_radii_known;
    int corner_tl, corner_tr, corner_br, corner_bl;
} CompWindow;

typedef struct KiComp {
    xcb_connection_t *conn;
    xcb_screen_t *screen;
    int screen_num;

    xcb_window_t root;
    xcb_window_t overlay;      /* Composite overlay window (the COW) */
    xcb_window_t cm_window;    /* owns _NET_WM_CM_Sn */

    int root_w, root_h;

    CompCaps caps;

    uint8_t damage_event;
    uint8_t xfixes_event;
    uint8_t present_opcode;    /* Present events arrive as XGE generic events */
    uint8_t randr_event;
    uint8_t shape_event;
    uint8_t xkb_event;

    CompOutput outputs[MAX_OUTPUTS];
    int output_count;

    CompWindow *stack;         /* bottom-most first */

    struct {
        xcb_atom_t net_wm_cm;
        xcb_atom_t kicomp_peek;     /* the panel hovering a window (effects/peek.c) */
        xcb_atom_t net_wm_window_opacity;
        xcb_atom_t net_wm_bypass_compositor;
        xcb_atom_t xrootpmap_id;
        xcb_atom_t esetroot_pmap_id;
        xcb_atom_t kiwm_layer;
        xcb_atom_t kicomp_quit;

        /* _NET_WM_WINDOW_TYPE and the handful of values that decide a
         * CompWindowKind. */
        xcb_atom_t net_wm_window_type;
        xcb_atom_t type_normal;
        xcb_atom_t type_dialog;
        xcb_atom_t type_utility;
        xcb_atom_t type_toolbar;
        xcb_atom_t type_splash;
        xcb_atom_t type_dock;
        xcb_atom_t type_desktop;
        xcb_atom_t type_menu;
        xcb_atom_t type_dropdown_menu;
        xcb_atom_t type_popup_menu;
        xcb_atom_t type_combo;
        xcb_atom_t type_tooltip;
        xcb_atom_t type_notification;
        xcb_atom_t type_dnd;

        /* State, so an unmap or a resize can be classified (see
         * CompWindowState). */
        xcb_atom_t wm_state;               /* ICCCM WM_STATE: Normal vs Iconic */
        xcb_atom_t net_wm_state;
        xcb_atom_t state_maximized_horz;
        xcb_atom_t state_maximized_vert;
        xcb_atom_t state_shaded;
        xcb_atom_t state_fullscreen;
        xcb_atom_t state_hidden;
        xcb_atom_t state_above;
        xcb_atom_t wm_client_leader;
        xcb_atom_t net_wm_pid;
        xcb_atom_t net_wm_icon_geometry;   /* where the taskbar keeps this window */
        xcb_atom_t net_active_window;
        xcb_atom_t net_current_desktop;
        xcb_atom_t net_number_of_desktops;
        xcb_atom_t net_desktop_layout;     /* the grid the desktops sit in */
        /* X-DENSITY (density.h) */
        xcb_atom_t density_manager;
        xcb_atom_t manager;               /* ICCCM 2.8: "I now own selection X" */
        xcb_atom_t density_requested;
        xcb_atom_t density_scale;
        xcb_atom_t density_pixmap;
        xcb_atom_t density_passthrough;
        xcb_atom_t density_sources;
        xcb_atom_t kiwm_corner_radius;     /* kiwm's frame corner radii */

        xcb_atom_t xis_confined_area;      /* X-SCALE 1.0 leftover, deleted */
        xcb_atom_t kiwm_outputs;           /* output names, in index order */
        xcb_atom_t kiwm_output_desktop;    /* one current desktop per output */
        xcb_atom_t kiwm_num_desktops;      /* how many each output has */
        xcb_atom_t kiwm_set_output_desktop;/* the message that switches one */
        xcb_atom_t kiwm_prime_desktop_layers;/* ...and the one that asks for a
                                              * look at the hidden wallpapers */
        xcb_atom_t kiwm_hold_window;     /* ...and for a live look at one window */
        xcb_atom_t kiwm_held;            /* which the WM marks while it lasts */
        /* The window manager driving a compositor mode, and what the
         * compositor answers that it can be asked for -- see the
         * protocol in effects/cover-switch.c. */
        xcb_atom_t kicomp_switcher;
        xcb_atom_t kicomp_effects;
        xcb_atom_t kicomp_stowed_pixmap; /* the kept picture of a hidden window,
                                          * offered to others (stowpix.h) */
        xcb_atom_t kiwm_wm_output;         /* which output a window is on */
        xcb_atom_t net_wm_desktop;         /* which desktop a window is on */
    } atoms;

    bool running;
    bool verbose;

    /* When a desktop switch was last seen on the root window. A window
     * disappearing right after one left with the desktop rather than
     * being closed -- the only evidence available without the IPC of
     * section 32. */
    double desktop_changed_ms;

    xcb_window_t active_window;   /* _NET_ACTIVE_WINDOW, for focus events */

    /* --single-drawable: one drawable for the whole screen instead of one
     * per output. The per-output pipeline is the real one (section 18);
     * this exists as a fallback/comparison for servers or drivers where
     * per-output presentation misbehaves, and it is the one place where
     * that architectural rule is deliberately switched off. */
    bool single_drawable;

    /* apply_scale: turn an [output:NAME] scale in the config into a RandR
     * transform on that output, moving its neighbours to its new logical
     * edge (output.c). Off, or for an output without one, kicomp only
     * ever follows whatever transform is set. */
    bool apply_scale;

    /* --skip-wm-layers: leave kiwm's own overlay windows (_KIWM_LAYER)
     * out of the scene, for when the compositor draws its own switcher/
     * preview effects instead of showing the WM's. */
    bool skip_wm_layers;

    /* Keep the last picture of a window the WM has put away -- minimized,
     * or on a desktop that isn't showing. X frees an unmapped window's
     * contents, so this costs one pixmap per hidden window and is the
     * only way an effect can draw one at all (the expo grid, a taskbar
     * preview, show-windows' minimized half).
     *
     * Kept windows are left out of the scene until an effect asks for
     * them (scene.h's comp.show_stowed_output), so nothing changes on
     * screen from having them. */
    /* Step out of the way when one window fills an output and nothing
     * else is visible on it: unredirect that window and stop compositing
     * that output, so the server can scan the window's own buffer out
     * (unredirect.h). Per output, which is what this fork's per-CRTC
     * flip makes worth doing -- a game on one monitor no longer pays for
     * the desktop on the other. */
    bool unredirect;

    /* kicomp.conf's unredirect_hotkey= (default "Meta+F11", empty
     * disables): toggles `unredirect` above at runtime, for the game
     * that misbehaves handed the screen -- or the one that wants it
     * back. Not persisted: the config file stays the statement of how
     * kicomp starts, the hotkey is for this session. */
    char unredirect_hotkey[64];

    /* kicomp.conf's density= (default on): whether to claim
     * _X_DENSITY_MANAGER_Sn at all (density.c's density_init()). Off
     * means no client ever sees a density manager, so none of them
     * requests or renders a dense pixmap in the first place -- the
     * protocol costs nothing to begin with on a 1x, non-zoomed desktop
     * (wanted_density() already comes out 1/1 there), so this only
     * actually saves anything on a scaled output or with the zoom effect
     * in heavy use, at the cost of decoration/content going back to
     * plain magnified pixels in exactly those cases. */
    bool density_enabled;

    bool keep_stowed;

    /* kicomp.conf's resize_behavior= (default hold): what a window
     * being resized looks like while its client has not painted the
     * new size yet (comp.h's content_ready). Hold keeps drawing it
     * at the size its contents actually are -- the stash rectangle
     * -- and it steps to the new size when the content arrives, so
     * nothing is ever stretched; stretch draws the old contents
     * scaled to the new geometry in the meantime. */
    bool resize_hold;

    /* kicomp.conf's live_windows= (default desktop): which windows on
     * the desktops nobody is showing are kept *drawing*, all the time,
     * rather than only while an effect that shows them is open.
     *
     * X keeps nothing of a window that is not on screen, and the WM
     * takes a desktop's windows off screen when the desktop is left. So
     * a screen recorder pointed at a window on another desktop gets the
     * picture it had when that desktop was left, and nothing more --
     * unless the window is held up (kiwm/PROTOCOL.md's
     * _KIWM_HOLD_WINDOW): on screen for X, so the application keeps
     * drawing into a real pixmap, and left out of the scene here, so
     * nobody sees it. That is what kwin's "keep windows alive on
     * inactive desktops" is, done from the compositor's side.
     *
     *   desktop  only the desktop you are on is live (nothing is held)
     *   active   ...and the last-used window of every other desktop
     *   all      every window of every desktop
     *
     * Minimized windows are never held: the user put them away, and
     * kiwm refuses. What it costs is every application on every desktop
     * drawing as if it were being looked at, which is the same cost
     * kwin's option has and why it is off by default.
     *
     * The effects that hold windows up while they are open (expo, cube,
     * cover-switch) take this as their own default, and each may still
     * say otherwise in its section. */
    CompLiveWindows live_windows;

    /* kicomp.conf's claim_ms= (default 500): how long an effect's claim
     * on a change lasts (effect.h's effects_claim). It has to cover the
     * round trip -- the compositor asks the window manager, the WM acts,
     * and the events come back -- and no more: every millisecond past
     * that is one in which a change the *user* makes is mistaken for the
     * one already being shown and goes unanimated. */
    double claim_ms;

    /* Which output is being shown them, by id -- COMP_NO_OUTPUT for
     * none. An output rather than a flag because the effect that asks is
     * one screen's: expo lays out the desktops of the monitor it was
     * opened on, and the other monitor is still showing an ordinary
     * desktop somebody is using. Drawn there, the windows put away on
     * *its* desktops -- every one of its wallpapers, one per desktop --
     * pile up over the one that belongs on screen. */
    int show_stowed_output;

    /* Effects, and the single number they are all written in terms of
     * (kicomp.conf: effects=, animation_duration=). No effect states a
     * duration in milliseconds of its own -- each asks for a multiple of
     * this one (animation.h's comp_anim_duration), so this one key
     * retimes the whole desktop coherently instead of leaving a
     * collection of independently-tuned animations. */
    bool effects;
    double anim_duration_ms;

    /* Backend choice from kicomp.conf (renderer=, presenter=). "auto"
     * lets capability detection decide, which is the answer for anyone
     * not deliberately comparing one backend against another. */
    char renderer_name[16];
    char presenter_name[16];
} KiComp;

extern KiComp comp;

/* comp_log: only with -v. comp_info: always, for the handful of lines
 * that should say out loud what the compositor decided to be. */
void comp_log(const char *fmt, ...);
void comp_info(const char *fmt, ...);

#endif /* KICOMP_COMP_H */
