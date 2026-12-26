/* Per-output frame clocks -- see scheduler.h. */
#include "scheduler.h"
#include "effect.h"
#include "output.h"
#include "presenter.h"
#include "region.h"
#include "renderer.h"
#include "unredirect.h"
#include "window.h"

#include <math.h>

static double period_ms(const CompOutput *o)
{
    double hz = o->refresh_hz > 1.0 ? o->refresh_hz : 60.0;
    return 1000.0 / hz;
}

/* How long after a vblank the frame clock's deadline sits. Long enough
 * for what the vblank sets in motion to have arrived -- the server
 * copies a vsynced client's frame at the vblank and the damage for it
 * reaches us a few hundred microseconds later -- and no longer, so that
 * frame goes out in the very next scanout rather than the one after. */
#define VBLANK_PHASE_MS 1.0

bool scheduler_may_paint(CompOutput *o, double now)
{
    if (now < o->next_frame_ms)
        return false;

    double p = period_ms(o);

    /* Phased to the monitor when the presenter can say when the last
     * frame was scanned out: the next deadline is the first
     * (vblank + phase) after now, however many periods on that is. A
     * deadline that sits at an arbitrary point of the refresh interval
     * -- which is what a clock that only ever adds a period to itself
     * has -- was holding a frame whose damage arrived just after the
     * vblank for as much as ten milliseconds, for no reason but where
     * the clock happened to start. */
    double vblank = presenter && presenter->vblank_ms
                    ? presenter->vblank_ms(o) : 0.0;
    if (vblank > 0.0 && now - vblank < 1000.0) {
        double phase = vblank + VBLANK_PHASE_MS;
        double periods = floor((now - phase) / p) + 1.0;
        if (periods < 1.0)
            periods = 1.0;
        o->next_frame_ms = phase + periods * p;
        return true;
    }

    /* Advance from the deadline, not from `now`, so a steady animation
     * keeps a steady cadence instead of drifting a little later every
     * frame. Falling more than one period behind (the machine was busy,
     * the session was suspended) resets to now rather than trying to
     * catch up with a burst of frames nobody will see. */
    o->next_frame_ms += p;
    if (o->next_frame_ms < now)
        o->next_frame_ms = now + p;

    return true;
}

void scheduler_tick(double now)
{
    (void)now;

    /* Nothing to do, and that is the point.
     *
     * This used to mark every output dirty on every frame for as long as
     * any effect was running, on the reasoning that an animation changes
     * the picture without damaging a window. Every effect in effects/
     * does damage what it changes, in its own update(), because it is
     * the only thing that knows what area that is -- so the blanket
     * marking was never what made animations work. What it did instead
     * was repaint every screen, whole, at the refresh rate, for as long
     * as an effect existed.
     *
     * Which is harmless for something that lasts 180 ms and expensive
     * for something that does not: the zoom lens stays until it is wound
     * back out, the stats panel until the key is pressed again, and both
     * held the whole desktop at a full repaint per frame while showing a
     * picture that was not changing. The stats panel is what caught it:
     * it read 60 fps on an idle screen.
     *
     * What still comes from the effects being active is the *waking*
     * (scheduler_timeout below): the loop keeps a frame cadence so every
     * update() runs on time. Only the dirtying is gone. */
}

bool scheduler_wants_frame(CompOutput *o)
{
    if (!o->dirty || !o->render_data)
        return false;

    /* Not ours to paint: a window is filling this output and drawing
     * itself (unredirect.h). */
    if (unredirect_holds(o))
        return false;

    /* Blocked behind a frame in flight. Nothing to *wait* for either: the
     * Present completion arrives as an X event, and the loop is already
     * sleeping on that fd. */
    if (presenter && presenter->busy && presenter->busy(o))
        return false;

    return true;
}

/* How long a paint may wait for a resizing client before it happens
 * anyway: long enough to coalesce a slow client's steps, short
 * enough that one that never paints costs a lag, not a frozen
 * window. */
#define RESIZE_DEFER_CAP_MS 150.0

static bool rect_inside(const CompRect *r, const CompRect *box)
{
    return r->x >= box->x && r->y >= box->y &&
           r->x + r->w <= box->x + box->w &&
           r->y + r->h <= box->y + box->h;
}

