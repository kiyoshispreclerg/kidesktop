/* See damage.h -- X Damage in, the core's per-output regions out. */
#include "damage.h"
#include "capture.h"
#include "output.h"
#include "window.h"
#include "effect.h"
#include "region.h"
#include "renderer.h"
#include "density.h"

#include <stdlib.h>

/* How many windows one frame collects precisely. Past this the rest fall
 * back to their whole rectangle, which is always correct and merely
 * repaints more -- a frame with hundreds of windows changing at once is
 * repainting most of the screen anyway. */
#define MAX_COLLECT 64

/* And how many rectangles are taken from one window before its own
 * bounding box is used instead. A window reporting twenty separate little
 * damaged areas is cheaper to repaint as one box than to carry twenty
 * rectangles through the region, the renderer and the presenter. */
#define MAX_RECTS_PER_WINDOW 8

static void content_arrived(CompWindow *w)
{
    /* No request, no reply, nothing. The server keeps accumulating into
     * the Damage object and won't report again until the subtract at
     * frame time, which is also what fetches all of it at once. */
    /* Real pixels changed, so if this is the first report since a resize,
     * whatever the client drew is there now -- comp.h's content_ready,
     * which the drawing path checks to stop preferring the stashed
     * picture over the live one. Release matches the hold window.c took
     * out when it went false, one per pending resize rather than one per
     * report.
     *
     * Unless that resize hasn't been classified yet (comp.h's
     * content_ready_deferred): this report can arrive well before
     * windows_flush_events gets to say what the resize *was*, and an
     * effect that turns out to want the stash for its own reasons --
     * shade.c rolling a window up -- has to get its own hold in first.
     * windows_flush_events applies this once it has. */
    if (!w->content_ready) {
        if (w->pending_geometry)
            w->content_ready_deferred = true;
        else
            renderer_stash_release(w);
    }
    w->content_ready = true;
}

void damage_window_reported(CompWindow *w)
{
    /* No request, no reply, nothing. The server keeps accumulating into
     * the Damage object and won't report again until the subtract at
     * frame time, which is also what fetches all of it at once. */
    w->damage_pending = true;
    w->damage_seq++;

    /* A framed window's damage is not proof the client painted: the
     * WM redraws the decoration at the new size first, and releasing
     * the resize hold on that frame is exactly the gap between
     * decoration and content seen during a drag. The client's own
     * Damage (damage_client_reported) is the proof. Unframed, this
     * window is its own client and its damage is the proof. */
    if (w->client == XCB_NONE || w->client == w->id ||
        w->client_damage == XCB_NONE)
        content_arrived(w);
}

void damage_client_reported(CompWindow *w)
{
    w->client_damage_pending = true;
    content_arrived(w);
}

/* On screen only to be photographed (comp.h's held), and nothing open
 * that photographs it: the scene leaves it out. */
static bool unwatched(const CompWindow *w)
{
    return w->held && comp.show_stowed_output == COMP_NO_OUTPUT &&
           w->retain_count <= (w->stowed ? 1 : 0);
}

/* A client's dense video windows (density.h's sources): their damage
 * taken unfetched -- they are drawn whole into a rectangle anyway, and a
 * video changes all of it -- and that rectangle repainted. */
static void collect_sources(void)
{
    for (CompWindow *w = comp.stack; w; w = w->next) {
        for (int i = 0; i < w->density_source_count; i++) {
            CompDensitySource *s = &w->density_sources[i];
            if (!s->damage_pending)
                continue;
            s->damage_pending = false;
            if (s->damage)
                xcb_discard_reply(comp.conn,
                    xcb_damage_subtract_checked(comp.conn, s->damage,
                                                XCB_XFIXES_REGION_NONE,
                                                XCB_XFIXES_REGION_NONE).sequence);
            CompRect r;
            if (unwatched(w) || !density_source_root_rect(w, s, &r))
                continue;
            effects_damage_window(w, &r);
            if (w->occluded)
                capture_damage_unseen(&r);
            else
                output_damage_window_rect(w, &r);
        }
    }
}

/* What a collected region belongs to: the window's own pixels, or one of
 * its dense pixmaps (comp.h's density_damage). */
enum collected { COLLECT_WINDOW, COLLECT_DENSE, COLLECT_DENSE_DECO };

/* A rectangle of a dense pixmap as the logical area of the root it shows:
 * divided by the density, rounded outwards. The content pixmap starts at
 * the client inside the frame, the decoration's at the frame. False when
 * the layer isn't being shown, so there is nothing to repaint. */
