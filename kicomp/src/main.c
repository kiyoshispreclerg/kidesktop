/*
 * kicomp - XiS compositor for kiwm
 *
 * kiwm's optional compositor. Every effect and renderer described in
 * README.md and CONFIGURATION.md is implemented; current work is
 * bug-fixing.
 *
 * Summary:
 *   - Capability detection at runtime for Composite/Damage/XFixes/Render/
 *     RandR/Present/X-SCALE/X-DENSITY. Nothing here assumes a
 *     particular server.
 *   - Manual redirection of root's children, painted onto the Composite
 *     overlay window.
 *   - One scene, one drawable, one dirty flag per RandR output. A window
 *     crossing two outputs is clipped into each output's scene
 *     separately.
 *   - Renderer (`xrender`, `glx`, `egl`) and presenter (`copy`,
 *     `present`) behind their own vtables.
 *   - Real per-window alpha: depth-32 windows blend, and
 *     _NET_WM_WINDOW_OPACITY is honoured.
 *   - Idle costs nothing: the process sleeps in poll() and repaints only
 *     the outputs damage actually touched.
 *   - Effects behind their own vtable, each a module with a per-output
 *     frame clock driving it. Durations are time, never frames, and
 *     every one of them is a multiple of a single number in kicomp.conf.
 *
 * This version learns everything from plain X events, so kiwm needs no
 * changes at all to be composited, and killing kicomp returns the
 * session to the uncomposited path.
 */

#define _GNU_SOURCE             /* ppoll */

#define KICOMP_VERSION "0.4.18"

#include "../../shared/xis_i18n.h"

#include "comp.h"
#include "output.h"
#include "unredirect.h"
#include "window.h"
#include "scene.h"
#include "renderer.h"
#include "presenter.h"
#include "dri3.h"
#include "effect.h"
#include "animation.h"
#include "scheduler.h"
#include "config.h"
#include "shadow.h"
#include "desktop.h"
#include "region.h"
#include "damage.h"
#include "xscale.h"
#include "density.h"
#include "input.h"
#include "hotcorner.h"
#include "capture.h"

#include <xcb/randr.h>
#include <xcb/shape.h>
#include <xcb/xkb.h>
#include <xcb/present.h>

#include <errno.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

KiComp comp;

void comp_log(const char *fmt, ...)
{
    if (!comp.verbose)
        return;
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "kicomp: [%.2f] ", comp_now_ms());
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

