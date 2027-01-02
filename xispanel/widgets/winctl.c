/*
 * winctl widget - shows the active window's icon + title, plus a
 * configurable set of window-control buttons (minimize/maximize/close),
 * similar in spirit to KDE's "Active Window Control" plasmoid.
 *
 * Everything about which buttons appear, in what order, on which side of
 * the icon/title, and whether they're only shown while the active window
 * is maximized (vs. always) is a config key on the WIDGET line -- same
 * "hand-edit the .conf and RELOAD" mechanism every other widget's options
 * already go through, see PROTOCOL.md.
 *
 * Also: right-click anywhere on the widget (icon, title, or a button slot
 * -- unlike the button slots' own left-click actions, this doesn't care
 * where exactly) opens a context menu with the common window actions
 * (minimize/restore, maximize/restore, toggle sticky, close), and
 * double-clicking the icon/title area toggles maximize -- both mirror
 * what a real titlebar/taskbar button already offers elsewhere in
 * KiDesktop, just reachable here too without needing `buttons=` to list
 * every action as its own always-visible button.
 */
#include "../xispanel.h"
#include "../../shared/xis_double_click.h"

#include <X11/Xlib.h>

#include <math.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define WINCTL_MAX_BUTTONS 3

/* Column indices into a theme's btns.png grid -- fixed order shared with
 * kiwm (kiwm/wm.h's BTNCOL_*), so one theme folder's btns.png/btns.slice
 * draws both kiwm's titlebar buttons and this widget's. winctl only ever
 * uses the first four columns; the rest (shade, keep_above,
 * keep_all_desktops) are kiwm-only window states this widget has no
 * button for. */
enum { BTNCOL_CLOSE = 0, BTNCOL_MAXIMIZE = 1, BTNCOL_RESTORE = 2, BTNCOL_MINIMIZE = 3 };

/* Maps one of winctl's own button letters (see WinctlPriv::buttons) to its
 * btns.png column -- 'a' (maximize) is BTNCOL_RESTORE once the window is
 * already maximized, same "restore takes maximize's slot" convention
 * kiwm's own decoration.c uses. -1 for an unknown letter (shouldn't
 * happen, parse_buttons() already rejects anything else). */
static int btn_theme_column(char c, int maximized)
{
    switch (c) {
    case 'x':
        return BTNCOL_CLOSE;
    case 'a':
        return maximized ? BTNCOL_RESTORE : BTNCOL_MAXIMIZE;
    case 'i':
        return BTNCOL_MINIMIZE;
    default:
        return -1;
    }
}

enum winctl_fallback {
    FALLBACK_NONE = 0,
    FALLBACK_CLOCK,
    FALLBACK_USERNAME,
    FALLBACK_OS,
    FALLBACK_OS_VERSION,
    FALLBACK_TEXT,
};

typedef struct {
    char buttons[WINCTL_MAX_BUTTONS]; /* 'i'=minimize, 'a'=maximize, 'x'=close */
    int n_buttons;
    int show_always; /* 0 = only while the active window is maximized, 1 = always */
    int side_start;  /* 1 = buttons before the icon/title, 0 = after (default) */
    int same_desktop_only; /* 1 = only show controls while the active window is on this panel's desktop */
    int same_output_only;  /* 1 = only show controls while the active window is on this panel's output */
    /* collapse_buttons=yes: only the *last* configured button (whatever
     * buttons= ends with -- close, by the default order) draws/hit-tests
     * while the pointer isn't over the widget at all; every button slot
     * still reserves its space either way (see winctl_layout()), so
     * hovering in doesn't reflow anything else in the panel -- the other
     * buttons just fade in over already-reserved space. See
     * winctl_button_slot_active(). */
    int collapse_buttons;
    int fixed_width;     /* width= in raw pixels; 0 if unset or width= was a percentage instead */
    int fixed_width_pct; /* width= as "NN%"; 0 if unset or width= was raw pixels instead. Re-resolved
                           * against the panel's current main-axis length on every measure() call (not
                           * cached in pixels), so it tracks RandR/output geometry changes automatically. */

    /* What to show instead of icon+title+buttons when there's no
     * applicable active window -- only relevant when width=/width=NN% is
     * set (fixed_width/fixed_width_pct > 0), since otherwise the widget
     * just collapses to zero width as before. FALLBACK_CLOCK's text is
     * computed fresh every paint(); the rest are resolved once at init()
     * into fallback_static since they can't change at runtime. */
    enum winctl_fallback fallback;
    char fallback_format[32]; /* strftime format, FALLBACK_CLOCK only */
    char fallback_static[128];

    Window active_win;
    int active_applies; /* active_win != None, isn't a desktop/dock/skip-taskbar window, and passes
                          * same_desktop_only/same_output_only */
    char title[128];
    int minimized, maximized;
    cairo_surface_t *icon;
    /* 1 once a .desktop-entry icon fallback lookup has been attempted for
     * active_win -- reset alongside `icon` whenever active_win changes
     * (see winctl_on_tick()). Without this, a window whose icon never
     * resolves (no matching .desktop file) would get its directory scan
     * repeated every ~2s/property-event for as long as it stays active,
     * same concern tasklist.c's own icon_lookup_tried avoids. */
    int icon_lookup_tried;

    /* Recomputed by winctl_layout() from the widget's actual allotted
     * w->len every paint/on_button call, same pattern as tasklist's
     * vis_x/vis_w -- keeps drawing and hit-testing from ever disagreeing. */
    int n_visible_buttons;
    int btn_pos[WINCTL_MAX_BUTTONS]; /* main-axis physical position of slot i */
    int btn_w[WINCTL_MAX_BUTTONS];
    /* btn_pos[i]/btn_w[i] describe visual slot i; btn_orig_idx[i] is which
     * entry of `buttons` (and so which action/icon) that slot draws --
     * only ever different from the identity mapping when collapse_buttons
     * folds some entries away (see winctl_layout()). */
    int btn_orig_idx[WINCTL_MAX_BUTTONS];

    /* Last Button1 timestamp on the icon/title area (not a button slot) --
     * a second click within xis_double_click_ms() toggles maximize. Reset to
     * 0 right after firing so a third click doesn't immediately retrigger
     * as "double" against the second. */
    uint64_t last_title_click_ms;
} WinctlPriv;

