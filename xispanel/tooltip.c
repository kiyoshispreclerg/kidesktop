/*
 * tooltip.c - generic hover-tooltip popup.
 *
 * Any widget can opt in by implementing PanelWidgetOps.get_tooltip(); this
 * file doesn't know what the text means, only how to time/position/draw
 * it. It's positioned just outside the panel's own rectangle (below a top
 * panel, above a bottom one, beside a left/right one), the same
 * convention plasmashell's tooltips use, so it never overlaps a panel
 * widget.
 *
 * Unlike menu.c's popup, this one takes no pointer/keyboard grab: it's
 * meant to coexist with normal desktop interaction, not take it over.
 * That means dismissal can't rely on "any click outside the grab" like
 * menu.c does -- instead, closing is driven by a short hover-intent grace
 * period (see close_deadline below) so the pointer can cross from the
 * panel widget into the popup itself (to click something in it) without
 * the popup vanishing out from under it.
 *
 * A widget can optionally make its tooltip clickable (get_tooltip()
 * reporting *out_closable = 1) -- e.g. tasklist's tooltip can activate
 * the window it describes, or close it via a small icon in the corner.
 * Widgets that don't need that (clock, winctl) just leave it at 0 and
 * the popup stays purely informational.
 *
 * Only one tooltip can be pending/shown at a time, mirroring menu.c.
 */
#include "xispanel.h"

#include <X11/Xatom.h>
#include <cairo/cairo-xlib.h>

#include <stdio.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

/* Show-delay is per-panel and configurable (PANEL's tooltip_delay=<ms>,
 * default 500, 0 = instant) -- see Panel::tooltip_delay_ms. Close-delay
 * (hover-intent grace window before an actual close) is likewise per-panel
 * and configurable (tooltip_close_delay=<ms>, default 300, 0 = instant) --
 * see Panel::tooltip_close_delay_ms and close_delay_ms() below. */
#define TOOLTIP_REFRESH_MS 1000 /* how often to re-poll get_tooltip() while shown */
#define THUMB_FALLBACK_DEFAULT_MS 33 /* used when the panel's output refresh rate is unknown -- see
                                        * thumb_fallback_interval_ms() */
#define TOOLTIP_GAP 0 /* no dead zone between panel and popup, so the pointer
                        * can cross directly from one to the other */
#define TOOLTIP_PAD_X 10
#define TOOLTIP_PAD_Y 6
#define TOOLTIP_FONT_SIZE 13.0
#define TOOLTIP_MAX_LINES 4
#define TOOLTIP_MAX_LINE_W 420 /* ellipsize a single line past this width, so one huge
                                 * window title can't blow the popup up huge */
#define TOOLTIP_CLOSE_ICON 14
#define MPRIS_BTN_SIZE 22
#define MPRIS_BTN_GAP 4
#define MPRIS_ROW_H (MPRIS_BTN_SIZE + TOOLTIP_PAD_Y)
/* Fallback bounding box a live thumbnail (single or grouped) is fit into
 * when the hovered widget doesn't implement get_tooltip_thumb_size() --
 * see g_thumb_w/g_thumb_h below, which every actual use of a thumbnail
 * size in this file reads instead of these directly. */
#define DEFAULT_THUMB_W 200
#define DEFAULT_THUMB_H 130
#define THUMB_MARGIN 2 /* extra gap between thumbnail and content below it, on
                        * top of the content's own pad_y() -- 6 made the title
                        * float too far under the preview */

/* Grouped-item (tasklist group=yes) tooltip layout -- a completely separate
 * rendering mode from the single-item text/thumb/mpris one above, see the
 * g_has_group branches in show_popup()/paint_popup()/handle_popup_click().
 * Cells are arranged in a row-major grid, wrapping to a new row once the
 * output's width is exhausted and capping the row count once its height
 * is too -- see compute_group_grid(). Grouped thumbnails always use the
 * exact same box as the single-window tooltip (g_thumb_w/g_thumb_h) -- the
 * tooltip is meant to grow with the group instead of shrinking thumbnails
 * to fit, capped by compute_group_grid()'s wrap/"+N mais" overflow
 * handling rather than by making each cell smaller. */
#define GROUP_CELL_GAP 8
#define GROUP_TITLE_ROW_H (TOOLTIP_CLOSE_ICON + 6) /* title + close icon share this row, under the thumbnail */
#define GROUP_TITLE_MAXW 150 /* text-mode cell content width cap before ellipsis */
#define GROUP_ROW_GAP 6
#define GROUP_SCREEN_MARGIN 24 /* stay this far from the output's edges */

typedef struct {
    Window win;
    cairo_surface_t *surface; /* window-backed -- only ever touched by the one atomic blit at the end of paint_popup() */
    cairo_t *cr;
    /* Offscreen composition buffer, same size as the window -- every
     * paint_popup()/paint_popup_group() drawing call targets this, not
     * `cr` above, so a damage-driven thumbnail repaint (which can happen
     * many times a second for a busy window) never shows the window
     * itself mid-draw (background cleared, then border, then text, then
     * thumbnail, each a separate visible frame on an unbuffered window
     * surface -- exactly the flicker plasmashell-style live thumbnails
     * don't have). The window surface only ever receives one `cairo_
     * paint()` of this fully-composed buffer per repaint.
     *
     * Deliberately a *server-side pixmap* (back_pix, same depth/visual as
     * the popup window) rather than a cairo image surface. That single
     * choice is what keeps live thumbnails cheap: thumb_paint()'s source
     * is an X pixmap (the composited window contents), so with an image
     * surface as the destination cairo has no choice but to pull the
     * whole source window down to client memory with XGetImage, scale it
     * in pixman on the CPU, and push the result back up with XPutImage --
     * roughly 8 MB of readback per frame for a 1080p window, per
     * thumbnail, at the repaint rate. Pixmap-to-pixmap, the exact same
     * cairo calls become one XRender composite with a scaling transform,
     * entirely inside the server (on the GPU where the driver does that),
     * and no window pixel ever crosses the socket. */
    Pixmap back_pix;
    cairo_surface_t *back;
    cairo_t *back_cr;
    /* X-DENSITY (density.c) for this popup window -- registered once at
     * XCreateWindow time, torn down in destroy_popup() below alongside
     * everything else. See tooltip_density_paint()/paint_popup(). */
    DensityLayer *density;
    /* Rounded-corner state (panel_round_corners()) -- see TooltipPopup's
     * sibling in toast.c (Toast::shaped/alpha_clip) for the pair's
     * meaning; same idea, one popup window here instead of many. */
    int shaped;
    int alpha_clip;
    int width, height;
    /* Close-icon hit-rect, in popup-local coordinates; only meaningful
     * when g_closable. */
    int close_x, close_y, close_w, close_h;
    /* previous/play-pause/next button hit-rects, only meaningful when
     * g_has_mpris. */
    int mpris_btn_x[3], mpris_btn_y, mpris_btn_size;
    /* The speaker (mute) button sits last in the same row; only meaningful
     * when g_has_audio. */
    int audio_btn_x;
    /* y where "normal" content (text/close-icon/mpris row) starts --
     * 0 unless g_has_thumb, in which case it's g_thumb_h + THUMB_MARGIN,
     * pushed down to make room for the thumbnail drawn at the top. */
    int content_y0;
    /* Single-item thumbnail's actually-drawn size: the window fitted
     * into the g_thumb_w x g_thumb_h box preserving aspect (never
     * upscaled), so layout uses this instead of the box -- otherwise
     * a wide window letterboxes inside the box and leaves a blank
     * band between the picture and the title below it. */
    int thumb_eff_w, thumb_eff_h;

    /* Only meaningful when g_has_group -- see the comment above. */
    int group_shown_n; /* items actually laid out (<= g_group_n) */
    int group_more; /* items folded into the trailing "+N mais" cell, 0 if none */
    int group_thumbs; /* 1 = thumbnail grid cells, 0 = plain text rows */
    int group_item_x[TOOLTIP_GROUP_MAX_ITEMS], group_item_y[TOOLTIP_GROUP_MAX_ITEMS];
    int group_item_w[TOOLTIP_GROUP_MAX_ITEMS], group_item_h[TOOLTIP_GROUP_MAX_ITEMS]; /* whole cell, click = activate */
    int group_close_x[TOOLTIP_GROUP_MAX_ITEMS], group_close_y[TOOLTIP_GROUP_MAX_ITEMS];
} TooltipPopup;

static TooltipPopup *g_popup = NULL;

/* Hover target currently pending (waiting out its panel's tooltip_delay_ms)
 * or shown. */
static Panel *g_panel = NULL;
static PanelWidget *g_widget = NULL;
static int g_local_x = 0;
static int g_anchor_x = 0, g_anchor_w = 0;
static char g_text[256];
static uint64_t g_since_ms = 0;
static uint64_t g_last_refresh_ms = 0;
static uint64_t g_last_thumb_paint_ms = 0;
static int g_shown = 0;
static int g_closable = 0;
/* Button under the pointer, for hover feedback: -1 none, 0 close,
 * 1..3 mpris prev/play/next, 4 audio, 10+i grouped item i's close. */
static int g_hover_btn = -1;
static void *g_ctx = NULL;
/* Set when the show delay elapsed with the pointer off g_widget's sub-item
 * (tooltip_tick()'s live re-check failed), cleared by the next motion
 * event. While set, the elapsed delay is not a wake-up: without this the
 * deadline stays in the past, select() gets a zero timeout and the main
 * loop spins on XQueryPointer until the pointer moves. */
static int g_delay_parked = 0;

/* TOOLTIP_PAD_X/Y plus the owning panel's tooltip_toast_padding_extra (see
 * that field's doc comment in xispanel.h) -- lets a panel stay packed
 * tight while its tooltips get more room from their own edges. Falls back
 * to the plain constant if g_panel isn't set yet (shouldn't normally
 * happen: these are only called while laying out/painting an actual
 * popup, which always has g_panel set first). */
static int pad_x(void)
{
    return TOOLTIP_PAD_X + (g_panel ? g_panel->tooltip_toast_padding_extra : 0);
}
static int pad_y(void)
{
    return TOOLTIP_PAD_Y + (g_panel ? g_panel->tooltip_toast_padding_extra : 0);
}

/* Set alongside g_text whenever the current hover target implements
 * get_tooltip_mpris() and reports an active player -- see mpris.c and
 * PanelWidgetOps.get_tooltip_mpris's doc comment in xispanel.h. */
static int g_has_mpris = 0;
static char g_mpris_busname[128];
static int g_mpris_playing = 0;
/* get_tooltip_audio(): the hovered item's process is playing audio. */
static int g_has_audio = 0;
static unsigned long g_audio_pid = 0;
static int g_audio_muted = 0;