void comp_info(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fputs("kicomp: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

/* _NET_ACTIVE_WINDOW, the focused window as the WM publishes it. */
/* What the window manager wants the switcher to show (effects/
 * cover-switch.c). Read whole, because a walk is a burst of these and
 * only the last one is worth acting on -- the property is the state,
 * not a queue of events. */
static void read_switcher_request(void)
{
    xcb_get_property_reply_t *r = xcb_get_property_reply(comp.conn,
        xcb_get_property(comp.conn, 0, comp.root, comp.atoms.kicomp_switcher,
                         XCB_ATOM_CARDINAL, 0, 2 + MAX_SCENE_NODES), NULL);
    if (!r)
        return;

    int len = xcb_get_property_value_length(r) / 4;
    if (len >= 2)
        cover_switch_external(xcb_get_property_value(r), len);
    free(r);
}

/* The window the panel is hovering, or none (effects/peek.c). The
 * property is the state: whatever it holds now is what is wanted. */
static void read_peek_request(bool deleted)
{
    xcb_window_t win = XCB_NONE;

    if (!deleted) {
        xcb_get_property_reply_t *r = xcb_get_property_reply(comp.conn,
            xcb_get_property(comp.conn, 0, comp.root, comp.atoms.kicomp_peek,
                             XCB_ATOM_WINDOW, 0, 1), NULL);
        if (r && r->type == XCB_ATOM_WINDOW &&
            xcb_get_property_value_length(r) >= 4)
            win = *(xcb_window_t *)xcb_get_property_value(r);
        free(r);
    }
    peek_request(win);
}

static xcb_window_t read_active_window(void)
{
    if (comp.atoms.net_active_window == XCB_NONE)
        return XCB_NONE;

    xcb_get_property_reply_t *r = xcb_get_property_reply(comp.conn,
        xcb_get_property(comp.conn, 0, comp.root, comp.atoms.net_active_window,
                         XCB_ATOM_WINDOW, 0, 1), NULL);
    if (!r)
        return XCB_NONE;

    xcb_window_t win = XCB_NONE;
    if (r->type == XCB_ATOM_WINDOW && xcb_get_property_value_length(r) >= 4)
        win = *(xcb_window_t *)xcb_get_property_value(r);
    free(r);
    return win;
}

static void on_signal(int sig)
{
    (void)sig;
    comp.running = false;
}

/* SIGUSR1: print the scene's stacking order, bottom to top, next to the
 * server's, so a "drawn in the wrong order" report can be told apart from
 * a "server has it wrong" one without guessing. Only a flag is set here;
 * the loop does the printing, off the signal handler. */
static volatile sig_atomic_t dump_stack_requested;

static void on_dump_stack(int sig)
{
    (void)sig;
    dump_stack_requested = 1;
}

static void dump_stack(void)
{
    xcb_query_tree_reply_t *tree =
        xcb_query_tree_reply(comp.conn, xcb_query_tree(comp.conn, comp.root), NULL);
    xcb_window_t *kids = tree ? xcb_query_tree_children(tree) : NULL;
    int nkids = tree ? xcb_query_tree_children_length(tree) : 0;

    fprintf(stderr, "kicomp: stack, bottom to top (scene | server):\n");
    int i = 0;
    CompWindow *w = comp.stack;
    /* Two columns walked side by side; the server's column skips windows
     * the scene never tracks (our own), so the rows line up when the two
     * agree and visibly drift when they do not. */
    int k = 0;
    while (w || k < nkids) {
        xcb_window_t sv = XCB_NONE;
        while (k < nkids) {
            xcb_window_t cand = kids[k++];
            if (cand == comp.overlay || cand == comp.cm_window)
                continue;
            sv = cand;
            break;
        }
        fprintf(stderr, "  %3d  scene 0x%08x %s%s  |  server 0x%08x%s\n", i++,
                w ? w->id : 0, w && w->mapped ? "mapped  " : "unmapped",
                w && w->input_only ? " io" : "   ",
                sv, (w && sv && w->id != sv) ? "   <-- differs" : "");
        /* What decides how far this window's repaints reach: its
         * rectangle, the state that turns the shadow off, and the
         * reach the shadow adds to every damage rectangle. A window
         * flush against an output's edge that still shows a reach here
         * is one whose every repaint wakes the neighbouring output. */
        if (w && w->mapped && !w->input_only) {
            CompRect r = window_rect(w);
            fprintf(stderr, "                %dx%d%+d%+d %s%s%s%s shadow +%d\n",
                    r.w, r.h, r.x, r.y,
                    comp_window_type_name(w->type),
                    (w->state & COMP_STATE_MAXIMIZED) ? " maximized" : "",
                    (w->state & COMP_STATE_FULLSCREEN) ? " fullscreen" : "",
                    w->focused ? " focused" : "",
                    shadow_margin_for_window(w));
        }
        if (w)
            w = w->next;
    }
    free(tree);
}

/* ------------------------------------------------------------------ */
/* atoms                                                               */
/* ------------------------------------------------------------------ */

static xcb_atom_t intern(const char *name)
{
    xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(comp.conn,
        xcb_intern_atom(comp.conn, 0, (uint16_t)strlen(name), name), NULL);
    if (!r)
        return XCB_NONE;
    xcb_atom_t a = r->atom;
    free(r);
    return a;
}

static void atoms_init(void)
{
    char cm[32];
    snprintf(cm, sizeof(cm), "_NET_WM_CM_S%d", comp.screen_num);

    comp.atoms.net_wm_cm              = intern(cm);
    comp.atoms.manager                = intern("MANAGER");
    comp.atoms.net_wm_window_opacity  = intern("_NET_WM_WINDOW_OPACITY");
    comp.atoms.net_wm_bypass_compositor = intern("_NET_WM_BYPASS_COMPOSITOR");
    comp.atoms.xrootpmap_id           = intern("_XROOTPMAP_ID");
    comp.atoms.esetroot_pmap_id       = intern("ESETROOT_PMAP_ID");
    comp.atoms.kiwm_layer             = intern("_KIWM_LAYER");
    comp.atoms.kiwm_num_desktops      = intern("_KIWM_NUM_OUTPUT_DESKTOPS");
    comp.atoms.kiwm_set_output_desktop = intern("_KIWM_SET_OUTPUT_DESKTOP");
    comp.atoms.kiwm_prime_desktop_layers = intern("_KIWM_PRIME_DESKTOP_LAYERS");
    comp.atoms.kiwm_hold_window = intern("_KIWM_HOLD_WINDOW");
    comp.atoms.kiwm_held = intern("_KIWM_HELD");
    comp.atoms.kiwm_wm_output         = intern("_KIWM_WM_OUTPUT");
    comp.atoms.net_wm_desktop         = intern("_NET_WM_DESKTOP");
    comp.atoms.net_number_of_desktops = intern("_NET_NUMBER_OF_DESKTOPS");
    /* "Shut down cleanly" -- sent by `kicomp --toggle` to whichever
     * instance already owns the selection. */
    comp.atoms.kicomp_quit            = intern("_KICOMP_QUIT");
    comp.atoms.kicomp_switcher        = intern("_KICOMP_SWITCHER");
    comp.atoms.kicomp_effects         = intern("_KICOMP_EFFECTS");
    comp.atoms.kicomp_peek            = intern("_KICOMP_PEEK");
    comp.atoms.kicomp_stowed_pixmap   = intern("_KICOMP_STOWED_PIXMAP");
    capture_init();

    comp.atoms.net_wm_window_type     = intern("_NET_WM_WINDOW_TYPE");
    comp.atoms.type_normal            = intern("_NET_WM_WINDOW_TYPE_NORMAL");
    comp.atoms.type_dialog            = intern("_NET_WM_WINDOW_TYPE_DIALOG");
    comp.atoms.type_utility           = intern("_NET_WM_WINDOW_TYPE_UTILITY");
    comp.atoms.type_toolbar           = intern("_NET_WM_WINDOW_TYPE_TOOLBAR");
    comp.atoms.type_splash            = intern("_NET_WM_WINDOW_TYPE_SPLASH");
    comp.atoms.type_dock              = intern("_NET_WM_WINDOW_TYPE_DOCK");
    comp.atoms.type_desktop           = intern("_NET_WM_WINDOW_TYPE_DESKTOP");
    comp.atoms.type_menu              = intern("_NET_WM_WINDOW_TYPE_MENU");
    comp.atoms.type_dropdown_menu     = intern("_NET_WM_WINDOW_TYPE_DROPDOWN_MENU");
    comp.atoms.type_popup_menu        = intern("_NET_WM_WINDOW_TYPE_POPUP_MENU");
    comp.atoms.type_combo             = intern("_NET_WM_WINDOW_TYPE_COMBO");
    comp.atoms.type_tooltip           = intern("_NET_WM_WINDOW_TYPE_TOOLTIP");
    comp.atoms.type_notification      = intern("_NET_WM_WINDOW_TYPE_NOTIFICATION");
    comp.atoms.type_dnd               = intern("_NET_WM_WINDOW_TYPE_DND");

    comp.atoms.wm_state               = intern("WM_STATE");
    comp.atoms.net_wm_state           = intern("_NET_WM_STATE");
    comp.atoms.state_maximized_horz   = intern("_NET_WM_STATE_MAXIMIZED_HORZ");
    comp.atoms.state_maximized_vert   = intern("_NET_WM_STATE_MAXIMIZED_VERT");
    comp.atoms.state_shaded           = intern("_NET_WM_STATE_SHADED");
    comp.atoms.state_fullscreen       = intern("_NET_WM_STATE_FULLSCREEN");
    comp.atoms.state_hidden           = intern("_NET_WM_STATE_HIDDEN");
    comp.atoms.state_above            = intern("_NET_WM_STATE_ABOVE");
    comp.atoms.wm_client_leader       = intern("WM_CLIENT_LEADER");
    comp.atoms.net_wm_pid             = intern("_NET_WM_PID");
    comp.atoms.net_wm_icon_geometry   = intern("_NET_WM_ICON_GEOMETRY");
    comp.atoms.net_active_window      = intern("_NET_ACTIVE_WINDOW");
    comp.atoms.net_current_desktop    = intern("_NET_CURRENT_DESKTOP");
    comp.atoms.net_desktop_layout     = intern("_NET_DESKTOP_LAYOUT");
    char density_mgr[40];
    snprintf(density_mgr, sizeof(density_mgr), "_X_DENSITY_MANAGER_S%d",
             comp.screen_num);
    comp.atoms.density_manager        = intern(density_mgr);
    comp.atoms.density_requested      = intern("_X_DENSITY_REQUESTED");
    comp.atoms.density_scale          = intern("_X_DENSITY_SCALE");
    comp.atoms.density_pixmap         = intern("_X_DENSITY_PIXMAP");
    comp.atoms.density_passthrough    = intern("_X_DENSITY_PASSTHROUGH");
    comp.atoms.density_sources        = intern("_X_DENSITY_SOURCES");
    comp.atoms.kiwm_corner_radius     = intern("_KIWM_CORNER_RADIUS");

    /* Not a standard atom: the XLibre fork's per-output DPI property,
     * literally called "DPI" (TESTS/DPI-PER-OUTPUT.md). Interned
     * unconditionally here so the event handler can compare against it;
     * output.c still asks the server with only_if_exists before reading
     * any output's value. */
    comp.atoms.xis_confined_area      = intern("_XIS_CONFINED_AREA");

    comp.atoms.kiwm_outputs           = intern("_KIWM_OUTPUTS");
    comp.atoms.kiwm_output_desktop    = intern("_KIWM_OUTPUT_DESKTOP");
}

/* ------------------------------------------------------------------ */
/* capability detection (sections 17, 30, 45)                          */
/* ------------------------------------------------------------------ */

static bool caps_detect(void)
{
    const xcb_query_extension_reply_t *ext;

    ext = xcb_get_extension_data(comp.conn, &xcb_composite_id);
    if (ext && ext->present) {
        xcb_composite_query_version_reply_t *v =
            xcb_composite_query_version_reply(comp.conn,
                xcb_composite_query_version(comp.conn, 0, 4), NULL);
        if (v) {
            comp.caps.composite = true;
            /* The overlay window arrived in Composite 0.3; without it
             * there is nowhere to present to that doesn't fight the
             * applications for the root window. */
            comp.caps.overlay = (v->major_version > 0 || v->minor_version >= 3);
            comp_log("Composite %u.%u", v->major_version, v->minor_version);
            free(v);
        }
    }

    ext = xcb_get_extension_data(comp.conn, &xcb_xfixes_id);
    if (ext && ext->present) {
        /* XFixes insists on a version handshake before any of its
         * requests, and Damage is defined in terms of XFixes regions. */
        xcb_xfixes_query_version_reply_t *v =
            xcb_xfixes_query_version_reply(comp.conn,
                xcb_xfixes_query_version(comp.conn, 5, 0), NULL);
        if (v) {
            comp.caps.xfixes = true;
            comp.xfixes_event = ext->first_event;
            free(v);
        }
    }

    ext = xcb_get_extension_data(comp.conn, &xcb_damage_id);
    if (ext && ext->present) {
        xcb_damage_query_version_reply_t *v =
            xcb_damage_query_version_reply(comp.conn,
                xcb_damage_query_version(comp.conn, 1, 1), NULL);
        if (v) {
            comp.caps.damage = true;
            comp.damage_event = ext->first_event;
            free(v);
        }
    }

    ext = xcb_get_extension_data(comp.conn, &xcb_render_id);
    if (ext && ext->present) {
        xcb_render_query_version_reply_t *v =
            xcb_render_query_version_reply(comp.conn,
                xcb_render_query_version(comp.conn, 0, 11), NULL);
        if (v) {
            comp.caps.render = true;
            free(v);
        }
    }

    ext = xcb_get_extension_data(comp.conn, &xcb_randr_id);
    if (ext && ext->present) {
        xcb_randr_query_version_reply_t *v =
            xcb_randr_query_version_reply(comp.conn,
                xcb_randr_query_version(comp.conn, 1, 5), NULL);
        if (v) {
            comp.caps.randr = true;
            comp.randr_event = ext->first_event;
            free(v);
        }
    }

    ext = xcb_get_extension_data(comp.conn, &xcb_shape_id);
    if (ext && ext->present) {
        comp.caps.shape = true;
        comp.shape_event = ext->first_event;
    }

    /* XKB, only for BellNotify: a window ringing the bell is the one
     * thing an effect can answer that no other extension reports. Asked
     * for by version, because the extension refuses to speak at all
     * until a client says which one it understands. */
    ext = xcb_get_extension_data(comp.conn, &xcb_xkb_id);
    if (ext && ext->present) {
        xcb_xkb_use_extension_reply_t *use = xcb_xkb_use_extension_reply(comp.conn,
            xcb_xkb_use_extension(comp.conn, XCB_XKB_MAJOR_VERSION,
                                  XCB_XKB_MINOR_VERSION), NULL);
        if (use && use->supported) {
            comp.caps.xkb = true;
            comp.xkb_event = ext->first_event;

            /* Every bell, whoever rings it. The map has to be asked for
             * per event type, and this asks for exactly one. */
            xcb_xkb_select_events(comp.conn, XCB_XKB_ID_USE_CORE_KBD,
                                  XCB_XKB_EVENT_TYPE_BELL_NOTIFY, 0,
                                  XCB_XKB_EVENT_TYPE_BELL_NOTIFY,
                                  0, 0, NULL);
        }
        free(use);
    }

    ext = xcb_get_extension_data(comp.conn, &xcb_present_id);
    if (ext && ext->present) {
        /* 1.0 is all this uses: PresentPixmap with a target CRTC, and
         * CompleteNotify to hear when the frame actually landed. */
        xcb_present_query_version_reply_t *v =
            xcb_present_query_version_reply(comp.conn,
                xcb_present_query_version(comp.conn, 1, 2), NULL);
        if (v) {
            comp.caps.present = true;
            comp.present_opcode = ext->major_opcode;
            comp_log("Present %u.%u", v->major_version, v->minor_version);
            free(v);
        }
    }

    dri3_probe();

    /* Per-CRTC FLIP isn't implemented yet: declared false so no code path
     * can accidentally believe in it. Present being here does not mean
     * frames are flipping -- an XRender pixmap is not a scanout buffer, so
     * the server will copy it at vblank, which is already the point. */
    comp.caps.flip_per_crtc = false;

    if (!comp.caps.composite || !comp.caps.overlay) {
        fprintf(stderr, "kicomp: server has no Composite overlay window; "
                        "kiwm keeps running uncomposited\n");
        return false;
    }
    if (!comp.caps.render) {
        fprintf(stderr, "kicomp: server has no RENDER extension\n");
        return false;
    }
    if (!comp.caps.damage || !comp.caps.xfixes) {
        fprintf(stderr, "kicomp: server has no DAMAGE/XFIXES; "
                        "cannot know when to repaint\n");
        return false;
    }
    if (!comp.caps.randr)
        comp_log("no RandR: treating the whole root window as one output");

    return true;
}

/* ------------------------------------------------------------------ */
/* _NET_WM_CM_Sn ownership                                             */
/* ------------------------------------------------------------------ */

static xcb_window_t selection_owner(void)
{
    if (comp.atoms.net_wm_cm == XCB_NONE)
        return XCB_NONE;

    xcb_get_selection_owner_reply_t *own = xcb_get_selection_owner_reply(comp.conn,
        xcb_get_selection_owner(comp.conn, comp.atoms.net_wm_cm), NULL);
    xcb_window_t w = own ? own->owner : XCB_NONE;
    free(own);
    return w;
}

/* --toggle: one command bound to one key that turns compositing off if it
 * is on, and on if it is off -- the compositing toggle every desktop has.
 *
 * "Is it on?" is not asked of a process name or a pid file but of the
 * session itself: whoever owns _NET_WM_CM_Sn is the compositor, which is
 * the same question every other client asks and the same answer another
 * compositor would give. So this turns off *a* compositor, not
 * specifically one of ours, which is what a user pressing the key means.
 *
 * Returns true when something was turned off and this process is done.
 */
static bool toggle_off(void)
{
    xcb_window_t owner = selection_owner();
    if (owner == XCB_NONE)
        return false;      /* nothing running: the caller starts up */

    /* Asked, not imposed: a ClientMessage with an empty event mask goes
     * to the client that created the window, and the running instance
     * answers it by leaving its loop -- so it unredirects, releases the
     * overlay, gives back any scanout source it set and repaints
     * nothing half-done. */
    xcb_client_message_event_t msg;
    memset(&msg, 0, sizeof(msg));
    msg.response_type = XCB_CLIENT_MESSAGE;
    msg.format = 32;
    msg.window = owner;
    msg.type = comp.atoms.kicomp_quit;
    xcb_send_event(comp.conn, 0, owner, 0, (const char *)&msg);
    xcb_flush(comp.conn);

    /* Gone when the selection is: that is the one fact everything else in
     * the session keys off. */
    int waited = 0;
    bool killed = false;
    while (waited < 3000) {
        struct timespec ts = { 0, 50 * 1000 * 1000 };
        nanosleep(&ts, NULL);
        waited += 50;

        if (selection_owner() != owner)
            return true;

        /* An instance too old to know the message, or one wedged: take
         * the connection out from under it. The server then reverts
         * everything that client did -- the redirection, the overlay, the
         * scanout sources -- which is exactly the uncomposited session, just
         * without the tidy exit. */
        if (waited >= 1000 && !killed) {
            fprintf(stderr, "kicomp: the running compositor did not answer, "
                            "closing its connection\n");
            xcb_kill_client(comp.conn, owner);
            xcb_flush(comp.conn);
            killed = true;
        }
    }

    fprintf(stderr, "kicomp: a compositor still owns _NET_WM_CM_S%d\n",
            comp.screen_num);
    return true;   /* done either way: never two compositors at once */
}

static bool acquire_selection(bool replace)
{
    if (comp.atoms.net_wm_cm == XCB_NONE)
        return false;

    xcb_get_selection_owner_reply_t *own = xcb_get_selection_owner_reply(comp.conn,
        xcb_get_selection_owner(comp.conn, comp.atoms.net_wm_cm), NULL);
    xcb_window_t previous = own ? own->owner : XCB_NONE;
    free(own);

    if (previous != XCB_NONE && !replace) {
        fprintf(stderr, "kicomp: another compositor is running "
                        "(use --replace to take over)\n");
        return false;
    }

    comp.cm_window = xcb_generate_id(comp.conn);
    uint32_t values[] = { 1, XCB_EVENT_MASK_PROPERTY_CHANGE };
    xcb_create_window(comp.conn, XCB_COPY_FROM_PARENT, comp.cm_window, comp.root,
                      -1, -1, 1, 1, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT,
                      XCB_COPY_FROM_PARENT,
                      XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK, values);
    xcb_change_property(comp.conn, XCB_PROP_MODE_REPLACE, comp.cm_window,
                        XCB_ATOM_WM_NAME, XCB_ATOM_STRING, 8, 6, "kicomp");

    if (previous != XCB_NONE) {
        /* Watch the old owner so we can wait for it to actually let go
         * before we start redirecting -- two compositors redirecting at
         * once is how you get a black screen. */
        uint32_t mask = XCB_EVENT_MASK_STRUCTURE_NOTIFY;
        xcb_change_window_attributes(comp.conn, previous, XCB_CW_EVENT_MASK, &mask);
    }

    xcb_set_selection_owner(comp.conn, comp.cm_window, comp.atoms.net_wm_cm,
                            XCB_CURRENT_TIME);
    xcb_flush(comp.conn);

    own = xcb_get_selection_owner_reply(comp.conn,
        xcb_get_selection_owner(comp.conn, comp.atoms.net_wm_cm), NULL);
    bool ours = own && own->owner == comp.cm_window;
    free(own);
    if (!ours) {
        fprintf(stderr, "kicomp: failed to acquire %s\n", "_NET_WM_CM_Sn");
        return false;
    }


    if (previous != XCB_NONE) {
        /* The old owner answers SelectionClear by shutting down, and
         * the last thing its shutdown does is destroy the window that
         * owned the selection -- after it has unredirected the screen.
         * So that window's DestroyNotify is the moment the screen is
         * free, and the only one: redirecting before it is two
         * compositors redirecting at once, which is a black screen.
         *
         * Bounded wait, then the same answer `--toggle` gives an
         * instance that doesn't respond: close its connection, which
         * makes the server revert everything it did -- the redirection
         * included -- and destroy its windows, so the same DestroyNotify
         * arrives. An owner that never lets go is otherwise an owner
         * that was "replaced" while still redirecting the screen, and
         * this instance failing at the redirect a moment later. */
        bool gone = false, killed = false;
        int waited_ms = 0;
        while (waited_ms < 5000) {
            xcb_generic_event_t *ev = xcb_poll_for_event(comp.conn);
            if (!ev) {
                if (waited_ms >= 3000 && !killed) {
                    fprintf(stderr, "kicomp: the running compositor did not let "
                                    "go of the screen; closing its connection\n");
                    xcb_kill_client(comp.conn, previous);
                    xcb_flush(comp.conn);
                    killed = true;
                }
                struct pollfd p = { xcb_get_file_descriptor(comp.conn), POLLIN, 0 };
                if (poll(&p, 1, 50) < 0 && errno != EINTR)
                    break;
                waited_ms += 50;
                continue;
            }
            gone = ((ev->response_type & 0x7f) == XCB_DESTROY_NOTIFY) &&
                   ((xcb_destroy_notify_event_t *)ev)->window == previous;
            free(ev);
            if (gone)
                break;
        }
        if (gone)
            comp_log("previous compositor released the screen%s",
                     killed ? " (once its connection was closed)" : "");
        else
            fprintf(stderr, "kicomp: the previous compositor's window is still "
                            "there; trying to take over anyway\n");
    }

    return true;
}

/* ICCCM 2.8: a client that takes a manager selection announces it with
 * a MANAGER message to the root. Sent from main(), *after* the event
 * mask is selected and the existing windows are scanned -- not from
 * acquire_selection(), where it first went. kiwm answers this message
 * by re-framing every window on screen (a burst of creates, restacks
 * and destroys), and a compositor that is not yet listening sees only
 * the tail of that burst and then scans a tree that no longer matches
 * what it half-saw: windows drawn in the wrong order until the next
 * thing restacked them. Announce when ready, not when owning. */
static void announce_selection(void)
{
    xcb_client_message_event_t msg;
    memset(&msg, 0, sizeof(msg));
    msg.response_type = XCB_CLIENT_MESSAGE;
    msg.format = 32;
    msg.window = comp.root;
    msg.type = comp.atoms.manager;
    msg.data.data32[0] = XCB_CURRENT_TIME;
    msg.data.data32[1] = comp.atoms.net_wm_cm;
    msg.data.data32[2] = comp.cm_window;
    xcb_send_event(comp.conn, 0, comp.root, XCB_EVENT_MASK_STRUCTURE_NOTIFY,
                   (const char *)&msg);
    xcb_flush(comp.conn);
}

/* ------------------------------------------------------------------ */
/* overlay                                                             */
/* ------------------------------------------------------------------ */

static bool overlay_acquire(void)
{
    xcb_composite_get_overlay_window_reply_t *r =
        xcb_composite_get_overlay_window_reply(comp.conn,
            xcb_composite_get_overlay_window(comp.conn, comp.root), NULL);
    if (!r) {
        fprintf(stderr, "kicomp: cannot get the Composite overlay window\n");
        return false;
    }
    comp.overlay = r->overlay_win;
    free(r);

    /* The overlay sits above every application window, so it must be
     * transparent to input or the desktop becomes unclickable: empty
     * input shape, unrestricted bounding shape. */
    xcb_xfixes_region_t empty = xcb_generate_id(comp.conn);
    xcb_xfixes_create_region(comp.conn, empty, 0, NULL);
    xcb_xfixes_set_window_shape_region(comp.conn, comp.overlay,
                                       XCB_SHAPE_SK_BOUNDING, 0, 0,
                                       XCB_XFIXES_REGION_NONE);
    xcb_xfixes_set_window_shape_region(comp.conn, comp.overlay,
                                       XCB_SHAPE_SK_INPUT, 0, 0, empty);
    xcb_xfixes_destroy_region(comp.conn, empty);

    return true;
}

/* ------------------------------------------------------------------ */
/* paint                                                               */
/* ------------------------------------------------------------------ */

/* One scene buffer reused across outputs and frames: scene_build() fills
 * it from scratch each time, and there is exactly one render thread. */
static CompScene scene;

static void paint_dirty_outputs(double now)
{
    bool painted = false;

    for (int i = 0; i < comp.output_count; i++) {
        CompOutput *o = &comp.outputs[i];

        /* An output handed to a window drawing itself is left *clean*
         * rather than skipped-but-dirty, so nothing waits on a frame that
         * will never be asked for (unredirect.h). Done before the
         * predicate below, because it is a state change and not a
         * question. */
        if (o->dirty && unredirect_holds(o)) {
            o->dirty = false;
            continue;
        }

        /* Dirty, with backend state of its own, and not already waiting
         * on a frame in flight -- scheduler.h. The same question
         * scheduler_timeout() asks, from the same function, because the
         * two answering it separately is what once spun this loop at tens
         * of thousands of iterations a second.
         *
         * ("Backend state of its own" is render_data, not target: the
         * latter is the XRender backend's Picture and a GL backend has no
         * such thing. Having per-output state is exactly what "this
         * output can be painted" means.)
         *
         * An output blocked on a frame in flight stays dirty and is
         * painted the moment the completion arrives, which is what makes
         * the loop vblank-paced rather than timer-paced. */
        if (!scheduler_wants_frame(o))
            continue;

        /* Only a resize waiting for its client damaged this output:
         * the frame on screen already shows that window at the size
         * its contents are, so painting would redraw the same
         * picture. Stay dirty; the client's damage, or the cap,
         * brings the paint back (scheduler.h). */
        if (scheduler_resize_defer_until(o, now) > now)
            continue;

        /* Its own clock decides, not the event that dirtied it: a burst
         * of damage becomes one frame, and an output stays at its own
         * refresh rate while another animates at a different one. An
         * output whose slot already passed paints right away, so nothing
         * waits for a deadline that isn't there. */
        if (!scheduler_may_paint(o, now))
            continue;

        /* What of it to repaint. Passed to the renderer and the presenter
         * rather than read by them off the output, so the frame works
         * from one region that cannot change under it. */
        CompRegion region;
        output_paint_region(o, &region);

        scene_build(&scene, o);
        effects_apply(&scene, o);
        /* After the effects, never before: what covers what is exactly
         * what they change (scene.h). */
        scene_cull_occluded(&scene, o);
        if (comp.verbose) {
            char buf[512]; int len = 0;
            for (int k = 0; k < region.count && len < 400; k++)
                len += snprintf(buf + len, sizeof buf - len, " %dx%d+%d+%d",
                                region.rects[k].w, region.rects[k].h,
                                region.rects[k].x, region.rects[k].y);
            comp_log("paint %s: %d node%s, %s%s", o->name, scene.count,
                     scene.count == 1 ? "" : "s",
                     region_is_full(&region) ? "whole output" : "damaged parts:",
                     region_is_full(&region) ? "" : buf);
        }

        renderer->begin(o, &region);
        renderer->draw_scene(o, &scene, &region);
        renderer->end(o);

        /* A sourced XRender output goes into its scanout source instead of
         * onto the overlay; either way the server is handed the source
         * after the first frame that's in it (xscale.h). */
        if (o->source_picture)
            xscale_present(o, &region);
        else
            presenter->present(o, COMP_PRESENT_COPY, &region);
        xscale_frame_done(o);

        output_painted(o);
        painted = true;

        /* A paint that went ahead with a resize still waiting --
         * the cap ran out, or other damage forced it -- starts the
         * deferral clock again, so a long drag coalesces in cap-
         * sized bursts instead of deferring once and then painting
         * every step. */
        for (CompWindow *w = comp.stack; w; w = w->next)
            if (!w->content_ready)
                w->resize_wait_since = now;
    }

    if (painted)
        xcb_flush(comp.conn);
}

/* ------------------------------------------------------------------ */
/* events                                                              */
/* ------------------------------------------------------------------ */

static void handle_event(xcb_generic_event_t *ev)
{
    uint8_t type = ev->response_type & 0x7f;

    /* Keyboard and pointer first, and only when something asked for them
     * (input.h): a hotkey firing, or every event there is while an effect
     * that is a *mode* holds the grab. */
    if (input_handle_event(ev))
        return;

    if (hotcorner_handle_event(ev))
        return;

    /* Anything restacked may have been put over the corners. */
    if (type == XCB_MAP_NOTIFY)
        hotcorner_note_restack(((xcb_map_notify_event_t *)ev)->window);
    else if (type == XCB_CONFIGURE_NOTIFY)
        hotcorner_note_restack(((xcb_configure_notify_event_t *)ev)->window);
    else if (type == XCB_CIRCULATE_NOTIFY)
        hotcorner_note_restack(((xcb_circulate_notify_event_t *)ev)->window);

    /* The presenter gets first refusal: Present's completions arrive as
     * XGE generic events, and nothing else here knows what those are. */
    if (presenter && presenter->handle_event && presenter->handle_event(ev))
        return;

    if (comp.caps.damage && type == comp.damage_event + XCB_DAMAGE_NOTIFY) {
        xcb_damage_notify_event_t *e = (xcb_damage_notify_event_t *)ev;
        CompWindow *w = window_find(e->drawable);
        if (w) {
            /* Only noted, not answered: the region is collected once per
             * frame, for every window at once (damage.h). A window
             * damaging itself five hundred times between two frames costs
             * exactly what one damaging itself once costs. */
            damage_window_reported(w);
        } else if (!density_pixmap_damaged(e->drawable)) {
            /* Not one of ours, nor a dense pixmap: maybe a client's dense
             * video window (density.h's sources), collected the same
             * way. */
            density_source_damaged(e->drawable);
        }
        return;
    }

    /* The bell. XKB reports which window it was rung *at* when the client
     * used XkbBell with one; a plain XBell() from a terminal names none,
     * and then the window that has focus is the one that rang -- that is
     * where the keystroke went. */
    if (comp.caps.xkb && type == comp.xkb_event) {
        xcb_xkb_bell_notify_event_t *e = (xcb_xkb_bell_notify_event_t *)ev;
        if (e->xkbType == XCB_XKB_BELL_NOTIFY) {
            xcb_window_t at = e->window != XCB_NONE ? e->window : comp.active_window;
            window_bell(at);
        }
        return;
    }

    /* ShapeNotify: the window's silhouette changed (kiwm reshaping a
     * frame it just resized, or a client changing its own shape). The
     * cached region has to go with it -- see renderer-xrender.c's
     * window_shape(). Extension event numbers are runtime-assigned, hence
     * the if-chain rather than case labels. */
    if (comp.caps.shape && type == comp.shape_event + XCB_SHAPE_NOTIFY) {
        xcb_shape_notify_event_t *e = (xcb_shape_notify_event_t *)ev;
        CompWindow *w = window_find(e->affected_window);
        if (w) {
            renderer_window_shape_invalidate(w);
            CompRect r = window_rect(w);
            output_damage_rect(&r);
        }
        return;
    }

    if (comp.caps.randr && type == comp.randr_event + XCB_RANDR_SCREEN_CHANGE_NOTIFY) {
        comp_log("RandR screen change");
        outputs_refresh();
        hotcorner_relayout();
        renderer_background_invalidate();
        output_damage_all();
        return;
    }

    switch (type) {
    case XCB_CREATE_NOTIFY: {
        xcb_create_notify_event_t *e = (xcb_create_notify_event_t *)ev;
        if (e->parent == comp.root)
            window_add_top(e->window);   /* where X just put it */
        break;
    }
    case XCB_DESTROY_NOTIFY: {
        xcb_destroy_notify_event_t *e = (xcb_destroy_notify_event_t *)ev;
        window_remove(e->window);
        capture_window_destroyed(e->window);
        density_source_gone(e->window, true);
        break;
    }
    case XCB_MAP_NOTIFY: {
        xcb_map_notify_event_t *e = (xcb_map_notify_event_t *)ev;
        window_map(e->window);
        density_source_configured(e->window);
        break;
    }
    case XCB_UNMAP_NOTIFY: {
        xcb_unmap_notify_event_t *e = (xcb_unmap_notify_event_t *)ev;
        window_unmap(e->window);
        density_source_gone(e->window, false);
        break;
    }
    case XCB_REPARENT_NOTIFY: {
        /* kiwm reparents every managed client into a frame: the client
         * stops being a top-level (we drop it, its pixels now arrive as
         * part of the frame's) and the frame appears as one instead. */
        xcb_reparent_notify_event_t *e = (xcb_reparent_notify_event_t *)ev;
        /* Selecting STRUCTURE_NOTIFY on a client (window.c) makes the server
         * send its own reparent events too, with event == window; the root
         * already reported this one (event == root), and handling both
         * would add or reparent the window twice. */
        if (e->event == e->window && window_find_by_client(e->window))
            break;
        if (e->parent == comp.root) {
            window_add_top(e->window);   /* reparenting stacks it on top */
        } else {
            window_remove(e->window);
            /* Into one of our frames: that window is the frame's client,
             * and the frame's properties are really its properties. */
            window_client_reparented(e->parent, e->window);
        }
        break;
    }
    case XCB_CONFIGURE_NOTIFY: {
        xcb_configure_notify_event_t *e = (xcb_configure_notify_event_t *)ev;
        if (e->window == comp.root) {
            comp_log("root resized to %ux%u", e->width, e->height);
            outputs_refresh();
            hotcorner_relayout();
            output_damage_all();
        } else if (e->event == comp.root) {
            window_configure(e->window, e->x, e->y, e->width, e->height,
                             e->border_width, e->above_sibling);
        } else {
            /* A window inside one of ours -- the client in its frame.
             * Nothing about the frame changed, but where the client sits
             * in it did, and that is what decides how much of the frame
             * is opaque (window.h). */
            /* A client's own ConfigureNotify (window.c selects it): where it
             * sits in its frame, or how big it is, changed -- comp.h's
             * client_rect_dirty. */
            if (e->event == e->window) {
                CompWindow *cw = window_find_by_client(e->window);
                if (cw)
                    cw->client_rect_dirty = true;
            }
            window_client_reconfigured(e->event, e->window, e->x, e->y,
                                       e->width, e->height, e->border_width);
            /* Or a dense video window resized: its named pixmap is the
             * old size's (density.h). */
            density_source_configured(e->window);
        }
        break;
    }
    case XCB_CIRCULATE_NOTIFY: {
        xcb_circulate_notify_event_t *e = (xcb_circulate_notify_event_t *)ev;
        xcb_window_t above = XCB_NONE;
        if (e->place == XCB_PLACE_ON_TOP) {
            for (CompWindow *w = comp.stack; w; w = w->next)
                if (w->id != e->window)
                    above = w->id;
        }
        window_restack(e->window, above);
        break;
    }
    case XCB_PROPERTY_NOTIFY: {
        xcb_property_notify_event_t *e = (xcb_property_notify_event_t *)ev;

        if (e->window == comp.root) {
            if (e->atom == comp.atoms.xrootpmap_id ||
                e->atom == comp.atoms.esetroot_pmap_id) {
                renderer_background_invalidate();
                output_damage_all();
            } else if (e->atom == comp.atoms.net_active_window) {
                window_focus_changed(read_active_window());
            } else if (e->atom == comp.atoms.kicomp_switcher) {
                read_switcher_request();
            } else if (e->atom == comp.atoms.kicomp_peek) {
                read_peek_request(e->state == XCB_PROPERTY_DELETE);
            } else if (e->atom == comp.atoms.net_current_desktop ||
                       e->atom == comp.atoms.kiwm_output_desktop ||
                       e->atom == comp.atoms.kiwm_outputs ||
                       e->atom == comp.atoms.net_desktop_layout) {
                /* Windows that vanish or appear right after this left or
                 * arrived with a desktop rather than being closed or
                 * opened -- see window.c's windows_flush_events(). And
                 * which desktop each output moved to, and in which
                 * direction, which is what the wall slides along. */
                comp.desktop_changed_ms = comp_now_ms();
                desktop_refresh();
                shadow_context_changed();   /* what covers the panel is per desktop */
            }
            break;
        }

        if (capture_property_notify(e->window, e->atom)) {
            /* _KIWM_CAPTURE_EXCLUDE set or removed on a client */
        } else if (e->atom == comp.atoms.kiwm_held) {
            /* The WM saying this window is (or is no longer) on screen
             * only to be looked at -- window.h. It lives on the frame,
             * which is the window tracked here. */
            CompWindow *w = window_find(e->window);
            if (w)
                window_held_changed(w, e->state != XCB_PROPERTY_DELETE);
        } else if (e->atom == comp.atoms.net_wm_window_opacity) {
            CompWindow *w = window_find(e->window);
            if (w)
                window_update_opacity(w);
        } else if (e->atom == comp.atoms.density_scale ||
                   e->atom == comp.atoms.density_pixmap) {
            /* The client answering a density request -- or saying it drew
             * a new frame into the same pixmap (density.h). */
            CompWindow *w = window_find_by_client(e->window);
            if (!w)
                w = window_find(e->window);
            if (w)
                density_property_changed(w, e->window, e->atom);
        } else if (e->atom == comp.atoms.density_passthrough ||
                   e->atom == comp.atoms.density_sources) {
            /* Where the dense pixmap has holes: only on the client, which
             * is what publishes the pixmap they are holes in. */
            CompWindow *w = window_find_by_client(e->window);
            if (!w)
                w = window_find(e->window);
            if (w && e->window == w->client)
                density_holes_changed(w, e->atom);
        } else if (e->atom == comp.atoms.kiwm_corner_radius) {
            /* Lives on the frame itself, same as the SHAPE it describes. */
            CompWindow *w = window_find(e->window);
            if (w)
                window_update_corner_radii(w);
        } else if (e->atom == comp.atoms.net_wm_state ||
                   e->atom == comp.atoms.wm_state) {
            /* These live on the client window inside the frame, which is
             * not the window the compositor tracks -- hence the lookup by
             * client. */
            CompWindow *w = window_find_by_client(e->window);
            if (!w)
                w = window_find(e->window);
            if (w)
                window_state_changed(w);
        } else if (e->atom == comp.atoms.net_wm_bypass_compositor) {
            /* On the client, like the state above. */
            CompWindow *w = window_find_by_client(e->window);
            if (!w)
                w = window_find(e->window);
            if (w)
                window_update_bypass(w);
        } else if (e->atom == comp.atoms.net_wm_desktop ||
                   e->atom == comp.atoms.kiwm_wm_output) {
            /* Same split: whichever the WM published this on. */
            CompWindow *w = window_find_by_client(e->window);
            if (!w)
                w = window_find(e->window);
            if (w)
                desktop_of_window_invalidate(w);
        }
        break;
    }
    case XCB_CLIENT_MESSAGE: {
        xcb_client_message_event_t *e = (xcb_client_message_event_t *)ev;
        /* `kicomp --toggle` asking us to stand down. Leaving the loop
         * rather than exiting here: the shutdown path below is what puts
         * the session back the way it was. */
        if (e->type == comp.atoms.kicomp_quit && comp.atoms.kicomp_quit != XCB_NONE) {
            comp_info("asked to quit; compositing off");
            comp.running = false;
        } else {
            capture_client_message(e);
        }
        break;
    }
    case XCB_SELECTION_CLEAR: {
        /* Another compositor took _NET_WM_CM_Sn (`kicomp --replace`, or
         * anything else that owns the manager selection): the screen is
         * theirs now. Leave the loop so the shutdown path unredirects,
         * releases the overlay and destroys the selection window -- the
         * DestroyNotify on that window is what the new owner is waiting
         * for before it redirects (acquire_selection). Until this was
         * handled a replaced instance simply kept running, and the new
         * one found the screen still redirected. */
        xcb_selection_clear_event_t *e = (xcb_selection_clear_event_t *)ev;
        if (e->owner == comp.cm_window && e->selection == comp.atoms.net_wm_cm) {
            comp_info("replaced by another compositor; compositing off");
            comp.running = false;
        }
        break;
    }

    case XCB_EXPOSE:
        /* Something drew over the overlay (or it was just mapped): the
         * only correct answer is to present again. */
        output_damage_all();
        break;
    case 0: {
        xcb_generic_error_t *e = (xcb_generic_error_t *)ev;
        comp_log("X error %u (major %u minor %u, resource 0x%x)",
                 e->error_code, e->major_code, e->minor_code, e->resource_id);
        break;
    }
    default:
        break;
    }
}

/* Every event queued right now, motion coalesced.
 *
 * A grabbed drag (input.c) turns every MotionNotify into an XWarpPointer
 * -- cube.c's on_motion puts the pointer back on its anchor so the turn
 * has nowhere to run out of screen -- and each of those is a request the
 * server has to act on and a reply-generating round of its own besides.
 * Reading the queue one event at a time during a fast drag means one
 * warp per raw sample the mouse ever reported, which is where kicomp and
 * the X server were both spending most of a spin's CPU: nothing was
 * costing more than warping the pointer for a position nobody was ever
 * going to see painted, because a later sample in the same burst was
 * about to replace it before the next frame.
 *
 * Only the *last* position in an unbroken run of motion matters for
 * anything downstream -- the drag target it feeds (cube.c's DRAG_SMOOTH_MS
 * chase) is already decoupled from how the samples arrived -- so a run of
 * them is collapsed to one dispatch. Anything else in the queue still
 * goes out one at a time, in order, exactly as before. */
static void drain_events(void)
{
    xcb_generic_event_t *ev;
    xcb_generic_event_t *pending_motion = NULL;

    while ((ev = xcb_poll_for_event(comp.conn))) {
        if ((ev->response_type & 0x7f) == XCB_MOTION_NOTIFY) {
            free(pending_motion);
            pending_motion = ev;
            continue;
        }
        if (pending_motion) {
            handle_event(pending_motion);
            free(pending_motion);
            pending_motion = NULL;
        }
        handle_event(ev);
        free(ev);
    }
    if (pending_motion) {
        handle_event(pending_motion);
        free(pending_motion);
    }
}

/* ------------------------------------------------------------------ */
/* setup / teardown                                                    */
/* ------------------------------------------------------------------ */

static void shutdown_compositor(void)
{
    /* Before anything else goes: a window left unredirected against a
     * compositor that no longer exists is a window the next one will not
     * be compositing either. */
    unredirect_release_all();

    capture_shutdown();
    hotcorner_shutdown();
    input_shutdown();
    effects_shutdown();
    density_shutdown();
    xscale_shutdown();
    desktop_shutdown();
    windows_teardown();
    outputs_teardown();
    presenter_shutdown();
    renderer_shutdown();

    if (comp.overlay != XCB_NONE) {
        xcb_composite_release_overlay_window(comp.conn, comp.overlay);
        comp.overlay = XCB_NONE;
    }
    /* Hand the screen back to the server's own painting, so the session
     * continues exactly as it did before kicomp started. */
    xcb_composite_unredirect_subwindows(comp.conn, comp.root,
                                        XCB_COMPOSITE_REDIRECT_MANUAL);
    if (comp.cm_window != XCB_NONE)
        xcb_destroy_window(comp.conn, comp.cm_window);

    xcb_flush(comp.conn);
    xcb_disconnect(comp.conn);
}

/* The renderer and the presenter, by name or by probing.
 *
 * `auto` -- the default, and what a config that names nothing gets --
 * tries the renderers in order of preference, egl then glx then
 * xrender, and takes the first that starts. Naming one is a deliberate
 * choice: it is tried alone, and xrender, the one backend that needs
 * nothing but the server, is what a name that cannot start falls back
 * to.
 *
 * Probing happens before the selection is claimed and any window is
 * redirected: a driver that dies while starting takes down a process
 * the desktop has not noticed yet, not the compositor mid-session. */
static void backends_choose(void)
{
    bool want_glx = (strcmp(comp.renderer_name, "glx") == 0);
    bool want_egl = (strcmp(comp.renderer_name, "egl") == 0);
    bool want_auto = (strcmp(comp.renderer_name, "auto") == 0);
    if (!want_glx && !want_egl && !want_auto &&
        strcmp(comp.renderer_name, "xrender"))
        fprintf(stderr, "kicomp: no renderer named '%s'; using xrender\n",
                comp.renderer_name);

    if (want_auto) {
        want_egl = renderer_egl_available();
        if (!want_egl)
            want_glx = renderer_glx_available(true);
    } else if (want_egl && !renderer_egl_available()) {
        /* Said why already. */
        want_egl = false;
    } else if (want_glx && !renderer_glx_available(false)) {
        want_glx = false;
    }

    renderer = want_glx ? renderer_glx()
             : want_egl ? renderer_egl()
             : renderer_xrender();

    /* Presenter: capability decides, name overrides. `auto` takes Present
     * when the server has it -- a frame that lands at vblank instead of
     * whenever the copy happens to reach the scanout is strictly better,
     * and it is the only one of the two that can say when the frame
     * actually appeared. `copy` is the fallback and the way to compare
     * the two.
     *
     * The EGL renderer's frames are pixmaps like XRender's -- GBM
     * buffers the server knows through DRI3 -- so the same two X
     * presenters serve it, and Present is where they can flip. */
    if (want_glx) {
        /* With GL the frame *is* the drawable's back buffer, so the swap
         * is the presentation -- an X presenter has no pixmap of ours to
         * copy. The two come as a pair (presenter-glx.c). */
        if (strcmp(comp.presenter_name, "auto") &&
            strcmp(comp.presenter_name, "glx"))
            fprintf(stderr, "kicomp: the glx renderer presents its own frames; "
                            "ignoring presenter=%s\n", comp.presenter_name);
        presenter = presenter_glx();
    } else if (strcmp(comp.presenter_name, "present") == 0) {
        if (comp.caps.present) {
            presenter = presenter_present();
        } else {
            fprintf(stderr, "kicomp: no Present extension; using copy\n");
            presenter = presenter_copy();
        }
    } else if (strcmp(comp.presenter_name, "copy") == 0) {
        presenter = presenter_copy();
    } else {
        if (strcmp(comp.presenter_name, "auto"))
            fprintf(stderr, "kicomp: no presenter named '%s'; using auto\n",
                    comp.presenter_name);
        presenter = comp.caps.present ? presenter_present() : presenter_copy();
    }
}

static void usage(void)
{
    printf("kicomp " KICOMP_VERSION " - %s\n", _("compositor for kiwm"));
    printf("%s\n", _("usage: kicomp [--replace] [--toggle] [--single-drawable]\n"
           "              [--skip-wm-layers]\n"
           "              [--effects|--no-effects] [--anim-ms=N]\n"
           "              [--renderer=NAME] [--presenter=NAME]\n"
           "              [-v|--verbose] [--version] [--help]"));
    printf("\n\n");
    printf("  --replace          %s\n", _("take over from a running compositor"));
    printf("  --toggle           %s\n", _("turn compositing off if a compositor is"));
    printf("                     %s\n", _("running, on if none is -- one key binding"));
    printf("  --single-drawable  %s\n", _("legacy mode: one drawable for the whole"));
    printf("                     %s\n", _("screen instead of one per output"));
    printf("  --skip-wm-layers   %s\n", _("don't composite kiwm's own overlay windows"));
    printf("                     %s\n", _("(_KIWM_LAYER: the switcher OSD, the"));
    printf("                     %s\n", _("move/resize wireframe)"));
    printf("  --effects, --no-effects\n");
    printf("                     %s\n", _("turn animations on/off (kicomp.conf: effects=)"));
    printf("  --anim-ms=N        %s\n", _("global animation unit in ms; every effect's"));
    printf("                     %s\n", _("duration is a multiple of it"));
    printf("                     %s\n", _("(kicomp.conf: animation_duration=)"));
    printf("  --renderer=NAME    %s\n", _("auto|xrender|glx|egl (kicomp.conf: renderer=)"));
    printf("  --presenter=NAME   %s\n", _("auto|present|copy (kicomp.conf: presenter=)"));
    printf("\n");
    printf("%s\n", _("kicomp is optional: kiwm is fully usable without it, and\n"
           "killing kicomp returns the session to the uncomposited path."));
}

/* unredirect_hotkey= (default Meta+F11): flip comp.unredirect for
 * this session. unredirect_update() re-decides every frame, so the
 * next one hands the output over or takes it back; nothing else has
 * to happen here. */
static void toggle_unredirect_hotkey(void *data)
{
    (void)data;
    comp.unredirect = !comp.unredirect;
    comp_info("fullscreen unredirect %s (hotkey)",
              comp.unredirect ? "on" : "off");
}

int main(int argc, char **argv)
{
    xis_i18n_init("kicomp");

    bool replace = false;
    bool toggle = false;

    /* No Mesa glthread, unless asked for: every GLX call (the per-frame
     * texture-from-pixmap binds, the swap) makes the calling thread wait
     * for it to drain, so for a compositor it is a second thread doing
     * the same work in lockstep. Measured ~0.6 pts of CPU on a 60 fps
     * video. */
    setenv("mesa_glthread", "false", 0);

    /* The file first, the command line second: an option always wins
     * over kicomp.conf. */
    config_load();

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--replace")) {
            replace = true;
        } else if (!strcmp(argv[i], "--toggle")) {
            toggle = true;
        } else if (!strcmp(argv[i], "--single-drawable")) {
            comp.single_drawable = true;
        } else if (!strcmp(argv[i], "--skip-wm-layers")) {
            comp.skip_wm_layers = true;
        } else if (!strcmp(argv[i], "--no-effects")) {
            comp.effects = false;
        } else if (!strcmp(argv[i], "--effects")) {
            comp.effects = true;
        } else if (!strncmp(argv[i], "--anim-ms=", 10)) {
            comp.anim_duration_ms = atof(argv[i] + 10);
        } else if (!strncmp(argv[i], "--presenter=", 12)) {
            snprintf(comp.presenter_name, sizeof(comp.presenter_name), "%s", argv[i] + 12);
        } else if (!strncmp(argv[i], "--renderer=", 11)) {
            snprintf(comp.renderer_name, sizeof(comp.renderer_name), "%s", argv[i] + 11);
        } else if (!strcmp(argv[i], "-v") || !strcmp(argv[i], "--verbose")) {
            comp.verbose = true;
        } else if (!strcmp(argv[i], "--version")) {
            printf("kicomp " KICOMP_VERSION "\n");
            return 0;
        } else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            usage();
            return 0;
        } else {
            fprintf(stderr, "kicomp: unknown option '%s'\n", argv[i]);
            usage();
            return 1;
        }
    }

    comp.conn = xcb_connect(NULL, &comp.screen_num);
    if (xcb_connection_has_error(comp.conn)) {
        fprintf(stderr, "kicomp: cannot connect to the X server\n");
        return 1;
    }

    const xcb_setup_t *setup = xcb_get_setup(comp.conn);
    xcb_screen_iterator_t it = xcb_setup_roots_iterator(setup);
    for (int i = 0; i < comp.screen_num; i++)
        xcb_screen_next(&it);
    comp.screen = it.data;
    comp.root = comp.screen->root;
    comp.root_w = comp.screen->width_in_pixels;
    comp.root_h = comp.screen->height_in_pixels;

    atoms_init();

    /* Before any capability is checked or anything is claimed: if this is
     * the "off" half of the toggle there is nothing to set up. */
    if (toggle && toggle_off()) {
        xcb_flush(comp.conn);
        xcb_disconnect(comp.conn);
        return 0;
    }

    if (!caps_detect()) {
        xcb_disconnect(comp.conn);
        return 1;
    }

    backends_choose();

    if (!acquire_selection(replace)) {
        xcb_disconnect(comp.conn);
        return 1;
    }

    /* Listen before scanning, so a window created during startup is
     * caught by the event rather than missed by both. */
    uint32_t root_mask = XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY |
                         XCB_EVENT_MASK_STRUCTURE_NOTIFY |
                         XCB_EVENT_MASK_PROPERTY_CHANGE |
                         XCB_EVENT_MASK_EXPOSURE;
    xcb_generic_error_t *err = xcb_request_check(comp.conn,
        xcb_change_window_attributes_checked(comp.conn, comp.root,
                                             XCB_CW_EVENT_MASK, &root_mask));
    if (err) {
        fprintf(stderr, "kicomp: cannot select root events (error %u)\n",
                err->error_code);
        free(err);
        xcb_disconnect(comp.conn);
        return 1;
    }

    if (comp.caps.randr)
        xcb_randr_select_input(comp.conn, comp.root,
                               XCB_RANDR_NOTIFY_MASK_SCREEN_CHANGE);

    err = xcb_request_check(comp.conn,
        xcb_composite_redirect_subwindows_checked(comp.conn, comp.root,
                                                  XCB_COMPOSITE_REDIRECT_MANUAL));
    if (err) {
        fprintf(stderr, "kicomp: another compositor already redirects "
                        "this screen (error %u)\n", err->error_code);
        free(err);
        xcb_disconnect(comp.conn);
        return 1;
    }

    if (!overlay_acquire()) {
        xcb_composite_unredirect_subwindows(comp.conn, comp.root,
                                            XCB_COMPOSITE_REDIRECT_MANUAL);
        xcb_disconnect(comp.conn);
        return 1;
    }

    /* Before the capability line, because it is one of the capabilities
     * that line reports -- and because whether outputs may be scaled at
     * all depends on the answer (xscale.h). */
    xscale_init();

    comp_info("kicomp " KICOMP_VERSION " on %s screen %d (%dx%d)",
              getenv("DISPLAY") ? getenv("DISPLAY") : "?", comp.screen_num,
              comp.root_w, comp.root_h);
    comp_info("renderer=%s presenter=%s", renderer->name, presenter->name);
    comp_info("capabilities: composite=%d overlay=%d damage=%d xfixes=%d "
              "render=%d randr=%d present=%d dri3=%d x-scale=%d "
              "flip-per-crtc=%d",
              comp.caps.composite, comp.caps.overlay, comp.caps.damage,
              comp.caps.xfixes, comp.caps.render, comp.caps.randr,
              comp.caps.present, comp.caps.dri3, comp.caps.xscale,
              comp.caps.flip_per_crtc);
    if (comp.skip_wm_layers)
        comp_info("skipping kiwm's own layers (_KIWM_LAYER)");
    if (comp_shadow.enabled)
        comp_info("shadows: radius %d/%d, opacity %.2f/%.2f, offset %+d%+d/%+d%+d "
                  "(focused/unfocused)",
                  comp_shadow.active.radius, comp_shadow.inactive.radius,
                  comp_shadow.active.opacity, comp_shadow.inactive.opacity,
                  comp_shadow.active.offset_x, comp_shadow.active.offset_y,
                  comp_shadow.inactive.offset_x, comp_shadow.inactive.offset_y);
    /* Input before the effects, so a module can arm a hotkey of its own
     * as it is created (effect.h's init) -- and whether or not effects
     * are on, because the unredirect toggle below is not an effect. */
    input_init();
    if (comp.unredirect_hotkey[0])
        input_bind_hotkey(comp.unredirect_hotkey,
                          toggle_unredirect_hotkey, NULL);
    if (comp.effects) {
        effects_init();
    } else {
        comp_info("effects off");
    }

    /* What a window manager may ask this compositor to draw for it
     * (effects/cover-switch.c). Published on the window owning
     * _NET_WM_CM_Sn, which is what a WM already has to look up to know
     * there is a compositor at all, and left absent when there is
     * nothing on offer -- the absence is the answer.
     *
     * Set once, after the effects are built, because whether a mode is
     * on the list depends on the config having enabled it. */
    {
        char offer[128];
        int n = 0;
        if (comp.effects && cover_switch_available())
            n += snprintf(offer + n, sizeof offer - n, "%scover-switch",
                          n ? " " : "");
        if (n > 0)
            xcb_change_property(comp.conn, XCB_PROP_MODE_REPLACE, comp.cm_window,
                                comp.atoms.kicomp_effects, XCB_ATOM_STRING, 8,
                                (uint32_t)n, offer);
    }

    /* The censored-capture offer (capture.h), absent when switched off. */
    capture_publish();

    /* Before the outputs are built: whether a scaled output is drawn
     * sharp depends on this extension being there (xscale.h). */
    density_init();

    /* A config scale that asks for something the layout doesn't have yet
     * (output.h). Its RandR events arrive later; the outputs built just
     * below are rebuilt then. */
    outputs_apply_scale_policy();

    /* Prints the drawable count/geometry itself, here and on every later
     * output change. */
    outputs_refresh();

    /* Needs the outputs: a corner belongs to one. */
    if (comp.effects)
        hotcorner_init();

    /* The scan has to be a snapshot nothing else touches. The root's
     * event mask was selected at the top of main(), and everything that
     * happened on the screen between then and now -- the WM reacting to
     * the overlay appearing, to the previous compositor letting go --
     * has been sitting in xcb's queue the whole time. Left there, it is
     * replayed *after* the scan: ConfigureNotifys whose above_sibling
     * was true a second ago, each one dragging a window back to where
     * the tree no longer has it. That is how a compositor came up with
     * an unfocused window painted over the focused one, or an ordinary
     * window painted over the panel, while the input plainly went to
     * the right place.
     *
     * So: grab the server (no client changes anything from here to the
     * ungrab), round-trip once so every event generated before the grab
     * took hold is in our queue, apply those to the scene in the order
     * they came, and only then read the tree. Whatever arrives after
     * the ungrab postdates the tree and is consistent with it. */
    xcb_grab_server(comp.conn);
    free(xcb_get_input_focus_reply(comp.conn,
                                   xcb_get_input_focus(comp.conn), NULL));
    {
        /* Adopted, like the tree: what these events describe happened
         * while the compositor was still coming up -- kiwm re-framing
         * every window for it, above all -- and nobody watched it
         * happen. Taken as live events, the frames of the windows on
         * other desktops arrived as never having been mapped, and the
         * first switch to one of those desktops had them open rather
         * than slide in. */
        windows_adopting(true);
        xcb_generic_event_t *ev;
        while ((ev = xcb_poll_for_event(comp.conn))) {
            handle_event(ev);
            free(ev);
        }
    }
    windows_scan();
    windows_adopting(false);
    xcb_ungrab_server(comp.conn);
    xcb_flush(comp.conn);

    announce_selection();
    /* The windows that were already on screen never "appear", so this is
     * where they get asked for the density their output wants -- the
     * appear/move paths in window.c cover every later one. */
    density_update_all();
    /* Read once now so the *first* desktop switch has an old value to be
     * a change from; without it the wall would sit out the first one. */
    desktop_refresh();
    window_focus_changed(read_active_window());
    output_damage_all();

    /* And ask the WM for a look at the wallpapers it is hiding, now
     * rather than when something wants to draw one: the answer is a
     * window on screen for a moment, and by the time anyone opens an
     * expo grid the pictures are already taken (desktop.h). */
    if (comp.keep_stowed)
        desktop_request_prime();

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    sa.sa_handler = on_dump_stack;
    sigaction(SIGUSR1, &sa, NULL);

    comp.running = true;
    int fd = xcb_get_file_descriptor(comp.conn);

    while (comp.running) {
        /* Drain everything queued, *then* paint once: a burst of damage
         * from one application costs one repaint, not one per event. */
        drain_events();

        /* Something is waiting to be classified, and the evidence may be
         * one event behind: a shade arrives as a ConfigureNotify plus the
         * _NET_WM_STATE that explains it, and if the property is read
         * before it lands the resize is classified as a plain move and
         * the wrong effect runs.
         *
         * A round trip pulls in everything the server has already
         * generated, which covers the case where both were sent and only
         * one had been read. It is not a guarantee -- the WM's request may
         * still be sitting unprocessed -- so the real fix lives in the WM,
         * which publishes state *before* the geometry that carries it out
         * (see kiwm's client.c). This is the best-effort half, for window
         * managers that don't. */
        if (windows_have_pending()) {
            free(xcb_get_input_focus_reply(comp.conn,
                                           xcb_get_input_focus(comp.conn), NULL));
            drain_events();
            /* And the same question asked of the desktop properties, by
             * reading them rather than by waiting for their PropertyNotify:
             * kiwm unmaps the outgoing windows *before* publishing the new
             * desktop (its output.c), so the unmaps can be classified a
             * beat before the property event that explains them -- which
             * is a desktop switch coming out as a window being closed, and
             * the wrong effect running on it. */
            desktop_refresh();
        }

        if (xcb_connection_has_error(comp.conn)) {
            comp_log("X connection lost");
            break;
        }

        /* The batch is complete: now it can be said what actually
         * happened to each window (window.c), and the effects get told in
         * those terms rather than in X's. */
        windows_flush_events();

        /* Everything that damaged itself since the last frame, collected
         * in one batch (damage.h): one round trip for the whole frame,
         * and only when something actually damaged itself. */
        damage_collect();

        double now = comp_now_ms();

        /* Animations advance on the wall clock, never on a frame count.
         * update() is also where an effect posts the damage for what it
         * is about to change, so it runs before the paint. */
        if (effects_active()) {
            effects_update(now);
            scheduler_tick(now);
        }

        /* The other desktops' windows, kept drawing for whoever is
         * recording one (comp.h's live_windows): asked for again before
         * the WM lets them go. */
        desktop_live_tick(now);

        /* Before the paint, and after the events that decide it: an
         * output handed over in this frame must not also be painted in
         * it, and one taken back must be. */
        capture_update();
        capture_serve();
        unredirect_update();

        hotcorner_tick(now);

        paint_dirty_outputs(now);
        xcb_flush(comp.conn);

        if (!comp.running)
            break;

        /* Idle costs nothing: with nothing animating and nothing waiting
         * for its slot, this blocks until X has something to say. While
         * an animation runs, the timeout is the next output's frame
         * deadline -- each output on its own clock, none waiting for
         * another. */
        if (dump_stack_requested) {
            dump_stack_requested = 0;
            dump_stack();
        }

        /* Anything already sitting in xcb's queue must be handled before
         * this loop is allowed to sleep.
         *
         * The drain at the top of the iteration empties the queue, but
         * everything after it that waits for a *reply* -- damage_collect's
         * fetch_region, the input-focus round trip above -- reads from the
         * socket to find that reply, and any events that arrived ahead of
         * it come off the socket with it and are left in the queue. They
         * are no longer on the fd, so poll() below has nothing to report
         * and sleeps for the whole timeout with work already in hand.
         *
         * For a window whose damage is reported at NON_EMPTY that is not
         * merely late, it is a stall: the DamageNotify sitting in the
         * queue is what would have set damage_pending, damage_pending is
         * what leads to the subtract, and until the subtract the server
         * reports nothing further for that window. So the window stops
         * being repainted until some *other* event happens to wake the
         * loop -- measured on the real session as up to a second of a
         * 60 fps video going unpainted (63 frames the client had drawn
         * and nobody saw), with the second monitor's traffic as what
         * eventually woke it.
         *
         * Handling one and going round again is enough: the top of the
         * loop drains the rest. */
        xcb_generic_event_t *queued = xcb_poll_for_queued_event(comp.conn);
        if (queued) {
            handle_event(queued);
            free(queued);
            continue;
        }

        double timeout = scheduler_timeout(comp_now_ms());

        /* A standing hold has to be renewed whether or not X has
         * anything to say meanwhile. */
        int live = desktop_live_timeout_ms(comp_now_ms());
        if (live >= 0 && (timeout < 0 || live < timeout))
            timeout = live;

        int dwell = hotcorner_timeout_ms(comp_now_ms());
        if (dwell >= 0 && (timeout < 0 || dwell < timeout))
            timeout = dwell;

        /* ppoll, not poll: the frame deadline is not on a millisecond
         * boundary, and poll() rounding the last fraction of one down to
         * 0 had the loop spinning through it every frame. */
        struct pollfd p = { fd, POLLIN, 0 };
        struct timespec ts = {
            (time_t)(timeout / 1000.0),
            (long)(fmod(timeout, 1000.0) * 1e6),
        };
        if (ppoll(&p, 1, timeout < 0 ? NULL : &ts, NULL) < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
    }

    comp_log("shutting down");
    shutdown_compositor();
    return 0;
}