static int winctl_vertical(const PanelWidget *w)
{
    return w->panel->edge == EDGE_LEFT || w->panel->edge == EDGE_RIGHT;
}

/* The button glyphs and the app icon always draw upright; only the
 * title text turns, by rotate_hint. That only fits when the rotated
 * text runs along the panel's main axis -- rotate 0/180 on a
 * horizontal bar, 90/270 on a vertical one (same rule as launcher).
 * In the other combinations the title would run across the thickness
 * and overflow it, so the widget is icon+buttons there. */
static int winctl_shows_title(const PanelWidget *w)
{
    const WinctlPriv *wp = w->priv;
    if (!wp->title[0]) {
        return 0;
    }
    int sideways = w->rotate_hint == 90 || w->rotate_hint == 270;
    return winctl_vertical(w) == sideways;
}

/* Reading direction against the physical main axis: rotate=180 on a
 * horizontal bar (text reads right to left) and rotate=270 on a
 * vertical one (bottom to top). side=start/end and the button order
 * follow the reading direction, so both flip there -- close stays at
 * the reading-final end of its group, as it sits at the right on a
 * plain horizontal bar. Combinations where the title is hidden keep
 * the plain main-axis order. */
static int winctl_reversed(const PanelWidget *w)
{
    return winctl_vertical(w) ? w->rotate_hint == 270 : w->rotate_hint == 180;
}

/* Physical local coordinates arrive x-right/y-down (handles_rotation);
 * button slots live on the main axis. */
static int winctl_main_pos(const PanelWidget *w, int local_x, int local_y)
{
    return winctl_vertical(w) ? local_y : local_x;
}

static int winctl_hover_main_pos(PanelWidget *w, int *out_pos)
{
    int lx, ly;
    if (!panel_widget_hover_local_x(w, &lx) || !panel_widget_hover_local_y(w, &ly)) {
        return 0;
    }
    if (out_pos) {
        *out_pos = winctl_main_pos(w, lx, ly);
    }
    return 1;
}


static void parse_buttons(const char *kvline, char *out, int *out_n)
{
    char buf[32];
    if (!kv_get(kvline, "buttons", buf, sizeof(buf))) {
        snprintf(buf, sizeof(buf), "min,max,close");
    }
    int n = 0;
    char *save = NULL;
    char *tok = strtok_r(buf, ",", &save);
    while (tok && n < WINCTL_MAX_BUTTONS) {
        if (!strcmp(tok, "min")) {
            out[n++] = 'i';
        } else if (!strcmp(tok, "max")) {
            out[n++] = 'a';
        } else if (!strcmp(tok, "close")) {
            out[n++] = 'x';
        } else {
            fprintf(stderr, "xispanel: winctl: unknown button '%s', ignoring\n", tok);
        }
        tok = strtok_r(NULL, ",", &save);
    }
    *out_n = n;
}

/* Strips one matching pair of surrounding double quotes, if present --
 * /etc/os-release values are usually (not always) quoted. */
static void strip_quotes(const char *in, char *out, size_t outsz)
{
    size_t len = strlen(in);
    if (len >= 2 && in[0] == '"' && in[len - 1] == '"') {
        in++;
        len -= 2;
    }
    if (len >= outsz) {
        len = outsz - 1;
    }
    memcpy(out, in, len);
    out[len] = 0;
}

/* FALLBACK_OS uses NAME= (e.g. "Ubuntu"); FALLBACK_OS_VERSION uses
 * PRETTY_NAME= instead (e.g. "Ubuntu 22.04.3 LTS"), which already
 * includes the version -- no need to separately read VERSION= and
 * concatenate it. "Linux" if the file is missing or has neither key. */
