/*
 * PRESENT presenter: each output's frame handed to the server through the
 * Present extension, aimed at that output's own CRTC (sections 15/16/19).
 *
 * What this buys over the COPY presenter, which composites the target
 * straight onto the overlay:
 *
 *   - the copy happens at vblank, so a frame is never torn across the
 *     scanout it is landing in;
 *   - the server says *when* it landed -- PresentCompleteNotify carries
 *     the MSC (the monitor's frame counter) and the UST (when that frame
 *     was scanned out). That is the measurement the per-output frame clock
 *     has been missing: today's period is computed from the RandR mode,
 *     which is what the monitor claims rather than what it does;
 *   - and it is aimed per CRTC. A frame for the 144 Hz monitor is timed
 *     against that monitor's vblank, not against whichever one the server
 *     would have picked for a screen-spanning window.
 *
 * Each output gets a child window of the Composite overlay, exactly
 * covering it, and its pixmap is presented into that window. One window
 * per CRTC is not an implementation detail: it is the shape a per-CRTC
 * page flip needs later (Fase 8), where a window covering exactly one
 * CRTC can have its buffer scanned out directly instead of copied.
 *
 * Frames do not flip *yet*, and the reason is not the presenter: an
 * XRender pixmap is not allocated as a scanout buffer, so the server
 * copies it (PRESENT_COMPLETE_MODE_COPY) at the right moment rather than
 * handing it to the display engine. Flipping is what a GL/GBM renderer
 * unlocks -- with this presenter already in place.
 *
 * Throttling: an output that still has a frame in flight is not painted
 * again *unless the renderer has another buffer to paint into*. With a
 * single target (XRender) the frame in flight is the only buffer there
 * is, so the output stays dirty and is painted as soon as the completion
 * arrives -- vblank-driven for free. With a swapchain (EGL) the
 * completion is a measurement, not a gate: the backlog is bounded by the
 * swapchain, since a frame is drawn only into a buffer the server gave
 * back (an idle), and waiting would only hand the server's timing back
 * to us as our own -- the XLibre
 * server reports a per-CRTC flip a vblank late every few seconds, and
 * every one of those was a frame of a video merged into the next.
 *
 * A scaled output presented through X-SCALE (o->source_presented)
 * has no window: its frame is physical-sized while its box in the root
 * is logical, so a window would spill over the next output. The pixmap
 * goes to its CRTC directly (xscale_present_pixmap), and the server
 * answers with the same two things Present does -- a completion with its
 * MSC and UST, an idle per pixmap -- as X-SCALE events, which land in
 * the same bookkeeping below. A flip there means no copy at all.
 */
#include "presenter.h"
#include "output.h"
#include "renderer.h"
#include "region.h"
#include "animation.h"
#include "xscale.h"

#include <xcb/present.h>
#include <xcb/shape.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* If a completion never arrives -- an output nothing is scanning out, a
 * server that decided not to answer -- present again anyway rather than
 * leaving that output frozen. Deliberately much longer than any real
 * frame, so it never fires on a working output. */
#define COMPLETE_TIMEOUT_MS 250.0

typedef struct {
    xcb_window_t window;        /* CRTC-covering child of the overlay */
    xcb_present_event_t eid;

    uint32_t serial;
    bool pending;               /* the last frame sent is in flight */
    double pending_since;
    double starved_since;       /* since when no buffer was free; 0 if one is */

    uint64_t msc;               /* last completed frame's counter */
    uint64_t ust;               /* ...and when it was scanned out (us) */
    uint8_t mode;               /* how it landed: copy, flip, skip */
    uint8_t logged_mode;        /* X-SCALE: the last mode said in the log */

    /* What each frame in flight changed, by serial. A frame the server
     * skips never lands: in copy mode its damage never reaches the
     * backing, and nothing else remembers it -- the area stayed stale
     * until some unrelated full repaint. Kept so a skip can put its
     * damage back. Bounded by the swapchain plus slack. */
    struct { uint32_t serial; CompRegion damage; } sent[8];
    int sent_next;
} PresentOutput;

static void remember_damage(PresentOutput *po, uint32_t serial,
                            const CompOutput *o, const CompRegion *damage)
{
    CompRegion *slot = &po->sent[po->sent_next].damage;
    po->sent[po->sent_next].serial = serial;
    po->sent_next = (po->sent_next + 1) % 8;
    region_clear(slot);
    if (!damage || region_is_full(damage))
        region_add(slot, &o->rect);
    else
        *slot = *damage;
}