static bool dense_root_rect(const CompWindow *w, bool deco,
                            const xcb_rectangle_t *in, CompRect *out)
{
    uint32_t num = deco ? w->deco_density_num : w->density_num;
    uint32_t den = deco ? w->deco_density_den : w->density_den;

    if (deco ? !deco_density_active(w, NULL) : !density_active(w, NULL))
        return false;

    CompRect wr = window_rect(w);
    int ox = wr.x + (deco ? 0 : w->client_rect.x);
    int oy = wr.y + (deco ? 0 : w->client_rect.y);

    int64_t x0 = (int64_t)in->x * den / num;
    int64_t y0 = (int64_t)in->y * den / num;
    int64_t x1 = ((int64_t)(in->x + in->width) * den + num - 1) / num;
    int64_t y1 = ((int64_t)(in->y + in->height) * den + num - 1) / num;

    *out = (CompRect){ ox + (int)x0, oy + (int)y0,
                       (int)(x1 - x0), (int)(y1 - y0) };
    return true;
}

/* Takes damage without fetching it. Not optional: at NON_EMPTY the server
 * reports nothing further until the damage has been taken. */
static void damage_discard(xcb_damage_damage_t damage)
{
    xcb_discard_reply(comp.conn,
        xcb_damage_subtract_checked(comp.conn, damage, XCB_XFIXES_REGION_NONE,
                                    XCB_XFIXES_REGION_NONE).sequence);
}