static void read_os_release(int with_version, char *out, size_t outsz)
{
    snprintf(out, outsz, "Linux");
    FILE *f = fopen("/etc/os-release", "r");
    if (!f) {
        return;
    }
    char line[256];
    char name[128] = "";
    char pretty[128] = "";
    while (fgets(line, sizeof(line), f)) {
        size_t len = strlen(line);
        while (len && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = 0;
        }
        if (!strncmp(line, "NAME=", 5)) {
            strip_quotes(line + 5, name, sizeof(name));
        } else if (!strncmp(line, "PRETTY_NAME=", 12)) {
            strip_quotes(line + 12, pretty, sizeof(pretty));
        }
    }
    fclose(f);
    const char *src = with_version ? (pretty[0] ? pretty : name) : (name[0] ? name : pretty);
    if (src[0]) {
        snprintf(out, outsz, "%s", src);
    }
}

/* Fills `out` with whatever winctl should show in place of icon+title
 * when there's no applicable active window. FALLBACK_CLOCK is the only
 * mode computed here rather than cached in fallback_static at init(),
 * since it has to change every call. */
static void winctl_fallback_text(WinctlPriv *wp, char *out, size_t outsz)
{
    if (wp->fallback == FALLBACK_CLOCK) {
        time_t t = time(NULL);
        struct tm tmv;
        localtime_r(&t, &tmv);
        if (strftime(out, outsz, wp->fallback_format, &tmv) == 0) {
            out[0] = 0;
        }
        return;
    }
    snprintf(out, outsz, "%s", wp->fallback_static);
}

static int winctl_init(PanelWidget *w)
{
    WinctlPriv *wp = w->priv;
    parse_buttons(w->config_kv, wp->buttons, &wp->n_buttons);

    char buf[16];
    wp->show_always = kv_get(w->config_kv, "show", buf, sizeof(buf)) && strcmp(buf, "always") == 0;
    wp->side_start = kv_get(w->config_kv, "side", buf, sizeof(buf)) && strcmp(buf, "start") == 0;
    wp->same_desktop_only = kv_get(w->config_kv, "same_desktop", buf, sizeof(buf)) && strcmp(buf, "yes") == 0;
    wp->same_output_only = kv_get(w->config_kv, "same_output", buf, sizeof(buf)) && strcmp(buf, "yes") == 0;
    wp->collapse_buttons = kv_get(w->config_kv, "collapse_buttons", buf, sizeof(buf)) && strcmp(buf, "yes") == 0;

    char width_buf[16];
    if (kv_get(w->config_kv, "width", width_buf, sizeof(width_buf)) && width_buf[0]) {
        size_t wlen = strlen(width_buf);
        if (width_buf[wlen - 1] == '%') {
            width_buf[wlen - 1] = 0;
            int pct = atoi(width_buf);
            wp->fixed_width_pct = pct < 1 ? 1 : (pct > 100 ? 100 : pct);
        } else {
            wp->fixed_width = atoi(width_buf);
        }
    }

    char fallback_buf[16];
    if (kv_get(w->config_kv, "fallback", fallback_buf, sizeof(fallback_buf))) {
        if (!strcmp(fallback_buf, "clock")) {
            wp->fallback = FALLBACK_CLOCK;
        } else if (!strcmp(fallback_buf, "username")) {
            wp->fallback = FALLBACK_USERNAME;
        } else if (!strcmp(fallback_buf, "os")) {
            wp->fallback = FALLBACK_OS;
        } else if (!strcmp(fallback_buf, "os_version")) {
            wp->fallback = FALLBACK_OS_VERSION;
        } else if (!strcmp(fallback_buf, "text")) {
            wp->fallback = FALLBACK_TEXT;
        } else {
            fprintf(stderr, "xispanel: winctl: unknown fallback '%s', ignoring\n", fallback_buf);
        }
    }
    if (!kv_get(w->config_kv, "fallback_format", wp->fallback_format, sizeof(wp->fallback_format)) ||
        !wp->fallback_format[0]) {
        snprintf(wp->fallback_format, sizeof(wp->fallback_format), "%%H:%%M");
    }
    switch (wp->fallback) {
    case FALLBACK_USERNAME: {
        const char *u = getenv("USER");
        if (!u || !u[0]) {
            struct passwd *pw = getpwuid(getuid());
            u = pw ? pw->pw_name : "?";
        }
        snprintf(wp->fallback_static, sizeof(wp->fallback_static), "%s", u);
        break;
    }
    case FALLBACK_OS:
        read_os_release(0, wp->fallback_static, sizeof(wp->fallback_static));
        break;
    case FALLBACK_OS_VERSION:
        read_os_release(1, wp->fallback_static, sizeof(wp->fallback_static));
        break;
    case FALLBACK_TEXT:
        kv_get(w->config_kv, "fallback_text", wp->fallback_static, sizeof(wp->fallback_static));
        break;
    default:
        break;
    }

    wp->active_win = None;
    w->next_tick_ms = now_ms();
    return 0;
}

static void winctl_destroy(PanelWidget *w)
{
    WinctlPriv *wp = w->priv;
    if (wp->icon) {
        cairo_surface_destroy(wp->icon);
    }
}

