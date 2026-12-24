/*
 * peek.c - tells the compositor which window's thumbnail is being
 * hovered, so kicomp can fade the other windows out and show that one on
 * its own (effects/peek.c there).
 *
 * The whole protocol is one property on the root window,
 * _KICOMP_PEEK (WINDOW[1]): the client window being pointed at, deleted
 * when the hover ends. It is state, not an event, so it is rewritten about
 * once a second while the hover lasts -- kicomp ends a peek that is not
 * renewed, which is what keeps a crashed panel from leaving the desktop
 * invisible. Without kicomp (or with its peek effect off) nobody reads it
 * and nothing happens.
 *
 * The first peek waits PEEK_DELAY_MS, so sweeping the pointer across a
 * popup does not strobe the desktop; once one is showing, moving to
 * another thumbnail retargets at once. The delay is only for starting:
 * crossing the gap or the title row between two thumbnails is not
 * leaving, so a peek already showing is held for PEEK_GRACE_MS while
 * the pointer is between targets, and coming back to a thumbnail
 * within PEEK_RESUME_MS of a peek ending -- off the popup and back,
 * or across to the next tasklist button -- resumes without waiting
 * the delay out again. Leaving the popup or closing it still ends
 * the peek on the spot (peek_end).
 */
#include "xispanel.h"

#include <X11/Xatom.h>

#define PEEK_DELAY_MS 400
#define PEEK_GRACE_MS 250
#define PEEK_RESUME_MS 500
#define PEEK_RENEW_MS 1000

static Window g_hover = None;     /* what the pointer is on, or None */
static Window g_shown = None;     /* what the property says now */
static uint64_t g_since_ms = 0;   /* hover started (arms the first peek) */
static uint64_t g_renewed_ms = 0; /* last write of the property */
static uint64_t g_grace_until_ms = 0; /* between targets: hold until then */
static uint64_t g_ended_ms = 0;   /* when the last peek ended (resume) */
static int g_active = 0;          /* a peek has been published and not ended */

static void publish(Window win, uint64_t now)
{
    static Atom atom = None;
    if (atom == None) {
        atom = XInternAtom(g_dpy, "_KICOMP_PEEK", False);
    }
    if (win == None) {
        XDeleteProperty(g_dpy, g_root, atom);
        g_active = 0;
        g_ended_ms = now;
    } else {
        XChangeProperty(g_dpy, g_root, atom, XA_WINDOW, 32, PropModeReplace, (unsigned char *)&win, 1);
        g_active = 1;
    }
    g_shown = win;
    g_renewed_ms = now;
    XFlush(g_dpy);
}

/* The pointer is on `win`'s thumbnail, or on no thumbnail (None) while
 * still inside the popup. */
void peek_set(Window win)
{
    if (win == g_hover) {
        return;
    }
    uint64_t now = now_ms();
    g_hover = win;
    g_grace_until_ms = 0;

    if (win == None) {
        /* Between targets, not gone: hold the peek showing for a
         * grace, so crossing to the next thumbnail retargets at
         * once instead of ending and re-arming the first-peek delay.
         * A peek that never started has nothing to hold. */
        if (g_active) {
            g_grace_until_ms = now + PEEK_GRACE_MS;
        }
    } else if (g_active || (g_ended_ms && now - g_ended_ms <= PEEK_RESUME_MS)) {
        publish(win, now);
    } else {
        g_since_ms = now;
    }
}

/* The hover is over for real: the pointer left the popup, or the
 * popup closed. Ends the peek now, no grace. */
void peek_end(void)
{
    g_hover = None;
    g_grace_until_ms = 0;
    if (g_active) {
        publish(None, now_ms());
    }
}

void peek_tick(uint64_t now)
{
    if (g_grace_until_ms && now >= g_grace_until_ms) {
        g_grace_until_ms = 0;
        publish(None, now);
        return;
    }
    if (g_hover == None && !g_active) {
        return;
    }
    if (!g_active) {
        if (now - g_since_ms >= PEEK_DELAY_MS) {
            publish(g_hover, now);
        }
    } else if (now - g_renewed_ms >= PEEK_RENEW_MS) {
        /* Renew what is showing, which during the grace is the last
         * target, not the None under the pointer. */
        publish(g_shown, now);
    }
}

uint64_t peek_next_wake_ms(void)
{
    uint64_t wake = 0;
    if (g_grace_until_ms) {
        wake = g_grace_until_ms;
    }
    if (g_hover != None || g_active) {
        uint64_t next = g_active ? g_renewed_ms + PEEK_RENEW_MS
                                 : g_since_ms + PEEK_DELAY_MS;
        if (!wake || next < wake) {
            wake = next;
        }
    }
    return wake;
}
