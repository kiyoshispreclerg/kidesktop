/*
 * notif widget - bell icon + unread-count badge over notifd.c's ring
 * buffer (see xispanel.h's NotifEntry API doc comment). Thin view only:
 * never stores anything of its own, just queries notifd_count()/
 * notifd_get()/notifd_unread_count() on demand.
 *
 * Left-click opens xisserve's notification-history page anchored to this
 * icon (see xisserve/PROTOCOL.md's --notifications); right-click opens
 * the same history inline as a normal panel_menu_open() popup -- the
 * widget-agnostic menu mechanism tasklist's context menu uses. The
 * inline list stays because it's the fallback that always works: it
 * needs no second process, and it's the only view available while
 * xisserve's own page doesn't exist yet. Either one marks every
 * currently-held notification read (clearing the badge), the same
 * "viewing the list dismisses the count" convention most desktop
 * notification centers use -- there's no per-item read/unread affordance
 * in the menu itself.
 *
 * cmd= (default "xisserve") picks the binary opened on left click, same
 * option name the xisserve and clock widgets use.
 *
 * corner= (bottom-right (default), bottom-left, bottom-center, top-right,
 * top-left, top-center, center-left, center-right) and timeout=<ms>
 * (default 5000) don't affect this widget's own layout at all -- both
 * are forwarded straight to the single global toast stack
 * (toast_set_corner()/notifd_set_default_expire_ms() in xispanel.h),
 * since only one stack of toast popups exists regardless of how many
 * `notif` widgets/panels are configured. The last `notif` widget to
 * init() (or reload) wins if more than one sets either. timeout= only
 * changes what a sender that didn't request its own expire_timeout gets
 * -- see notifd_set_default_expire_ms()'s doc comment.
 *
 * The toast stack is also confined to *this* widget's own panel's
 * output (toast_set_output_rect(), see xispanel.h) -- never the whole
 * multi-monitor screen -- minus every dock bar on it and any open
 * container popup (panel_free_area()), and painted in this panel's own bg/fg theme
 * colors (toast_set_colors()), so toasts visually match the panel that
 * owns the bell icon rather than using a hardcoded look.
 */
#include "../xispanel.h"

#include <X11/Xlib.h>

#include <stdio.h>
#include <string.h>

#define NOTIF_MENU_MAX 64

typedef struct {
    unsigned int last_shown_count; /* just to know when to re-dirty, see on_tick */
    int last_jobs;                 /* jobs_progress() last painted, same purpose */
    char cmd[192];                 /* xisserve binary opened on left click */
} NotifPriv;

static ToastCorner parse_corner(const char *s)
{
    if (!strcmp(s, "bottom-left") || !strcmp(s, "bl")) {
        return TOAST_CORNER_BOTTOM_LEFT;
    }
    if (!strcmp(s, "bottom-center") || !strcmp(s, "bc")) {
        return TOAST_CORNER_BOTTOM_CENTER;
    }
    if (!strcmp(s, "top-right") || !strcmp(s, "tr")) {
        return TOAST_CORNER_TOP_RIGHT;
    }
    if (!strcmp(s, "top-left") || !strcmp(s, "tl")) {
        return TOAST_CORNER_TOP_LEFT;
    }
    if (!strcmp(s, "top-center") || !strcmp(s, "tc")) {
        return TOAST_CORNER_TOP_CENTER;
    }
    if (!strcmp(s, "center-left") || !strcmp(s, "cl")) {
        return TOAST_CORNER_CENTER_LEFT;
    }
    if (!strcmp(s, "center-right") || !strcmp(s, "cr")) {
        return TOAST_CORNER_CENTER_RIGHT;
    }
    return TOAST_CORNER_BOTTOM_RIGHT;
}

static int notif_init(PanelWidget *w)
{
    NotifPriv *np = w->priv;
    char buf[32];
    if (!kv_get(w->config_kv, "cmd", np->cmd, sizeof(np->cmd)) || !np->cmd[0]) {
        snprintf(np->cmd, sizeof(np->cmd), "xisserve");
    }
    if (kv_get(w->config_kv, "corner", buf, sizeof(buf))) {
        toast_set_corner(parse_corner(buf));
    }
    /* ms a toast stays on screen when its sender didn't request its own
     * expire_timeout (the common case) -- see notifd_set_default_expire_
     * ms()'s doc comment. */
    int timeout_ms = kv_get_int(w->config_kv, "timeout", 0);
    if (timeout_ms > 0) {
        notifd_set_default_expire_ms(timeout_ms);
    }

    /* Deliberately NOT syncing output rect/colors here: init() runs from
     * load_config(), which calls a WIDGET line's init() the moment it's
     * parsed -- *before* any THEME line for this panel (conventionally
     * listed after its WIDGET lines) has been applied, and before
     * panel_activate() has resolved out_x/out_y/out_w/out_h/thickness at
     * all (that only happens afterward, once every PANEL/WIDGET/THEME
     * line has been read -- see reload_all_panels()). Reading the
     * panel's bg/fg colors or out_x/out_y/out_w/out_h this early would
     * capture stale pre-THEME/pre-geometry values. See notif_on_tick(). */
    w->next_tick_ms = now_ms();
    return 0;
}