static int winctl_on_tick(PanelWidget *w, uint64_t now)
{
    WinctlPriv *wp = w->priv;
    /* Slow fallback only: active-window / title / max-min-state changes now
     * arrive as PropertyNotify events that re-poll this widget immediately
     * (see ewmh_watch_init() and the PropertyNotify handler in xispanel.c),
     * so this periodic tick just backstops anything the event path might
     * miss rather than being the primary refresh. */
    w->next_tick_ms = now + 5000;

    /* Snapshot everything winctl_paint() draws, so this tick only asks
     * for a repaint when one of them actually changed (the active window
     * usually isn't changing 3x/sec while the user works in it). */
    int o_applies = wp->active_applies, o_min = wp->minimized, o_max = wp->maximized;
    char o_title[sizeof(wp->title)];
    snprintf(o_title, sizeof(o_title), "%s", wp->title);
    cairo_surface_t *o_icon = wp->icon;

    /* The active window *for this panel's output*, not whatever
     * _NET_ACTIVE_WINDOW says globally -- which under kiwm can be a window
     * on the other monitor, or on a desktop this output isn't showing.
     * The same call hands back that output's index and the desktop it is
     * currently on, which is what the same_desktop filter below needs:
     * tasklist has been doing exactly this (see its on_tick). */
    int kiwm_output_idx = -1;
    int current_desktop = -1;
    Window active = ewmh_resolve_active_for_output(w->panel->output,
                                                   &kiwm_output_idx, &current_desktop);
    if (active != wp->active_win) {
        if (wp->icon) {
            cairo_surface_destroy(wp->icon);
            wp->icon = NULL;
        }
        wp->icon_lookup_tried = 0;
        wp->active_win = active;
    }

    /* _NET_ACTIVE_WINDOW can briefly point at a desktop/dock/skip-taskbar
     * window (e.g. clicking the desktop itself, or another panel) --
     * tasklist already excludes these from its own list, winctl should
     * likewise never show controls for one. */
    int applies = active != None && !ewmh_skip_taskbar(active);
    if (applies && wp->same_desktop_only) {
        /* Under kiwm, `current_desktop` is *this output's* desktop and the
         * window's own must be read in the same terms -- a desktop number
         * belongs to an output there (kiwm/PROTOCOL.md), so comparing a
         * window's _NET_WM_DESKTOP against the global _NET_CURRENT_DESKTOP
         * compares two different numbering systems. It happens to agree on
         * the primary output and disagrees on every other one: with the
         * two monitors showing different desktops, every window on the
         * second panel failed this test and winctl showed nothing at all.
         *
         * Off kiwm, kiwm_output_idx is -1 and the global property is the
         * only answer there is, which is the right one there. */
        if (kiwm_output_idx < 0) {
            current_desktop = ewmh_get_current_desktop();
        }

        int win_desktop = ewmh_get_desktop(active);
        int wrong_output = kiwm_output_idx >= 0 &&
                            ewmh_kiwm_get_wm_output(active) != kiwm_output_idx;

        if (wrong_output ||
            (current_desktop >= 0 && win_desktop >= 0 && win_desktop != current_desktop)) {
            applies = 0;
        }
    }
    if (applies && wp->same_output_only &&
        !ewmh_window_on_output(active, kiwm_output_idx, w->panel->out_x, w->panel->out_y,
                               w->panel->out_w, w->panel->out_h)) {
        applies = 0;
    }
    wp->active_applies = applies;

    if (applies) {
        ewmh_get_title(active, wp->title, sizeof(wp->title));
        ewmh_get_state_flags(active, &wp->minimized, &wp->maximized);
        int icon_px = w->thickness > 8 ? w->thickness - 8 : 16;
        if (!wp->icon) {
            wp->icon = ewmh_get_icon_surface(active, icon_fetch_size_for(icon_px));
        }
        if (!wp->icon && !wp->icon_lookup_tried) {
            /* _NET_WM_ICON didn't supply one -- fall back to the same
             * .desktop-entry lookup tasklist.c uses (see its on_tick doc
             * comment for the apps this covers). */
            wp->icon_lookup_tried = 1;
            char wm_class[64], icon_name[256] = "";
            ewmh_get_class(active, wm_class, sizeof(wm_class));
            if (wm_class[0] &&
                desktop_entry_find_by_wm_class(wm_class, NULL, 0, NULL, 0, icon_name, sizeof(icon_name), NULL, 0) &&
                icon_name[0]) {
                wp->icon = xis_icon_resolve_theme(icon_name, icon_fetch_size_for(icon_px), g_icon_theme);
            }
        }
    } else {
        wp->title[0] = 0;
        wp->minimized = 0;
        wp->maximized = 0;
    }

    return o_applies != wp->active_applies || o_min != wp->minimized || o_max != wp->maximized ||
           o_icon != wp->icon || strcmp(o_title, wp->title) != 0;
}