void damage_collect(void)
{
    if (!comp.caps.damage || !comp.caps.xfixes)
        return;

    collect_sources();

    /* The clients' own Damage objects carry no region anyone wants --
     * the frame's already covers the pixels -- they only had to say
     * the client painted. Taken so they report again next time. */
    for (CompWindow *w = comp.stack; w; w = w->next) {
        if (!w->client_damage_pending)
            continue;
        w->client_damage_pending = false;
        if (w->client_damage != XCB_NONE)
            damage_discard(w->client_damage);
    }

    CompWindow *windows[MAX_COLLECT];
    enum collected kinds[MAX_COLLECT];
    xcb_xfixes_region_t regions[MAX_COLLECT];
    xcb_xfixes_fetch_region_cookie_t cookies[MAX_COLLECT];
    int n = 0;

    for (CompWindow *w = comp.stack; w; w = w->next) {
        if (!w->damage_pending)
            continue;
        w->damage_pending = false;

        if (w->damage == XCB_NONE)
            continue;

        /* On screen only to be photographed (comp.h's held), and nothing
         * open that photographs it: the scene leaves it out, so what it
         * drew is not on anyone's screen and repainting there would be
         * repainting the same pixels. This is what a video playing on
         * another desktop costs while live_windows keeps it going, and
         * it should be nothing. Taken, not fetched, like the occluded
         * case below -- the server reports nothing more until it is. */
        if (unwatched(w)) {
            xcb_discard_reply(comp.conn,
                xcb_damage_subtract_checked(comp.conn, w->damage,
                                            XCB_XFIXES_REGION_NONE,
                                            XCB_XFIXES_REGION_NONE).sequence);
            continue;
        }

        if (w->occluded) {
            /* Covered by something opaque (scene.c). The damage still has
             * to be *taken* -- the server stops reporting until it is --
             * but there is nothing to repaint: whatever is drawn over
             * this window is unchanged, and the moment something uncovers
             * it, that movement damages the area itself.
             *
             * This is where a video behind a maximized window stops
             * costing anything. */
            /* ...except where an effect is drawing this window somewhere
             * of its own: covered here is not covered there. Its whole
             * rectangle, since the pieces were never fetched. */
            CompRect whole = window_rect(w);
            effects_damage_window(w, &whole);
            capture_damage_unseen(&whole);

            xcb_discard_reply(comp.conn,
                xcb_damage_subtract_checked(comp.conn, w->damage,
                                            XCB_XFIXES_REGION_NONE,
                                            XCB_XFIXES_REGION_NONE).sequence);
            continue;
        }

        if (n >= MAX_COLLECT) {
            /* Out of slots: correct, just coarser -- the whole window
             * rather than the pieces that changed.
             *
             * The subtract is not optional even here. It is what re-arms
             * the reporting: at NON_EMPTY the server says nothing further
             * about a window until its damage has been taken, so a
             * window that only ever fell down this branch would go
             * permanently silent and stop being repainted. Nothing is
             * fetched with it, because the region is not wanted. */
            CompRect r = window_rect(w);
            output_damage_window_rect(w, &r);
            effects_damage_window(w, &r);
            xcb_discard_reply(comp.conn,
                xcb_damage_subtract_checked(comp.conn, w->damage,
                                            XCB_XFIXES_REGION_NONE,
                                            XCB_XFIXES_REGION_NONE).sequence);
            continue;
        }

        /* Subtract with a region to receive what was subtracted: that
         * both hands us everything damaged since the last frame and
         * re-arms the reporting for the next one. All asynchronous -- the
         * replies are read below, in one go.
         *
         * Checked, with the error discarded: the window may have been
         * destroyed between the DamageNotify that set damage_pending and
         * this request, taking its Damage with it, and the DestroyNotify
         * that would have told us is still on its way. The region then
         * simply comes back empty. */
        xcb_xfixes_region_t region = xcb_generate_id(comp.conn);
        xcb_xfixes_create_region(comp.conn, region, 0, NULL);
        xcb_discard_reply(comp.conn,
            xcb_damage_subtract_checked(comp.conn, w->damage,
                                        XCB_XFIXES_REGION_NONE, region).sequence);

        windows[n] = w;
        kinds[n] = COLLECT_WINDOW;
        regions[n] = region;
        cookies[n] = xcb_xfixes_fetch_region(comp.conn, region);
        n++;
    }

    /* The dense pixmaps' own (density.h), in the same round trip and by
     * the same rules: a client at a density draws there, not into its
     * window, and what it drew is a few rectangles of it, not all. */
    for (CompWindow *w = comp.stack; w; w = w->next) {
        for (int deco = 0; deco < 2; deco++) {
            bool *pending = deco ? &w->deco_density_damage_pending
                                 : &w->density_damage_pending;
            xcb_damage_damage_t damage = deco ? w->deco_density_damage
                                              : w->density_damage;
            if (!*pending)
                continue;
            *pending = false;
            if (damage == XCB_NONE)
                continue;

            if (unwatched(w)) {
                damage_discard(damage);
                continue;
            }
            if (w->occluded || n >= MAX_COLLECT) {
                CompRect whole = window_rect(w);
                effects_damage_window(w, &whole);
                if (w->occluded)
                    capture_damage_unseen(&whole);
                else
                    output_damage_window_rect(w, &whole);
                damage_discard(damage);
                continue;
            }

            /* Checked and discarded like the windows': the client may
             * have freed the pixmap, and its Damage with it. */
            xcb_xfixes_region_t region = xcb_generate_id(comp.conn);
            xcb_xfixes_create_region(comp.conn, region, 0, NULL);
            xcb_discard_reply(comp.conn,
                xcb_damage_subtract_checked(comp.conn, damage,
                                            XCB_XFIXES_REGION_NONE, region).sequence);

            windows[n] = w;
            kinds[n] = deco ? COLLECT_DENSE_DECO : COLLECT_DENSE;
            regions[n] = region;
            cookies[n] = xcb_xfixes_fetch_region(comp.conn, region);
            n++;
        }
    }

    /* One round trip for the whole frame happens here, at the first
     * reply. */
    for (int i = 0; i < n; i++) {
        CompWindow *w = windows[i];
        xcb_xfixes_fetch_region_reply_t *r =
            xcb_xfixes_fetch_region_reply(comp.conn, cookies[i], NULL);

        xcb_xfixes_destroy_region(comp.conn, regions[i]);

        if (!r) {
            /* The window died between the event and the reply, or the
             * server refused: repaint where it was and move on. */
            CompRect whole = window_rect(w);
            output_damage_window_rect(w, &whole);
            effects_damage_window(w, &whole);
            continue;
        }

        int count = xcb_xfixes_fetch_region_rectangles_length(r);
        xcb_rectangle_t *rects = xcb_xfixes_fetch_region_rectangles(r);

        if (count <= 0 || count > MAX_RECTS_PER_WINDOW) {
            /* Nothing (the damage was already collected some other way)
             * or too many to be worth carrying separately: the window's
             * own rectangle covers both cases. */
            if (count > 0) {
                CompRect whole = window_rect(w);
                output_damage_window_rect(w, &whole);
                effects_damage_window(w, &whole);
            }
            free(r);
            continue;
        }

        for (int j = 0; j < count; j++) {
            /* Damage rectangles are relative to the window's origin --
             * not to its pixmap's, which starts at the border. A dense
             * pixmap's are in its own pixels, the density times finer. */
            CompRect d = {
                w->x + rects[j].x,
                w->y + rects[j].y,
                rects[j].width,
                rects[j].height,
            };
            if (kinds[i] != COLLECT_WINDOW &&
                !dense_root_rect(w, kinds[i] == COLLECT_DENSE_DECO,
                                 &rects[j], &d))
                continue;   /* not shown: at 1/1 again, or no pixmap */
            /* A piece of a window that something opaque is drawn over:
             * repainting it would compose the same pixels again
             * (comp.h's cover). This is what a video behind a text
             * editor costs, and it should be nothing. */
            bool unseen = false;
            if (w->cover_count > 0) {
                /* Under the covers *together*: a piece that straddles two
                 * opaque windows is as invisible as one under either. */
                CompRegion left;
                region_clear(&left);
                region_add(&left, &d);
                for (int c = 0; c < w->cover_count; c++)
                    region_subtract_rect(&left, &w->cover[c]);
                unseen = region_is_empty(&left);
            }
            /* Or where the screen shows a client's dense video window
             * instead of this one's pixels (density.h's sources). */
            if (!unseen)
                unseen = density_source_hides(w, &d);

            /* ...unless an effect is drawing this window somewhere else,
             * where nothing is covering it: what is hidden here is not
             * hidden there (effect.h's damage_map). */
            effects_damage_window(w, &d);

            if (unseen) {
                capture_damage_unseen(&d);
                continue;
            }

            output_damage_window_rect(w, &d);
        }

        free(r);
    }
}
