/*
 * tray widget - one square button per active StatusNotifierItem (see
 * sni.c for the actual DBus protocol work; this file is purely layout +
 * painting + click dispatch, same split as tasklist.c/mpris.c).
 *
 * Left-click always performs the item's primary action (Activate()) --
 * same convention plasmashell follows (e.g. left-click on OpenSnitch's
 * tray icon opens its UI, not a menu). Only right-click tries
 * sni_menu_open(): if the item has a Menu (DBusMenu) property set,
 * xispanel fetches+renders that menu itself (see sni.c's DBusMenu client)
 * rather than relying on the item's own process to pop up something near
 * (x,y) -- many real items (fcitx5's input-method switcher, network
 * applets) don't implement ContextMenu() at all once they set Menu,
 * expecting hosts to do exactly this. Falls back to plain ContextMenu(x,y)
 * when there's no Menu property. Middle-click always just
 * SecondaryActivate()s the item -- DBusMenu has no equivalent for it.
 *
 * rows=<N> (default 1): lays icons out in an N-row grid instead of one
 * long single-row strip, filling column by column (the first N icons
 * become column 0 top-to-bottom, the next N column 1, and so on) --
 * useful on a wide panel where a single row of icons would otherwise
 * just keep growing sideways forever; a few rows keeps the icons a
 * sensible size instead of tracking the panel's own thickness. The gap
 * between rows is icon_padding=, the exact same value already used
 * between columns and around the whole grid's own edge, so the result
 * reads as one evenly-spaced grid rather than rows and columns spaced
 * differently from each other. A last column that doesn't fill every
 * row (visible count not a multiple of rows) is centered across the
 * panel's thickness instead of hugging the top edge -- one icon with
 * rows=2 sits mid-panel, not in the corner. Only visible items are
 * laid out, in the order xispanel-tray.conf gives them (edited in
 * kiconf's Paineis tab; sni.c owns that state).
 *
 * Icons are always drawn upright (handles_rotation): the grid follows
 * the panel's orientation -- along the bar on a horizontal panel, down
 * it on a vertical one, rows= bands across the thickness either way.
 * Grid logic stays in main/cross-axis coordinates; paint and the
 * input callbacks convert to/from the physical rect at the boundary.
 *
 * Hidden items: when any exist, a half-slot chevron at the leading
 * edge says so. Clicking it expands the tray to every item (hidden
 * ones in their configured places) for as long as the pointer stays
 * over the widget; leaving collapses it again. The chevron stays
 * while expanded (pointing back) and clicking it collapses at once.
 */
#include "../xispanel.h"

#include <X11/Xlib.h>

#include <stdio.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    /* px of empty space around the whole widget's icon grid, *and*
     * between adjacent icons (horizontally *and*, with rows > 1,
     * vertically) -- deliberately the same amount everywhere (not
     * doubled between icons the way padding-per-icon-slot would), so
     * every gap in the grid -- icon to icon, row to row, icon to the
     * widget's own edge -- matches. 0 (default) = icons fill the whole
     * button height with no gaps at all, touching edge to edge. See
     * icon_size_for() in ewmh.c and tray_layout() below. */
    int icon_padding;
    int rows; /* rows=<N>, default 1 -- see the file comment */
    int expanded; /* hidden items shown, until the pointer leaves */
    uint64_t leave_since_ms; /* when the pointer left while expanded, 0 = over it */
} TrayPriv;

static int tray_init(PanelWidget *w)
{
    TrayPriv *tp = w->priv;
    tp->icon_padding = kv_get_int(w->config_kv, "icon_padding", 0);
    if (tp->icon_padding < 0) {
        tp->icon_padding = 0;
    }
    tp->rows = kv_get_int(w->config_kv, "rows", 1);
    if (tp->rows < 1) {
        tp->rows = 1;
    }
    w->next_tick_ms = now_ms();
    return 0;
}

static void tray_layout(PanelWidget *w, int *out_icon_px, int *out_slot, int *out_pad, int *out_rows);