static void winctl_measure(PanelWidget *w, int cross_axis, int *out_len, int *out_min_len)
{
    WinctlPriv *wp = w->priv;
    Panel *p = w->panel;

    int fixed = wp->fixed_width;
    if (wp->fixed_width_pct > 0) {
        /* Resolved fresh every measure() (not cached) against the panel's
         * full (pct=) length, so a RandR/output geometry change keeps the
         * percentage accurate. Not p->w: on a min_pct= bar that is the
         * autosized length, which this very width feeds back into -- the
         * bar and the tasklist's wide/icon choice then flip-flopped. */
        int main_axis_len = panel_full_len(p);
        fixed = (main_axis_len * wp->fixed_width_pct) / 100;
    }

    if (!wp->active_applies) {
        /* No active window to show -- keep reserving the configured
         * width (winctl_paint() renders `fallback` into it instead of
         * icon+title+buttons) rather than collapsing to zero, so nothing
         * else in the panel shifts just because focus moved to a window
         * this instance doesn't apply to. Auto width (fixed == 0) still
         * collapses, same as before -- there's no natural width to
         * reserve without an active window's title to measure. */
        *out_len = fixed > 0 ? fixed : 0;
        *out_min_len = *out_len;
        return;
    }

    if (fixed > 0) {
        /* Always exactly this wide regardless of title length or
         * whether the buttons are currently shown -- winctl_paint()
         * ellipsizes the title into whatever room that leaves instead. */
        *out_len = fixed;
        *out_min_len = fixed;
        return;
    }

    int icon_px = cross_axis > 8 ? cross_axis - 8 : 16;
    int len = 8 + icon_px + 8;
    if (winctl_shows_title(w)) {
        double tw;
        pango_text_extents_panel(p->cr, wp->title, panel_text_size(p), 0, &tw, NULL, p);
        if (tw > 220) {
            tw = 220;
        }
        len += (int)tw + 8;
    }
    int show_buttons = wp->show_always || wp->maximized;
    if (show_buttons) {
        len += wp->n_buttons * cross_axis;
    }
    *out_len = len;
    *out_min_len = len; /* short/fixed enough content that shrinking isn't worth supporting yet */
}

/* Whether buttons=...'s entry `orig_idx` (of `total` configured buttons)
 * actually draws/hit-tests this frame -- everything does unless
 * collapse_buttons=yes has folded it away (see WinctlPriv::
 * collapse_buttons). The *last* configured entry (close, under the
 * default order) stays active either way so there's always something
 * clickable even collapsed. */
static int winctl_button_should_show(PanelWidget *w, int orig_idx, int total)
{
    WinctlPriv *wp = w->priv;
    if (!wp->collapse_buttons) {
        return 1;
    }
    if (orig_idx == total - 1) {
        return 1;
    }
    return panel_widget_hover_local_x(w, NULL);
}

/* Recomputes button hit-rects (and how many are actually shown) from the
 * widget's real allotted w->len -- see the WinctlPriv comment. Folded-away
 * buttons (collapse_buttons=yes, pointer not over the widget) aren't just
 * skipped in place -- they're left out of the packed layout entirely, so
 * the *visible* buttons (and, in turn, the title -- see winctl_paint()'s
 * content_end, computed from wp->n_visible_buttons the same as always)
 * shift to reclaim the space, which is the whole point of collapsing them
 * rather than just hiding icons over dead reserved space. w->len itself
 * never changes here -- measure() already reserved room for every
 * configured button regardless of collapse state, so this reshuffling
 * never touches any other widget's position in the panel. */
static void winctl_layout(PanelWidget *w)
{
    WinctlPriv *wp = w->priv;
    int show_buttons = wp->active_applies && (wp->show_always || wp->maximized);
    int total = show_buttons ? wp->n_buttons : 0;

    int n_visible = 0;
    for (int i = 0; i < total; i++) {
        if (winctl_button_should_show(w, i, total)) {
            wp->btn_orig_idx[n_visible++] = i;
        }
    }
    wp->n_visible_buttons = n_visible;

    int btn_w = w->thickness;
    int span = n_visible * btn_w;
    /* Group at the reading start or end of the slot; within it, the
     * configured order runs in the reading direction. */
    int group = (wp->side_start != winctl_reversed(w)) ? 0 : w->len - span;
    for (int k = 0; k < n_visible; k++) {
        int slot = winctl_reversed(w) ? n_visible - 1 - k : k;
        wp->btn_pos[k] = group + slot * btn_w;
        wp->btn_w[k] = btn_w;
    }
}