/* Everything the media row shows, packed, to compare before/after a re-query. */
static int row_sig(void)
{
    return g_has_mpris | g_mpris_playing << 1 | g_has_audio << 2 | g_audio_muted << 3;
}

/* Set alongside g_text whenever the current hover target implements
 * get_tooltip_thumb() and reports a window to draw a live thumbnail of
 * -- see thumb.c and PanelWidgetOps.get_tooltip_thumb's doc comment in
 * xispanel.h. */
static int g_has_thumb = 0;
static Window g_thumb_win = None;
/* The bounding box every live thumbnail this hover draws (single or, via
 * get_tooltip_group(), grouped) is fit into -- DEFAULT_THUMB_W/H unless
 * the hovered widget implements get_tooltip_thumb_size(), reset alongside
 * g_has_thumb/g_thumb_win by query_thumb() below regardless of whether
 * *this* particular hover turns out to have a thumbnail at all, since a
 * grouped hover (no get_tooltip_thumb) still needs it. */
static int g_thumb_w = DEFAULT_THUMB_W;
static int g_thumb_h = DEFAULT_THUMB_H;

/* Set alongside g_text whenever the current hover target implements
 * get_tooltip_group() and reports a grouped (count > 1) item -- see
 * PanelWidgetOps.get_tooltip_group's doc comment in xispanel.h. When set,
 * this entirely replaces the normal text/close/mpris/thumb rendering
 * with a multi-window grid (see TooltipPopup's group_* fields). */
static int g_has_group = 0;
static TooltipGroupItem g_group_items[TOOLTIP_GROUP_MAX_ITEMS];
static int g_group_n = 0;

/* 0 = no close pending. Set on LeaveNotify from either the panel widget or
 * the popup itself; cleared on EnterNotify to either -- see the file
 * comment on why this replaces menu.c's grab-based dismissal here. */
static uint64_t g_close_deadline_ms = 0;

/* Set right after show_popup()'s reuse path moves/resizes/raises the
 * existing popup window (tooltip_reuse=1, now the default), cleared by
 * the very next EnterNotify tooltip_handle_event() sees for it. Purely
 * defensive: X generates a crossing event for a window's configuration
 * change (move/resize/restack) landing it under an otherwise-stationary
 * pointer exactly the same way it does for real pointer motion -- mode
 * is NotifyNormal either way, nothing in the event tells the two apart
 * -- so sliding a large reused popup (a thumbnail's is tall) into place
 * under the panel, right as the pointer happens to be leaving through
 * that same screen area, can raise a phantom EnterNotify on the popup.
 * Uncaught, that cancels the close that was just armed by the genuine
 * LeaveNotify on the panel moments earlier, and nothing else was ever
 * going to re-arm it -- the tooltip is then stuck until a real hover
 * cycle (back onto the panel, then away again) produces a LeaveNotify
 * that isn't shadowed by a reposition. Ignoring one EnterNotify right
 * after our own reposition trades a vanishingly rare "closes instead of
 * granting the crossing-into-the-popup grace window" for never getting
 * stuck open -- no polling or timer added, still purely event-driven. */
static int g_suppress_popup_enter = 0;

static void destroy_popup(void)
{
    if (!g_popup) {
        return;
    }
    g_suppress_popup_enter = 0; /* whatever window it applied to is going away */
    if (g_popup->back_cr) {
        cairo_destroy(g_popup->back_cr);
    }
    if (g_popup->back) {
        cairo_surface_destroy(g_popup->back);
    }
    if (g_popup->back_pix != None) {
        XFreePixmap(g_dpy, g_popup->back_pix); /* only after its cairo surface is gone */
    }
    if (g_popup->cr) {
        cairo_destroy(g_popup->cr);
    }
    if (g_popup->surface) {
        cairo_surface_destroy(g_popup->surface);
    }
    density_layer_unregister(g_popup->density);
    XDestroyWindow(g_dpy, g_popup->win);
    free(g_popup);
    g_popup = NULL;
    XFlush(g_dpy);
}

void tooltip_close(void)
{
    peek_end();
    destroy_popup();
    g_panel = NULL;
    g_widget = NULL;
    g_text[0] = 0;
    g_since_ms = 0;
    g_shown = 0;
    g_closable = 0;
    g_ctx = NULL;
    g_delay_parked = 0;
    g_hover_btn = -1;
    g_has_mpris = 0;
    g_mpris_busname[0] = 0;
    g_mpris_playing = 0;
    g_has_audio = 0;
    g_has_thumb = 0;
    g_thumb_win = None;
    g_has_group = 0;
    g_group_n = 0;
    g_close_deadline_ms = 0;
    thumb_unwatch_all();
}

/* Queries get_tooltip_mpris() (if `w` implements it) for `local_x`,
 * updating g_has_mpris/g_mpris_busname/g_mpris_playing. Cheap: mpris.c's
 * side of this is a lookup against its own periodically-polled cache, no
 * DBus traffic happens here. */
static void query_mpris(PanelWidget *w, int local_x)
{
    g_hover_btn = -1;
    g_has_mpris = 0;
    g_mpris_busname[0] = 0;
    g_mpris_playing = 0;
    g_has_audio = 0;
    g_audio_muted = 0;
    if (w->ops->get_tooltip_audio) {
        int state = 0;
        if (w->ops->get_tooltip_audio(w, local_x, &g_audio_pid, &state)) {
            g_has_audio = 1;
            g_audio_muted = state == 2;
        }
    }
    if (!w->ops->get_tooltip_mpris) {
        return;
    }
    char busname[128];
    int playing = 0;
    if (w->ops->get_tooltip_mpris(w, local_x, busname, sizeof(busname), &playing)) {
        g_has_mpris = 1;
        snprintf(g_mpris_busname, sizeof(g_mpris_busname), "%s", busname);
        g_mpris_playing = playing;
    }
}

/* Queries get_tooltip_thumb() (if `w` implements it) for `local_x`,
 * updating g_has_thumb/g_thumb_win, and get_tooltip_thumb_size() (if `w`
 * implements *that*), updating g_thumb_w/g_thumb_h -- unconditionally,
 * even for a widget with no single-window thumbnail at all, since a
 * grouped hover (get_tooltip_group(), queried separately) still wants a
 * custom box size from the same widget instance. thumb_available() itself
 * is cheap (a cached extension check + one XGetSelectionOwner), so
 * there's no need to gate the get_tooltip_thumb call on anything beyond
 * the widget implementing the optional callback at all. */
static void query_thumb(PanelWidget *w, int local_x)
{
    g_has_thumb = 0;
    g_thumb_win = None;
    g_thumb_w = DEFAULT_THUMB_W;
    g_thumb_h = DEFAULT_THUMB_H;
    /* How thumb.c should answer for a window that isn't on screen, for
     * as long as this hover is shown -- asked of the widget the same way
     * the box size is, and for the same reason: it is that widget
     * instance's own option (tasklist's live_thumbs=), and two tasklists
     * on two panels may well disagree. Reset to the default here so a
     * widget that has no opinion never inherits the last one's. */
    thumb_set_live(w->ops->get_tooltip_thumb_live ? w->ops->get_tooltip_thumb_live(w) : 1);
    if (w->ops->get_tooltip_thumb_size) {
        int tw = 0, th = 0;
        if (w->ops->get_tooltip_thumb_size(w, &tw, &th) && tw > 0 && th > 0) {
            g_thumb_w = tw;
            g_thumb_h = th;
        }
    }
    if (!w->ops->get_tooltip_thumb || !thumb_available()) {
        return;
    }
    Window win = None;
    if (w->ops->get_tooltip_thumb(w, local_x, &win) && thumb_has_picture(win)) {
        /* No picture (minimized with nothing kept, no compositor):
         * reserve no space -- title and media row only. */
        g_has_thumb = 1;
        g_thumb_win = win;
    }
}

/* Queries get_tooltip_group() (if `w` implements it) for `local_x`,
 * updating g_has_group/g_group_items/g_group_n. */
static void query_group(PanelWidget *w, int local_x)
{
    g_has_group = 0;
    g_group_n = 0;
    if (!w->ops->get_tooltip_group) {
        return;
    }
    int n = 0;
    if (w->ops->get_tooltip_group(w, local_x, g_group_items, TOOLTIP_GROUP_MAX_ITEMS, &n)) {
        g_has_group = 1;
        g_group_n = n;
    }
}

/* g_panel->font_size_px (system-detected or THEME's font_size=) if set,
 * else the historical fixed constant -- same layering panel_text_size()
 * (xispanel.c) applies to in-panel widget text, just for tooltip popups,
 * which are always owned by a specific panel (g_panel) so can follow
 * that same panel's setting. */
static double tooltip_font_size(void)
{
    return g_panel && g_panel->font_size_px > 0 ? g_panel->font_size_px : TOOLTIP_FONT_SIZE;
}

/* g_panel->tooltip_close_delay_ms if a panel is currently tracked, else the
 * historical fixed default -- mirrors tooltip_font_size()'s fallback
 * shape. Used both when the pointer leaves the source widget and when it
 * leaves the popup itself, so both dismissal paths share one setting. */
static uint64_t close_delay_ms(void)
{
    return (uint64_t)(g_panel ? g_panel->tooltip_close_delay_ms : 300);
}

/* Baseline repaint cadence for a shown live thumbnail, on top of (not
 * instead of) the XDamage-driven repaint -- see thumb_take_dirty()'s
 * call site in tooltip_tick(). XDamage gives near-zero-latency updates
 * when it works, but on at least one real setup damage notifications for
 * a GPU-presented (video) window stopped arriving entirely a few frames
 * after the tooltip opened, confirmed via timestamped logging: the X
 * server/compositor simply never sent another XDamageNotify, while the
 * real window kept rendering fine. That's outside this file's control to
 * fix (likely a server/compositor-side Present+Composite propagation
 * limitation), so instead of treating this as a rare safety net, it's a
 * real polling driver -- thumb_paint() re-fetching the composited pixmap
 * directly is *always* correct when called (verified live), the only
 * thing damage timing affected was how often that happened.
 *
 * Paced to half the tooltip's own panel's output refresh rate (a
 * thumbnail doesn't need to match the source window's own frame rate 1:1
 * to read as "live", and matching a high-refresh output's full rate
 * would just burn X round-trips for no visible benefit at this size) --
 * falls back to THUMB_FALLBACK_DEFAULT_MS when the rate is unknown
 * (RandR reported no usable mode timing, or the panel spans "*"/every
 * output, see Panel::out_refresh_hz). Only affordable to poll this often
 * at all because thumb_paint() caches the resolved composited window
 * instead of re-discovering (and XSync'ing) it on every single call --
 * see ThumbWatch::target's doc comment in thumb.c. */