/* Average percent of the running jobs that report one; -1 if none does. */
static int jobs_progress(void)
{
    int sum = 0, n = 0;
    for (int i = 0; i < jobviewd_count(); i++) {
        const JobEntry *e = jobviewd_get(i);
        if (e && e->percent >= 0) {
            sum += e->percent;
            n++;
        }
    }
    return n ? sum / n : -1;
}

static int notif_on_tick(PanelWidget *w, uint64_t now)
{
    NotifPriv *np = w->priv;
    w->next_tick_ms = now + 1000;

    /* Where output rect/colors actually get synced to toast.c (see
     * notif_init()'s doc comment for why not there) -- cheap to just
     * always re-sync rather than trying to hook "geometry/theme just
     * became final": both setters are no-ops when nothing changed, and
     * this also keeps toasts in sync within a second of a later RELOAD
     * changing the panel's theme or a monitor being reconfigured. This
     * affects the *toasts*, not this widget's own paint, so it doesn't
     * by itself warrant a panel repaint. */
    Panel *p = w->panel;
    int ox, oy, ow, oh;
    panel_free_area(p, &ox, &oy, &ow, &oh);
    toast_set_output_rect(ox, oy, ow, oh);
    toast_set_wm_gap(panel_read_wm_gap(p));
    toast_avoid_refresh();
    toast_set_colors(p->bg_r, p->bg_g, p->bg_b, p->bg_a, p->fg_r, p->fg_g, p->fg_b, p->fg_a);
    toast_set_bg_image(p->bg_image_surface, p->bg_slice_l, p->bg_slice_t, p->bg_slice_r, p->bg_slice_b);
    toast_set_skin(&p->menu_skin);
    toast_set_text_panel(p);
    toast_set_padding_extra(p->tooltip_toast_padding_extra);
    toast_set_border_radius(p->border_radius);

    /* The one thing this widget draws that changes on its own (a new
     * Notify() arriving, or a toast/menu marking one read) is the unread
     * badge -- repaint only when that count changes. */
    unsigned int unread = (unsigned int)notifd_unread_count();
    int jobs = jobviewd_count() ? jobviewd_count() * 1000 + jobs_progress() : -1;
    if (unread == np->last_shown_count && jobs == np->last_jobs) {
        return 0;
    }
    np->last_shown_count = unread;
    np->last_jobs = jobs;
    return 1;
}

static void notif_measure(PanelWidget *w, int cross_axis, int *out_len, int *out_min_len)
{
    (void)cross_axis;
    int icon_px = icon_size_for(w->thickness, 0);
    *out_len = icon_px;
    *out_min_len = icon_px;
}

/* Simple hand-drawn bell (no themed icon lookup -- there's no reliable
 * cross-theme "notification" icon name the way tray/launcher icons have a
 * real freedesktop icon-theme grid to resolve against) -- a body arc plus
 * a small clapper, filled with the panel's fg color. */
static void draw_bell(cairo_t *cr, double x, double y, double size, double r, double g, double b)
{
    double cx = x + size / 2.0;
    double top = y + size * 0.14;
    double body_r = size * 0.32;
    double body_cy = top + body_r;

    cairo_save(cr);
    cairo_set_source_rgba(cr, r, g, b, 0.92);
    cairo_move_to(cr, cx - body_r, body_cy);
    cairo_arc(cr, cx, body_cy, body_r, 3.14159265, 0);
    cairo_line_to(cr, cx + body_r * 1.15, body_cy + size * 0.22);
    cairo_line_to(cr, cx - body_r * 1.15, body_cy + size * 0.22);
    cairo_close_path(cr);
    cairo_fill(cr);

    double clapper_cy = body_cy + size * 0.22 + size * 0.08;
    cairo_arc(cr, cx, clapper_cy, size * 0.06, 0, 2 * 3.14159265);
    cairo_fill(cr);
    cairo_restore(cr);
}