static int tray_on_tick(PanelWidget *w, uint64_t now)
{
    /* The tray's data is owned by sni.c, refreshed by sni_poll() in the
     * main loop, which already tells the loop when to repaint (see
     * sni_poll()'s return value). So this widget's own tick has nothing
     * to detect and never asks for a repaint itself -- it only keeps a
     * tick scheduled so the loop stays warm enough to call sni_poll() at
     * its own cadence even on an otherwise-idle panel. */
    w->next_tick_ms = now + 1000;

    /* Re-synced every tick rather than once at init() so a later RELOAD
     * (panel thickness change) or a second tray widget with a different
     * icon_padding=/rows= keeps sni.c's next IconPixmap/theme fetch
     * shrinking to the right size -- cheap, sni_set_icon_target_size() is
     * a plain assignment. Only ever affects icons (re)fetched *after*
     * this call, see its doc comment. */
    int icon_px, slot, pad, rows;
    tray_layout(w, &icon_px, &slot, &pad, &rows);
    sni_set_icon_target_size(icon_fetch_size_for(icon_px));

    /* Expanded only while the pointer is over the widget (checked on
     * the fast tick below; hover state is already tracked by the
     * panel, so this costs one comparison). */
    TrayPriv *tp = w->priv;
    if (tp->expanded) {
        if (panel_widget_hover_local_x(w, NULL)) {
            tp->leave_since_ms = 0;
        } else if (!tp->leave_since_ms) {
            tp->leave_since_ms = now;
        } else if (now - tp->leave_since_ms >= 800) {
            /* a grace period, so brushing past the edge or aiming
             * for a just-revealed icon doesn't collapse it under
             * the pointer */
            tp->expanded = 0;
            tp->leave_since_ms = 0;
            return 1; /* repaint + relayout without the hidden icons */
        }
        w->next_tick_ms = now + 100;
    }
    return 0;
}

/* icon_px: side length of each (square) icon -- with rows == 1 (the
 * default), the whole cross-axis (thickness) minus one padding's worth
 * on each edge, exactly as before rows= existed; with rows > 1, the
 * cross-axis is instead split into `rows` icon-sized bands with a
 * padding's worth of gap between and around them (rows+1 gaps total),
 * same formula generalized. slot: icon_px + one padding's worth of
 * trailing gap, used identically along both axes (columns horizontally,
 * rows vertically) since icons are square and padding is uniform -- the
 * leading edge gets its own padding too, so a grid of `cols` columns is
 * `pad + cols*slot` wide and `rows` rows is `pad + rows*slot` tall (which
 * is just w->thickness by construction). Shared by measure/paint/hit-
 * testing so they can never disagree about where an icon is, same
 * pattern tasklist uses. */
static void tray_layout(PanelWidget *w, int *out_icon_px, int *out_slot, int *out_pad, int *out_rows)
{
    TrayPriv *tp = w->priv;
    int pad = tp->icon_padding;
    int rows = tp->rows;
    int icon_px = (w->thickness - (rows + 1) * pad) / rows;
    if (icon_px < 4) {
        icon_px = 4;
    }
    *out_icon_px = icon_px;
    *out_pad = pad;
    *out_slot = icon_px + pad;
    *out_rows = rows;
}

static int tray_vertical(const PanelWidget *w)
{
    return w->panel->edge == EDGE_LEFT || w->panel->edge == EDGE_RIGHT;
}

/* Physical local coordinates (what on_button/hover/tooltip deliver to
 * a handles_rotation widget) into the grid's main/cross-axis space. */
static void tray_to_main_cross(const PanelWidget *w, int local_x, int local_y, int *main_pos, int *cross_pos)
{
    if (tray_vertical(w)) {
        *main_pos = local_y;
        *cross_pos = local_x;
    } else {
        *main_pos = local_x;
        *cross_pos = local_y;
    }
}

/* Items in configured display order (xispanel-tray.conf, via sni.c):
 * position in the grid -> item index. Collapsed, only the visible
 * ones; expanded, every item in its configured place. */
static int tray_display_count(PanelWidget *w)
{
    TrayPriv *tp = w->priv;
    return tp->expanded ? sni_count() : sni_visible_count();
}