static uint64_t thumb_fallback_interval_ms(void)
{
    double hz = g_panel ? g_panel->out_refresh_hz : 0;
    if (hz <= 1.0) {
        return THUMB_FALLBACK_DEFAULT_MS;
    }
    uint64_t ms = (uint64_t)(1000.0 / (hz / 2.0));
    if (ms < 8) {
        ms = 8; /* don't let a very high refresh rate turn this into a busy-loop */
    }
    return ms;
}

/* Splits g_text on '\n' into up to TOOLTIP_MAX_LINES lines and measures
 * them against `cr` (which must already have the tooltip font set at
 * `font_size`). */
static int measure_lines(cairo_t *cr, double font_size, char lines[TOOLTIP_MAX_LINES][128], int *out_text_w,
                          int *out_h)
{
    int n = 0;
    char buf[256];
    snprintf(buf, sizeof(buf), "%s", g_text);
    char *save = NULL;
    char *tok = strtok_r(buf, "\n", &save);
    while (tok && n < TOOLTIP_MAX_LINES) {
        snprintf(lines[n], sizeof(lines[0]), "%s", tok);
        n++;
        tok = strtok_r(NULL, "\n", &save);
    }

    double line_h = font_size * 1.4;
    int max_w = 0;
    for (int i = 0; i < n; i++) {
        double lw;
        pango_text_extents_panel(cr, lines[i], font_size, TOOLTIP_MAX_LINE_W, &lw, NULL, g_panel);
        if ((int)lw > max_w) {
            max_w = (int)lw;
        }
    }
    *out_text_w = max_w;
    *out_h = (int)(n * line_h) + pad_y() * 2;
    return n;
}

/* Draws every laid-out cell from show_popup_group_layout() -- thumbnail
 * or plain title, plus a per-item close icon -- and the trailing "+N
 * mais" note if the grid had to cap how many members fit on screen. */
/* Hover wash behind a tooltip button -- same fg translucent rect the
 * tasklist buttons use (widget_paint_hover_cell), honouring the
 * panel's configured hover color when it has one. */
static void draw_btn_hover(cairo_t *cr, double x, double y, double w, double h)
{
    Panel *p = g_panel;
    if (p->has_h_color) {
        cairo_set_source_rgba(cr, p->h_r, p->h_g, p->h_b, p->h_a);
    } else {
        cairo_set_source_rgba(cr, p->fg_r, p->fg_g, p->fg_b, 0.12);
    }
    cairo_save(cr);
    cairo_translate(cr, x, y);
    panel_trace_rounded_rect(cr, (int)w, (int)h, 4);
    cairo_fill(cr);
    cairo_restore(cr);
}

static void paint_popup_group(cairo_t *cr)
{
    Panel *p = g_panel;

    for (int i = 0; i < g_popup->group_shown_n; i++) {
        int ix = g_popup->group_item_x[i];
        int iy = g_popup->group_item_y[i];
        int ih = g_popup->group_item_h[i];
        const char *title = g_group_items[i].title;

        if (g_popup->group_thumbs) {
            if (!thumb_paint(cr, g_group_items[i].win, ix, iy, g_thumb_w, g_thumb_h)) {
                /* Window closed/unmapped, or compositor just stopped -- same
                 * graceful fallback as the single-window thumbnail: leave
                 * the reserved space blank rather than resizing mid-display. */
            }
            cairo_set_source_rgba(cr, p->fg_r, p->fg_g, p->fg_b, 0.95);
            /* Leave room for the close icon at the row's right edge -- title
             * is left-aligned in what's left, not centered under the whole
             * thumbnail, so it never runs under the icon. */
            double row_y = iy + g_thumb_h;
            pango_show_text_boxed(cr, ix, row_y, GROUP_TITLE_ROW_H, g_thumb_w - TOOLTIP_CLOSE_ICON - 8,
                                   tooltip_font_size(), title, NULL, p);
        } else {
            cairo_set_source_rgba(cr, p->fg_r, p->fg_g, p->fg_b, 0.95);
            pango_show_text_boxed(cr, ix, iy, ih, GROUP_TITLE_MAXW, tooltip_font_size(), title, NULL, p);
        }

        double cx = g_popup->group_close_x[i], cy = g_popup->group_close_y[i];
        double s = TOOLTIP_CLOSE_ICON;
        if (g_hover_btn == 10 + i) {
            draw_btn_hover(cr, cx - 2, cy - 2, s + 4, s + 4);
        }
        cairo_set_source_rgba(cr, p->fg_r, p->fg_g, p->fg_b, 0.85);
        cairo_set_line_width(cr, 1.4);
        cairo_move_to(cr, cx + 3, cy + 3);
        cairo_line_to(cr, cx + s - 3, cy + s - 3);
        cairo_stroke(cr);
        cairo_move_to(cr, cx + 3, cy + s - 3);
        cairo_line_to(cr, cx + s - 3, cy + 3);
        cairo_stroke(cr);
    }

    if (g_popup->group_more > 0) {
        int i = g_popup->group_shown_n; /* the trailing reserved cell */
        char more[32];
        snprintf(more, sizeof(more), "+%d mais", g_popup->group_more);
        cairo_set_source_rgba(cr, p->fg_r, p->fg_g, p->fg_b, 0.6);
        int ix = g_popup->group_item_x[i], iy = g_popup->group_item_y[i];
        int iw = g_popup->group_item_w[i], ih = g_popup->group_item_h[i];
        double tw;
        pango_text_extents_panel(cr, more, tooltip_font_size(), 0, &tw, NULL, p);
        double tx = ix + (iw - tw) / 2.0;
        pango_show_text_boxed(cr, tx, iy, ih, 0, tooltip_font_size(), more, NULL, p);
    }
}

/* Blits the fully-composed offscreen buffer onto the popup's real X
 * window in one shot -- the only point in this file that ever draws to
 * g_popup->cr (the window-backed surface), which is what keeps a
 * damage-driven thumbnail repaint from ever showing the window mid-draw
 * (background, then border, then text, then thumbnail, each as a
 * separate visible frame) -- see TooltipPopup's back/back_cr doc
 * comment. */