/* Centered over the bell; *out_r gets the radius a ring needs to enclose it. */
static void draw_badge(cairo_t *cr, double icon_x, double icon_y, double icon_px, int count, double *out_r)
{
    char label[8];
    if (count > 99) {
        snprintf(label, sizeof(label), "99+");
    } else {
        snprintf(label, sizeof(label), "%d", count);
    }
    double fs = icon_px * 0.32;
    double tw = 0;
    pango_text_extents_ellipsized(cr, label, fs, 0, &tw, NULL);
    double pad = icon_px * 0.14;
    double bw = tw + pad * 2;
    double bh = fs + pad * 1.2;
    if (bw < bh) {
        bw = bh; /* keep single-digit counts circular, not a thin pill */
    }
    double bx = icon_x + (icon_px - bw) / 2.0;
    double by = icon_y + (icon_px - bh) / 2.0;
    if (out_r) {
        *out_r = (bw > bh ? bw : bh) / 2.0;
    }

    cairo_save(cr);
    cairo_set_source_rgba(cr, 0.85, 0.15, 0.15, 0.95);
    double radius = bh / 2.0;
    cairo_new_sub_path(cr);
    cairo_arc(cr, bx + radius, by + radius, radius, 3.14159265 * 0.5, 3.14159265 * 1.5);
    cairo_arc(cr, bx + bw - radius, by + radius, radius, -3.14159265 * 0.5, 3.14159265 * 0.5);
    cairo_close_path(cr);
    cairo_fill(cr);

    cairo_set_source_rgb(cr, 1, 1, 1);
    pango_show_text_boxed(cr, bx + (bw - tw) / 2.0, by, bh, bw, fs, label, NULL, NULL);
    cairo_restore(cr);
}

/* Something is running (jobviewd.c): a ring around the centered count
 * badge (inner_r = the badge's radius), filled as far as the jobs'
 * average progress, so a closed job toast still leaves a trace of where
 * to look. */
static void draw_jobs_ring(cairo_t *cr, double icon_x, double icon_y, double icon_px, double inner_r, double r, double g, double b)
{
    int pct = jobs_progress();
    double lw = icon_px * 0.07;
    double rad = inner_r + lw * 0.9;
    double cx = icon_x + icon_px / 2.0, cy = icon_y + icon_px / 2.0;
    cairo_save(cr);
    cairo_set_line_width(cr, lw);
    cairo_set_source_rgba(cr, r, g, b, 0.3);
    cairo_arc(cr, cx, cy, rad, 0, 2 * 3.14159265);
    cairo_stroke(cr);
    cairo_set_source_rgba(cr, 0.2, 0.6, 1.0, 0.95);
    double end = pct >= 0 ? pct / 100.0 : 0.25; /* unknown progress: a fixed quarter */
    cairo_arc(cr, cx, cy, rad, -3.14159265 / 2, -3.14159265 / 2 + end * 2 * 3.14159265);
    cairo_stroke(cr);
    cairo_restore(cr);
}

static void notif_paint(PanelWidget *w, cairo_t *cr)
{
    int ox, oy, owidth, oheight;
    widget_get_rect(w, &ox, &oy, &owidth, &oheight);
    widget_paint_hover_bg(w, cr);

    int icon_px = icon_size_for(w->thickness, 0);
    /* Centered in the physical rect (handles_rotation): on a vertical
     * panel the slot is thickness wide x icon_px tall. */
    double icon_x = ox + (owidth - icon_px) / 2.0;
    double icon_y = oy + (oheight - icon_px) / 2.0;
    Panel *p = w->panel;
    /* icons/bell.png from the theme, if it has one -- icons/bell-unread
     * .png swaps in while something is unread, for themes that prefer a
     * different glyph over (or in addition to) the count badge below.
     * Missing either name just draws the vector bell as always. */
    int unread_now = notifd_unread_count();
    cairo_surface_t *themed = unread_now > 0 ? panel_theme_icon(p, "bell-unread", icon_px) : NULL;
    if (!themed) {
        themed = panel_theme_icon(p, "bell", icon_px);
    }
    if (themed) {
        xis_icon_draw_scaled(cr, themed, icon_x, icon_y, icon_px);
    } else {
        draw_bell(cr, icon_x, icon_y, icon_px, p->fg_r, p->fg_g, p->fg_b);
    }

    int unread = notifd_unread_count();
    double badge_r = icon_px * 0.2;
    if (unread > 0) {
        draw_badge(cr, icon_x, icon_y, icon_px, unread, &badge_r);
    }
    if (jobviewd_count() > 0) {
        draw_jobs_ring(cr, icon_x, icon_y, icon_px, badge_r, p->fg_r, p->fg_g, p->fg_b);
    }
}

/* Every currently-held notification's summary (falling back to its
 * app_name if empty) as one flat MenuItem list, newest first -- there's
 * no natural nesting to a notification history the way a folder or
 * DBusmenu tree has, so panel_menu_open() (not the _tree variant) is all
 * this needs. */