double scheduler_resize_defer_until(CompOutput *o, double now)
{
    if (!comp.resize_hold || effects_active())
        return 0;

    /* The rectangles a waiting resize could have damaged: where the
     * window was, where it is going, and a generous margin for its
     * shadow. Anything outside them is somebody else's damage and
     * paints now. */
    CompRect held[16];
    int n_held = 0;
    double deadline = 0;
    for (CompWindow *w = comp.stack; w; w = w->next) {
        if (w->content_ready || !w->mapped || w->held || w->stowed)
            continue;
        /* The cap runs from the last configure step, not from when
         * the wait began: a continuous drag keeps renewing it, so
         * paints happen when the client paints and the ring between
         * the held geometry and the new one is never repainted with
         * background. Once the steps stop, the cap expires and a
         * client that never paints cannot freeze the desktop. */
        if (now - w->last_configure_ms >= RESIZE_DEFER_CAP_MS)
            return 0;               /* steps stopped: paint */
        if (n_held + 2 > (int)(sizeof held / sizeof held[0]))
            return 0;
        CompRect was = renderer_window_stash_rect(w);
        CompRect is = window_rect(w);
        const int margin = 64;
        held[n_held++] = (CompRect){ was.x - margin, was.y - margin,
                                     was.w + 2 * margin, was.h + 2 * margin };
        held[n_held++] = (CompRect){ is.x - margin, is.y - margin,
                                     is.w + 2 * margin, is.h + 2 * margin };
        double cap = w->last_configure_ms + RESIZE_DEFER_CAP_MS;
        if (!deadline || cap < deadline)
            deadline = cap;
    }
    if (!n_held)
        return 0;

    /* The damage itself, not output_paint_region(): a backend
     * without buffer age paints whole, but that is its repaint
     * extent, not what changed. */
    CompRegion region = o->damage;
    if (region_is_full(&region) || region_is_empty(&region))
        return 0;
    for (int i = 0; i < region.count; i++) {
        bool covered = false;
        for (int j = 0; j < n_held && !covered; j++)
            covered = rect_inside(&region.rects[i], &held[j]);
        if (!covered)
            return 0;
    }
    return deadline;
}

double scheduler_timeout(double now)
{
    double earliest = -1.0;

    for (int i = 0; i < comp.output_count; i++) {
        CompOutput *o = &comp.outputs[i];

        /* Exactly the outputs the paint would paint, asked with exactly
         * the same question (scheduler_wants_frame).
         *
         * Asking a *different* question here is what made this loop spin.
         * It used to count "an effect is running" as reason enough for an
         * output to owe a frame, while the paint itself skips any output
         * that is not dirty -- and since next_frame_ms only advances when
         * a frame is actually painted, an output that is clean, or held
         * behind a frame in flight, keeps a deadline somewhere in the
         * past forever. So this returned 0, poll() did not sleep, the
         * paint painted nothing, and round it went: measured at ~95,000
         * iterations per second for as long as any animation lasted, each
         * one running every effect's update() and posting its damage
         * again. */
        if (!scheduler_wants_frame(o))
            continue;

        double defer = scheduler_resize_defer_until(o, now);
        if (defer > now) {
            if (earliest < 0.0 || defer < earliest)
                earliest = defer;
            continue;
        }

        double due = o->next_frame_ms;
        if (due <= now)
            return 0;                /* already owed -- don't sleep at all */
        if (earliest < 0.0 || due < earliest)
            earliest = due;
    }

    /* An animation is running with nothing dirty this instant. Something
     * is still owed -- the next update(), which is where each effect
     * damages what it is about to change -- so this must not sleep until
     * the next X event, or the animation stalls mid-way.
     *
     * A deadline already in the past is read as "no deadline standing"
     * rather than "a frame is late": that output has not painted in a
     * while, so its clock says nothing about when its next frame is due.
     * Answering `now + one period` is what turns this from a zero timeout
     * into an actual sleep. A dirty output whose slot has genuinely passed
     * is unaffected -- it returned 0 above and scheduler_may_paint() lets
     * it paint at once. */
    if (earliest < 0.0 && effects_active()) {
        for (int i = 0; i < comp.output_count; i++) {
            CompOutput *o = &comp.outputs[i];
            double due = o->next_frame_ms > now ? o->next_frame_ms
                                                : now + period_ms(o);
            if (earliest < 0.0 || due < earliest)
                earliest = due;
        }
    }

    if (earliest < 0.0)
        return -1;                   /* idle: sleep until an X event */

    double ms = earliest - now;
    return ms < 0.0 ? 0.0 : ms;
}