static void redamage_skipped(PresentOutput *po, uint32_t serial)
{
    for (int i = 0; i < 8; i++) {
        if (po->sent[i].serial != serial)
            continue;
        for (int k = 0; k < po->sent[i].damage.count; k++)
            output_damage_rect(&po->sent[i].damage.rects[k]);
        po->sent[i].serial = 0;
        region_clear(&po->sent[i].damage);
        return;
    }
}

static bool present_init(CompOutput *o)
{
    if (comp.overlay == XCB_NONE || o->physical.w <= 0 || o->physical.h <= 0)
        return false;

    PresentOutput *po = calloc(1, sizeof(*po));
    if (!po)
        return false;

    /* Presented through X-SCALE: no window to present into (above). */
    if (o->source_presented) {
        o->present_data = po;
        return true;
    }

    /* Same depth and visual as the target pixmap the renderer draws into
     * (the root's), because Present refuses a pixmap whose depth differs
     * from the window's. */
    po->window = xcb_generate_id(comp.conn);

    uint32_t mask = XCB_CW_BACK_PIXMAP | XCB_CW_EVENT_MASK;
    uint32_t values[] = { XCB_BACK_PIXMAP_NONE, 0 };

    /* Covering the *scanout*, not the logical desktop: this window is
     * where real pixels land, and on a scaled output there are more of
     * them than the logical box has. */
    xcb_create_window(comp.conn, XCB_COPY_FROM_PARENT, po->window, comp.overlay,
                      (int16_t)o->physical.x, (int16_t)o->physical.y,
                      (uint16_t)o->physical.w, (uint16_t)o->physical.h, 0,
                      XCB_WINDOW_CLASS_INPUT_OUTPUT, XCB_COPY_FROM_PARENT,
                      mask, values);

    /* Transparent to input, exactly as the overlay itself is: the
     * compositor's windows must never eat a click meant for the desktop
     * underneath them. */
    if (comp.caps.xfixes) {
        xcb_xfixes_region_t empty = xcb_generate_id(comp.conn);
        xcb_xfixes_create_region(comp.conn, empty, 0, NULL);
        xcb_xfixes_set_window_shape_region(comp.conn, po->window,
                                           XCB_SHAPE_SK_INPUT, 0, 0, empty);
        xcb_xfixes_destroy_region(comp.conn, empty);
    }

    /* Completions, and IdleNotify: when the server is done with a pixmap
     * it was handed. XRender draws into the same target every frame and
     * waits for the completion anyway; a renderer that rotates buffers
     * (EGL) needs the idle, because a *flipped* buffer is the screen
     * until the next flip lands, and its completion says nothing about
     * that. */
    po->eid = xcb_generate_id(comp.conn);
    xcb_present_select_input(comp.conn, po->eid, po->window,
                             XCB_PRESENT_EVENT_MASK_COMPLETE_NOTIFY |
                             XCB_PRESENT_EVENT_MASK_IDLE_NOTIFY);

    xcb_map_window(comp.conn, po->window);

    o->present_data = po;
    return true;
}

static void present_destroy(CompOutput *o)
{
    PresentOutput *po = o->present_data;
    if (!po)
        return;

    if (po->eid != XCB_NONE)
        xcb_present_select_input(comp.conn, po->eid, po->window, 0);
    if (po->window != XCB_NONE)
        xcb_destroy_window(comp.conn, po->window);

    free(po);
    o->present_data = NULL;
}

/* The damaged part of the output, in the presented window's own
 * coordinates, as a region the server can clip the update to. XCB_NONE
 * means "all of it", which is what a full region turns into. */
static xcb_xfixes_region_t update_region(CompOutput *o, const CompRegion *damage)
{
    if (!comp.caps.xfixes || !damage || region_is_full(damage) || damage->count <= 0)
        return XCB_NONE;

    xcb_rectangle_t rects[COMP_REGION_MAX];
    int n = 0;

    for (int i = 0; i < damage->count && n < COMP_REGION_MAX; i++) {
        CompRect d;
        if (!present_physical_rect(o, &damage->rects[i], &d))
            continue;
        rects[n].x = (int16_t)(d.x - o->physical.x);
        rects[n].y = (int16_t)(d.y - o->physical.y);
        rects[n].width = (uint16_t)d.w;
        rects[n].height = (uint16_t)d.h;
        n++;
    }

    if (n == 0)
        return XCB_NONE;

    xcb_xfixes_region_t region = xcb_generate_id(comp.conn);
    xcb_xfixes_create_region(comp.conn, region, (uint32_t)n, rects);
    return region;
}