static int tray_display_item(PanelWidget *w, int pos)
{
    TrayPriv *tp = w->priv;
    return sni_display_item(pos, tp->expanded);
}

/* Width of the leading chevron cell, or 0 when nothing is hidden:
 * half a slot, so it reads as an indicator, not another icon. */
static int tray_arrow_w(int slot)
{
    return sni_hidden_count() > 0 ? slot / 2 : 0;
}

/* Cross-axis offset of column `col`: the last column, when it holds
 * fewer than `rows` icons, is centered across the thickness rather
 * than top-aligned. Full columns (and a count that divides evenly)
 * get 0. A cross-axis offset: screen-vertical on a horizontal
 * panel, screen-horizontal on a vertical one. */
static int tray_col_offset(int n, int rows, int slot, int col)
{
    int rem = rows > 0 ? n % rows : 0;
    if (rem == 0 || col != n / rows) {
        return 0;
    }
    return (rows - rem) * slot / 2;
}

static void tray_measure(PanelWidget *w, int cross_axis, int *out_len, int *out_min_len)
{
    (void)cross_axis;
    int icon_px, slot, pad, rows;
    tray_layout(w, &icon_px, &slot, &pad, &rows);
    int n = tray_display_count(w);
    int cols = n > 0 ? (n + rows - 1) / rows : 0;
    *out_len = tray_arrow_w(slot) + (cols > 0 ? pad + cols * slot : 0);
    *out_min_len = *out_len;
}

static int tray_hit_test(int local_x, int local_y, int icon_px, int slot, int pad, int rows, int n);

static void tray_paint(PanelWidget *w, cairo_t *cr)
{
    int ox, oy, owidth, oheight;
    widget_get_rect(w, &ox, &oy, &owidth, &oheight);
    (void)owidth;
    (void)oheight;

    int icon_px, slot, pad, rows;
    tray_layout(w, &icon_px, &slot, &pad, &rows);
    int n = tray_display_count(w);
    int arrow_w = tray_arrow_w(slot);
    int hover_local_x, hover_local_y;
    int hover_main = -1, hover_cross = -1;
    int have_hover = panel_widget_hover_local_x(w, &hover_local_x) && panel_widget_hover_local_y(w, &hover_local_y);
    if (have_hover) {
        tray_to_main_cross(w, hover_local_x, hover_local_y, &hover_main, &hover_cross);
    }
    int hovered = have_hover ? tray_hit_test(hover_main - arrow_w, hover_cross, icon_px, slot, pad, rows, n) : -1;
    int vertical = tray_vertical(w);
    if (arrow_w > 0) {
        /* Chevron in the panel foreground, centered across the
         * thickness, pointing along the bar (see dir below). */
        TrayPriv *tp = w->priv;
        /* Chevron cell: arrow_w along the bar, full thickness across;
         * its point runs along the main axis, down a vertical bar. */
        double cmain = arrow_w / 2.0;
        double ccross = w->thickness / 2.0;
        double a = icon_px * 0.18;
        double dir = tp->expanded ? 1 : -1;
        if (have_hover && hover_main < arrow_w)
            widget_paint_hover_cell(w, cr, ox, oy, vertical ? w->thickness : arrow_w,
                                    vertical ? arrow_w : w->thickness);
        cairo_set_source_rgb(cr, w->panel->fg_r, w->panel->fg_g, w->panel->fg_b);
        cairo_set_line_width(cr, icon_px * 0.09 > 1.5 ? icon_px * 0.09 : 1.5);
        cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
        cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
        const double pts[3][2] = {{cmain - dir * a * 0.6, ccross - a},
                                  {cmain + dir * a * 0.6, ccross},
                                  {cmain - dir * a * 0.6, ccross + a}};
        for (int i = 0; i < 3; i++) {
            double px = ox + (vertical ? pts[i][1] : pts[i][0]);
            double py = oy + (vertical ? pts[i][0] : pts[i][1]);
            if (i == 0) {
                cairo_move_to(cr, px, py);
            } else {
                cairo_line_to(cr, px, py);
            }
        }
        cairo_stroke(cr);
    }
    for (int i = 0; i < n; i++) {
        int item = tray_display_item(w, i);
        int col = i / rows;
        int row = i % rows;
        int bmain = arrow_w + pad + col * slot;
        int bcross = pad + tray_col_offset(n, rows, slot, col) + row * slot;
        int bx = ox + (vertical ? bcross : bmain);
        int by = oy + (vertical ? bmain : bcross);
        if (i == hovered) {
            widget_paint_hover_cell(w, cr, bx, by, icon_px, icon_px);
        }
        cairo_surface_t *icon = sni_icon(item);
        if (icon) {
            xis_icon_draw_scaled(cr, icon, bx, by, icon_px);
        } else {
            draw_fallback_icon(cr, bx, by, icon_px, sni_title(item), w->panel->fg_r, w->panel->fg_g,
                                w->panel->fg_b, panel_text_size(w->panel));
        }
    }
}