static void winctl_paint(PanelWidget *w, cairo_t *cr)
{
    WinctlPriv *wp = w->priv;
    Panel *p = w->panel;
    int vertical = winctl_vertical(w);
    if (!wp->active_applies) {
        wp->n_visible_buttons = 0;
        if (w->len <= 0 || wp->fallback == FALLBACK_NONE) {
            return;
        }
        char text[160];
        winctl_fallback_text(wp, text, sizeof(text));
        if (!text[0]) {
            return;
        }
        /* Fallback is text only, so it follows the title rule: turned
         * by rotate_hint when that runs along the panel, hidden when
         * it would run across the thickness. */
        int sideways = w->rotate_hint == 90 || w->rotate_hint == 270;
        if (vertical != sideways) {
            return;
        }
        int ox, oy, owidth, oheight;
        widget_get_rect(w, &ox, &oy, &owidth, &oheight);
        (void)owidth;
        (void)oheight;
        cairo_set_source_rgba(cr, p->fg_r, p->fg_g, p->fg_b, 0.95);
        double tw;
        pango_text_extents_panel(cr, text, panel_text_size(p), w->len - 16, &tw, NULL, p);
        if (w->rotate_hint == 0) {
            pango_show_text_boxed(cr, ox + (w->len - tw) / 2.0, oy, w->thickness, w->len - 16,
                                  panel_text_size(p), text, NULL, p);
        } else {
            cairo_save(cr);
            cairo_translate(cr, ox + (vertical ? w->thickness : w->len) / 2.0,
                            oy + (vertical ? w->len : w->thickness) / 2.0);
            cairo_rotate(cr, w->rotate_hint * M_PI / 180.0);
            pango_show_text_boxed(cr, -tw / 2.0, -w->thickness / 2.0, w->thickness, w->len - 16,
                                  panel_text_size(p), text, NULL, p);
            cairo_restore(cr);
        }
        return;
    }

    int ox, oy, owidth, oheight;
    widget_get_rect(w, &ox, &oy, &owidth, &oheight);
    (void)owidth;
    (void)oheight;

    winctl_layout(w);

    int icon_px = w->thickness > 8 ? w->thickness - 8 : 16;
    int btn_w = w->thickness;
    int buttons_span = wp->n_visible_buttons * btn_w;
    int reversed = winctl_reversed(w);

    /* Content (icon+title) main-axis span: whatever the button group
     * doesn't take, on the opposite side of it. The icon sits at the
     * reading start of that span, upright; the title follows it in
     * the reading direction, turned by rotate_hint. */
    int group_at_start = (wp->side_start != reversed);
    int c0 = group_at_start ? buttons_span : 0;
    int c1 = group_at_start ? w->len : w->len - buttons_span;
    int icon_main = reversed ? c1 - 8 - icon_px : c0 + 8;
    int icon_cross = (w->thickness - icon_px) / 2;
    int icon_x = ox + (vertical ? icon_cross : icon_main);
    int icon_y = oy + (vertical ? icon_main : icon_cross);
    if (wp->icon) {
        xis_icon_draw_scaled(cr, wp->icon, icon_x, icon_y, icon_px);
    } else {
        draw_fallback_icon(cr, icon_x, icon_y, icon_px, wp->title, p->fg_r, p->fg_g, p->fg_b, panel_text_size(p));
    }

    int t0 = reversed ? c0 + 8 : c0 + 8 + icon_px + 8;
    int t1 = reversed ? c1 - 8 - icon_px - 8 : c1 - 8;
    /* When width= is tight enough that icon+buttons alone eat the whole
     * fixed width, there's no room left for any title text at all --
     * pango_show_text_boxed() with max_width_px <= 0 just skips
     * ellipsizing rather than shrinking to nothing, so still skip
     * drawing entirely rather than overflow into the buttons. */
    if (winctl_shows_title(w) && t1 - t0 > 0) {
        cairo_set_source_rgba(cr, p->fg_r, p->fg_g, p->fg_b, 0.95);
        if (w->rotate_hint == 0) {
            pango_show_text_boxed(cr, ox + t0, oy, w->thickness, t1 - t0, panel_text_size(p), wp->title, NULL, p);
        } else {
            cairo_save(cr);
            cairo_translate(cr, ox + (vertical ? w->thickness / 2.0 : (t0 + t1) / 2.0),
                            oy + (vertical ? (t0 + t1) / 2.0 : w->thickness / 2.0));
            cairo_rotate(cr, w->rotate_hint * M_PI / 180.0);
            pango_show_text_boxed(cr, -(t1 - t0) / 2.0, -w->thickness / 2.0, w->thickness, t1 - t0,
                                  panel_text_size(p), wp->title, NULL, p);
            cairo_restore(cr);
        }
    }

    int hover_pos;
    int has_hover = winctl_hover_main_pos(w, &hover_pos);

    cairo_set_line_width(cr, 1.4);
    for (int i = 0; i < wp->n_visible_buttons; i++) {
        char btn = wp->buttons[wp->btn_orig_idx[i]];
        int hovered = has_hover && hover_pos >= wp->btn_pos[i] && hover_pos < wp->btn_pos[i] + wp->btn_w[i];
        int bx = ox + (vertical ? 0 : wp->btn_pos[i]);
        int by = oy + (vertical ? wp->btn_pos[i] : 0);

        /* Themed sprite takes over entirely when a btns.png loaded --
         * falls through to the vector glyphs below only when it didn't
         * (no theme, or this theme just doesn't ship btns.png), same
         * per-file degrade-gracefully rule as bg_image_surface. Drawn
         * upright either way: the glyphs never turn. */
        int col = p->btns_image_surface ? btn_theme_column(btn, wp->maximized) : -1;
        if (col >= 0) {
            int row = hovered ? 1 : 0;
            draw_slice_region(cr, p->btns_image_surface, col * p->btns_cell_w, row * p->btns_cell_h, p->btns_cell_w,
                               p->btns_cell_h, bx, by, wp->btn_w[i], w->thickness);
            continue;
        }

        if (hovered) {
            widget_paint_hover_cell(w, cr, bx, by, vertical ? w->thickness : wp->btn_w[i],
                                    vertical ? wp->btn_w[i] : w->thickness);
        }
        double cx = bx + (vertical ? w->thickness : wp->btn_w[i]) / 2.0;
        double cy = by + (vertical ? wp->btn_w[i] : w->thickness) / 2.0;
        cairo_set_source_rgba(cr, p->fg_r, p->fg_g, p->fg_b, 0.85);
        switch (btn) {
        case 'i':
            cairo_move_to(cr, cx - 5, cy + 5);
            cairo_line_to(cr, cx + 5, cy + 5);
            cairo_stroke(cr);
            break;
        case 'a':
            if (wp->maximized) {
                cairo_rectangle(cr, cx - 5, cy - 3, 8, 8);
                cairo_stroke(cr);
                cairo_rectangle(cr, cx - 3, cy - 5, 8, 8);
                cairo_stroke(cr);
            } else {
                cairo_rectangle(cr, cx - 5, cy - 5, 10, 10);
                cairo_stroke(cr);
            }
            break;
        case 'x':
            cairo_move_to(cr, cx - 5, cy - 5);
            cairo_line_to(cr, cx + 5, cy + 5);
            cairo_stroke(cr);
            cairo_move_to(cr, cx - 5, cy + 5);
            cairo_line_to(cr, cx + 5, cy - 5);
            cairo_stroke(cr);
            break;
        default:
            break;
        }
    }
}