static bool present_present(CompOutput *o, CompPresentMode mode,
                            const CompRegion *damage)
{
    PresentOutput *po = o->present_data;

    if (!po || mode == COMP_PRESENT_FLIP)
        return false;

    /* Present hands the server a *pixmap*, where the COPY presenter reads
     * a Picture -- both are the renderer's target seen from a different
     * side, and both are asked for rather than assumed. */
    xcb_pixmap_t pixmap = renderer_output_pixmap(o);
    if (pixmap == XCB_NONE)
        return false;

    if (o->source_presented) {
        remember_damage(po, po->serial + 1, o, damage);
        if (!xscale_present_pixmap(o, pixmap, ++po->serial, damage)) {
            /* Not sent (given back for now): nobody will say idle */
            renderer_output_pixmap_idle(o, pixmap);
            return false;
        }
        po->pending = true;
        po->pending_since = comp_now_ms();
        return true;
    }

    xcb_xfixes_region_t update = update_region(o, damage);

    /* target_msc 0: at the next vblank, not at a particular frame number.
     * divisor/remainder 0 for the same reason -- this is "show it as soon
     * as it can be shown without tearing", which is what a compositor
     * driven by damage wants; a fixed cadence would be the wrong shape for
     * a screen that is idle most of the time. */
    remember_damage(po, po->serial + 1, o, damage);
    xcb_present_pixmap(comp.conn, po->window, pixmap, ++po->serial,
                       XCB_NONE,          /* valid: the whole pixmap */
                       update,            /* update: only what changed */
                       0, 0,              /* no offset */
                       o->crtc,           /* timed against this monitor */
                       XCB_NONE, XCB_NONE,/* no fences */
                       XCB_PRESENT_OPTION_NONE,
                       0, 0, 0,           /* target_msc, divisor, remainder */
                       0, NULL);

    if (update != XCB_NONE)
        xcb_xfixes_destroy_region(comp.conn, update);

    po->pending = true;
    po->pending_since = comp_now_ms();
    return true;
}

/* Still waiting for the last frame to land: painting another one now
 * would only queue latency behind it. */
static bool present_busy(CompOutput *o)
{
    PresentOutput *po = o->present_data;
    if (!po)
        return false;

    /* A frame is in flight, but the next one has a buffer of its own to
     * go into: no reason to wait, the completion is a measurement rather
     * than a gate. What the gate cost was a whole frame every time the
     * server reported a flip late, which it does. Frames sent meanwhile
     * do queue up -- Present only replaces a queued frame when the new
     * one has no update region, and ours always has one -- but no deeper
     * than the swapchain, which is what stops it below. */
    if (renderer_output_has_free_buffer(o)) {
        po->starved_since = 0;
        return false;
    }

    /* No buffer to draw into. With a single target (XRender) that only
     * means the frame in flight. With a swapchain (EGL) it means every
     * buffer is still the server's, the flipped one on the screen among
     * them, whatever the completions said: drawing now would be drawing
     * onto the monitor, half a scene at a time. Wait for an idle, which
     * wakes the loop like a completion does. */
    if (!po->pending && !renderer_has_swapchain())
        return false;

    double now = comp_now_ms();
    if (po->starved_since == 0)
        po->starved_since = po->pending ? po->pending_since : now;
    if (now - po->starved_since > COMPLETE_TIMEOUT_MS) {
        /* Nothing is coming back. Say so and carry on rather than
         * leaving the output frozen. */
        comp_log("present: no completion or idle for %s in %.0f ms; "
                 "presenting anyway", o->name, COMPLETE_TIMEOUT_MS);
        po->pending = false;
        po->starved_since = 0;
        return false;
    }
    return true;
}

static const char *mode_name(uint8_t mode)
{
    switch (mode) {
    case XCB_PRESENT_COMPLETE_MODE_COPY:        return "copy";
    case XCB_PRESENT_COMPLETE_MODE_FLIP:        return "flip";
    case XCB_PRESENT_COMPLETE_MODE_SKIP:        return "skip";
    case XCB_PRESENT_COMPLETE_MODE_SUBOPTIMAL_COPY: return "suboptimal-copy";
    default:                                    return "?";
    }
}

/* The X-SCALE side of the same bookkeeping, for outputs presented that
 * way: a completion says when and how a frame landed, an idle hands a
 * buffer back to the renderer. */