/* -1 if (local_x, local_y) isn't over any icon at all -- before the
 * leading edge on either axis, past the last column/row, or sitting in
 * a padding gap between two icons (within a slot but past that slot's
 * own icon_px on either axis). Plain integer division of (local - pad)
 * would mis-hit slot 0 for a negative local - pad (truncates toward
 * zero), so the leading-edge case needs its own check rather than
 * falling out of the division. Column-major indexing matches how
 * tray_paint() places icons (col = i / rows, row = i % rows): the first
 * `rows` icons fill column 0 top-to-bottom, the next `rows` column 1,
 * and so on. */
static int tray_hit_test(int local_x, int local_y, int icon_px, int slot, int pad, int rows, int n)
{
    if (slot <= 0 || local_x < pad || local_y < pad) {
        return -1;
    }
    int col = (local_x - pad) / slot;
    int y = local_y - tray_col_offset(n, rows, slot, col);
    if (y < pad) {
        return -1; /* above the centered remainder column */
    }
    int row = (y - pad) / slot;
    if (row < 0 || row >= rows) {
        return -1;
    }
    int within_col = (local_x - pad) - col * slot;
    int within_row = (y - pad) - row * slot;
    if (within_col >= icon_px || within_row >= icon_px) {
        return -1; /* in a gap, between two icons on either axis */
    }
    int idx = col * rows + row;
    if (idx < 0 || idx >= n) {
        return -1;
    }
    return idx;
}

static int tray_get_tooltip(PanelWidget *w, int local_x, char *buf, size_t bufsz, int *anchor_x, int *anchor_w,
                             int *out_closable, void **out_ctx)
{
    (void)out_closable;
    (void)out_ctx;
    int icon_px, slot, pad, rows;
    tray_layout(w, &icon_px, &slot, &pad, &rows);
    /* The real pointer y whenever it's known -- tray_hit_test() rejects
     * anything above the grid's own leading pad, so the old "just pass 0
     * unless rows > 1" shortcut made every single-row tray with a nonzero
     * icon_padding= (0 < pad) miss on every hover, and no tooltip ever
     * appeared no matter what the item's title said. The fallback for a
     * hover position we don't have has to sit *inside* a row band for the
     * same reason, so it's pad (row 0's top edge), not 0. */
    /* local_x is physical x; the pointer's physical y comes from the
     * hover state. Convert both into main/cross before hit-testing. */
    int phys_y;
    int have_y = panel_widget_hover_local_y(w, &phys_y);
    if (!have_y && (rows > 1 || tray_vertical(w))) {
        /* Multi-row: no way to tell which row without the pointer's
         * position. Vertical: local_x alone is the cross axis, the
         * main-axis position lives in the hover's y. */
        return 0;
    }
    int main_pos, cross_pos;
    tray_to_main_cross(w, local_x, have_y ? phys_y : pad, &main_pos, &cross_pos);
    if (!have_y) {
        cross_pos = pad; /* fallback sits inside row 0's band, see above */
    }
    int arrow_w = tray_arrow_w(slot);
    int idx = tray_hit_test(main_pos - arrow_w, cross_pos, icon_px, slot, pad, rows, tray_display_count(w));
    if (idx < 0) {
        return 0;
    }
    const char *title = sni_title(tray_display_item(w, idx));
    if (!title[0]) {
        return 0;
    }
    snprintf(buf, bufsz, "%s", title);
    *anchor_x = arrow_w + pad + (idx / rows) * slot;
    *anchor_w = icon_px;
    return 1;
}