static void notif_menu_select(Panel *panel, PanelWidget *widget, void *ctx, int index)
{
    (void)panel;
    (void)widget;
    (void)ctx;
    (void)index;
    /* Nothing to do on selection -- there's no per-item action (no
     * "activate"/"close" affordance for a past notification), viewing the
     * list already marked everything read on open. A click just closes
     * the menu, same as clicking any other disabled-feeling info list. */
}

/* "X notificações não lidas" / "Sem notificações não lidas" -- the same
 * count the badge already draws, spelled out for anyone who can't quite
 * read a small red digit at a glance. No click behavior of its own (both
 * left- and right-click already work identically regardless of hover) --
 * *out_closable is left at its default 0. */
static int notif_get_tooltip(PanelWidget *w, int local_x, char *buf, size_t bufsz, int *anchor_x, int *anchor_w,
                              int *out_closable, void **out_ctx)
{
    (void)w;
    (void)local_x;
    (void)out_closable;
    (void)out_ctx;
    int unread = notifd_unread_count();
    if (unread == 0) {
        snprintf(buf, bufsz, _("Sem notifica\xc3\xa7\xc3\xb5""es n\xc3\xa3o lidas"));
    } else if (unread == 1) {
        snprintf(buf, bufsz, _("1 notifica\xc3\xa7\xc3\xa3o n\xc3\xa3o lida"));
    } else {
        snprintf(buf, bufsz, _("%d notifica\xc3\xa7\xc3\xb5""es n\xc3\xa3o lidas"), unread);
    }
    int jobs = jobviewd_count();
    if (jobs > 0) {
        size_t o = strlen(buf);
        snprintf(buf + o, bufsz - o, "\n");
        o = strlen(buf);
        if (jobs == 1) {
            snprintf(buf + o, bufsz - o, _("1 opera\xc3\xa7\xc3\xa3o em andamento"));
        } else {
            snprintf(buf + o, bufsz - o, _("%d opera\xc3\xa7\xc3\xb5""es em andamento"), jobs);
        }
    }
    *anchor_x = 0;
    *anchor_w = w->len;
    return 1;
}

static int notif_on_button(PanelWidget *w, int button, int local_x, int local_y, int root_x, int root_y)
{
    (void)local_x;
    (void)local_y;
    (void)root_x;
    (void)root_y;
    NotifPriv *np = w->priv;
    if (button == Button1) {
        /* Opening the history counts as reading it, exactly like the
         * inline list below -- the badge clears either way. */
        for (int i = notifd_count() - 1; i >= 0; i--) {
            const NotifEntry *e = notifd_get(i);
            if (e) {
                notifd_mark_read(e->id);
            }
        }
        xisserve_spawn_for_widget(w, np->cmd, "--notifications");
        w->panel->dirty = 1;
        return 1;
    }
    if (button != Button3) {
        return 0;
    }

    int n = notifd_count();
    MenuItem items[NOTIF_MENU_MAX];
    memset(items, 0, sizeof(items));
    int nitems = 0;
    if (n == 0) {
        snprintf(items[0].label, sizeof(items[0].label), _("Sem notifica\xc3\xa7\xc3\xb5""es"));
        items[0].enabled = 0;
        items[0].is_separator = 0;
        nitems = 1;
    } else {
        for (int i = n - 1; i >= 0 && nitems < NOTIF_MENU_MAX; i--) {
            const NotifEntry *e = notifd_get(i);
            if (!e) {
                continue;
            }
            const char *text = e->summary[0] ? e->summary : e->app_name;
            if (e->app_name[0] && e->summary[0]) {
                xis_fmt_trunc(items[nitems].label, sizeof(items[nitems].label), "%s: %s", e->app_name, e->summary);
            } else {
                xis_strlcpy(items[nitems].label, text, sizeof(items[nitems].label));
            }
            items[nitems].enabled = 0; /* informational only, see notif_menu_select() */
            items[nitems].is_separator = 0;
            nitems++;
            notifd_mark_read(e->id);
        }
    }

    panel_menu_open(w->panel, w, 0, w->len, items, nitems, NULL, notif_menu_select);
    w->panel->dirty = 1;
    return 1;
}

static int notif_is_urgent(PanelWidget *w)
{
    (void)w;
    /* unread notifications, or a task with progress running (a file copy...) */
    return notifd_unread_count() > 0 || jobviewd_count() > 0;
}

const PanelWidgetOps notif_ops = {
    .type_name = "notif",
    .handles_rotation = 1,
    .embeddable = 1,
    .priv_size = sizeof(NotifPriv),
    .init = notif_init,
    .paint = notif_paint,
    .measure = notif_measure,
    .on_button = notif_on_button,
    .on_tick = notif_on_tick,
    .get_tooltip = notif_get_tooltip,
    .is_urgent = notif_is_urgent,
};