static int winctl_get_tooltip(PanelWidget *w, int local_x, char *buf, size_t bufsz, int *anchor_x, int *anchor_w,
                               int *out_closable, void **out_ctx)
{
    (void)local_x;
    (void)out_closable;
    (void)out_ctx;
    WinctlPriv *wp = w->priv;
    if (!wp->active_applies || !wp->title[0]) {
        return 0;
    }
    snprintf(buf, bufsz, "%s", wp->title); /* wp->title is never truncated, unlike the trimmed on-panel label */
    *anchor_x = 0;
    *anchor_w = w->len;
    return 1;
}

/* winctl's right-click context menu -- indices into the item array
 * winctl_on_button() builds, also the index winctl_menu_select() switches
 * on. Same common-window-actions set tasklist.c's own per-task Button3
 * menu offers, plus the sticky toggle winctl has no dedicated button
 * for. */
enum { WINCTL_MENU_MIN_RESTORE, WINCTL_MENU_MAX_RESTORE, WINCTL_MENU_STICKY, WINCTL_MENU_CLOSE };

static void winctl_menu_select(Panel *panel, PanelWidget *w, void *ctx, int index)
{
    (void)panel;
    WinctlPriv *wp = w->priv;
    Window win = (Window)(uintptr_t)ctx;
    switch (index) {
    case WINCTL_MENU_MIN_RESTORE:
        ewmh_toggle_minimize(win, wp->minimized);
        break;
    case WINCTL_MENU_MAX_RESTORE:
        ewmh_toggle_maximize(win);
        break;
    case WINCTL_MENU_STICKY:
        ewmh_toggle_sticky(win);
        break;
    case WINCTL_MENU_CLOSE:
        ewmh_close(win);
        break;
    default:
        break;
    }
    XFlush(g_dpy);
    w->panel->dirty = 1;
}