/* Every SNI call here waits for the physical button to come up (at most
 * ~400 ms): an app popping its own menu while the button is still down has
 * it dismissed by the release, and xembedsniproxy (the bridge for XEmbed
 * icons -- GtkStatusIcon apps like stardict) answers Activate/ContextMenu
 * by faking an XTest click on the real icon, which is lost while the real
 * button is still held. */
static void tray_wait_button_release(int button)
{
    unsigned int mask_bit = button == Button3 ? Button3Mask : button == Button2 ? Button2Mask : Button1Mask;
    for (int i = 0; i < 80; i++) {
        Window r, c;
        int rx, ry, wx, wy;
        unsigned int mask;
        if (!XQueryPointer(g_dpy, DefaultRootWindow(g_dpy), &r, &c, &rx, &ry, &wx, &wy, &mask) ||
            !(mask & mask_bit)) {
            return;
        }
        usleep(5000);
    }
}

static int tray_on_button(PanelWidget *w, int button, int phys_x, int phys_y, int root_x, int root_y)
{
    int local_x, local_y; /* main/cross, as the grid logic speaks */
    tray_to_main_cross(w, phys_x, phys_y, &local_x, &local_y);
    int icon_px, slot, pad, rows;
    tray_layout(w, &icon_px, &slot, &pad, &rows);
    int arrow_w = tray_arrow_w(slot);
    if (arrow_w > 0 && local_x < arrow_w) {
        if (button == Button1) {
            TrayPriv *tp = w->priv;
            tp->expanded = !tp->expanded;
            tp->leave_since_ms = 0;
            w->next_tick_ms = now_ms(); /* fast tick watches for leaving */
            return 1;
        }
        return 0;
    }
    int idx = tray_hit_test(local_x - arrow_w, local_y, icon_px, slot, pad, rows, tray_display_count(w));
    if (idx < 0) {
        return 0;
    }
    int anchor_x = arrow_w + pad + (idx / rows) * slot;
    idx = tray_display_item(w, idx);
    switch (button) {
    case Button1:
        tray_wait_button_release(Button1);
        sni_activate(idx, root_x, root_y);
        return 1;
    case Button2:
        tray_wait_button_release(Button2);
        sni_secondary_activate(idx, root_x, root_y);
        return 1;
    case Button3:
        tray_wait_button_release(Button3);
        if (!sni_menu_open(idx, w->panel, w, anchor_x, icon_px)) {
            sni_context_menu(idx, root_x, root_y);
        }
        return 1;
    case Button4:
        sni_scroll(idx, 120, 0);
        return 1;
    case Button5:
        sni_scroll(idx, -120, 0);
        return 1;
    case 6:
        sni_scroll(idx, 120, 1);
        return 1;
    case 7:
        sni_scroll(idx, -120, 1);
        return 1;
    default:
        return 0;
    }
}

static int tray_key_item(PanelWidget *w, int i, int *x, int *len, int *y, int *thick)
{
    int icon_px, slot, pad, rows;
    tray_layout(w, &icon_px, &slot, &pad, &rows);
    int n = tray_display_count(w);
    if (i < 0 || i >= n) {
        return n;
    }
    *x = tray_arrow_w(slot) + pad + (i / rows) * slot; /* column-major, as tray_paint() */
    *y = pad + tray_col_offset(n, rows, slot, i / rows) + (i % rows) * slot;
    *len = icon_px;
    *thick = icon_px;
    return n;
}

const PanelWidgetOps tray_ops = {
    .type_name = "tray",
    .embeddable = 1,
    .priv_size = sizeof(TrayPriv),
    .init = tray_init,
    .paint = tray_paint,
    .measure = tray_measure,
    .on_button = tray_on_button,
    .on_tick = tray_on_tick,
    .get_tooltip = tray_get_tooltip,
    .key_item = tray_key_item,
    .handles_rotation = 1, /* icons upright, grid follows the bar */
};