static bool xscale_handle_event(xcb_generic_event_t *ev)
{
    XScaleEvent x;
    if (!xscale_decode_event(ev, &x))
        return false;

    for (int i = 0; i < comp.output_count; i++) {
        CompOutput *o = &comp.outputs[i];
        PresentOutput *po = o->present_data;
        if (!po || !o->source_presented || o->crtc != x.crtc)
            continue;

        if (!x.complete) {
            renderer_output_pixmap_idle(o, x.pixmap);
            break;
        }
        if (x.serial == po->serial)
            po->pending = false;
        if (x.mode == XSCALE_MODE_SKIP) {
            redamage_skipped(po, x.serial);
            break;      /* never shown: nothing to measure */
        }
        po->msc = x.msc;
        po->ust = x.ust;
        po->mode = x.mode == XSCALE_MODE_FLIP ? XCB_PRESENT_COMPLETE_MODE_FLIP
                                              : XCB_PRESENT_COMPLETE_MODE_COPY;

        /* What the server actually does with them, said when it starts
         * and whenever it changes (PerCRTCFlip toggled, a VT switch): */
        if (x.mode + 1 != po->logged_mode) {
            po->logged_mode = (uint8_t)(x.mode + 1);
            comp_info("%s: frames %s by the server", o->name,
                      x.mode == XSCALE_MODE_FLIP ? "flipped onto the CRTC"
                                                 : "copied");
        }
        comp_log("x-scale %s: msc %llu mode %s ust %llu", o->name,
                 (unsigned long long)x.msc, mode_name(po->mode),
                 (unsigned long long)x.ust);
        break;
    }
    return true;
}

static bool present_handle_event(xcb_generic_event_t *ev)
{
    if (xscale_handle_event(ev))
        return true;

    if ((ev->response_type & 0x7f) != XCB_GE_GENERIC)
        return false;

    xcb_ge_generic_event_t *ge = (xcb_ge_generic_event_t *)ev;
    if (ge->extension != comp.present_opcode)
        return false;

    if (ge->event_type == XCB_PRESENT_IDLE_NOTIFY) {
        xcb_present_idle_notify_event_t *idle =
            (xcb_present_idle_notify_event_t *)ev;
        for (int i = 0; i < comp.output_count; i++) {
            CompOutput *o = &comp.outputs[i];
            PresentOutput *po = o->present_data;
            if (po && po->window == idle->window) {
                renderer_output_pixmap_idle(o, idle->pixmap);
                break;
            }
        }
        return true;
    }
    if (ge->event_type != XCB_PRESENT_COMPLETE_NOTIFY)
        return true;   /* ours, but not something this presenter uses */

    xcb_present_complete_notify_event_t *c =
        (xcb_present_complete_notify_event_t *)ev;

    for (int i = 0; i < comp.output_count; i++) {
        CompOutput *o = &comp.outputs[i];
        PresentOutput *po = o->present_data;
        if (!po || po->window != c->window)
            continue;

        /* Only the last frame sent landing means none is in flight: an
         * earlier one completing with later ones queued behind it does
         * not, and taking it so let the next frame start with every
         * buffer still the server's. */
        if (c->serial == po->serial)
            po->pending = false;
        if (c->mode == XCB_PRESENT_COMPLETE_MODE_SKIP)
            redamage_skipped(po, c->serial);
        po->msc = c->msc;
        po->ust = c->ust;
        po->mode = c->mode;

        /* The output may still be dirty (something changed while that
         * frame was in flight); the main loop paints it on this same
         * wake-up, which is what makes the loop vblank-paced. */
        comp_log("present %s: msc %llu mode %s ust %llu", o->name,
                 (unsigned long long)c->msc, mode_name(c->mode), (unsigned long long)c->ust);
        break;
    }

    return true;
}

static uint64_t present_msc(CompOutput *o)
{
    PresentOutput *po = o->present_data;
    return po ? po->msc : 0;
}

/* UST is microseconds on CLOCK_MONOTONIC -- the same clock as
 * comp_now_ms(), which is what makes it usable as a deadline. */
static double present_vblank_ms(CompOutput *o)
{
    PresentOutput *po = o->present_data;
    if (!po || po->ust == 0)
        return 0.0;
    return (double)po->ust / 1000.0;
}

/* What the server actually told us the last frame did, not what was
 * asked for: target_msc 0 only ever asks for "the next vblank", and the
 * mode a CompleteNotify reports back is the honest answer to whether
 * that landed as a flip or fell back to a copy. Nothing to report before
 * the first completion arrives. */
static void present_sync_info(CompOutput *o, char *buf, size_t n)
{
    PresentOutput *po = o->present_data;
    if (!po || (po->msc == 0 && po->mode == 0 && !po->pending)) {
        snprintf(buf, n, "vblank via Present (msc pending)");
        return;
    }

    snprintf(buf, n, "vblank msc %llu (%s)",
             (unsigned long long)po->msc, mode_name(po->mode));
}

static const CompPresenter present_presenter = {
    .name         = "present",
    .init         = present_init,
    .destroy      = present_destroy,
    .present      = present_present,
    .busy         = present_busy,
    .handle_event = present_handle_event,
    .get_msc      = present_msc,
    .vblank_ms    = present_vblank_ms,
    .sync_info    = present_sync_info,
    .reports_idle = true,
};

const CompPresenter *presenter_present(void)
{
    return &present_presenter;
}