static void blit_and_flush(void)
{
    cairo_t *wcr = g_popup->cr;
    cairo_set_operator(wcr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_surface(wcr, g_popup->back, 0, 0);
    cairo_paint(wcr);
    cairo_surface_flush(g_popup->surface);
    XFlush(g_dpy);
}

/* blit_and_flush() restricted to one rectangle -- the partial-repaint
 * counterpart used by repaint_thumbs_only(). */
static void blit_rect_and_flush(int x, int y, int w, int h)
{
    cairo_t *wcr = g_popup->cr;
    cairo_save(wcr);
    cairo_rectangle(wcr, x, y, w, h);
    cairo_clip(wcr);
    cairo_set_operator(wcr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_surface(wcr, g_popup->back, 0, 0);
    cairo_paint(wcr);
    cairo_restore(wcr);
    cairo_surface_flush(g_popup->surface);
    XFlush(g_dpy);
}

/* Background + border, i.e. everything under the popup's content. Split
 * out of paint_popup() so repaint_thumbs_only() can restore just the
 * strip it's about to redraw a thumbnail into, without also redoing the
 * text. Honours whatever clip is set on `cr`, so calling it under a clip
 * costs only the slices that actually intersect. */
static void draw_popup_background(cairo_t *cr)
{
    Panel *p = g_panel;
    /* Unconditional, regardless of alpha_clip right now -- back_cr/img_cr
     * are reused across repaints, so corner pixels a *previous* repaint
     * left solid (SHAPE was rounding instead, say) would otherwise just
     * sit there once alpha-clip takes back over, since a clip only holds
     * back *new* painting -- see panel_paint_content()'s own doc comment
     * for the same reasoning. */
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_rgba(cr, 0, 0, 0, 0);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

    /* Real alpha instead of XShape when there's a compositor to render it
     * (panel_round_corners()). Left as an open clip -- not saved/restored
     * here -- so it also covers whatever the caller paints after this
     * returns (draw_popup()'s icon/text/mpris row, repaint_thumbs_only()'s
     * thumbnail): both already wrap their own call to this in a
     * save/restore of their own. */
    if (g_popup->alpha_clip && p->border_radius > 0) {
        int r = p->border_radius;
        int max_r = (g_popup->width < g_popup->height ? g_popup->width : g_popup->height) / 2;
        if (r > max_r) {
            r = max_r;
        }
        panel_trace_rounded_rect(cr, g_popup->width, g_popup->height, r);
        cairo_clip(cr);
    }

    /* Frame preference: the theme's own popup frame (menu.png) first,
     * then the panel background's 9-slice, then the flat bg color -- a
     * tooltip is a popup, so a theme that draws popups differently from
     * the bar itself should win here. */
    if (!panel_draw_skin(&p->menu_skin, cr, SKIN_NORMAL, 0, 0, g_popup->width, g_popup->height)) {
        if (p->bg_image_surface) {
            int sw = cairo_image_surface_get_width(p->bg_image_surface);
            int sh = cairo_image_surface_get_height(p->bg_image_surface);
            panel_draw_9slice(cr, p->bg_image_surface, sw, sh, p->bg_slice_l, p->bg_slice_t, p->bg_slice_r,
                               p->bg_slice_b, g_popup->width, g_popup->height);
        } else {
            cairo_set_source_rgba(cr, p->bg_r, p->bg_g, p->bg_b, p->bg_a);
            cairo_paint(cr);
        }
        cairo_set_source_rgba(cr, p->fg_r, p->fg_g, p->fg_b, 0.15);
        cairo_rectangle(cr, 0.5, 0.5, g_popup->width - 1, g_popup->height - 1);
        cairo_set_line_width(cr, 1);
        cairo_stroke(cr);
    }
}

/* Bounding box (popup-local) of every thumbnail cell the current popup
 * shows -- the only region a live-thumbnail repaint can possibly change.
 * Returns 0 if this popup has no thumbnails at all. */
static int thumb_bbox(int *out_x, int *out_y, int *out_w, int *out_h)
{
    if (!g_popup) {
        return 0;
    }
    if (g_has_thumb) {
        *out_x = (int)((g_popup->width - g_popup->thumb_eff_w) / 2.0);
        *out_y = pad_y();
        *out_w = g_popup->thumb_eff_w;
        *out_h = g_popup->thumb_eff_h;
        return 1;
    }
    if (!g_has_group || !g_popup->group_thumbs || g_popup->group_shown_n <= 0) {
        return 0;
    }
    int x0 = g_popup->group_item_x[0], y0 = g_popup->group_item_y[0];
    int x1 = x0 + g_thumb_w, y1 = y0 + g_thumb_h;
    for (int i = 0; i < g_popup->group_shown_n; i++) {
        int ix = g_popup->group_item_x[i], iy = g_popup->group_item_y[i];
        if (ix < x0) {
            x0 = ix;
        }
        if (iy < y0) {
            y0 = iy;
        }
        if (ix + g_thumb_w > x1) {
            x1 = ix + g_thumb_w;
        }
        if (iy + g_thumb_h > y1) {
            y1 = iy + g_thumb_h;
        }
    }
    *out_x = x0;
    *out_y = y0;
    *out_w = x1 - x0;
    *out_h = y1 - y0;
    return 1;
}

/* Background strip plus every thumbnail cell, into whichever context
 * (window buffer or density layer) the caller has clipped to the cells. */
static void draw_thumb_cells(cairo_t *cr)
{
    draw_popup_background(cr);
    if (g_has_group) {
        for (int i = 0; i < g_popup->group_shown_n; i++) {
            thumb_paint(cr, g_group_items[i].win, g_popup->group_item_x[i], g_popup->group_item_y[i], g_thumb_w,
                         g_thumb_h);
        }
    } else {
        thumb_paint(cr, g_thumb_win, (g_popup->width - g_popup->thumb_eff_w) / 2.0, pad_y(),
                    g_popup->thumb_eff_w, g_popup->thumb_eff_h);
    }
}

/* Redraws *only* the thumbnail cells (plus the background strip behind
 * them, since a thumbnail is letterboxed inside its cell and doesn't
 * necessarily cover it), then blits just that rectangle.
 *
 * This, not the composited-pixmap handling, is what a live thumbnail
 * actually costs: driven by XDamage plus the half-refresh backstop, the
 * repaint runs ~30x a second, and paint_popup() rebuilds the *entire*
 * popup every time -- 9-slice background, border, and a fresh Pango
 * layout per title (six of them in a grouped tooltip). Measured, that was
 * ~35% of a core with zero pixel readback happening: the window contents
 * were already going straight from pixmap to pixmap inside the server,
 * while the client burned its time re-laying-out text that hadn't
 * changed. Nothing outside these cells can change between two thumbnail
 * frames -- the text refresh has its own path (TOOLTIP_REFRESH_MS, which
 * calls show_popup()/paint_popup() properly). */
static void repaint_thumbs_only(void)
{
    int bx, by, bw, bh;
    if (!g_popup || !g_panel || !thumb_bbox(&bx, &by, &bw, &bh)) {
        return;
    }

    /* On a scaled output the compositor shows the density layer, not the
     * window, so that is where the cells must be redrawn -- otherwise the
     * thumbnail freezes while everything else looks fine. And only there:
     * while a dense pixmap is being sampled the window's own buffer is
     * never seen, so drawing it too would be the same work twice. It is
     * brought up to date by paint_popup() when the density is withdrawn
     * (density_layer_handle_property() -> paint_popup()). */
    cairo_t *dcr = density_layer_partial_begin(g_popup->density, g_popup->width, g_popup->height, bx, by, bw, bh);
    if (dcr) {
        draw_thumb_cells(dcr);
        density_layer_partial_end(g_popup->density, bx, by, bw, bh);
        return;
    }

    cairo_t *cr = g_popup->back_cr;
    cairo_save(cr);
    cairo_rectangle(cr, bx, by, bw, bh);
    cairo_clip(cr);
    draw_thumb_cells(cr);
    cairo_restore(cr);
    blit_rect_and_flush(bx, by, bw, bh);
}

/* The actual content draw, shared between the normal on-screen path
 * (paint_popup() below, into g_popup->back_cr at scale 1) and the
 * X-DENSITY path (tooltip_density_paint(), into the density layer's own
 * img_cr with a cairo_scale() already pushed) -- everything here draws
 * in the popup's own logical (unscaled) coordinates either way, same as
 * panel_paint_content() does for a Panel. Does not blit anywhere itself;
 * callers own that (blit_and_flush() for the normal path, density_layer_
 * render()'s own img_surface->pixmap blit for the other). */
static void draw_popup(cairo_t *cr)
{
    Panel *p = g_panel;
    /* Own save/restore: draw_popup_background() above may leave a clip
     * open on `cr` (the alpha-clip case), and this is where it gets
     * closed again -- paint_popup() calls this directly with no save of
     * its own, unlike tooltip_density_paint()'s cairo_scale() wrapper. */
    cairo_save(cr);
    draw_popup_background(cr);

    if (g_has_group) {
        paint_popup_group(cr);
        cairo_restore(cr);
        return;
    }

    if (g_has_thumb) {
        double thumb_x = (g_popup->width - g_popup->thumb_eff_w) / 2.0;
        if (!thumb_paint(cr, g_thumb_win, thumb_x, pad_y(), g_popup->thumb_eff_w, g_popup->thumb_eff_h)) {
            /* Window closed/unmapped between query_thumb() and now, or
             * the compositor just stopped -- fall through with just the
             * reserved blank space rather than resizing the popup
             * mid-display. */
        }
    }

    double fsz = tooltip_font_size();

    char lines[TOOLTIP_MAX_LINES][128];
    int text_w, h;
    int n = measure_lines(cr, fsz, lines, &text_w, &h);
    double line_h = fsz * 1.4;
    int content_y0 = g_popup->content_y0;

    /* Ellipsize before the close icon when there is one -- with a
     * preview the icon is at the preview's right edge, which a long
     * title would otherwise run under. */
    int line_max_w = TOOLTIP_MAX_LINE_W;
    if (g_closable) {
        int avail = g_popup->close_x - 6 - pad_x();
        if (avail > 0 && avail < line_max_w) {
            line_max_w = avail;
        }
    }
    cairo_set_source_rgba(cr, p->fg_r, p->fg_g, p->fg_b, p->fg_a);
    for (int i = 0; i < n; i++) {
        double ty = content_y0 + pad_y() + i * line_h;
        pango_show_text_boxed(cr, pad_x(), ty, line_h, line_max_w, fsz, lines[i], NULL, p);
    }

    if (g_closable) {
        double cx = g_popup->close_x, cy = g_popup->close_y;
        double s = TOOLTIP_CLOSE_ICON;
        if (g_hover_btn == 0) {
            draw_btn_hover(cr, cx - 2, cy - 2, s + 4, s + 4);
        }
        cairo_set_source_rgba(cr, p->fg_r, p->fg_g, p->fg_b, 0.85);
        cairo_set_line_width(cr, 1.4);
        cairo_move_to(cr, cx + 3, cy + 3);
        cairo_line_to(cr, cx + s - 3, cy + s - 3);
        cairo_stroke(cr);
        cairo_move_to(cr, cx + 3, cy + s - 3);
        cairo_line_to(cr, cx + s - 3, cy + 3);
        cairo_stroke(cr);
    }

    if (g_has_mpris) {
        double s = g_popup->mpris_btn_size;
        double by = g_popup->mpris_btn_y;
        for (int i = 0; i < 3; i++) {
            if (g_hover_btn == 1 + i) {
                draw_btn_hover(cr, g_popup->mpris_btn_x[i], by, s, s);
            }
        }
        cairo_set_source_rgba(cr, p->fg_r, p->fg_g, p->fg_b, 0.85);

        /* previous: two left-pointing triangles */
        double bx = g_popup->mpris_btn_x[0];
        double cy = by + s / 2.0;
        cairo_move_to(cr, bx + s * 0.55, by + s * 0.2);
        cairo_line_to(cr, bx + s * 0.2, cy);
        cairo_line_to(cr, bx + s * 0.55, by + s * 0.8);
        cairo_close_path(cr);
        cairo_fill(cr);
        cairo_move_to(cr, bx + s * 0.85, by + s * 0.2);
        cairo_line_to(cr, bx + s * 0.5, cy);
        cairo_line_to(cr, bx + s * 0.85, by + s * 0.8);
        cairo_close_path(cr);
        cairo_fill(cr);

        /* play (triangle) or pause (two bars), depending on current state */
        bx = g_popup->mpris_btn_x[1];
        if (g_mpris_playing) {
            cairo_rectangle(cr, bx + s * 0.28, by + s * 0.2, s * 0.16, s * 0.6);
            cairo_fill(cr);
            cairo_rectangle(cr, bx + s * 0.56, by + s * 0.2, s * 0.16, s * 0.6);
            cairo_fill(cr);
        } else {
            cairo_move_to(cr, bx + s * 0.28, by + s * 0.18);
            cairo_line_to(cr, bx + s * 0.78, cy);
            cairo_line_to(cr, bx + s * 0.28, by + s * 0.82);
            cairo_close_path(cr);
            cairo_fill(cr);
        }

        /* next: two right-pointing triangles */
        bx = g_popup->mpris_btn_x[2];
        cairo_move_to(cr, bx + s * 0.15, by + s * 0.2);
        cairo_line_to(cr, bx + s * 0.5, cy);
        cairo_line_to(cr, bx + s * 0.15, by + s * 0.8);
        cairo_close_path(cr);
        cairo_fill(cr);
        cairo_move_to(cr, bx + s * 0.45, by + s * 0.2);
        cairo_line_to(cr, bx + s * 0.8, cy);
        cairo_line_to(cr, bx + s * 0.45, by + s * 0.8);
        cairo_close_path(cr);
        cairo_fill(cr);
    }

    if (g_has_audio) {
        /* Speaker, with waves while audible and a cross once muted. */
        double s = g_popup->mpris_btn_size;
        double bx = g_popup->audio_btn_x, by = g_popup->mpris_btn_y;
        double cy = by + s / 2.0;
        if (g_hover_btn == 4) {
            draw_btn_hover(cr, bx, by, s, s);
        }
        cairo_set_source_rgba(cr, p->fg_r, p->fg_g, p->fg_b, 0.85);
        cairo_move_to(cr, bx + s * 0.12, by + s * 0.38);
        cairo_line_to(cr, bx + s * 0.30, by + s * 0.38);
        cairo_line_to(cr, bx + s * 0.52, by + s * 0.18);
        cairo_line_to(cr, bx + s * 0.52, by + s * 0.82);
        cairo_line_to(cr, bx + s * 0.30, by + s * 0.62);
        cairo_line_to(cr, bx + s * 0.12, by + s * 0.62);
        cairo_close_path(cr);
        cairo_fill(cr);
        cairo_set_line_width(cr, 1.4);
        cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
        if (g_audio_muted) {
            cairo_move_to(cr, bx + s * 0.64, cy - s * 0.16);
            cairo_line_to(cr, bx + s * 0.90, cy + s * 0.16);
            cairo_move_to(cr, bx + s * 0.90, cy - s * 0.16);
            cairo_line_to(cr, bx + s * 0.64, cy + s * 0.16);
            cairo_stroke(cr);
        } else {
            cairo_arc(cr, bx + s * 0.50, cy, s * 0.22, -1.0472, 1.0472);
            cairo_stroke(cr);
            cairo_arc(cr, bx + s * 0.50, cy, s * 0.38, -1.0472, 1.0472);
            cairo_stroke(cr);
        }
    }

    cairo_restore(cr);
}

/* xispanel: X-DENSITY paint callback (density_layer_register()'s `paint`)
 * -- draws the popup's content at `scale` into `cr` (the density layer's
 * own offscreen img_cr), then density_layer_render() blits and publishes
 * it. `ctx` is unused: there's only ever one tooltip popup at a time, so
 * draw_popup() already knows what to draw from g_popup/g_panel same as
 * the normal path does. */
static void tooltip_density_paint(cairo_t *cr, double scale, void *ctx)
{
    (void)ctx;
    cairo_save(cr);
    cairo_scale(cr, scale, scale);
    draw_popup(cr);
    cairo_restore(cr);
}

static void paint_popup(void)
{
    if (!g_popup || !g_panel) {
        return;
    }
    /* Dense first: when the compositor shows it, the window isn't seen. */
    if (density_layer_render(g_popup->density, g_popup->width, g_popup->height, tooltip_font_size())) {
        return;
    }
    draw_popup(g_popup->back_cr);
    blit_and_flush();
}

/* Original single-item layout (text + optional close icon/mpris row/
 * thumbnail) -- unchanged from before grouped tooltips existed, just
 * extracted so show_popup() can pick between this and
 * show_popup_group_layout() below. */
/* Fitted thumbnail size for g_thumb_win inside the configured box,
 * mirroring paint_scaled()'s fit in thumb.c. Falls back to the whole
 * box when the geometry can't be read (window just closed). */
static void thumb_eff_size(int *out_w, int *out_h)
{
    *out_w = g_thumb_w;
    *out_h = g_thumb_h;
    Window root;
    int gx, gy;
    unsigned gw, gh, gborder, gdepth;
    if (!XGetGeometry(g_dpy, g_thumb_win, &root, &gx, &gy, &gw, &gh, &gborder, &gdepth) ||
        gw == 0 || gh == 0) {
        return;
    }
    double scale = (double)g_thumb_w / gw < (double)g_thumb_h / gh
                       ? (double)g_thumb_w / gw
                       : (double)g_thumb_h / gh;
    if (scale > 1.0) {
        scale = 1.0;
    }
    *out_w = (int)(gw * scale + 0.5);
    *out_h = (int)(gh * scale + 0.5);
    if (*out_w < 1) *out_w = 1;
    if (*out_h < 1) *out_h = 1;
}

static void show_popup_single_layout(TooltipPopup *pop)
{
    /* Measure against a throwaway surface first -- need width/height to
     * create the real window. */
    cairo_surface_t *probe_surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
    cairo_t *probe_cr = cairo_create(probe_surf);
    double fsz = tooltip_font_size();
    if (g_font_face) {
        cairo_set_font_face(probe_cr, g_font_face);
    }
    cairo_set_font_size(probe_cr, fsz);
    char lines[TOOLTIP_MAX_LINES][128];
    int text_w, text_h;
    measure_lines(probe_cr, fsz, lines, &text_w, &text_h);
    cairo_destroy(probe_cr);
    cairo_surface_destroy(probe_surf);

    int close_reserve = g_closable ? (TOOLTIP_CLOSE_ICON + 6) : 0;
    if (g_has_thumb) {
        thumb_eff_size(&pop->thumb_eff_w, &pop->thumb_eff_h);
    }
    if (g_has_thumb && g_closable && text_w > pop->thumb_eff_w - close_reserve) {
        /* The close icon sits at the preview's right edge, so a long
         * title ellipsizes within the preview's width instead of
         * widening the popup and running under the icon. */
        text_w = pop->thumb_eff_w - close_reserve;
    }
    pop->width = text_w + pad_x() * 2 + close_reserve;
    /* `body_h`/`pop->height` below are relative to content_y0, i.e. they
     * don't yet know about the thumbnail reserved above them -- that's
     * added once, right at the end, by shifting everything down. */
    int body_h = text_h;
    if (g_closable && body_h < TOOLTIP_CLOSE_ICON + pad_y() * 2) {
        body_h = TOOLTIP_CLOSE_ICON + pad_y() * 2;
    }
    int close_y_in_body = (body_h - TOOLTIP_CLOSE_ICON) / 2;

    if (g_has_mpris || g_has_audio) {
        int n_btn = (g_has_mpris ? 3 : 0) + (g_has_audio ? 1 : 0);
        int row_w = n_btn * MPRIS_BTN_SIZE + (n_btn - 1) * MPRIS_BTN_GAP;
        if (row_w + pad_x() * 2 > pop->width) {
            pop->width = row_w + pad_x() * 2;
        }
        pop->mpris_btn_y = body_h;
        body_h += MPRIS_ROW_H;
        pop->mpris_btn_size = MPRIS_BTN_SIZE;
        /* Button x positions are set below, once the thumbnail has had
         * its say on the final width -- centering the row on the
         * pre-thumbnail width left it pulled toward the title's side
         * whenever the preview was wider than the title. */
    }

    if (g_has_thumb) {
        int thumb_row_w = pop->thumb_eff_w + pad_x() * 2;
        if (thumb_row_w > pop->width) {
            pop->width = thumb_row_w;
        }
        pop->content_y0 = pad_y() + pop->thumb_eff_h + THUMB_MARGIN;
    } else {
        pop->content_y0 = 0;
    }
    pop->height = pop->content_y0 + body_h;
    if (g_has_mpris || g_has_audio) {
        pop->mpris_btn_y += pop->content_y0;
        int n_btn = (g_has_mpris ? 3 : 0) + (g_has_audio ? 1 : 0);
        int row_w = n_btn * MPRIS_BTN_SIZE + (n_btn - 1) * MPRIS_BTN_GAP;
        int row_x0 = (pop->width - row_w) / 2;
        for (int i = 0; i < 3; i++) {
            pop->mpris_btn_x[i] = row_x0 + i * (MPRIS_BTN_SIZE + MPRIS_BTN_GAP);
        }
        pop->audio_btn_x = row_x0 + (n_btn - 1) * (MPRIS_BTN_SIZE + MPRIS_BTN_GAP);
    }

    if (pop->width < 1) {
        pop->width = 1;
    }
    if (pop->height < 1) {
        pop->height = 1;
    }
    /* Right edge aligned with the preview (mirroring the title's left
     * alignment with it), or with the content padding when there is
     * no preview. */
    pop->close_x = g_has_thumb ? (pop->width - pop->thumb_eff_w) / 2 + pop->thumb_eff_w - TOOLTIP_CLOSE_ICON
                               : pop->width - pad_x() - TOOLTIP_CLOSE_ICON;
    pop->close_y = pop->content_y0 + close_y_in_body;
    pop->close_w = TOOLTIP_CLOSE_ICON;
    pop->close_h = TOOLTIP_CLOSE_ICON;
}

/* Splits n_items cells of cell_w x cell_h (plus GROUP_CELL_GAP/
 * GROUP_ROW_GAP between them) into a row-major grid that fits within
 * avail_w x avail_h: as many columns as fit the width, wrapping to more
 * rows for the rest -- capped at as many rows as fit the height too. If
 * even that isn't enough for every item, the last cell of the capped grid
 * is reserved for a "+N mais" note instead of silently dropping items with
 * no indication more exist. */
static void compute_group_grid(int n_items, int cell_w, int cell_h, int avail_w, int avail_h, int *out_cols,
                                int *out_rows, int *out_shown, int *out_more)
{
    int cols = avail_w / (cell_w + GROUP_CELL_GAP);
    if (cols < 1) {
        cols = 1;
    }
    if (cols > n_items) {
        cols = n_items > 0 ? n_items : 1;
    }
    int rows_for_all = (n_items + cols - 1) / cols;
    int max_rows = avail_h / (cell_h + GROUP_ROW_GAP);
    if (max_rows < 1) {
        max_rows = 1;
    }

    if (rows_for_all <= max_rows) {
        *out_cols = cols;
        *out_rows = rows_for_all;
        *out_shown = n_items;
        *out_more = 0;
        return;
    }

    int max_cells = cols * max_rows;
    int shown = max_cells - 1;
    if (shown < 1) {
        shown = 1;
    }
    if (shown >= n_items) {
        shown = n_items > 1 ? n_items - 1 : 0;
    }
    *out_cols = cols;
    *out_rows = max_rows;
    *out_shown = shown;
    *out_more = n_items - shown;
}

/* Grouped-item layout: a grid of thumbnails (if a compositor's running) or
 * plain title rows (if not), wrapped/capped to fit the output rectangle --
 * see compute_group_grid()'s doc comment for the overflow behavior. */
static void show_popup_group_layout(TooltipPopup *pop)
{
    Panel *p = g_panel;
    pop->group_thumbs = 0;
    if (thumb_available()) {
        for (int i = 0; i < g_group_n; i++) {
            if (thumb_has_picture(g_group_items[i].win)) {
                pop->group_thumbs = 1;
                break;
            }
        }
    }
    pop->content_y0 = 0;

    cairo_surface_t *probe_surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
    cairo_t *probe_cr = cairo_create(probe_surf);

    int cell_w, cell_h;
    if (pop->group_thumbs) {
        cell_w = g_thumb_w;
        cell_h = g_thumb_h + GROUP_TITLE_ROW_H;
    } else {
        /* Widest title across every member (capped to GROUP_TITLE_MAXW,
         * same width pango_show_text_boxed() below will ellipsize each
         * row's own title into), so every row's close icon lines up in
         * the same column. */
        int max_tw = 0;
        for (int i = 0; i < g_group_n; i++) {
            double tw;
            pango_text_extents_panel(probe_cr, g_group_items[i].title, tooltip_font_size(), GROUP_TITLE_MAXW, &tw,
                                      NULL, g_panel);
            if ((int)tw > max_tw) {
                max_tw = (int)tw;
            }
        }
        cell_w = max_tw + 10 + TOOLTIP_CLOSE_ICON + 6;
        cell_h = TOOLTIP_CLOSE_ICON + 6;
    }
    cairo_destroy(probe_cr);
    cairo_surface_destroy(probe_surf);

    int avail_w = p->out_w - 2 * GROUP_SCREEN_MARGIN;
    int avail_h = p->out_h - 2 * GROUP_SCREEN_MARGIN;
    if (avail_w < cell_w) {
        avail_w = cell_w;
    }
    if (avail_h < cell_h) {
        avail_h = cell_h;
    }

    int cols, rows, shown, more;
    compute_group_grid(g_group_n, cell_w, cell_h, avail_w, avail_h, &cols, &rows, &shown, &more);
    pop->group_shown_n = shown;
    pop->group_more = more;

    int total_cells = shown + (more > 0 ? 1 : 0);
    for (int i = 0; i < total_cells && i < TOOLTIP_GROUP_MAX_ITEMS; i++) {
        int row = i / cols;
        int col = i % cols;
        int ix = pad_x() + col * (cell_w + GROUP_CELL_GAP);
        int iy = pad_y() + row * (cell_h + GROUP_ROW_GAP);
        pop->group_item_x[i] = ix;
        pop->group_item_y[i] = iy;
        pop->group_item_w[i] = cell_w;
        pop->group_item_h[i] = cell_h;
        if (pop->group_thumbs) {
            /* Title row, under the thumbnail -- not overlapping it -- same
             * "close icon at the row's right edge" convention as the
             * single-window tooltip's own close icon. */
            pop->group_close_x[i] = ix + cell_w - TOOLTIP_CLOSE_ICON;
            pop->group_close_y[i] = iy + g_thumb_h + (GROUP_TITLE_ROW_H - TOOLTIP_CLOSE_ICON) / 2;
        } else {
            pop->group_close_x[i] = ix + cell_w - TOOLTIP_CLOSE_ICON;
            pop->group_close_y[i] = iy + (cell_h - TOOLTIP_CLOSE_ICON) / 2;
        }
    }

    int used_cols = total_cells < cols ? total_cells : cols;
    if (used_cols < 1) {
        used_cols = 1;
    }
    int used_rows = (total_cells + cols - 1) / cols;
    if (used_rows < 1) {
        used_rows = 1;
    }
    (void)rows;
    pop->width = pad_x() * 2 + used_cols * cell_w + (used_cols - 1) * GROUP_CELL_GAP;
    pop->height = pad_y() * 2 + used_rows * cell_h + (used_rows - 1) * GROUP_ROW_GAP;
    if (pop->width < 1) {
        pop->width = 1;
    }
    if (pop->height < 1) {
        pop->height = 1;
    }
}

static void show_popup(void)
{
    if (!g_panel || !g_widget || (!g_has_group && !g_text[0])) {
        return;
    }

    /* tooltip_reuse=1: keep the same X window (and Cairo surface) across
     * successive tooltips instead of destroying and recreating it. Only
     * the window's geometry/content changes (XMoveResizeWindow +
     * cairo_xlib_surface_set_size below), which lets a compositor's
     * "geometry change" animation (e.g. KWin) smooth the transition
     * instead of a create/destroy flicker. Every layout field pop gets
     * written below is set unconditionally by show_popup_single_layout()/
     * show_popup_group_layout() whenever it's actually read by
     * paint_popup() (gated behind the same g_has_mpris/g_has_thumb/
     * g_has_group flags), so leftover values from a previous popup's
     * layout are never drawn -- no need to zero the struct out again. */
    int reuse = g_panel->tooltip_reuse_window && g_popup != NULL;
    TooltipPopup *pop;
    if (reuse) {
        pop = g_popup;
    } else {
        destroy_popup();
        pop = calloc(1, sizeof(TooltipPopup));
        if (!pop) {
            return;
        }
    }

    if (g_has_group) {
        show_popup_group_layout(pop);
    } else {
        show_popup_single_layout(pop);
    }

    /* Glued to the panel's outer edge, centered on the anchor item --
     * plasmashell-style, never overlapping the panel itself. */
    Panel *p = g_panel;
    int panel_anchor_x = g_widget->x + g_anchor_x;
    int screen_x, screen_y;
    /* A bar floating off its edge (follow_wm_gap=) makes its tooltips
     * float too: that far from the bar and from the output's edges. */
    int gap = panel_edge_margin(p);
    int away = gap > TOOLTIP_GAP ? gap : TOOLTIP_GAP;
    if (p->edge == EDGE_TOP || p->edge == EDGE_BOTTOM) {
        int anchor_screen_x0 = p->x + panel_anchor_x;
        screen_x = anchor_screen_x0 + g_anchor_w / 2 - pop->width / 2;
        screen_y = (p->edge == EDGE_TOP) ? (p->y + p->h + away) : (p->y - pop->height - away);
        if (screen_x + pop->width > p->out_x + p->out_w - gap) {
            screen_x = p->out_x + p->out_w - gap - pop->width;
        }
        if (screen_x < p->out_x + gap) {
            screen_x = p->out_x + gap;
        }
    } else {
        int anchor_screen_y0 = p->y + panel_anchor_x;
        screen_y = anchor_screen_y0 + g_anchor_w / 2 - pop->height / 2;
        screen_x = (p->edge == EDGE_LEFT) ? (p->x + p->w + away) : (p->x - pop->width - away);
        if (screen_y + pop->height > p->out_y + p->out_h - gap) {
            screen_y = p->out_y + p->out_h - gap - pop->height;
        }
        if (screen_y < p->out_y + gap) {
            screen_y = p->out_y + gap;
        }
    }

    if (reuse) {
        XMoveResizeWindow(g_dpy, pop->win, screen_x, screen_y, (unsigned)pop->width, (unsigned)pop->height);
        cairo_xlib_surface_set_size(pop->surface, pop->width, pop->height);
        /* Re-applied every time, not just at creation: a reused popup's
         * size changes with its content (a longer line, a group gaining a
         * thumbnail row...), and the SHAPE mask has to match exactly or
         * it'd clip a stale rectangle instead of the current one. */
        pop->alpha_clip = panel_round_corners(pop->win, pop->width, pop->height, p->border_radius, p->depth,
                                              &pop->shaped);
        XRaiseWindow(g_dpy, pop->win);
        /* See g_suppress_popup_enter's own doc comment: this move/raise
         * can itself generate a crossing event indistinguishable from a
         * real one. */
        g_suppress_popup_enter = 1;
    } else {
        XSetWindowAttributes attrs;
        memset(&attrs, 0, sizeof(attrs));
        attrs.override_redirect = True;
        attrs.colormap = p->cmap;
        attrs.border_pixel = 0;
        attrs.background_pixel = 0;
        /* PropertyChangeMask: needed for _X_DENSITY_REQUESTED (density.c),
         * same reason xispanel.c's own panel windows carry it. */
        attrs.event_mask = ExposureMask | EnterWindowMask | LeaveWindowMask | ButtonPressMask | PointerMotionMask |
                           PropertyChangeMask;

        /* A fresh window, not the one any stale g_suppress_popup_enter
         * (left over from a previous reused popup) could possibly apply
         * to -- its first EnterNotify is trustworthy. */
        g_suppress_popup_enter = 0;
        pop->win = XCreateWindow(g_dpy, g_root, screen_x, screen_y, (unsigned)pop->width, (unsigned)pop->height, 0,
                                  p->depth, InputOutput, p->visual,
                                  CWOverrideRedirect | CWColormap | CWBorderPixel | CWBackPixel | CWEventMask, &attrs);
        XChangeProperty(g_dpy, pop->win, g_atom_wm_window_type, XA_ATOM, 32, PropModeReplace,
                         (unsigned char *)&g_atom_wm_window_type_tooltip, 1);
        pop->alpha_clip = panel_round_corners(pop->win, pop->width, pop->height, p->border_radius, p->depth,
                                              &pop->shaped);

        pop->surface = cairo_xlib_surface_create(g_dpy, pop->win, p->visual, pop->width, pop->height);
        pop->cr = cairo_create(pop->surface);
        pop->density = density_layer_register(pop->win, p->visual, p->depth, tooltip_density_paint, NULL);

        XMapWindow(g_dpy, pop->win);
        XRaiseWindow(g_dpy, pop->win);
    }

    /* (Re)create the offscreen composition buffer at the current size --
     * needed on every call, not just non-reuse ones, since content/size
     * can change on a reused popup too. See TooltipPopup's back/back_cr
     * doc comment and blit_and_flush(). */
    if (pop->back_cr) {
        cairo_destroy(pop->back_cr);
    }
    if (pop->back) {
        cairo_surface_destroy(pop->back);
    }
    if (pop->back_pix != None) {
        XFreePixmap(g_dpy, pop->back_pix);
    }
    /* Server-side, matching the popup window's own depth/visual so the
     * final blit_and_flush() is a plain same-format composite and the
     * thumbnail composite into it never leaves the server -- see
     * TooltipPopup::back_pix's doc comment. g_root is only used to pick
     * the screen here; the pixmap's depth comes from p->depth, not from
     * root's. */
    pop->back_pix = XCreatePixmap(g_dpy, g_root, (unsigned)pop->width, (unsigned)pop->height, (unsigned)p->depth);
    pop->back = cairo_xlib_surface_create(g_dpy, pop->back_pix, p->visual, pop->width, pop->height);
    pop->back_cr = cairo_create(pop->back);

    g_popup = pop;

    /* Live-thumbnail tracking: re-sync the XDamage watch set to whatever
     * window(s) this paint is about to show a thumbnail of, so later
     * content changes repaint just this popup instead of it staying a
     * one-shot snapshot from the moment it opened -- see thumb_watch()/
     * thumb_take_dirty() in thumb.c and the dirty-flag check in
     * tooltip_tick(). Unwatch-then-rewatch on every show_popup() call
     * (not every repaint) keeps this cheap: it only runs when the tracked
     * item/text actually changed, not on every damage-triggered repaint.
     *
     * Deliberately done *before* the paint_popup() call below rather than
     * after: thumb_watch() resolves the composited window and caches its
     * pixmap (ThumbWatch::pix) as part of setting up the watch, so
     * calling it first means this first paint_popup() finds that cache
     * already warm and takes thumb_paint()'s fast path like every repaint
     * after it, instead of redoing that resolve itself as a one-off. It
     * also means the one-time fallback self-redirect a compositor-less
     * setup needs (see thumb.c's file comment) happens exactly once, in
     * the one place (thumb_watch()) that remembers to undo it again on
     * thumb_unwatch_all() -- doing it here first, paint_popup()'s own
     * thumb_paint() call would hit that fallback itself instead, with no
     * ThumbWatch slot yet to record it in. */
    thumb_unwatch_all();
    if (g_has_thumb) {
        thumb_watch(g_thumb_win);
    } else if (g_has_group && pop->group_thumbs) {
        for (int i = 0; i < pop->group_shown_n; i++) {
            thumb_watch(g_group_items[i].win);
        }
    }

    paint_popup();
    g_shown = 1;
    g_last_refresh_ms = now_ms();
    g_last_thumb_paint_ms = g_last_refresh_ms;
}

/* Re-queries get_tooltip() for the current hover target and updates
 * g_text/g_closable/g_ctx, returning 1 if the text actually changed. Used
 * both to detect a different sub-item under the pointer and to keep shown
 * content (e.g. a ticking clock) current without requiring pointer
 * movement. */
static int refresh_text(void)
{
    if (!g_widget || !g_widget->ops->get_tooltip) {
        return 0;
    }
    char buf[256];
    int ax = 0, aw = g_widget->len;
    int closable = 0;
    void *ctx = NULL;
    if (!g_widget->ops->get_tooltip(g_widget, g_local_x, buf, sizeof(buf), &ax, &aw, &closable, &ctx)) {
        return 0;
    }
    int had_mpris = row_sig();
    int was_playing = g_mpris_playing;
    query_mpris(g_widget, g_local_x);
    int had_thumb = g_has_thumb;
    query_thumb(g_widget, g_local_x);
    int had_group = g_has_group;
    query_group(g_widget, g_local_x);
    int changed = strcmp(g_text, buf) != 0 || g_closable != closable || had_mpris != row_sig() ||
                  was_playing != g_mpris_playing || had_thumb != g_has_thumb || had_group != g_has_group;
    snprintf(g_text, sizeof(g_text), "%s", buf);
    g_anchor_x = ax;
    g_anchor_w = aw;
    g_closable = closable;
    g_ctx = ctx;
    return changed;
}

void tooltip_notice_motion(Panel *p, int axis_pos, int cross_pos)
{
    if (panel_menu_is_open()) {
        /* A menu is up somewhere -- don't track hover or open a tooltip
         * over it (or anything else) until the user closes it. */
        if (g_widget) {
            tooltip_close();
        }
        return;
    }
    g_delay_parked = 0; /* any motion is worth one more live re-check */

    PanelWidget *hit = panel_widget_at(p, axis_pos, cross_pos);

    if (!hit || !hit->ops->get_tooltip) {
        /* Empty panel space -- a spacer, the gap between two widgets, or
         * past the last widget -- doesn't count as leaving at all: no
         * grace-period deadline gets started here, unlike actually leaving
         * the panel window (tooltip_notice_leave()). The pointer crossing
         * that gap while moving from one tooltip-bearing widget to another
         * is completely normal, not a sign of hover intent lapsing, so it
         * shouldn't cost the still-open (or still-pending) tooltip any of
         * its grace window -- landing on a *different* widget below is
         * what actually resets/closes things. */
        return;
    }

    int local_x, local_y_unused;
    widget_local_coords(hit, axis_pos, cross_pos, &local_x, &local_y_unused);
    char buf[256];
    int ax = 0, aw = hit->len;
    int closable = 0;
    void *ctx = NULL;
    if (!hit->ops->get_tooltip(hit, local_x, buf, sizeof(buf), &ax, &aw, &closable, &ctx)) {
        /* Inside a widget that has tooltips (tasklist, tray) but between
         * two sub-items (button/icon padding) -- same grace period as the
         * "no tooltip at all" branch above, not an instant close, so a
         * quick pass over that padding doesn't kill a tooltip the pointer
         * is still effectively near (and, with tooltip_reuse=1, so the
         * still-open window is there to reuse once it reaches the next
         * sub-item instead of having already been torn down). */
        if (g_panel == p && g_widget) {
            g_close_deadline_ms = now_ms() + close_delay_ms();
        }
        return;
    }

    g_close_deadline_ms = 0; /* pointer is over the source widget again */

    if (g_widget == hit && g_anchor_x == ax && g_anchor_w == aw) {
        /* Same sub-item as before: keep waiting, or keep showing (and
         * refresh in case content changed under a stationary pointer). */
        g_local_x = local_x;
        g_ctx = ctx;
        int had_mpris = row_sig();
        int was_playing = g_mpris_playing;
        query_mpris(hit, local_x);
        query_thumb(hit, local_x);
        int had_group = g_has_group;
        int had_group_n = g_group_n;
        query_group(hit, local_x);
        if (strcmp(g_text, buf) != 0 || g_closable != closable || had_mpris != row_sig() ||
            was_playing != g_mpris_playing || had_group != g_has_group || had_group_n != g_group_n) {
            snprintf(g_text, sizeof(g_text), "%s", buf);
            g_closable = closable;
            if (g_shown) {
                show_popup(); /* size may have changed (group membership) -- not just a repaint */
            }
        }
        return;
    }

    /* Different item: restart the delay timer. In tooltip_reuse mode,
     * leave a currently-shown popup's window up (still showing the old
     * item's content) instead of destroying it here -- once the new
     * item's delay elapses, show_popup() will move/resize/repaint that
     * same window rather than recreating one from scratch. Keyed on the
     * window still existing, not on g_shown: the first item crossed
     * already cleared g_shown, so sweeping over several items before the
     * delay elapses used to destroy it on the second one -- and a
     * compositor then saw a close+open instead of one geometry change. */
    if (!(p->tooltip_reuse_window && g_popup && g_panel == p)) {
        destroy_popup();
    }
    g_shown = 0;
    g_panel = p;
    g_widget = hit;
    g_local_x = local_x;
    g_anchor_x = ax;
    g_anchor_w = aw;
    g_closable = closable;
    g_ctx = ctx;
    query_mpris(hit, local_x);
    query_thumb(hit, local_x);
    query_group(hit, local_x);
    snprintf(g_text, sizeof(g_text), "%s", buf);
    g_since_ms = now_ms();
}

void tooltip_show_at(Panel *p, int axis_pos, int cross_pos)
{
    PanelWidget *hit = panel_widget_at(p, axis_pos, cross_pos);
    char buf[256];
    int ax = 0, aw = 0, closable = 0;
    void *ctx = NULL;
    int local_x = 0, local_y_unused = 0;
    if (hit) {
        widget_local_coords(hit, axis_pos, cross_pos, &local_x, &local_y_unused);
    }
    if (panel_menu_is_open() || !hit || !hit->ops->get_tooltip ||
        !hit->ops->get_tooltip(hit, local_x, buf, sizeof(buf), &ax, &aw, &closable, &ctx)) {
        tooltip_close();
        return;
    }
    tooltip_notice_motion(p, axis_pos, cross_pos);
    if (g_widget == hit && !g_shown) {
        show_popup();
    }
}

void tooltip_notice_leave(Panel *p)
{
    if (g_panel == p && g_widget) {
        /* Don't close outright: the pointer may be crossing straight into
         * the popup itself (TOOLTIP_GAP is 0, so that's one continuous
         * motion, not a click into empty space) -- give it a short grace
         * window, cancelled by EnterNotify on either the source widget or
         * the popup. Applies uniformly, even to non-closable tooltips
         * (clock, winctl) -- one consistent hover behavior for every
         * tooltip rather than two different dismissal rules to reason
         * about. */
        g_close_deadline_ms = now_ms() + close_delay_ms();
    }
}

void tooltip_tick(uint64_t now)
{
    peek_tick(now);
    if (panel_menu_is_open()) {
        /* A menu opened (e.g. via click) while a tooltip's delay timer was
         * still running, with no further motion event to catch it in
         * tooltip_notice_motion() -- close/suppress here too. */
        if (g_widget) {
            tooltip_close();
        }
        return;
    }
    if (g_close_deadline_ms && now >= g_close_deadline_ms) {
        tooltip_close();
        return;
    }
    if (!g_widget) {
        return;
    }
    if (!g_shown) {
        if (!g_delay_parked && now - g_since_ms >= (uint64_t)g_panel->tooltip_delay_ms) {
            /* Re-check what's actually under the pointer right before
             * opening, instead of trusting g_widget/g_anchor_* as of the
             * last motion event: g_since_ms only ever gets reset when the
             * hit-tested widget itself changes (tooltip_notice_motion()'s
             * "different item" branch) -- moving off that widget into dead
             * panel space (a spacer, the gap between two sub-items) leaves
             * g_widget and g_since_ms untouched on purpose, so a tooltip
             * that's merely paused for the hover-intent grace period can
             * resume instead of restarting. But that same untouched state
             * means the delay elapsing while the pointer has actually moved
             * elsewhere (dead space, or a different widget entirely) would
             * otherwise pop the tooltip up over nothing. Query the pointer
             * live and only open when it still lands on g_widget's same
             * sub-item -- anywhere else (including empty panel space, which
             * is fine to sit in without arming the close grace period, but
             * not fine to *open* a tooltip while sitting in) skips this
             * tick and tries again next one: it'll open the moment the
             * pointer is back over the widget that started the timer, or,
             * if it moved to a different widget instead, that motion event
             * already restarted g_since_ms for it, so this same check
             * naturally applies to the new target. */
            Window root, child;
            int root_x, root_y, win_x, win_y;
            unsigned mask;
            int on_target = 0;
            if (XQueryPointer(g_dpy, g_panel->win, &root, &child, &root_x, &root_y, &win_x, &win_y, &mask)) {
                Panel *p = g_panel;
                int axis_pos = (p->edge == EDGE_TOP || p->edge == EDGE_BOTTOM) ? win_x : win_y;
                PanelWidget *hit = panel_widget_at(p, axis_pos, (p->edge == EDGE_TOP || p->edge == EDGE_BOTTOM) ? win_y : win_x);
                if (hit == g_widget) {
                    char buf[256];
                    int ax = 0, aw = hit->len, closable = 0;
                    void *ctx = NULL;
                    int local_x, local_y_unused;
                    widget_local_coords(hit, axis_pos,
                                        (p->edge == EDGE_TOP || p->edge == EDGE_BOTTOM) ? win_y : win_x,
                                        &local_x, &local_y_unused);
                    if (hit->ops->get_tooltip && hit->ops->get_tooltip(hit, local_x, buf, sizeof(buf), &ax, &aw, &closable, &ctx) &&
                        ax == g_anchor_x && aw == g_anchor_w) {
                        on_target = 1;
                    }
                }
            }
            if (on_target) {
                show_popup();
            } else {
                g_delay_parked = 1;
            }
        }
        return;
    }
    if (now - g_last_refresh_ms >= TOOLTIP_REFRESH_MS) {
        g_last_refresh_ms = now;
        if (refresh_text()) {
            show_popup(); /* size may have changed (e.g. group membership), not just content */
            return; /* show_popup() already repainted */
        }
    }
    /* Live-thumbnail repaint: primarily driven by XDamage notifications
     * for the watched window(s) (thumb_handle_event(), called from
     * xispanel.c's main event loop, sets the dirty flag as soon as one
     * arrives) -- repaints exactly when the source window's content
     * actually changed, not on a blind cadence. thumb_fallback_interval_
     * ms()'s poll is a backstop on top of that for when damage
     * notifications stop arriving for reasons outside this file's
     * control (see its doc comment) -- without it, that looks like the
     * thumbnail silently freezing instead of just becoming a little less
     * than instant. */
    if (g_has_thumb || (g_has_group && g_popup && g_popup->group_thumbs)) {
        int dirty = thumb_take_dirty();
        /* ...and not at all for a picture that cannot change: the
         * compositor's kept one (thumb_needs_poll()). */
        if (dirty || (thumb_needs_poll() && now - g_last_thumb_paint_ms >= thumb_fallback_interval_ms())) {
            g_last_thumb_paint_ms = now;
            /* Just the thumbnail cells -- see repaint_thumbs_only(). The
             * rest of the popup can't have changed since the last full
             * paint_popup(), and rebuilding it here was the actual cost
             * of a live thumbnail. */
            repaint_thumbs_only();
        }
    }
}

uint64_t tooltip_next_wake_ms(void)
{
    uint64_t wake = peek_next_wake_ms();
    if (g_close_deadline_ms) {
        wake = g_close_deadline_ms;
    }
    if (g_widget) {
        uint64_t w2 = g_shown ? (g_last_refresh_ms + TOOLTIP_REFRESH_MS)
                               : (g_since_ms + (uint64_t)g_panel->tooltip_delay_ms);
        if (!g_shown && g_delay_parked) {
            w2 = 0;
        }
        if (w2 && (wake == 0 || w2 < wake)) {
            wake = w2;
        }
        /* Bounds select()'s timeout so thumb_fallback_interval_ms()'s
         * backstop poll (tooltip_tick()) actually fires on schedule even
         * with zero X activity in between -- the fast path (XDamage)
         * doesn't need an entry here since it wakes select() via the X
         * fd on its own. */
        if (g_shown && thumb_needs_poll() &&
            (g_has_thumb || (g_has_group && g_popup && g_popup->group_thumbs))) {
            uint64_t w3 = g_last_thumb_paint_ms + thumb_fallback_interval_ms();
            if (wake == 0 || w3 < wake) {
                wake = w3;
            }
        }
    }
    return wake;
}

/* Fires the click action for `local_x/local_y` (popup-local) if the
 * tooltip is closable, then closes it -- mirrors menu.c's
 * select-and-close pattern. */
static void handle_popup_click(int local_x, int local_y)
{
    if (!g_widget) {
        tooltip_close();
        return;
    }

    if (g_has_group && g_popup) {
        for (int i = 0; i < g_popup->group_shown_n; i++) {
            int ix = g_popup->group_item_x[i], iy = g_popup->group_item_y[i];
            int iw = g_popup->group_item_w[i], ih = g_popup->group_item_h[i];
            if (local_x < ix || local_x >= ix + iw || local_y < iy || local_y >= iy + ih) {
                continue;
            }
            Window win = g_group_items[i].win;
            int on_close = local_x >= g_popup->group_close_x[i] &&
                            local_x < g_popup->group_close_x[i] + TOOLTIP_CLOSE_ICON &&
                            local_y >= g_popup->group_close_y[i] &&
                            local_y < g_popup->group_close_y[i] + TOOLTIP_CLOSE_ICON;
            tooltip_close();
            if (on_close) {
                ewmh_close(win);
            } else {
                ewmh_activate(win);
            }
            XFlush(g_dpy);
            return;
        }
        /* Click landed on the popup but not on any item cell (e.g. the
         * "+N mais" note, or the padding around the grid) -- just dismiss,
         * same as clicking a non-closable single-item tooltip's body. */
        tooltip_close();
        return;
    }

    if (g_has_mpris && g_popup) {
        int s = g_popup->mpris_btn_size;
        int by = g_popup->mpris_btn_y;
        for (int i = 0; i < 3; i++) {
            int bx = g_popup->mpris_btn_x[i];
            if (local_x >= bx && local_x < bx + s && local_y >= by && local_y < by + s) {
                /* Unlike the thumbnail/close-icon zones, media transport
                 * buttons only perform their action -- the tooltip stays
                 * open so play/pause/next/prev can be clicked repeatedly
                 * without reopening the popup each time. Re-query mpris
                 * right away so a play<->pause icon flip shows up
                 * immediately instead of waiting for the ~1s periodic
                 * refresh. */
                char busname[128];
                snprintf(busname, sizeof(busname), "%s", g_mpris_busname);
                if (i == 0) {
                    mpris_previous(busname);
                } else if (i == 1) {
                    mpris_play_pause(busname);
                } else {
                    mpris_next(busname);
                }
                query_mpris(g_widget, g_local_x);
                paint_popup();
                return;
            }
        }
    }

    if (g_has_audio && g_popup) {
        int s = g_popup->mpris_btn_size;
        int bx = g_popup->audio_btn_x, by = g_popup->mpris_btn_y;
        if (local_x >= bx && local_x < bx + s && local_y >= by && local_y < by + s) {
            /* Like the transport buttons: acts, keeps the tooltip open. The
             * icon flips when the sink-input event has refreshed the
             * stream table, picked up by the periodic re-query. */
            audio_streams_toggle_mute_for_pid(g_audio_pid);
            return;
        }
    }

    if (!g_closable) {
        tooltip_close();
        return;
    }
    PanelWidget *w = g_widget;
    void *ctx = g_ctx;
    int on_close_icon = g_popup && local_x >= g_popup->close_x && local_x < g_popup->close_x + g_popup->close_w &&
                         local_y >= g_popup->close_y && local_y < g_popup->close_y + g_popup->close_h;
    tooltip_close();
    if (on_close_icon) {
        if (w->ops->tooltip_close_item) {
            w->ops->tooltip_close_item(w, ctx);
        }
    } else {
        if (w->ops->tooltip_activate) {
            w->ops->tooltip_activate(w, ctx);
        }
    }
}

/* The window whose thumbnail is at popup-local (x, y), or None -- what
 * peek.c is told. Only the picture counts, not the title row under it. */
static Window thumb_at(int x, int y)
{
    if (g_has_group && g_popup && g_popup->group_thumbs) {
        for (int i = 0; i < g_popup->group_shown_n; i++) {
            int ix = g_popup->group_item_x[i], iy = g_popup->group_item_y[i];
            if (x >= ix && x < ix + g_thumb_w && y >= iy && y < iy + g_thumb_h) {
                return g_group_items[i].win;
            }
        }
    } else if (g_has_thumb && g_popup) {
        int tx = (g_popup->width - g_popup->thumb_eff_w) / 2;
        if (x >= tx && x < tx + g_popup->thumb_eff_w && y >= pad_y() && y < pad_y() + g_popup->thumb_eff_h) {
            return g_thumb_win;
        }
    }
    return None;
}

/* Which tooltip button (g_hover_btn encoding) is at popup-local
 * (x, y), -1 for none. Same rects handle_popup_click() acts on, with
 * the close icons' hover wash extending 2px past the glyph. */
static int btn_at(int x, int y)
{
    if (!g_popup) {
        return -1;
    }
    if (g_has_group) {
        for (int i = 0; i < g_popup->group_shown_n; i++) {
            int cx = g_popup->group_close_x[i], cy = g_popup->group_close_y[i];
            if (x >= cx - 2 && x < cx + TOOLTIP_CLOSE_ICON + 2 &&
                y >= cy - 2 && y < cy + TOOLTIP_CLOSE_ICON + 2) {
                return 10 + i;
            }
        }
        return -1;
    }
    if (g_closable && x >= g_popup->close_x - 2 && x < g_popup->close_x + TOOLTIP_CLOSE_ICON + 2 &&
        y >= g_popup->close_y - 2 && y < g_popup->close_y + TOOLTIP_CLOSE_ICON + 2) {
        return 0;
    }
    int s = g_popup->mpris_btn_size, by = g_popup->mpris_btn_y;
    if (g_has_mpris) {
        for (int i = 0; i < 3; i++) {
            int bx = g_popup->mpris_btn_x[i];
            if (x >= bx && x < bx + s && y >= by && y < by + s) {
                return 1 + i;
            }
        }
    }
    if (g_has_audio && x >= g_popup->audio_btn_x && x < g_popup->audio_btn_x + s &&
        y >= by && y < by + s) {
        return 4;
    }
    return -1;
}

int tooltip_handle_event(const XEvent *ev)
{
    if (!g_popup) {
        return 0;
    }
    if (ev->type == Expose && ev->xexpose.window == g_popup->win) {
        /* A move/resize (almost) always generates at least a partial
         * Expose -- by the time one arrives, our own reposition's
         * immediate aftermath is over, so any *further* EnterNotify is
         * trustworthy again. Bounds how long g_suppress_popup_enter can
         * possibly wait for an Enter that never comes (the common case:
         * the reposition didn't land under the pointer at all) -- without
         * this, that flag would sit armed indefinitely and swallow the
         * next genuinely real crossing whenever it eventually happened. */
        g_suppress_popup_enter = 0;
        paint_popup();
        return 1;
    }
    if (ev->type == EnterNotify && ev->xcrossing.window == g_popup->win) {
        if (g_suppress_popup_enter) {
            /* Our own reposition, not a real crossing -- see
             * g_suppress_popup_enter's doc comment. Consumed once. */
            g_suppress_popup_enter = 0;
        } else {
            g_close_deadline_ms = 0;
        }
        return 1;
    }
    if (ev->type == MotionNotify && ev->xmotion.window == g_popup->win) {
        /* Motion is the one proof the pointer really is in the popup. If
         * our own reposition swallowed the real EnterNotify
         * (g_suppress_popup_enter), the close armed by the panel's
         * LeaveNotify would still be pending and the popup would vanish
         * under the pointer -- hopping from one tasklist button to the
         * next and straight down into its thumbnail. */
        g_suppress_popup_enter = 0;
        g_close_deadline_ms = 0;
        peek_set(thumb_at(ev->xmotion.x, ev->xmotion.y));
        int hover = btn_at(ev->xmotion.x, ev->xmotion.y);
        if (hover != g_hover_btn) {
            g_hover_btn = hover;
            paint_popup();
        }
        return 1;
    }
    if (ev->type == LeaveNotify && ev->xcrossing.window == g_popup->win) {
        peek_end();
        if (g_hover_btn != -1) {
            g_hover_btn = -1;
            paint_popup();
        }
        g_suppress_popup_enter = 0;
        g_close_deadline_ms = now_ms() + close_delay_ms();
        return 1;
    }
    if (ev->type == ButtonPress && ev->xbutton.window == g_popup->win) {
        g_suppress_popup_enter = 0;
        handle_popup_click(ev->xbutton.x, ev->xbutton.y);
        return 1;
    }
    if (ev->type == PropertyNotify && density_layer_handle_property(g_popup->density, &ev->xproperty)) {
        /* _X_DENSITY_REQUESTED changed -- repaint now rather than waiting
         * for the next Expose, same reasoning as Panel's own p->dirty=1
         * (density_handle_property()'s doc comment), just immediate here
         * since paint_popup() is cheap and this event is rare. */
        paint_popup();
        return 1;
    }
    return 0;
}