static int winctl_on_button(PanelWidget *w, int button, int local_x, int local_y, int root_x, int root_y)
{
    (void)root_x;
    (void)root_y;
    WinctlPriv *wp = w->priv;
    if (!wp->active_applies) {
        return 0;
    }
    winctl_layout(w);

    /* Right-click anywhere on the widget -- icon, title, a button slot, a
     * collapsed-away button slot, doesn't matter -- opens the same
     * context menu, unlike the button slots' own left-click actions which
     * only fire when the click actually lands on that slot. */
    if (button == Button3) {
        MenuItem items[4];
        memset(items, 0, sizeof(items));
        int n = 0;
        snprintf(items[n].label, sizeof(items[n].label), "%s", wp->minimized ? _("Restaurar") : _("Minimizar"));
        items[n].enabled = 1;
        n++;
        snprintf(items[n].label, sizeof(items[n].label), "%s", wp->maximized ? _("Restaurar tamanho") : _("Maximizar"));
        items[n].enabled = 1;
        n++;
        snprintf(items[n].label, sizeof(items[n].label), "%s",
                 ewmh_get_sticky(wp->active_win) ? _("Remover de todas as áreas de trabalho")
                                                  : _("Fixar em todas as áreas de trabalho"));
        items[n].enabled = 1;
        n++;
        snprintf(items[n].label, sizeof(items[n].label), _("Fechar"));
        items[n].enabled = 1;
        n++;
        panel_menu_open(w->panel, w, 0, w->len, items, n, (void *)(uintptr_t)wp->active_win, winctl_menu_select);
        return 1;
    }

    if (button != Button1) {
        return 0;
    }

    int main_pos = winctl_main_pos(w, local_x, local_y);
    for (int i = 0; i < wp->n_visible_buttons; i++) {
        if (main_pos >= wp->btn_pos[i] && main_pos < wp->btn_pos[i] + wp->btn_w[i]) {
            switch (wp->buttons[wp->btn_orig_idx[i]]) {
            case 'i':
                ewmh_toggle_minimize(wp->active_win, wp->minimized);
                break;
            case 'a':
                ewmh_toggle_maximize(wp->active_win);
                break;
            case 'x':
                ewmh_close(wp->active_win);
                break;
            default:
                break;
            }
            XFlush(g_dpy);
            w->panel->dirty = 1;
            return 1;
        }
    }

    /* Fell through every button slot -- this click landed on the
     * icon/title area instead. A second one within xis_double_click_ms()
     * toggles maximize, same as double-clicking a real titlebar. */
    uint64_t now = now_ms();
    if (wp->last_title_click_ms && now - wp->last_title_click_ms < (uint64_t)xis_double_click_ms()) {
        wp->last_title_click_ms = 0;
        ewmh_toggle_maximize(wp->active_win);
        XFlush(g_dpy);
        w->panel->dirty = 1;
    } else {
        wp->last_title_click_ms = now;
    }
    return 1;
}

/* Keyboard items: the title area (context menu, tooltip with the full
 * title), then each button. Laid out as if hovered, since focusing the
 * widget hovers it -- collapse_buttons= then shows all of them. */
static int winctl_key_item(PanelWidget *w, int i, int *x, int *len, int *y, int *thick)
{
    WinctlPriv *wp = w->priv;
    if (!wp->active_applies) {
        return 0;
    }
    int show_buttons = wp->show_always || wp->maximized;
    int nb = show_buttons ? wp->n_buttons : 0;
    int btn_w = w->thickness;
    int title_len = w->len - nb * btn_w;
    int has_title = title_len > 0;
    int n = has_title + nb;
    if (i < 0 || i >= n) {
        return n;
    }
    /* Main/cross-axis span, as key_item always reports; positions
     * follow the same reading-direction layout winctl_layout() uses
     * (all buttons, since focusing hovers the widget). */
    int reversed = winctl_reversed(w);
    int group_at_start = (wp->side_start != reversed);
    int btn0 = group_at_start ? 0 : w->len - nb * btn_w;
    *y = 0;
    *thick = w->thickness;
    if (has_title && i == 0) {
        *x = group_at_start ? nb * btn_w : 0;
        *len = title_len;
    } else {
        int slot = reversed ? nb - 1 - (i - has_title) : i - has_title;
        *x = btn0 + slot * btn_w;
        *len = btn_w;
    }
    return n;
}

/* The buttons' tooltip is the window title like the rest of the widget;
 * name them for what they do instead. The title item keeps the tooltip. */
static int winctl_key_item_label(PanelWidget *w, int i, char *buf, size_t bufsz)
{
    WinctlPriv *wp = w->priv;
    int x, len, y, thick;
    int n = winctl_key_item(w, -1, &x, &len, &y, &thick);
    int nb = (wp->show_always || wp->maximized) ? wp->n_buttons : 0;
    int b = i - (n - nb);
    if (b < 0 || b >= nb) {
        return 0;
    }
    switch (wp->buttons[b]) {
    case 'i':
        snprintf(buf, bufsz, "%s", wp->minimized ? _("Restaurar") : _("Minimizar"));
        return 1;
    case 'a':
        snprintf(buf, bufsz, "%s", wp->maximized ? _("Restaurar tamanho") : _("Maximizar"));
        return 1;
    case 'x':
        snprintf(buf, bufsz, "%s", _("Fechar"));
        return 1;
    default:
        return 0;
    }
}

static const WidgetConfigEntry winctl_config[] = {
    {"Gerenciamento de janelas", N_("Configurações de janelas…")},
    {NULL, NULL},
};

const PanelWidgetOps winctl_ops = {
    .type_name = "winctl",
    .wm_state = 1,
    .config_entries = winctl_config,
    .priv_size = sizeof(WinctlPriv),
    .init = winctl_init,
    .destroy = winctl_destroy,
    .measure = winctl_measure,
    .paint = winctl_paint,
    .on_button = winctl_on_button,
    .on_tick = winctl_on_tick,
    .get_tooltip = winctl_get_tooltip,
    .key_item = winctl_key_item,
    .key_item_label = winctl_key_item_label,
    /* Buttons at the configured side in reading order, glyphs and
     * app icon upright; only the title turns -- see
     * winctl_shows_title()/winctl_reversed(). */
    .handles_rotation = 1,
};
