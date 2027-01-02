/*
 * xispanel - minimal desktop panel/taskbar daemon.
 *
 * One process per session (guarded by an flock'd lock file under
 * XDG_RUNTIME_DIR, same pattern as xisback/xisguard). Any further
 * invocation talks to the already running instance over a Unix socket
 * (see PROTOCOL.md) instead of spawning a second process.
 *
 * A "panel" is a bar anchored to one edge (top/bottom/left/right) of one
 * XRandR output, sized by a percentage of that edge plus a fixed
 * thickness, holding an ordered list of "widgets" (spacer, clock,
 * tasklist, ...). Multiple panels (e.g. one per output, or two on the
 * same output) are multiple entries in one config file served by one
 * daemon process -- same relationship xisback has between its process
 * and its per-(output, desktop) wallpaper layers.
 *
 * Panel windows are override-redirect: this keeps xispanel independent of
 * whatever window manager happens to be running (no reparenting, no
 * negotiating "always on top" state with the WM) while still reserving
 * screen space via _NET_WM_STRUT_PARTIAL in "dock" mode -- every WM that
 * matters here reads that property from any top-level window, managed or
 * not. The tradeoff is that xispanel itself is fully responsible for
 * raising/positioning/clipping its own windows, which is why the autohide
 * state machine below does its own slide animation instead of asking the
 * WM for one.
 *
 * This file owns the panel/window/layout/config/IPC machinery. Widget
 * types live in their own widgets/ directory (see xispanel.h for the
 * PanelWidgetOps vtable + core API they're built against) and are wired
 * in as a compile-time registry below -- no dlopen, in the same "flat
 * files, no abstraction beyond what's needed" spirit as the rest of this
 * kit. EWMH/ICCCM helpers live in ewmh.c, the context-menu popup in
 * menu.c. Widget add/remove/reorder is done by editing the config file
 * and sending RELOAD (or restarting) -- there is no live IPC mutation of
 * a panel's widget list yet, see PROTOCOL.md.
 *
 * Rendering: one ARGB32 (if available) cairo_xlib_surface per panel
 * window. Imlib2 is pulled in for future bitmap-theme decoding (nothing
 * uses it yet); window icons come from _NET_WM_ICON via Xlib directly
 * (ewmh.c), not Imlib2 -- it's already raw ARGB pixel data, no
 * image-format decoding needed. Text goes through
 * cairo_ft_font_face_create_for_ft_face with a Fontconfig-resolved font
 * -- no Pango, no GLib.
 *
 * Config lives at $XDG_CONFIG_HOME/xispanel.conf and is *not* written by
 * this program in general: PANEL/WIDGET/THEME lines are hand-edited (or
 * written by a future xisconf tab) and picked up on startup or via the
 * IPC RELOAD command. Persisting live-mutated state (SET_WIDGET etc. over
 * the IPC socket) is a later phase once there is any IPC command that
 * actually mutates a panel. See PROTOCOL.md.
 *
 * One narrow, deliberate exception: tasklist.c's pinned-apps list writes
 * its own fixed_list= key onto its own WIDGET line the first time the
 * user pins something (see config_widget_set_key() and
 * tasklist_persist_pinned() in widgets/tasklist.c) -- not a general
 * config-mutation mechanism, just enough for one widget's own sidecar
 * file path to survive a restart without requiring the user to hand-edit
 * it in first.
 */

#include "xispanel.h"

#include "../shared/xis_outputs.h"
#include "../shared/xis_spawn.h"
#include "../shared/xis_direction.h"

#include <Imlib2.h>
#include <strings.h>
#include <sys/inotify.h>
#include <fcntl.h>
#include <X11/Xatom.h>
#include <X11/keysym.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/Xfixes.h>
#include <X11/extensions/Xrandr.h>
#include <X11/XKBlib.h>
#include <X11/extensions/shape.h>

#include <cairo/cairo-ft.h>
#include <cairo/cairo-xlib.h>
#include <fontconfig/fontconfig.h>
#include <ft2build.h>
#include FT_FREETYPE_H

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <locale.h>
#include <malloc.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include "../shared/xis_safefile.h"

#define XISPANEL_VERSION "0.9.18"
#define MAX_PANELS 8
#define LINE_MAX_LEN 2048
/* 128KB, not 4KB: GET_NOTIFICATIONS can hand back up to NOTIFD_MAX (50)
 * full-size entries (app_name/summary/body near their NOTIFD_*_MAX caps,
 * plus up to NOTIFD_ACTIONS_MAX key/label pairs, JSON-escaped to up to 2x)
 * in one response -- worst case runs past 90KB. Every other command's
 * request/response stays tiny; this only costs a bigger stack buffer per
 * accepted connection, never held long-term. */
#define IPC_MAX_LEN 131072
#define AUTOHIDE_ANIM_MS 150
#define AUTOHIDE_DELAY_MS 400

/* ------------------------------------------------------------------ */
/* globals                                                              */
/* ------------------------------------------------------------------ */

Display *g_dpy;
Window g_root;
int g_screen;
cairo_font_face_t *g_font_face;
char g_font_family[128]; /* filled once at startup, see config_scan_globals() */
char g_icon_theme[128];  /* same -- THEME's icon_theme=, passed to shared/xis_icon.c's xis_icon_resolve_theme() */
/* THEME's force_shape_corners=1 -- see config_scan_globals() and
 * panel_wants_alpha_clip()'s doc comment in xispanel.h. */
static int g_force_shape_corners = 0;

static int g_rr_event_base;
static int g_xkb_event_base = -1;
/* A scale/mode change arrives as a burst of RRScreenChangeNotify (CRTC
 * transform, screen size, per output); reloading on each one destroyed and
 * recreated the dock window several times, and the WM refitted maximized
 * windows to the strut-less area every time. The reload runs once, after the
 * burst has been quiet for this long (0 = none pending). */
#define RR_RELOAD_SETTLE_MS 150
static uint64_t g_rr_reload_due;
static uint64_t g_theme_reload_due;
static int g_theme_watch_fd = -1;
static int g_theme_watch_conf_wd = -1;
static int g_theme_watch_dir_wd = -1;
static volatile sig_atomic_t g_quit = 0;
static Panel g_panels[MAX_PANELS];
static char g_configpath[PATH_MAX];
/* The one container popup currently open (at most one at a time, same
 * as menus) -- see the "container popups" section. */
static Panel *g_open_container = NULL;

/* Edit mode state (see the edit-mode section after reload_all_panels()):
 * declared here because panel_paint_content() draws its overlay and the
 * autohide machine holds panels open while it is on. All zero/None when
 * off -- the mode costs nothing at rest. */
static int g_edit_active = 0;
static Panel *g_edit_origin = NULL;
static Window g_edit_bar_win[XIS_MAX_OUTPUTS]; /* central apply/cancel/config window, one per output */
static char g_edit_bar_output[XIS_MAX_OUTPUTS][64]; /* output that copy's + creates on (edid id or name; "*" only for the no-RandR fallback on an output=* origin) */
static char g_edit_bar_name[XIS_MAX_OUTPUTS][64];   /* that output's connector name, "" when unknown (fallback) */
static int g_edit_bar_n = 0;                   /* how many of those are live */
static Window g_edit_handle_win[MAX_PANELS]; /* per-panel move handle, by g_panels index */
static Window g_edit_close_win[MAX_PANELS];  /* per-panel remove (trash) button, ditto */
static Window g_edit_thick_win[MAX_PANELS];  /* per-panel thickness drag button, ditto */
static Window g_edit_pct_win[MAX_PANELS];    /* per-panel pct drag button, ditto */
static Window g_edit_add_win[MAX_PANELS];    /* per-panel add-widget (+) button, ditto */
static int g_edit_add_x[MAX_PANELS], g_edit_add_y[MAX_PANELS]; /* its root coords (list anchor) */
static int g_edit_added[MAX_PANELS][MAX_WIDGETS]; /* widget slot born in edit mode (no config line yet) */
static Window g_edit_list_win = None;        /* add-widget list popup */
static Panel *g_edit_list_panel = NULL;      /* panel the list adds to */
static int g_edit_list_x, g_edit_list_y, g_edit_list_w, g_edit_list_h, g_edit_list_col_w;
static int g_edit_list_hover = -1;
static int g_edit_list_cols = 2;             /* columns chosen at open */
static int g_edit_list_rows_vis = 0;         /* rows that fit the output */
static int g_edit_list_scroll = 0;           /* first visible row */
static cairo_surface_t *g_edit_list_buf = NULL; /* off-screen frame, blitted whole */
static int g_edit_removed[MAX_PANELS];       /* marked removed; only saved on apply */
static int g_edit_created[MAX_PANELS];       /* born in edit mode (+ button); no config block yet */
static int g_edit_entry_rotate[MAX_PANELS];  /* rotate= as saved when edit mode was entered */
static int g_edit_entry_thickness[MAX_PANELS]; /* thickness= ditto */
static int g_edit_entry_pct[MAX_PANELS];       /* pct= ditto */
static Window g_edit_confirm_win = None;     /* remove-confirmation window */
static Panel *g_edit_confirm_panel = NULL;
static int g_edit_confirm_w, g_edit_confirm_h;
static PanelWidget *g_edit_drag_widget = NULL;
static Panel *g_edit_drag_panel = NULL; /* panel being moved by its handle */
static int g_edit_dragging = 0;         /* past the motion threshold */
static int g_edit_press_root_x, g_edit_press_root_y;
static int g_edit_saved_order[MAX_WIDGETS]; /* widget_order at drag start (Esc) */
static enum edge g_edit_saved_edge;
static int g_edit_saved_align;
static char g_edit_saved_output[64]; /* output at panel-drag start (Esc) */
static int g_edit_saved_rotate;      /* rotate at panel-drag start (Esc) */
static Panel *g_edit_size_panel = NULL; /* panel being resized by a size button */
static int g_edit_size_is_pct = 0;      /* 0 = thickness button, 1 = pct button */
static int g_edit_saved_thickness;      /* thickness_cfg at size-drag start (Esc) */
static int g_edit_saved_pct;            /* pct at size-drag start (Esc) */

static FT_Library g_ft_lib;
static FT_Face g_ft_face;

/* Only needed for dock-mode windows, which (unlike overlay/autohide) are
 * managed rather than override-redirect -- see panel_create_window(). */
static Atom g_atom_net_wm_state;
static Atom g_atom_net_wm_state_skip_taskbar;
static Atom g_atom_net_wm_state_skip_pager;
static Atom g_atom_net_wm_desktop;

/* ------------------------------------------------------------------ */
/* small helpers exposed to widgets                                     */
/* ------------------------------------------------------------------ */

uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

/* Looks up "key=value" inside a whitespace-separated token line (the tail
 * of a PANEL/WIDGET/THEME config record, or a widget's own config_kv). A
 * value may be wrapped in double quotes to embed spaces (e.g. launcher's
 * `cmd="xterm -e htop"`) -- everything between the quotes, unparsed, is
 * treated as one token, and the surrounding quotes themselves are
 * stripped from the returned value. No escaping inside quotes (a value
 * can't contain a literal `"`); not needed by anything so far. Returns 1
 * if found. */
int kv_get(const char *kvline, const char *key, char *out, size_t outsz)
{
    if (!kvline) {
        return 0;
    }
    size_t keylen = strlen(key);
    const char *p = kvline;
    while (*p) {
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (!*p) {
            break;
        }
        const char *tok_start = p;
        int in_quotes = 0;
        while (*p && (in_quotes || (*p != ' ' && *p != '\t'))) {
            if (*p == '"') {
                in_quotes = !in_quotes;
            }
            p++;
        }
        size_t tok_len = (size_t)(p - tok_start);
        if (tok_len > keylen && tok_start[keylen] == '=' && strncmp(tok_start, key, keylen) == 0) {
            const char *val_start = tok_start + keylen + 1;
            size_t vlen = tok_len - keylen - 1;
            if (vlen >= 2 && val_start[0] == '"' && val_start[vlen - 1] == '"') {
                val_start++;
                vlen -= 2;
            }
            if (vlen >= outsz) {
                vlen = outsz - 1;
            }
            memcpy(out, val_start, vlen);
            out[vlen] = 0;
            return 1;
        }
    }
    return 0;
}

int kv_get_int(const char *kvline, const char *key, int defval)
{
    char buf[32];
    if (kv_get(kvline, key, buf, sizeof(buf))) {
        return atoi(buf);
    }
    return defval;
}

/* Local-frame rectangle for a widget to paint into: origin always at
 * (0,0), since panel_repaint() already translates+rotates the cairo_t
 * before calling paint() -- a widget never needs to know its own on-panel
 * position, the panel's edge, or its rotate angle.
 *
 * The *shape* reported still depends on both: at rotate 0/180 a widget
 * gets its panel's natural physical shape (wide/short for top/bottom,
 * narrow/tall for left/right); at 90/270 that shape is transposed, since
 * panel_repaint() rotates a quarter turn to fit the *same* physical
 * footprint with width and height swapped. Every widget (text, icons,
 * buttons, everything) therefore renders "rotated" for free with zero
 * orientation-specific code -- see the comment above panel_repaint(). */
void widget_get_rect(const PanelWidget *w, int *x, int *y, int *width, int *height)
{
    Panel *p = w->panel;
    int natural_horizontal = (p->edge == EDGE_TOP || p->edge == EDGE_BOTTOM);
    /* A handles_rotation widget gets its slot's physical shape: the
     * panel won't turn its drawing, so no transposition either. */
    int transposed = !w->ops->handles_rotation && (p->rotate == 90 || p->rotate == 270);
    *x = 0;
    *y = 0;
    if (natural_horizontal != transposed) {
        *width = w->len;
        *height = w->thickness;
    } else {
        *width = w->thickness;
        *height = w->len;
    }
}

void widget_local_coords(const PanelWidget *w, int axis_pos, int cross_pos, int *local_x, int *local_y)
{
    Panel *p = w->panel;
    int horiz = (p->edge == EDGE_TOP || p->edge == EDGE_BOTTOM);
    if (w->ops->handles_rotation && !horiz) {
        /* Physical rect space: x is the cross axis, y the main one. */
        *local_x = cross_pos - w->y;
        *local_y = axis_pos - w->x;
    } else {
        *local_x = axis_pos - w->x;
        *local_y = cross_pos - w->y;
    }
}

PanelWidget *panel_widget_at(Panel *p, int axis_pos, int cross_pos)
{
    for (int i = 0; i < p->n_layout; i++) {
        PanelWidget *w = p->layout[i];
        if (axis_pos >= w->x && axis_pos < w->x + w->len && cross_pos >= w->y && cross_pos < w->y + w->thickness) {
            return w;
        }
    }
    return NULL;
}

int panel_widget_hover_local_x(const PanelWidget *w, int *out_local_x)
{
    if (w->panel->hover_widget != w) {
        return 0;
    }
    if (out_local_x) {
        *out_local_x = w->panel->hover_local_x;
    }
    return 1;
}

int panel_widget_hover_local_y(const PanelWidget *w, int *out_local_y)
{
    if (w->panel->hover_widget != w) {
        return 0;
    }
    if (out_local_y) {
        *out_local_y = w->panel->hover_local_y;
    }
    return 1;
}

void widget_paint_hover_cell(PanelWidget *w, cairo_t *cr, int x, int y, int width, int height)
{
    Panel *p = w->panel;
    /* A theme's button.png replaces the translucent wash entirely -- this
     * is the one place every widget's generic hover feedback goes
     * through, so skinning it here covers launcher/folder/clock/volume/
     * notif/xisserve/tray at once. */
    if (panel_draw_skin(&p->button_skin, cr, SKIN_HOVER, x, y, width, height)) {
        return;
    }
    if (p->has_h_color) {
        cairo_set_source_rgba(cr, p->h_r, p->h_g, p->h_b, p->h_a);
    } else {
        cairo_set_source_rgba(cr, p->fg_r, p->fg_g, p->fg_b, 0.12);
    }
    cairo_rectangle(cr, x, y, width, height);
    cairo_fill(cr);
}

void widget_paint_hover_rect(PanelWidget *w, cairo_t *cr, int x, int width)
{
    widget_paint_hover_cell(w, cr, x, 0, width, w->thickness);
}

void widget_paint_hover_bg(PanelWidget *w, cairo_t *cr)
{
    if (panel_widget_hover_local_x(w, NULL)) {
        /* The rect paint() actually got: for a handles_rotation widget
         * on a vertical panel that is thickness wide x len tall, not
         * the len x thickness strip widget_paint_hover_rect() assumes. */
        int ox, oy, ow, oh;
        widget_get_rect(w, &ox, &oy, &ow, &oh);
        widget_paint_hover_cell(w, cr, ox, oy, ow, oh);
    }
}

double panel_text_size(const Panel *p)
{
    return p->font_size_px > 0 ? p->font_size_px : p->thickness * 0.45;
}

/* ------------------------------------------------------------------ */
/* config-only string helpers (not part of the widget-facing API)       */
/* ------------------------------------------------------------------ */

static void join_fields(char **fields, int start, int nf, char *out, size_t outsz)
{
    out[0] = 0;
    size_t used = 0;
    for (int i = start; i < nf; i++) {
        size_t len = strlen(fields[i]);
        if (used + len + 2 >= outsz) {
            break;
        }
        if (used > 0) {
            out[used++] = ' ';
        }
        memcpy(out + used, fields[i], len);
        used += len;
        out[used] = 0;
    }
}

int parse_hex_color(const char *hex, double *r, double *g, double *b, double *a)
{
    if (!hex || hex[0] != '#') {
        return 0;
    }
    size_t len = strlen(hex);
    if (len != 7 && len != 9) {
        return 0;
    }
    unsigned int ri, gi, bi, ai = 255;
    if (sscanf(hex + 1, "%2x%2x%2x", &ri, &gi, &bi) != 3) {
        return 0;
    }
    if (len == 9) {
        sscanf(hex + 7, "%2x", &ai);
    }
    *r = ri / 255.0;
    *g = gi / 255.0;
    *b = bi / 255.0;
    *a = ai / 255.0;
    return 1;
}

/* "dx dy" (kiwm's title_shadow_offset= grammar) -- a lone number applies to
 * both axes, same as kiwm's own parse_offset(). */
static void parse_offset(const char *val, double *dx, double *dy)
{
    double x = 0, y = 0;
    int n = sscanf(val, "%lf %lf", &x, &y);
    if (n < 1) {
        return;
    }
    *dx = x;
    *dy = (n == 2) ? y : x;
}

/* "bold", "semibold", "light", ... or a raw Pango weight number (100..1000)
 * -> PangoWeight, same table and fallback (keep normal) as kiwm's own
 * parse_font_weight() for THEME's font_weight=. */
static int parse_font_weight(const char *val)
{
    static const struct { const char *name; int weight; } weights[] = {
        { "thin", 100 },       { "ultralight", 200 }, { "light", 300 },
        { "semilight", 350 },  { "book", 380 },       { "normal", 400 },
        { "regular", 400 },    { "medium", 500 },     { "semibold", 600 },
        { "bold", 700 },       { "ultrabold", 800 },  { "heavy", 900 },
        { "black", 900 },
    };
    for (size_t i = 0; i < sizeof(weights) / sizeof(weights[0]); i++) {
        if (!strcasecmp(val, weights[i].name)) {
            return weights[i].weight;
        }
    }
    int n = atoi(val);
    if (n >= 100 && n <= 1000) {
        return n;
    }
    return 400;
}

/* ------------------------------------------------------------------ */
/* widget registry                                                      */
/* ------------------------------------------------------------------ */

static const PanelWidgetOps *g_widget_registry[] = {
    &spacer_ops,
    &clock_ops,
    &tasklist_ops,
    &winctl_ops,
    &tray_ops,
    &launcher_ops,
    &volume_ops,
    &globalmenu_ops,
    &folder_ops,
    &xisserve_ops,
    &notif_ops,
    &pager_ops,
    &monitor_ops,
    &energy_ops,
    &container_ops,
    &network_ops,
    &storage_ops,
    &clipboard_ops,
    &lockkeys_ops,
    &xisguard_ops,
    NULL,
};

static const PanelWidgetOps *find_widget_ops(const char *type_name)
{
    for (int i = 0; g_widget_registry[i]; i++) {
        if (strcmp(g_widget_registry[i]->type_name, type_name) == 0) {
            return g_widget_registry[i];
        }
    }
    return widget_module_find(type_name);
}

/* ------------------------------------------------------------------ */
/* font setup                                                           */
/* ------------------------------------------------------------------ */

/* xispanel.conf is the only source of truth for how the panel looks --
 * nothing is read out of any other desktop's configuration (kdeglobals,
 * gtk-3.0/settings.ini, ...) any more. Font family and icon theme are
 * process-global (one FT face, one icon search root for every panel),
 * but they are still written on a THEME line, since that is where every
 * other appearance key already lives; the first THEME line that sets
 * each key wins. Read here by a plain pre-scan of the config file rather
 * than in apply_theme_kv(), because init_font()/pango_text_init() have
 * to run before any panel exists to be themed.
 *
 * Unset font= keeps fontconfig's generic "sans-serif" (init_font()'s own
 * fallback); unset icon_theme= leaves xis_icon_resolve_theme() on its
 * hardcoded breeze/Adwaita/hicolor roots. Colors work the same way one
 * level down: no bg=/fg= means alloc_panel()'s built-in dark defaults. */
static const char *get_central_theme_dir(void);
static void config_scan_globals(void)
{
    g_font_family[0] = 0;
    g_icon_theme[0] = 0;
    g_force_shape_corners = 0;
    char theme_dir[PATH_MAX];
    theme_dir[0] = 0;
    int force_shape_seen = 0;
    FILE *f = xis_fopen_read(g_configpath, xis_check_usable);
    if (!f) {
        return;
    }
    char line[1024];
    while (fgets(line, sizeof(line), f)) {
        size_t len = strlen(line);
        while (len && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = 0;
        }
        if (strncmp(line, "THEME", 5) != 0) {
            continue;
        }
        if (!g_font_family[0]) {
            kv_get(line, "font", g_font_family, sizeof(g_font_family));
        }
        if (!g_icon_theme[0]) {
            kv_get(line, "icon_theme", g_icon_theme, sizeof(g_icon_theme));
        }
        if (!theme_dir[0]) {
            kv_get(line, "theme", theme_dir, sizeof(theme_dir));
        }
        if (!force_shape_seen) {
            char value[16];
            if (kv_get(line, "force_shape_corners", value, sizeof(value))) {
                g_force_shape_corners = atoi(value) != 0;
                force_shape_seen = 1;
            }
        }
        if (g_font_family[0] && g_icon_theme[0]) {
            break;
        }
    }
    fclose(f);

    /* Last resort for the font: the theme folder's own `colors` file,
     * whose font=/font_size= keys kiwm already reads for its titlebars --
     * so pointing both programs at one theme gives the whole desktop one
     * font without repeating it in either config. An explicit THEME
     * font= still wins, since it was read above. */
    if (!g_font_family[0] && !theme_dir[0]) {
        const char *central = get_central_theme_dir();
        if (central)
            snprintf(theme_dir, sizeof(theme_dir), "%s", central);
    }
    if (!g_font_family[0] && theme_dir[0]) {
        char path[PATH_MAX];
        snprintf(path, sizeof(path), "%s/colors", theme_dir);
        FILE *cf = fopen(path, "r");
        if (cf) {
            while (fgets(line, sizeof(line), cf)) {
                if (line[0] == '#') {
                    continue;
                }
                if (!strncmp(line, "font=", 5)) {
                    xis_strlcpy(g_font_family, line + 5, sizeof(g_font_family));
                    size_t l = strlen(g_font_family);
                    while (l && (g_font_family[l - 1] == '\n' || g_font_family[l - 1] == '\r' ||
                                 g_font_family[l - 1] == ' ')) {
                        g_font_family[--l] = 0;
                    }
                    break;
                }
            }
            fclose(cf);
        }
    }
}

static int init_font(const char *family_hint)
{
    if (FT_Init_FreeType(&g_ft_lib) != 0) {
        return -1;
    }
    if (!FcInit()) {
        return -1;
    }
    FcPattern *pat = FcNameParse((const FcChar8 *)(family_hint && *family_hint ? family_hint : "sans-serif"));
    FcConfigSubstitute(NULL, pat, FcMatchPattern);
    FcDefaultSubstitute(pat);
    FcResult result;
    FcPattern *match = FcFontMatch(NULL, pat, &result);
    FcPatternDestroy(pat);
    if (!match) {
        return -1;
    }
    FcChar8 *file = NULL;
    if (FcPatternGetString(match, FC_FILE, 0, &file) != FcResultMatch) {
        FcPatternDestroy(match);
        return -1;
    }
    if (FT_New_Face(g_ft_lib, (const char *)file, 0, &g_ft_face) != 0) {
        FcPatternDestroy(match);
        return -1;
    }
    FcPatternDestroy(match);
    g_font_face = cairo_ft_font_face_create_for_ft_face(g_ft_face, 0);
    return 0;
}

/* ------------------------------------------------------------------ */
/* RandR output geometry (same pattern as xisback's resolve_output_geometry)*/
/* ------------------------------------------------------------------ */

/* Resolves `name` -- a plain RandR connector name, an "edid:..."
 * stable-monitor id (see shared/xis_outputs.h), or "*" -- to the plain
 * connector name it currently refers to, via the same shared, canonical
 * xis_resolve_output() every other kidesktop program (xisback, kiconfd)
 * already uses for this. Unlike resolve_output_geometry() below (a hot
 * path that special-cases only the edid: prefix, to avoid this same
 * XRRGetScreenResourcesCurrent() round trip twice on every single
 * geometry resolve -- see its own comment), this one is for callers that
 * need a *name*, not a geometry, and aren't called anywhere near that
 * often: pager.c's same_output_only, and ewmh_kiwm_current_desktop_for_
 * output() (and everything built on it -- ewmh_resolve_active_for_
 * output(), tasklist.c/winctl.c, and globalmenu.c's own same_output_only
 * filter), all of which need to compare a panel's configured output
 * against kiwm's own _KIWM_OUTPUTS (always plain connector names, never
 * edid: ids) in the same plain-name terms. Without this, comparing an
 * unresolved edid: id (the common case once a panel's output has ever
 * been set via kiconf's own output combo box) against that list would
 * silently never match anything, and every one of those "restrict to
 * this panel's own output" features would fall back to treating every
 * output as this one's own -- looking exactly as if the feature were
 * off despite the config asking for it. Returns 0 (leaving `out`
 * untouched) for "*", or a name that doesn't currently resolve to a
 * connected output (edid: or plain -- unlike the hot path below, a
 * stale/disconnected plain name is caught here too, not just edid:
 * ids); 1 otherwise. */
int panel_resolve_output_name(const char *name, char *out, size_t outsz)
{
    return xis_resolve_output(g_dpy, name, out, outsz, 0);
}

/* *out_hz is left at 0 if the CRTC's current mode has no usable timing
 * info to compute one from -- callers should treat that as "unknown",
 * not "the output truly refreshes at 0Hz".
 *
 * `name` can also be an "edid:..." stable-monitor id (see
 * shared/xis_outputs.h) instead of a literal connector name -- resolved
 * fresh, live, right here, every call, so a connector rename between two
 * calls never needs any reconcile step for these the way a plain saved
 * name does (see build_output_rename_map() below, which only ever
 * touches plain-name panels). Deliberately doesn't just call
 * panel_resolve_output_name() for every name unconditionally: this runs
 * on every geometry resolve (panel move, RandR event, the periodic
 * reconcile poll), a hot path, and that would mean two full
 * XRRGetScreenResourcesCurrent()-plus-output-loop passes (one inside
 * xis_resolve_output(), one right here) for the common plain-name case
 * that needs only one. */
static int resolve_output_geometry(const char *name, int *ox, int *oy, int *ow, int *oh, double *out_hz)
{
    char resolved[XIS_OUTPUT_STR_LEN];
    if (strncmp(name, "edid:", 5) == 0) {
        /* forced=0: see xis_list_outputs()'s own doc comment on
         * `forced`; correct without ever forcing here because main()
         * forces one poll at startup before the first load_config(),
         * enough for every later cached read this session to see fresh
         * EDID -- RandR-change events keep the cache itself current
         * after that. */
        if (!xis_resolve_output(g_dpy, name, resolved, sizeof(resolved), 0)) {
            return 0;
        }
        name = resolved;
    }
    XRRScreenResources *res = XRRGetScreenResourcesCurrent(g_dpy, g_root);
    if (!res) {
        return 0;
    }
    int found = 0;
    for (int i = 0; i < res->noutput && !found; i++) {
        XRROutputInfo *oi = XRRGetOutputInfo(g_dpy, res, res->outputs[i]);
        if (oi && oi->connection == RR_Connected && oi->crtc && strcmp(oi->name, name) == 0) {
            XRRCrtcInfo *ci = XRRGetCrtcInfo(g_dpy, res, oi->crtc);
            if (ci) {
                *ox = ci->x;
                *oy = ci->y;
                *ow = (int)ci->width;
                *oh = (int)ci->height;
                *out_hz = 0;
                for (int m = 0; m < res->nmode; m++) {
                    if (res->modes[m].id != ci->mode) {
                        continue;
                    }
                    XRRModeInfo *mi = &res->modes[m];
                    if (mi->hTotal == 0 || mi->vTotal == 0) {
                        break;
                    }
                    /* Same formula xrandr itself uses to print "60.00*" etc. */
                    double vtotal = mi->vTotal;
                    if (mi->modeFlags & RR_DoubleScan) {
                        vtotal *= 2;
                    }
                    if (mi->modeFlags & RR_Interlace) {
                        vtotal /= 2;
                    }
                    *out_hz = (double)mi->dotClock / ((double)mi->hTotal * vtotal);
                    break;
                }
                found = 1;
                XRRFreeCrtcInfo(ci);
            }
        }
        if (oi) {
            XRRFreeOutputInfo(oi);
        }
    }
    XRRFreeScreenResources(res);
    return found;
}

int panel_resolve_own_output(const Panel *p, char *out, size_t outsz)
{
    return panel_resolve_output_name(p->output, out, outsz);
}

/* Public wrapper around resolve_output_geometry() for widgets that only
 * need an output's real pixel size by name (pager.c's proportional-square
 * mode) -- 0 if the output isn't currently connected. */
int panel_lookup_output_size(const char *name, int *out_w, int *out_h)
{
    int ox, oy, ow, oh;
    double hz;
    if (!resolve_output_geometry(name, &ox, &oy, &ow, &oh, &hz)) {
        return 0;
    }
    *out_w = ow;
    *out_h = oh;
    return 1;
}

/* Same, but also reporting the output's origin in root coordinates --
 * pager.c's window-outline mode needs it to map a window's root-relative
 * position into the miniature of the output it lives on. */
int panel_lookup_output_rect(const char *name, int *out_x, int *out_y, int *out_w, int *out_h)
{
    double hz;
    return resolve_output_geometry(name, out_x, out_y, out_w, out_h, &hz);
}

/* Name of the RandR-designated primary output (xrandr --output X --primary),
 * or 0 if none is set/RandR is unavailable -- used only when writing a
 * first-run default config (see write_default_config_if_missing()), so a
 * multi-monitor session's default panel lands on the right screen instead
 * of spanning every monitor combined ("*"). */
static int get_primary_output_name(char *out, size_t outsz)
{
    RROutput primary = XRRGetOutputPrimary(g_dpy, g_root);
    if (!primary) {
        return 0;
    }
    XRRScreenResources *res = XRRGetScreenResourcesCurrent(g_dpy, g_root);
    if (!res) {
        return 0;
    }
    int found = 0;
    XRROutputInfo *oi = XRRGetOutputInfo(g_dpy, res, primary);
    if (oi && oi->connection == RR_Connected) {
        snprintf(out, outsz, "%s", oi->name);
        found = 1;
    }
    if (oi) {
        XRRFreeOutputInfo(oi);
    }
    XRRFreeScreenResources(res);
    return found;
}

/* First run (no $XDG_CONFIG_HOME/xispanel.conf yet): rather than the
 * daemon silently running with zero panels -- which looks exactly like
 * xispanel isn't working at all -- write a minimal but usable default:
 * one panel at the bottom edge of the primary output (or "*", the whole
 * virtual screen, if RandR has no primary set -- equivalent on a
 * single-monitor session anyway), with launcher+tasklist on the left and
 * tray+clock pushed to the right edge by a spacer in between.
 * Deliberately no THEME line here: without one, alloc_panel()'s built-in
 * dark colors and fontconfig's default font are used. xispanel reads no
 * other desktop's configuration to fill those in -- xispanel.conf is the
 * only source of truth (a first-run session-import pass, seeding this
 * file from whatever KDE/GTK config the user already has, belongs to
 * kiconfd, not here). */
static void write_default_config_if_missing(void)
{
    if (xis_file_or_backup_exists(g_configpath)) {
        return;
    }
    char output[64];
    if (!get_primary_output_name(output, sizeof(output))) {
        snprintf(output, sizeof(output), "*");
    }
    char sf_tmp[PATH_MAX + 8];
    xis_write_tmpname(g_configpath, sf_tmp, sizeof(sf_tmp));
    FILE *f = xis_write_open(sf_tmp, g_configpath);
    if (!f) {
        fprintf(stderr, "xispanel: could not write default config to %s: %s\n", g_configpath, strerror(errno));
        return;
    }
    fprintf(f,
            "PANEL\tmain\t%s\tedge=bottom\tpct=100\tthickness=32\tmode=dock\n"
            "WIDGET\tmain\t0\txisserve\n"
            "WIDGET\tmain\t1\tpager	show_windows=yes\n"
            "WIDGET\tmain\t2\ttasklist\tmode=wide group=yes same_output=yes icon_padding=6 show_thumbs=yes\n"
            "WIDGET\tmain\t3\tspacer\n"
            "WIDGET\tmain\t4\tvolume\n"
            "WIDGET\tmain\t5\tenergy\n"
            "WIDGET\tmain\t6\ttray icon_padding=5\n"
            "WIDGET\tmain\t7\tclock\n",
            output);
    xis_write_commit(f, sf_tmp, g_configpath, xis_check_lines);
    fprintf(stderr, "xispanel: no config found, wrote a default panel to %s\n", g_configpath);
}

/* Offset along the edge for align=, given the room the panel leaves free
 * on it (edge length minus the panel's own length). */
static int panel_align_offset(const Panel *p, int slack)
{
    switch (p->align) {
    case PANEL_ALIGN_START:
        return 0;
    case PANEL_ALIGN_END:
        return slack;
    default:
        return slack / 2;
    }
}

/* follow_wm_gap=: how far the bar floats off its screen edge and off both
 * ends of it. The strut (panel_apply_strut()) is measured to the bar's far
 * side, so it includes this and the WM's own gap starts past it. */
int panel_edge_margin(const Panel *p)
{
    return p->follow_wm_gap ? p->gap_now : 0;
}

/* kiwm's current window_gap on the output this panel sits on (output "*"
 * or one kiwm doesn't list counts as the first). */
int panel_read_wm_gap(const Panel *p)
{
    char names[16][64];
    int n = 0;
    int idx = 0;
    /* output= may be an "edid:..." stable id; _KIWM_OUTPUTS is connector
     * names only, so without resolving it every such panel read output 0's
     * gap. */
    char resolved[XIS_OUTPUT_STR_LEN];
    const char *want = p->output;
    if (strncmp(want, "edid:", 5) == 0 && panel_resolve_output_name(want, resolved, sizeof(resolved))) {
        want = resolved;
    }
    if (ewmh_kiwm_get_outputs(names, 16, &n)) {
        for (int i = 0; i < n; i++) {
            if (strcmp(names[i], want) == 0) {
                idx = i;
                break;
            }
        }
    }
    return ewmh_kiwm_get_window_gap(idx);
}

/* The room along the panel's edge that pct=/align= divide up: the output's
 * width (top/bottom) or height (left/right), minus the margin at each end. */
static int panel_edge_len(const Panel *p)
{
    int full = (p->edge == EDGE_TOP || p->edge == EDGE_BOTTOM) ? p->out_w : p->out_h;
    return full - 2 * panel_edge_margin(p);
}

/* The longest the bar can ever be along its edge (pct=), regardless of
 * where min_pct= autosize has it right now. */
int panel_full_len(const Panel *p)
{
    return panel_edge_len(p) * p->pct / 100;
}

static void panel_resolve_geometry(Panel *p)
{
    /* A container popup lives on whatever output its owner widget's
     * panel is on -- its own PANEL line's output field only matters for
     * the unlinked fallback (see link_containers()). */
    const char *output = (p->mode == MODE_CONTAINER && p->owner) ? p->owner->panel->output : p->output;
    if (strcmp(output, "*") != 0 &&
        resolve_output_geometry(output, &p->out_x, &p->out_y, &p->out_w, &p->out_h, &p->out_refresh_hz)) {
        /* matched */
    } else {
        if (strcmp(output, "*") != 0) {
            fprintf(stderr, "xispanel: panel '%s': output '%s' not found, falling back to full screen\n", p->name, output);
        }
        p->out_x = 0;
        p->out_y = 0;
        p->out_w = DisplayWidth(g_dpy, g_screen);
        p->out_h = DisplayHeight(g_dpy, g_screen);
        p->out_refresh_hz = 0; /* spans every output ("*") or none matched -- no single rate applies */
    }

    p->thickness = p->thickness_cfg;

    if (p->mode == MODE_CONTAINER) {
        /* Widgets run along the owner panel's own axis (a horizontal
         * panel opens a horizontal popup, rows stacking away from the
         * panel; a vertical one opens columns) -- so the popup's layout
         * and its widgets' orientation match the bar it hangs off of.
         * Size comes from the content (panel_layout()) and the position
         * from the owner widget at open time (container_place()); 1x1 is
         * just so the window can be created now. */
        if (p->owner) {
            p->edge = p->owner->panel->edge;
        }
        p->w = 1;
        p->h = 1;
        p->x = p->out_x;
        p->y = p->out_y;
        p->hidden_x = p->x;
        p->hidden_y = p->y;
        return;
    }

    int m = panel_edge_margin(p);
    int len = panel_edge_len(p);

    if (p->edge == EDGE_TOP || p->edge == EDGE_BOTTOM) {
        p->w = len * p->pct / 100;
        p->h = p->thickness;
        p->x = p->out_x + m + panel_align_offset(p, len - p->w);
        p->y = (p->edge == EDGE_TOP) ? p->out_y + m : (p->out_y + p->out_h - p->thickness - m);
        p->hidden_x = p->x;
        p->hidden_y = (p->edge == EDGE_TOP) ? (p->out_y - p->thickness) : (p->out_y + p->out_h);
    } else {
        p->h = len * p->pct / 100;
        p->w = p->thickness;
        p->y = p->out_y + m + panel_align_offset(p, len - p->h);
        p->x = (p->edge == EDGE_LEFT) ? p->out_x + m : (p->out_x + p->out_w - p->thickness - m);
        p->hidden_y = p->y;
        p->hidden_x = (p->edge == EDGE_LEFT) ? (p->out_x - p->thickness) : (p->out_x + p->out_w);
    }
}

/* ------------------------------------------------------------------ */
/* strut (dock mode)                                                    */
/* ------------------------------------------------------------------ */

static void panel_apply_strut(Panel *p)
{
    if (p->mode != MODE_DOCK) {
        return;
    }
    /* _NET_WM_STRUT_PARTIAL: left, right, top, bottom, left_start_y,
     * left_end_y, right_start_y, right_end_y, top_start_x, top_end_x,
     * bottom_start_x, bottom_end_x */
    long strut[12] = {0};
    long strut4[4] = {0};
    switch (p->edge) {
    case EDGE_TOP:
        strut[2] = p->y + p->h; /* distance from top of screen */
        strut[8] = p->x;
        strut[9] = p->x + p->w - 1;
        strut4[2] = strut[2];
        break;
    case EDGE_BOTTOM:
        strut[3] = DisplayHeight(g_dpy, g_screen) - p->y;
        strut[10] = p->x;
        strut[11] = p->x + p->w - 1;
        strut4[3] = strut[3];
        break;
    case EDGE_LEFT:
        strut[0] = p->x + p->w;
        strut[4] = p->y;
        strut[5] = p->y + p->h - 1;
        strut4[0] = strut[0];
        break;
    case EDGE_RIGHT:
        strut[1] = DisplayWidth(g_dpy, g_screen) - p->x;
        strut[6] = p->y;
        strut[7] = p->y + p->h - 1;
        strut4[1] = strut[1];
        break;
    }
    XChangeProperty(g_dpy, p->win, g_atom_wm_strut_partial, XA_CARDINAL, 32, PropModeReplace, (unsigned char *)strut, 12);
    XChangeProperty(g_dpy, p->win, g_atom_wm_strut, XA_CARDINAL, 32, PropModeReplace, (unsigned char *)strut4, 4);
}

/* ------------------------------------------------------------------ */
/* window / cairo surface creation                                      */
/* ------------------------------------------------------------------ */

static void panel_pick_visual(Panel *p)
{
    XVisualInfo vinfo;
    if (XMatchVisualInfo(g_dpy, g_screen, 32, TrueColor, &vinfo)) {
        p->visual = vinfo.visual;
        p->depth = vinfo.depth;
        p->cmap = XCreateColormap(g_dpy, g_root, p->visual, AllocNone);
    } else {
        /* No ARGB visual available (no compositor advertising one): fall
         * back to the default visual. Backgrounds configured with alpha
         * < 1 will just render fully opaque. */
        p->visual = DefaultVisual(g_dpy, g_screen);
        p->depth = DefaultDepth(g_dpy, g_screen);
        p->cmap = DefaultColormap(g_dpy, g_screen);
    }
}

static Window panel_create_window(Panel *p, int x, int y, int w, int h)
{
    /* dock mode needs to be a WM-managed window: this KWin fork's strut
     * handling (workspace.cpp's updateClientArea()) only walks its list of
     * managed clients, never the separate unmanaged/override-redirect list
     * -- so an override-redirect panel can set _NET_WM_STRUT_PARTIAL all it
     * wants and no screen space will ever actually be reserved. overlay/
     * autohide don't need struts at all, so they stay override-redirect to
     * avoid the WM ever touching their position (matters for the autohide
     * slide animation). */
    int managed = (p->mode == MODE_DOCK);

    XSetWindowAttributes attrs;
    memset(&attrs, 0, sizeof(attrs));
    attrs.override_redirect = managed ? False : True;
    attrs.colormap = p->cmap;
    attrs.border_pixel = 0;
    attrs.background_pixel = 0;
    /* PropertyChangeMask: needed for _X_DENSITY_REQUESTED (see density.c) --
     * a compositor writes that directly onto this window. */
    attrs.event_mask =
        ButtonPressMask | ButtonReleaseMask | EnterWindowMask | LeaveWindowMask | PointerMotionMask | ExposureMask |
        PropertyChangeMask;

    Window win = XCreateWindow(g_dpy, g_root, x, y, (unsigned)w, (unsigned)h, 0, p->depth, InputOutput, p->visual,
                                CWOverrideRedirect | CWColormap | CWBorderPixel | CWBackPixel | CWEventMask, &attrs);

    char title[64];
    snprintf(title, sizeof(title), "xispanel:%s", p->name);
    XStoreName(g_dpy, win, title);
    XClassHint ch = {(char *)"xispanel", (char *)"xispanel"};
    XSetClassHint(g_dpy, win, &ch);

    /* A container popup is announced as a popup menu, not a dock: it's
     * transient and sits beside the bar, and a compositor's per-type
     * effects (menu fade/slide vs. dock treatment) should see it that way. */
    Atom type = (p->mode == MODE_CONTAINER) ? g_atom_wm_window_type_popup_menu : g_atom_wm_window_type_dock;
    XChangeProperty(g_dpy, win, g_atom_wm_window_type, XA_ATOM, 32, PropModeReplace, (unsigned char *)&type, 1);
    xdnd_set_aware(win); /* see xdnd.c */

    if (managed) {
        /* ICCCM input=False: never wants keyboard focus, so click-to-focus
         * policies must never give it focus (mouse clicks still work --
         * ButtonPress delivery doesn't require focus). */
        XWMHints hints;
        memset(&hints, 0, sizeof(hints));
        hints.flags = InputHint;
        hints.input = False;
        XSetWMHints(g_dpy, win, &hints);

        /* ICCCM PPosition: tells the WM the position was chosen by the
         * application, not left to the placement policy -- otherwise a
         * managed window's initial x/y is only a hint some WMs ignore. */
        XSizeHints sh;
        memset(&sh, 0, sizeof(sh));
        sh.flags = PPosition | PSize;
        sh.x = x;
        sh.y = y;
        sh.width = w;
        sh.height = h;
        XSetWMNormalHints(g_dpy, win, &sh);

        /* Initial _NET_WM_STATE: read by the WM at manage() time, same as
         * if these had been requested via a _NET_WM_STATE client message
         * after mapping. Keeps the panel out of the taskbar/pager despite
         * now being a real managed window. */
        Atom states[2] = {g_atom_net_wm_state_skip_taskbar, g_atom_net_wm_state_skip_pager};
        XChangeProperty(g_dpy, win, g_atom_net_wm_state, XA_ATOM, 32, PropModeReplace, (unsigned char *)states, 2);

        /* All desktops. */
        long all_desktops = -1;
        XChangeProperty(g_dpy, win, g_atom_net_wm_desktop, XA_CARDINAL, 32, PropModeReplace,
                         (unsigned char *)&all_desktops, 1);
    }

    return win;
}

static Window panel_create_sensor(Panel *p)
{
    XSetWindowAttributes attrs;
    memset(&attrs, 0, sizeof(attrs));
    attrs.override_redirect = True;
    attrs.background_pixel = BlackPixel(g_dpy, g_screen);
    attrs.event_mask = EnterWindowMask;

    int sx, sy, sw, sh;
    if (p->edge == EDGE_TOP || p->edge == EDGE_BOTTOM) {
        sx = p->x;
        sy = (p->edge == EDGE_TOP) ? p->out_y : (p->out_y + p->out_h - 1);
        sw = p->w;
        sh = 1;
    } else {
        sx = (p->edge == EDGE_LEFT) ? p->out_x : (p->out_x + p->out_w - 1);
        sy = p->y;
        sw = 1;
        sh = p->h;
    }

    Window win = XCreateWindow(g_dpy, g_root, sx, sy, (unsigned)sw, (unsigned)sh, 0, CopyFromParent, InputOutput,
                                DefaultVisual(g_dpy, g_screen), CWOverrideRedirect | CWBackPixel | CWEventMask, &attrs);
    /* A drag reaching the edge gets no EnterNotify (the drag source holds
     * the pointer grab); XDND is what reveals the panel then -- xdnd.c. */
    xdnd_set_aware(win);
    XMapWindow(g_dpy, win);
    /* Must stay on top (not lowered) or it would sit behind whatever else
     * occupies that screen edge and never receive the EnterNotify that
     * triggers the show animation -- X only delivers pointer-crossing
     * events to the topmost window under the pointer. */
    XRaiseWindow(g_dpy, win);
    return win;
}

/* ------------------------------------------------------------------ */
/* 9-slice PNG background theme                                        */
/* ------------------------------------------------------------------ */

/* Launches `cmd` as an independent user application (see xispanel.h's
 * doc comment). One line because every part of what "independent"
 * actually takes -- the double fork, the `exec` that keeps no shell
 * around, and the transient systemd scope that stops the app from being
 * a member of xispanel's own cgroup -- lives in shared/xis_spawn.c,
 * shared with xisserve's identically-named wrapper. */
void run_detached(const char *cmd)
{
    xis_spawn_detached(cmd);
}

/* Sidecar "measurements" file for a 9-slice bg_image: plain key=value
 * lines (left/top/right/bottom, pixels in the *source image*), same
 * spirit as the rest of this program's config format. Missing file or
 * missing keys just default that inset to 0 -- a 0-everywhere slice
 * degrades to a plain full-image stretch, not an error, so a theme author
 * can start simple. */
static void load_slice_file_quiet(const char *path, int *l, int *t, int *r, int *b)
{
    *l = *t = *r = *b = 0;
    if (!path[0]) {
        return;
    }
    FILE *f = fopen(path, "r");
    if (!f) {
        return;
    }
    char line[128];
    while (fgets(line, sizeof(line), f)) {
        int v;
        if (sscanf(line, "left=%d", &v) == 1) {
            *l = v;
        } else if (sscanf(line, "top=%d", &v) == 1) {
            *t = v;
        } else if (sscanf(line, "right=%d", &v) == 1) {
            *r = v;
        } else if (sscanf(line, "bottom=%d", &v) == 1) {
            *b = v;
        }
    }
    fclose(f);
}

/* Same, but warning when the file is missing -- bg.png's own sidecar is
 * the one case where its absence is more likely a mistake than a choice
 * (a stretched panel background rarely looks intentional). */
static void load_slice_file(const char *path, int *l, int *t, int *r, int *b)
{
    if (path[0] && access(path, R_OK) != 0) {
        fprintf(stderr, "xispanel: could not open theme slice file '%s', using 0-inset (full stretch)\n", path);
    }
    load_slice_file_quiet(path, l, t, r, b);
}

/* KiDesktop's central theme (kiconfd.conf's theme=, saved by kiconf's
 * Aparencia tab) -- resolved once, lazily, the first time a panel's own
 * `theme=` doesn't have a file this program is looking for, and cached
 * here for the rest of the run (xispanel never watches kiconfd.conf, same
 * as it never watches its own xispanel.conf outside of RELOAD). Empty
 * after resolution means there isn't one, so every lookup falls through
 * to this program's plain bg=/fg= colors, unchanged from before this
 * existed. */
static char g_central_theme_dir[PATH_MAX];
static int g_central_theme_resolved = 0;

static void read_central_theme_name(char *out, size_t outsz)
{
    out[0] = '\0';
    char path[PATH_MAX];
    const char *xdg = getenv("XDG_CONFIG_HOME");
    if (xdg && *xdg) {
        snprintf(path, sizeof(path), "%s/kiconfd.conf", xdg);
    } else {
        snprintf(path, sizeof(path), "%s/.config/kiconfd.conf", getenv("HOME") ? getenv("HOME") : "/tmp");
    }
    FILE *f = fopen(path, "r");
    if (!f) {
        return;
    }
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        char *eq = strchr(line, '=');
        if (!eq) {
            continue;
        }
        *eq = '\0';
        char *key = line;
        while (*key == ' ' || *key == '\t') {
            key++;
        }
        char *kend = key + strlen(key);
        while (kend > key && (kend[-1] == ' ' || kend[-1] == '\t')) {
            *--kend = '\0';
        }
        if (strcmp(key, "theme") != 0) {
            continue;
        }
        char *val = eq + 1;
        while (*val == ' ' || *val == '\t') {
            val++;
        }
        val[strcspn(val, "\r\n")] = '\0';
        snprintf(out, outsz, "%s", val);
        break;
    }
    fclose(f);
}

/* Resolves a bare theme name to an actual folder, trying the two real
 * install locations and the source-tree `themes/` folder relative to the
 * current directory (same spots kiwm's own find_theme_file() tries, see
 * kiwm/decoration.c) -- first existing directory wins. */
static int resolve_theme_dir(const char *name, char *out, size_t outsz)
{
    char home_base[PATH_MAX];
    const char *home = getenv("HOME");
    snprintf(home_base, sizeof(home_base), "%s/.local/share/kidesktop/themes", home ? home : "");
    const char *bases[] = {
        "/usr/share/kidesktop/themes", "/usr/local/share/kidesktop/themes", home_base, "../themes", "./themes", "themes",
    };
    for (size_t i = 0; i < sizeof(bases) / sizeof(bases[0]); i++) {
        snprintf(out, outsz, "%s/%s", bases[i], name);
        struct stat st;
        if (stat(out, &st) == 0 && S_ISDIR(st.st_mode)) {
            return 1;
        }
    }
    return 0;
}

static const char *get_central_theme_dir(void)
{
    if (!g_central_theme_resolved) {
        g_central_theme_resolved = 1;
        char name[NAME_MAX];
        read_central_theme_name(name, sizeof(name));
        if (!name[0] || !resolve_theme_dir(name, g_central_theme_dir, sizeof(g_central_theme_dir))) {
            g_central_theme_dir[0] = '\0';
        }
    }
    return g_central_theme_dir[0] ? g_central_theme_dir : NULL;
}

/* Live central-theme reload: inotify on the config directory (not the
 * file -- saves go through tmp+rename) filtered to kiconfd.conf, plus
 * the current theme folder. Zero cost at rest: the fd joins the main
 * select(). A hit schedules the same reload_all_panels() RELOAD uses,
 * debounced so one save's event burst coalesces. */
static void theme_watch_arm(void)
{
    if (g_theme_watch_fd < 0)
        return;
    if (g_theme_watch_dir_wd >= 0) {
        inotify_rm_watch(g_theme_watch_fd, g_theme_watch_dir_wd);
        g_theme_watch_dir_wd = -1;
    }
    const char *central = get_central_theme_dir();
    if (central)
        g_theme_watch_dir_wd = inotify_add_watch(g_theme_watch_fd, central,
                                                 IN_CLOSE_WRITE | IN_MOVED_TO | IN_DELETE | IN_CREATE);
}

static void theme_watch_init(void)
{
    g_theme_watch_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (g_theme_watch_fd < 0)
        return;
    char dir[PATH_MAX];
    const char *xdg = getenv("XDG_CONFIG_HOME");
    if (xdg && *xdg)
        snprintf(dir, sizeof(dir), "%s", xdg);
    else
        snprintf(dir, sizeof(dir), "%s/.config", getenv("HOME") ? getenv("HOME") : "/tmp");
    g_theme_watch_conf_wd = inotify_add_watch(g_theme_watch_fd, dir,
                                              IN_CLOSE_WRITE | IN_MOVED_TO | IN_DELETE | IN_CREATE);
    theme_watch_arm();
}

static void theme_watch_drain(void)
{
    char buf[4096];
    ssize_t n;
    int hit = 0;
    while ((n = read(g_theme_watch_fd, buf, sizeof(buf))) > 0) {
        for (char *p = buf; p < buf + n;) {
            struct inotify_event *ev = (struct inotify_event *)p;
            if (ev->wd == g_theme_watch_dir_wd)
                hit = 1;
            else if (ev->wd == g_theme_watch_conf_wd && ev->len &&
                     strcmp(ev->name, "kiconfd.conf") == 0)
                hit = 1;
            p += sizeof(struct inotify_event) + ev->len;
        }
    }
    if (hit)
        g_theme_reload_due = now_ms() + 80;
}

/* Resolves "<theme>/<relname>" against p's own theme_path first, falling
 * back to KiDesktop's central theme (see get_central_theme_dir() above)
 * only when p's own theme doesn't have this particular file -- a panel
 * theme missing a file (or with none configured at all) still gets it
 * from the central theme if there is one, per file, exactly like kiwm's
 * own find_theme_file(). Returns true and fills `out` with the winning
 * path, or false if neither has it. */
static int panel_find_theme_file(Panel *p, const char *relname, char *out, size_t outsz)
{
    if (p->theme_path[0]) {
        if (xis_fmt_fits(out, outsz, "%s/%s", p->theme_path, relname) && access(out, R_OK) == 0) {
            return 1;
        }
    }
    const char *central = get_central_theme_dir();
    if (central) {
        snprintf(out, outsz, "%s/%s", central, relname);
        if (access(out, R_OK) == 0) {
            return 1;
        }
    }
    return 0;
}

/* Loads (or reloads) p's bg_image_surface + slice insets from its
 * currently configured theme_path, falling back to KiDesktop's central
 * theme -- a folder containing fixed-named files (bg.png, bg.slice)
 * rather than separately-pointed-to files, so a theme can grow more files
 * later without new config keys. Called once from panel_activate() --
 * config paths don't change without a full RELOAD, which tears down and
 * re-activates every panel anyway. */
static void panel_load_bg_image(Panel *p)
{
    if (p->bg_image_surface) {
        cairo_surface_destroy(p->bg_image_surface);
        p->bg_image_surface = NULL;
    }
    char path[PATH_MAX];
    if (!panel_find_theme_file(p, "bg.png", path, sizeof(path))) {
        return;
    }
    p->bg_image_surface = xis_icon_load_image(path);
    if (!p->bg_image_surface) {
        fprintf(stderr, "xispanel: panel '%s': could not load theme background '%s', falling back to bg color\n",
                p->name, path);
        return;
    }
    if (panel_find_theme_file(p, "bg.slice", path, sizeof(path))) {
        load_slice_file(path, &p->bg_slice_l, &p->bg_slice_t, &p->bg_slice_r, &p->bg_slice_b);
    }
}

/* Sidecar grid measurements for btns.png -- unlike bg.png/bg.slice's 9-slice
 * insets, this is a plain fixed cell size (no stretching), so it only has
 * two keys. Defaults match kiwm's fallback (its own titlebar button size)
 * closely enough to look reasonable before any real theme is applied;
 * winctl.c scales whatever cell size is loaded to fit its own button slot
 * anyway (see winctl_paint()), so an exact match isn't required. */
static void load_btns_slice_file(const char *path, int *cell_w, int *cell_h)
{
    *cell_w = 24;
    *cell_h = 24;
    FILE *f = fopen(path, "r");
    if (!f) {
        return;
    }
    char line[128];
    int v;
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "cell_width=%d", &v) == 1) {
            *cell_w = v;
        } else if (sscanf(line, "cell_height=%d", &v) == 1) {
            *cell_h = v;
        }
    }
    fclose(f);
}

/* Loads (or reloads) p's btns_image_surface + cell size from the same
 * theme_path bg.png/bg.slice already come from -- btns.png/btns.slice, the
 * window-control button sprite sheet (see the Panel struct's doc comment
 * for the fixed column/row grid it follows). Independent of whether
 * bg.png loaded: a theme missing one file doesn't take the other down.
 * Called from panel_activate() right after panel_load_bg_image(). */
static void panel_load_btns_image(Panel *p)
{
    if (p->btns_image_surface) {
        cairo_surface_destroy(p->btns_image_surface);
        p->btns_image_surface = NULL;
    }
    char path[PATH_MAX];
    if (!panel_find_theme_file(p, "btns.png", path, sizeof(path))) {
        /* Not a warning like bg.png's: btns.png is the newer, optional
         * half of a theme -- plenty of valid themes (e.g. one authored
         * before winctl.c consumed this) only ship bg.png/bg.slice. */
        return;
    }
    p->btns_image_surface = xis_icon_load_image(path);
    if (!p->btns_image_surface) {
        return;
    }
    if (!panel_find_theme_file(p, "btns.slice", path, sizeof(path))) {
        path[0] = '\0';
    }
    load_btns_slice_file(path, &p->btns_cell_w, &p->btns_cell_h);
}

/* Loads one bitmap skin (<theme>/<name>.png + <name>.slice) into `skin`.
 * The sidecar carries the 9-slice insets (the same left/top/right/bottom
 * keys bg.png's does -- they apply to every row alike) plus
 * cell_width=/cell_height=, whose defaults are the image's own full width
 * and height, so a single-row skin needs only the insets. The row count
 * is the image height divided by cell_height, capped at the four states
 * the SKIN_* enum defines. A missing file is silent and leaves the skin
 * unloaded: every skin is optional, and its absence just means the
 * caller's own Cairo drawing stays in charge. */
static void panel_load_skin(Panel *p, const char *name, PanelSkin *skin)
{
    if (skin->surface) {
        cairo_surface_destroy(skin->surface);
    }
    memset(skin, 0, sizeof(*skin));
    char relname[NAME_MAX], path[PATH_MAX];
    snprintf(relname, sizeof(relname), "%s.png", name);
    if (!panel_find_theme_file(p, relname, path, sizeof(path))) {
        return;
    }
    skin->surface = xis_icon_load_image(path);
    if (!skin->surface) {
        return;
    }
    int img_w = cairo_image_surface_get_width(skin->surface);
    int img_h = cairo_image_surface_get_height(skin->surface);

    snprintf(relname, sizeof(relname), "%s.slice", name);
    if (!panel_find_theme_file(p, relname, path, sizeof(path))) {
        path[0] = '\0';
    }
    load_slice_file_quiet(path, &skin->l, &skin->t, &skin->r, &skin->b);
    skin->cell_w = img_w;
    skin->cell_h = img_h;
    FILE *f = fopen(path, "r");
    if (f) {
        char line[128];
        int v;
        while (fgets(line, sizeof(line), f)) {
            if (sscanf(line, "cell_width=%d", &v) == 1 && v > 0) {
                skin->cell_w = v;
            } else if (sscanf(line, "cell_height=%d", &v) == 1 && v > 0) {
                skin->cell_h = v;
            }
        }
        fclose(f);
    }
    if (skin->cell_w > img_w) {
        skin->cell_w = img_w;
    }
    if (skin->cell_h > img_h) {
        skin->cell_h = img_h;
    }
    skin->rows = skin->cell_h > 0 ? img_h / skin->cell_h : 0;
    if (skin->rows > SKIN_ATTENTION + 1) {
        skin->rows = SKIN_ATTENTION + 1;
    }
    if (skin->rows < 1) {
        cairo_surface_destroy(skin->surface);
        memset(skin, 0, sizeof(*skin));
        fprintf(stderr, "xispanel: panel '%s': theme's %s.png has no usable rows, ignoring it\n", p->name, name);
    }
}

static void panel_free_skin(PanelSkin *skin)
{
    if (skin->surface) {
        cairo_surface_destroy(skin->surface);
    }
    memset(skin, 0, sizeof(*skin));
}

/* Loads every skin file a theme may ship. Each is independent: one
 * missing (or broken) file never affects the others. */
static void panel_load_skins(Panel *p)
{
    panel_load_skin(p, "tasks", &p->tasks_skin);
    panel_load_skin(p, "button", &p->button_skin);
    panel_load_skin(p, "menu", &p->menu_skin);
    panel_load_skin(p, "menuitem", &p->menuitem_skin);
    panel_load_skin(p, "pager", &p->pager_skin);
    panel_load_skin(p, "bar", &p->bar_skin);
}

/* Reads the theme folder's `colors` file -- the same one kiwm reads for
 * its titlebar (see kiwm/README.md's "Theming"). xispanel takes only the
 * handful of keys that mean something for a panel:
 *
 *   bg_active / fg_active  -> this panel's bg/fg, but ONLY when the THEME
 *                             line didn't set bg=/fg= itself (an explicit
 *                             config value always wins over the theme
 *                             folder, same layering bg.png already has
 *                             against bg=).
 *   font_size              -> same rule, against THEME's font_size=.
 *   border_radius          -> rounded panel corners, via the SHAPE
 *                             extension (no compositor needed), the same
 *                             1/2/4-number form kiwm accepts.
 *   title_shadow(_offset)  -> drop shadow under every text xispanel draws
 *                             (task titles, menu items, tooltips...),
 *                             exactly the keys and #rrggbb[aa]/"dx dy"
 *                             grammar kiwm reads for its own titlebar text.
 *   font_weight            -> base weight for that same text, kiwm's own
 *                             names ("bold", "semibold", ...) or a raw
 *                             100-1000 Pango weight number.
 *   title_outline(_width)  -> stroke around the glyphs of that same text,
 *                             again the same #rrggbb[aa]/pixel-width keys
 *                             kiwm reads for its titlebar text.
 *
 * `font=` is deliberately not read here: the font face is process-global
 * and resolved before any panel exists, so config_scan_globals() reads it
 * from the theme instead (see there). Every other key in the file is
 * kiwm's business and ignored, not an error -- one folder, two programs,
 * each taking what applies to it. */
static void panel_load_theme_colors(Panel *p)
{
    p->border_radius = 0;
    p->text_shadow = 0;
    p->text_shadow_dx = p->text_shadow_dy = 1.0; /* kiwm's own default offset */
    p->font_weight = 400; /* PANGO_WEIGHT_NORMAL */
    p->text_outline = 0;
    p->text_outline_width = 1.0;
    char path[PATH_MAX];
    if (!panel_find_theme_file(p, "colors", path, sizeof(path))) {
        return;
    }
    FILE *f = fopen(path, "r");
    if (!f) {
        return;
    }
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        size_t len = strlen(line);
        while (len && (line[len - 1] == '\n' || line[len - 1] == '\r' || line[len - 1] == ' ')) {
            line[--len] = 0;
        }
        if (line[0] == '#' || !line[0]) {
            continue;
        }
        char value[64];
        if (!p->cfg_has_bg && sscanf(line, "bg_active=%63s", value) == 1) {
            parse_hex_color(value, &p->bg_r, &p->bg_g, &p->bg_b, &p->bg_a);
        } else if (!p->cfg_has_fg && sscanf(line, "fg_active=%63s", value) == 1) {
            parse_hex_color(value, &p->fg_r, &p->fg_g, &p->fg_b, &p->fg_a);
        } else if (!p->cfg_has_font_size && sscanf(line, "font_size=%63s", value) == 1) {
            double v = atof(value);
            if (v > 0) {
                p->font_size_px = v;
            }
        } else if (!strncmp(line, "border_radius=", 14)) {
            /* kiwm takes 1, 2 or 4 numbers (CSS corner order); a panel is
             * one flat rectangle against a screen edge, so only the first
             * is used -- rounding its four corners differently would need
             * a per-corner shape mask for no visible gain on a bar. */
            int v = atoi(line + 14);
            p->border_radius = v > 0 ? v : 0;
        } else if (!strncmp(line, "title_shadow_offset=", 20)) {
            parse_offset(line + 20, &p->text_shadow_dx, &p->text_shadow_dy);
        } else if (!strncmp(line, "title_shadow=", 13)) {
            const char *val = line + 13;
            if (!val[0] || !strcasecmp(val, "none") || !strcasecmp(val, "off")) {
                p->text_shadow = 0;
            } else {
                p->text_shadow = parse_hex_color(val, &p->text_shadow_r, &p->text_shadow_g, &p->text_shadow_b,
                                                  &p->text_shadow_a);
            }
        } else if (!strncmp(line, "font_weight=", 12)) {
            p->font_weight = parse_font_weight(line + 12);
        } else if (!strncmp(line, "title_outline_width=", 20)) {
            double v = atof(line + 20);
            if (v < 0) {
                v = 0;
            }
            /* Past a few pixels the stroke stops being an outline and
             * starts being a blob with a letter somewhere inside it --
             * same clamp as kiwm's own title_outline_width=. */
            if (v > 8.0) {
                v = 8.0;
            }
            p->text_outline_width = v;
        } else if (!strncmp(line, "title_outline=", 14)) {
            const char *val = line + 14;
            if (!val[0] || !strcasecmp(val, "none") || !strcasecmp(val, "off")) {
                p->text_outline = 0;
            } else {
                p->text_outline = parse_hex_color(val, &p->text_outline_r, &p->text_outline_g, &p->text_outline_b,
                                                   &p->text_outline_a);
            }
        }
    }
    fclose(f);
}

/* Traces the same rounded-rectangle path panel_apply_shape() masks the
 * window to (see there for why the corners can't just be a SHAPE mask
 * clipping p->win itself). Shared so painting and hit-testing never
 * disagree about where the curve actually falls. */
void panel_trace_rounded_rect(cairo_t *cr, int w, int h, int r)
{
    double rr = r;
    cairo_new_path(cr);
    cairo_arc(cr, rr, rr, rr, M_PI, 1.5 * M_PI);
    cairo_arc(cr, w - rr, rr, rr, 1.5 * M_PI, 2 * M_PI);
    cairo_arc(cr, w - rr, h - rr, rr, 0, 0.5 * M_PI);
    cairo_arc(cr, rr, h - rr, rr, 0.5 * M_PI, M_PI);
    cairo_close_path(cr);
}

/* Applies (r > 0) or clears (r <= 0) win's SHAPE bounding mask to a
 * rounded rectangle of the given radius, straight on a 1-bit pixmap -- no
 * compositor involved, works on a bare X server exactly like kiwm's own
 * rounded frames (kiwm/menu.c's own context-menu popup uses the same
 * technique). Shared by every ephemeral popup that wants the panel
 * theme's border_radius= look: menu.c's frames, tooltip.c's popup,
 * toast.c's toasts, all round the exact same way this same call.
 *
 * This does cost the popup's own rounded-off corner pixels their
 * clickability -- SHAPE-masking ShapeBounding always narrows what
 * XYToWindow() will hit-test into the window, and this server's
 * miSpriteTrace() ANDs that check with ShapeInput rather than letting
 * ShapeInput override it (confirmed empirically against a standalone
 * Xlib repro: setting ShapeInput back to the full rectangle does not
 * stop clicks in the rounded-off corners from falling through to
 * whatever's behind), so there is no way, from this side of the
 * protocol, to get them back once ShapeBounding excludes them. Fine for
 * a small popup with no interactive content anywhere near its own
 * corner; NOT fine for the panel bar itself (real widgets sit flush
 * against its edges), which is why panel_apply_shape() below takes a
 * different approach instead of calling this. */
void panel_shape_round_corners(Window win, int w, int h, int r)
{
    if (r <= 0) {
        XShapeCombineMask(g_dpy, win, ShapeBounding, 0, 0, None, ShapeSet);
        return;
    }
    int max_r = (w < h ? w : h) / 2;
    if (r > max_r) {
        r = max_r;
    }
    Pixmap mask = XCreatePixmap(g_dpy, win, (unsigned)w, (unsigned)h, 1);
    cairo_surface_t *ms = cairo_xlib_surface_create_for_bitmap(g_dpy, mask, DefaultScreenOfDisplay(g_dpy), w, h);
    cairo_t *mcr = cairo_create(ms);
    cairo_set_operator(mcr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_rgba(mcr, 0, 0, 0, 0); /* transparent = clipped away */
    cairo_paint(mcr);
    cairo_set_source_rgba(mcr, 1, 1, 1, 1);
    panel_trace_rounded_rect(mcr, w, h, r);
    cairo_fill(mcr);
    cairo_destroy(mcr);
    cairo_surface_destroy(ms);

    XShapeCombineMask(g_dpy, win, ShapeBounding, 0, 0, mask, ShapeSet);
    XFreePixmap(g_dpy, mask);
}

/* Whether a compositor is actually painting this screen right now, per
 * the standard EWMH convention (same selection kicomp/any other
 * compositor takes ownership of for as long as it's redirecting
 * windows). An ARGB *visual* being available (XMatchVisualInfo finding a
 * 32-bit TrueColor one) says nothing about this on its own -- that's a
 * static server capability, offered whether or not anything is actually
 * compositing, so painting alpha into an ARGB window with no compositor
 * running doesn't make it see-through, it just shows whatever raw,
 * unblended pixels land there. A live XGetSelectionOwner() round trip,
 * not cached -- every call site here is rare (panel_apply_shape(), on
 * resize/activate/theme RELOAD), not the per-repaint hot path. */
int panel_compositor_present(void)
{
    char name[32];
    snprintf(name, sizeof(name), "_NET_WM_CM_S%d", g_screen);
    Atom cm = XInternAtom(g_dpy, name, False);
    return XGetSelectionOwner(g_dpy, cm) != None;
}

/* Applies (or clears) the panel window's rounded-corner shape mask, from
 * the theme's border_radius=. A radius of 0 (the default, and any theme
 * without the key) resets the window to its plain rectangle, so nothing
 * changes for an unthemed panel.
 *
 * With an ARGB visual *and* an actual compositor (panel_compositor_
 * present()) this doesn't call panel_shape_round_corners() at all:
 * panel_paint_content() instead clips the *content* to the same rounded
 * rect and leaves those pixels transparent, which looks identical once
 * the compositor is painting p->win's alpha -- and unlike SHAPE, it
 * never touches the window's hit region, so real widgets flush against
 * the panel's own rounded corner stay fully clickable. Every other case
 * (no ARGB visual, or one exists but nothing is actually compositing)
 * falls back to panel_shape_round_corners() same as every other popup --
 * accepting that tradeoff (corners permanently unclickable, see that
 * function's doc comment) only because there's no alpha channel that
 * would actually render as transparent to fall back on instead. */
int panel_wants_alpha_clip(int depth)
{
    /* THEME's force_shape_corners=1 opts back out of alpha-clip
     * entirely, everywhere -- one knob for whoever wants the panel bar,
     * every toast/tooltip/menu, and (via density.c's DensityLayer, which
     * paints through the same clip) any X-DENSITY dense pixmap to go
     * back to plain XShape, corner-click loss and all, in exchange for
     * skipping the extra transparent clear + clip cairo does per repaint
     * -- real on a panel/tasklist that repaints often, negligible on an
     * ephemeral popup that doesn't. */
    return !g_force_shape_corners && depth == 32 && panel_compositor_present();
}

/* Tells the compositor how round this window's corners are, in the
 * _KIWM_CORNER_RADIUS format kiwm already publishes on its frames (tl, tr,
 * br, bl). Only needed for alpha-clipped corners: the window stays a full
 * rectangle as far as the server knows, so a compositor drawing a shadow
 * has no other way to learn that the corners are cut away. r <= 0 removes
 * the property again. Without a compositor that reads it, it is ignored. */
static void panel_publish_corner_radius(Window win, int w, int h, int r)
{
    static Atom atom = None;
    if (!atom) {
        atom = XInternAtom(g_dpy, "_KIWM_CORNER_RADIUS", False);
    }
    int max_r = (w < h ? w : h) / 2;
    if (r > max_r) {
        r = max_r;
    }
    if (r <= 0) {
        XDeleteProperty(g_dpy, win, atom);
        return;
    }
    long v[4] = { r, r, r, r };
    XChangeProperty(g_dpy, win, atom, XA_CARDINAL, 32, PropModeReplace, (unsigned char *)v, 4);
}

/* The generic form of panel_apply_shape() below: rounds `win` (w x h) to
 * `radius`, choosing between a real per-pixel-alpha clip the caller
 * applies in its own paint code (see panel_paint_content()'s own use of
 * panel_trace_rounded_rect() for the pattern) and a plain XShape mask,
 * by the same rule panel_apply_shape() uses for the panel bar itself --
 * alpha only where there's an ARGB visual *and* an actual compositor to
 * render it, since otherwise it would just show raw unblended pixels.
 * Any ephemeral popup (menu.c's frames, tooltip.c's popup, toast.c's
 * toasts) can round exactly this way instead of always paying XShape's
 * corner-hit-test cost.
 *
 * `*shaped` is the caller's own record of whether `win` currently
 * carries an XShape mask (start it at 0/false) -- kept across calls the
 * same way Panel::shaped is, so a plain repaint with nothing changed
 * never resends a mask that's already there, and a transition away from
 * XShape (radius changed to 0, or alpha-clip just became available)
 * still clears one that's stale.
 *
 * Returns whether the caller should now alpha-clip its own content
 * painting to panel_trace_rounded_rect(w, h, radius) instead of relying
 * on XShape -- the caller is responsible for that painting; this only
 * ever touches win's XShape mask, never its content. */
int panel_round_corners(Window win, int w, int h, int radius, int depth, int *shaped)
{
    int alpha_clip = panel_wants_alpha_clip(depth);
    panel_publish_corner_radius(win, w, h, alpha_clip ? radius : 0);
    int r = alpha_clip ? 0 : radius;
    if (r <= 0 && !*shaped) {
        return alpha_clip;
    }
    panel_shape_round_corners(win, w, h, r);
    *shaped = r > 0;
    return alpha_clip;
}

/* p->border_radius, unless square_when_maximized=yes and a window on this
 * panel's own current output+desktop is currently maximized (squared_now)
 * -- in which case the panel bar itself rounds to 0 while everything else
 * that reads p->border_radius directly (tooltip.c, menu.c, toast.c's own
 * mirrored copy) stays at the theme's radius as normal. Only the panel
 * bar's own shape (panel_apply_shape()) and content clip (panel_paint_
 * content()) go through this -- see square_when_maximized's doc comment
 * in xispanel.h. */
static int panel_effective_border_radius(Panel *p)
{
    if (p->square_when_maximized && p->squared_now) {
        return 0;
    }
    return p->border_radius;
}

static void panel_apply_shape(Panel *p)
{
    if (!p->win) {
        return;
    }
    p->corner_alpha_clip =
        panel_round_corners(p->win, p->w, p->h, panel_effective_border_radius(p), p->depth, &p->shaped);
}

/* Re-checks square_when_maximized's condition for `p` (no-op if the option
 * isn't set) and re-applies the panel's own shape if the result changed --
 * called whenever a window's maximize state (or the client list/current
 * desktop) might have changed, same events tasklist.c/winctl.c already
 * re-poll on. Reuses the exact same output+desktop filter tasklist.c's
 * same_desktop_only+same_output_only combination uses, since "is there a
 * maximized window on this panel's own view" is that same filter with an
 * early-out on the first match instead of collecting every task. */
static int panel_has_maximized(const Panel *p)
{
    int kiwm_output_idx = -1;
    int current_desktop = -1;
    ewmh_resolve_active_for_output(p->output, &kiwm_output_idx, &current_desktop);
    if (kiwm_output_idx < 0) {
        current_desktop = ewmh_get_current_desktop();
    }

    Window *list = NULL;
    int n = 0;
    int squared = 0;
    if (ewmh_get_client_list(&list, &n)) {
        for (int i = 0; i < n; i++) {
            Window win = list[i];
            if (ewmh_skip_taskbar(win)) {
                continue;
            }
            int desktop = ewmh_get_desktop(win);
            if (current_desktop >= 0 && desktop >= 0) {
                if (kiwm_output_idx >= 0) {
                    if (ewmh_kiwm_get_wm_output(win) != kiwm_output_idx || desktop != current_desktop) {
                        continue;
                    }
                } else if (desktop != current_desktop) {
                    continue;
                }
            }
            if (!ewmh_window_on_output(win, kiwm_output_idx, p->out_x, p->out_y, p->out_w, p->out_h)) {
                continue;
            }
            int minimized, maximized;
            ewmh_get_state_flags(win, &minimized, &maximized);
            if (maximized && !minimized) {
                squared = 1;
                break;
            }
        }
        XFree(list);
    }
    return squared;
}

static void panel_update_squared_for_maximized(Panel *p)
{
    if (!p->square_when_maximized && !p->max_when_maximized) {
        if (p->squared_now || p->maxed_now) {
            p->squared_now = 0;
            p->maxed_now = 0;
            panel_apply_shape(p);
            p->dirty = 1;
        }
        return;
    }

    int has = panel_has_maximized(p);
    int squared = p->square_when_maximized && has;
    int maxed = p->max_when_maximized && has;
    if (squared != p->squared_now) {
        p->squared_now = squared;
        panel_apply_shape(p);
        p->dirty = 1;
    }
    if (maxed != p->maxed_now) {
        p->maxed_now = maxed; /* panel_autosize_len() picks it up on the next layout */
        p->dirty = 1;
    }
}

/* Live tracking for panel_compositor_present(): panel_apply_shape() only
 * re-checks it on resize/activate/theme RELOAD, so a compositor toggling
 * on/off in between (kicomp started or killed while xispanel just keeps
 * running) needs its own push, or a panel stays on whichever corner-
 * rounding method it last picked -- alpha-clip with no compositor left to
 * composite it paints solid black where the corners should be, not
 * transparent. Watched via XFixes on _NET_WM_CM_S<screen>, same mechanism
 * (different selection) as density.c's own compositor tracking. */
static Atom g_cm_atom;
static int g_cm_xfixes_event_base = -1;

static void panel_reapply_shape_cb(Panel *p, void *ctx)
{
    (void)ctx;
    panel_apply_shape(p);
    p->dirty = 1;
}

static void panel_compositor_watch_init(void)
{
    char name[32];
    snprintf(name, sizeof(name), "_NET_WM_CM_S%d", g_screen);
    g_cm_atom = XInternAtom(g_dpy, name, False);
    int error_base;
    if (!XFixesQueryExtension(g_dpy, &g_cm_xfixes_event_base, &error_base)) {
        return;
    }
    XFixesSelectSelectionInput(g_dpy, g_root, g_cm_atom,
                                XFixesSetSelectionOwnerNotifyMask | XFixesSelectionWindowDestroyNotifyMask |
                                    XFixesSelectionClientCloseNotifyMask);
}

static int panel_compositor_handle_xfixes_event(const XEvent *ev)
{
    if (g_cm_xfixes_event_base < 0 || ev->type != g_cm_xfixes_event_base + XFixesSelectionNotify) {
        return 0;
    }
    if (((const XFixesSelectionNotifyEvent *)ev)->selection != g_cm_atom) {
        return 0;
    }
    panel_foreach(panel_reapply_shape_cb, NULL);
    return 1;
}

/* Drops every decoded theme icon (see panel_theme_icon()) -- called when
 * a panel is torn down or its theme reloaded. */
static void panel_free_theme_icons(Panel *p)
{
    for (int i = 0; i < p->n_icon_cache; i++) {
        if (p->icon_cache[i].surf) {
            cairo_surface_destroy(p->icon_cache[i].surf);
        }
    }
    p->n_icon_cache = 0;
    memset(p->icon_cache, 0, sizeof(p->icon_cache));
}

cairo_surface_t *panel_theme_icon(Panel *p, const char *name, int size)
{
    if (!name || !name[0] || size <= 0) {
        return NULL;
    }
    for (int i = 0; i < p->n_icon_cache; i++) {
        if (p->icon_cache[i].size == size && strcmp(p->icon_cache[i].name, name) == 0) {
            return p->icon_cache[i].surf; /* NULL here means "already looked up, not there" */
        }
    }
    if (p->n_icon_cache >= PANEL_ICON_CACHE_MAX) {
        return NULL;
    }
    char relname[NAME_MAX], path[PATH_MAX];
    snprintf(relname, sizeof(relname), "icons/%s.png", name);
    cairo_surface_t *surf = panel_find_theme_file(p, relname, path, sizeof(path))
                                 ? xis_icon_load_argb(path, icon_fetch_size_for(size))
                                 : NULL;
    /* Negative results are cached too -- a themeless icon name would
     * otherwise re-stat the same missing file on every single repaint. */
    snprintf(p->icon_cache[p->n_icon_cache].name, sizeof(p->icon_cache[0].name), "%s", name);
    p->icon_cache[p->n_icon_cache].size = size;
    p->icon_cache[p->n_icon_cache].surf = surf;
    p->n_icon_cache++;
    return surf;
}

cairo_surface_t *xispanel_first_panel_icon(const char *name, int size)
{
    for (int i = 0; i < MAX_PANELS; i++) {
        if (g_panels[i].in_use) {
            return panel_theme_icon(&g_panels[i], name, size);
        }
    }
    return NULL;
}

/* Paints one source sub-rectangle [sx,sy,sw,sh] of `src` into one
 * destination rectangle [dx,dy,dw,dh] of `cr`, scaling to fit -- the one
 * building block every corner/edge/center region of a 9-slice draw
 * reduces to (corners just happen to have dw==sw, dh==sh, i.e. no
 * scaling). */
void draw_slice_region(cairo_t *cr, cairo_surface_t *src, int sx, int sy, int sw, int sh, double dx, double dy,
                        double dw, double dh)
{
    if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) {
        return;
    }
    cairo_save(cr);
    cairo_translate(cr, dx, dy);
    cairo_scale(cr, dw / (double)sw, dh / (double)sh);
    cairo_set_source_surface(cr, src, -sx, -sy);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BILINEAR);
    cairo_rectangle(cr, 0, 0, sw, sh);
    cairo_clip(cr);
    cairo_paint(cr);
    cairo_restore(cr);
}

/* Draws `src` (sw x sh) into `cr`'s current (0,0)-(dw,dh) rect as a
 * 9-slice: the l/t/r/b-pixel corners are copied unscaled, the four edge
 * strips stretch along one axis, and the center stretches on both --
 * standard border-image technique, letting one theme image cover any
 * panel thickness/length instead of looking stretched-blurry at the
 * corners. Insets are silently clamped if they don't fit inside the
 * source image (a theme author's slice file shouldn't be able to corrupt
 * rendering, just look wrong). */
void panel_draw_9slice(cairo_t *cr, cairo_surface_t *src, int sw, int sh, int l, int t, int r, int b, double dw,
                        double dh)
{
    panel_draw_9slice_at(cr, src, 0, 0, sw, sh, l, t, r, b, dw, dh);
}

void panel_draw_9slice_at(cairo_t *cr, cairo_surface_t *src, int sx, int sy, int sw, int sh, int l, int t, int r,
                           int b, double dw, double dh)
{
    if (l + r > sw) {
        l = r = 0;
    }
    if (t + b > sh) {
        t = b = 0;
    }
    int cw = sw - l - r; /* source center width/height */
    int ch = sh - t - b;
    double dcw = dw - l - r; /* dest center width/height (may go negative on a tiny panel) */
    double dch = dh - t - b;
    if (dcw < 0) {
        dcw = 0;
    }
    if (dch < 0) {
        dch = 0;
    }

    /* corners: unscaled */
    draw_slice_region(cr, src, sx, sy, l, t, 0, 0, l, t);
    draw_slice_region(cr, src, sx + sw - r, sy, r, t, dw - r, 0, r, t);
    draw_slice_region(cr, src, sx, sy + sh - b, l, b, 0, dh - b, l, b);
    draw_slice_region(cr, src, sx + sw - r, sy + sh - b, r, b, dw - r, dh - b, r, b);
    /* edges: stretched along one axis */
    draw_slice_region(cr, src, sx + l, sy, cw, t, l, 0, dcw, t);
    draw_slice_region(cr, src, sx + l, sy + sh - b, cw, b, l, dh - b, dcw, b);
    draw_slice_region(cr, src, sx, sy + t, l, ch, 0, t, l, dch);
    draw_slice_region(cr, src, sx + sw - r, sy + t, r, ch, dw - r, t, r, dch);
    /* center: stretched on both axes */
    draw_slice_region(cr, src, sx + l, sy + t, cw, ch, l, t, dcw, dch);
}

int panel_draw_skin(const PanelSkin *skin, cairo_t *cr, int state, double x, double y, double w, double h)
{
    if (!skin->surface || skin->rows <= 0 || skin->cell_w <= 0 || skin->cell_h <= 0 || w <= 0 || h <= 0) {
        return 0;
    }
    if (state < 0) {
        state = 0;
    }
    if (state >= skin->rows) {
        state = skin->rows - 1;
    }
    cairo_save(cr);
    cairo_translate(cr, x, y);
    panel_draw_9slice_at(cr, skin->surface, 0, state * skin->cell_h, skin->cell_w, skin->cell_h, skin->l, skin->t,
                          skin->r, skin->b, w, h);
    cairo_restore(cr);
    return 1;
}

static void panel_create_buf(Panel *p)
{
    p->buf_surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, p->w, p->h);
    p->buf_cr = cairo_create(p->buf_surface);
    if (g_font_face) {
        cairo_set_font_face(p->buf_cr, g_font_face);
    }
    cairo_set_font_size(p->buf_cr, panel_text_size(p));
}

static void panel_create_surface(Panel *p)
{
    p->surface = cairo_xlib_surface_create(g_dpy, p->win, p->visual, p->w, p->h);
    p->cr = cairo_create(p->surface);
    if (g_font_face) {
        cairo_set_font_face(p->cr, g_font_face);
    }
    cairo_set_font_size(p->cr, panel_text_size(p));
    panel_create_buf(p);
}

static void panel_apply_shape(Panel *p);
static void panel_resize_buffers(Panel *p)
{
    cairo_xlib_surface_set_size(p->surface, p->w, p->h);
    cairo_destroy(p->buf_cr);
    cairo_surface_destroy(p->buf_surface);
    panel_create_buf(p);
    panel_apply_shape(p);
}

/* Container popups only: their size follows their content, so a widget
 * appearing/growing (a new tray icon, say) resizes the window in place.
 * Edge-anchored panels keep the size panel_resolve_geometry() gave them,
 * unless min_pct= makes them autosize (panel_autosize_set_len()). */
static void panel_set_size(Panel *p, int w, int h)
{
    p->w = w;
    p->h = h;
    if (!p->win) {
        return;
    }
    XResizeWindow(g_dpy, p->win, (unsigned)w, (unsigned)h);
    panel_resize_buffers(p);
}

/* Keeps the edge catcher directly beneath the bar in the root's stacking
 * order, so whatever the WM puts above the bar (a fullscreen window) is
 * above the catcher too. The bar's top-level is its WM frame when managed
 * (dock mode), itself otherwise. A no-op when already adjacent, which is
 * also what stops our own restack's ConfigureNotify from looping. */
static void panel_restack_edge_catcher(Panel *p)
{
    Window root, parent, *kids = NULL, top = p->win;
    unsigned int n = 0;
    for (;;) {
        Window *tmp = NULL;
        unsigned int tn = 0;
        if (!XQueryTree(g_dpy, top, &root, &parent, &tmp, &tn)) {
            return;
        }
        if (tmp) {
            XFree(tmp);
        }
        if (parent == None || parent == g_root) {
            break;
        }
        top = parent;
    }
    if (!XQueryTree(g_dpy, g_root, &root, &parent, &kids, &n)) {
        return;
    }
    unsigned int ti = n, ei = n;
    for (unsigned int i = 0; i < n; i++) {
        if (kids[i] == top) {
            ti = i;
        } else if (kids[i] == p->edge_win) {
            ei = i;
        }
    }
    XFree(kids);
    if (ti == n || ei + 1 == ti) {
        return;
    }
    XWindowChanges wc;
    memset(&wc, 0, sizeof(wc));
    wc.sibling = top;
    wc.stack_mode = Below;
    XConfigureWindow(g_dpy, p->edge_win, CWSibling | CWStackMode, &wc);
}

/* follow_wm_gap= floats the bar off its screen edge, so a click on the
 * edge itself (or, for a bar spanning to its end margins, the corner)
 * would land on whatever is behind it. An InputOnly window -- no pixels,
 * nothing for a compositor to draw -- fills that margin and hands its
 * pointer events to the bar, clamped onto it (edge_catcher_filter()). Its
 * input shape cuts the bar's own rectangle out, so it can sit on top
 * without stealing the bar's own events. Only exists while the gap does. */
static void panel_update_edge_catcher(Panel *p)
{
    int m = panel_edge_margin(p);
    if (m <= 0 || !p->win || p->mode == MODE_AUTOHIDE || p->mode == MODE_CONTAINER) {
        if (p->edge_win != None) {
            XDestroyWindow(g_dpy, p->edge_win);
            p->edge_win = None;
        }
        return;
    }
    int x0 = p->x, y0 = p->y, x1 = p->x + p->w, y1 = p->y + p->h;
    int ox1 = p->out_x + p->out_w, oy1 = p->out_y + p->out_h;
    if (p->edge == EDGE_TOP || p->edge == EDGE_BOTTOM) {
        if (p->edge == EDGE_TOP) {
            y0 = p->out_y;
        } else {
            y1 = oy1;
        }
        if (p->x - p->out_x <= m) {
            x0 = p->out_x;
        }
        if (ox1 - x1 <= m) {
            x1 = ox1;
        }
    } else {
        if (p->edge == EDGE_LEFT) {
            x0 = p->out_x;
        } else {
            x1 = ox1;
        }
        if (p->y - p->out_y <= m) {
            y0 = p->out_y;
        }
        if (oy1 - y1 <= m) {
            y1 = oy1;
        }
    }
    p->edge_x = x0;
    p->edge_y = y0;
    p->edge_w = x1 - x0;
    p->edge_h = y1 - y0;
    if (p->edge_win == None) {
        XSetWindowAttributes attrs;
        memset(&attrs, 0, sizeof(attrs));
        /* In dock mode the bar is a WM-managed dock, and the WM only keeps
         * windows it tracks in layer order (an active fullscreen window
         * goes above docks, and a click-to-focus restack runs *before* the
         * click is replayed). An override-redirect catcher is left behind
         * by that restack, ends up above the fullscreen window and eats
         * its corner clicks -- so it's a dock too, and rides the bar's
         * layer. Other modes' bars are override-redirect themselves. */
        int managed = (p->mode == MODE_DOCK);
        attrs.override_redirect = managed ? False : True;
        attrs.event_mask =
            ButtonPressMask | ButtonReleaseMask | PointerMotionMask | EnterWindowMask | LeaveWindowMask;
        p->edge_win = XCreateWindow(g_dpy, g_root, x0, y0, (unsigned)p->edge_w, (unsigned)p->edge_h, 0, 0,
                                    InputOnly, CopyFromParent, CWOverrideRedirect | CWEventMask, &attrs);
        if (managed) {
            XChangeProperty(g_dpy, p->edge_win, g_atom_wm_window_type, XA_ATOM, 32, PropModeReplace,
                            (unsigned char *)&g_atom_wm_window_type_dock, 1);
            XSizeHints sh;
            memset(&sh, 0, sizeof(sh));
            sh.flags = PPosition | PSize;
            sh.x = x0, sh.y = y0, sh.width = p->edge_w, sh.height = p->edge_h;
            XSetWMNormalHints(g_dpy, p->edge_win, &sh);
            Atom states[2] = {g_atom_net_wm_state_skip_taskbar, g_atom_net_wm_state_skip_pager};
            XChangeProperty(g_dpy, p->edge_win, g_atom_net_wm_state, XA_ATOM, 32, PropModeReplace,
                            (unsigned char *)states, 2);
            long all_desktops = -1;
            XChangeProperty(g_dpy, p->edge_win, g_atom_net_wm_desktop, XA_CARDINAL, 32, PropModeReplace,
                            (unsigned char *)&all_desktops, 1);
        }
        XMapWindow(g_dpy, p->edge_win);
        panel_restack_edge_catcher(p);
    } else {
        XMoveResizeWindow(g_dpy, p->edge_win, x0, y0, (unsigned)p->edge_w, (unsigned)p->edge_h);
    }
    XRectangle full = {0, 0, (unsigned short)p->edge_w, (unsigned short)p->edge_h};
    XRectangle bar = {(short)(p->x - x0), (short)(p->y - y0), (unsigned short)p->w, (unsigned short)p->h};
    XShapeCombineRectangles(g_dpy, p->edge_win, ShapeInput, 0, 0, &full, 1, ShapeSet, Unsorted);
    XShapeCombineRectangles(g_dpy, p->edge_win, ShapeInput, 0, 0, &bar, 1, ShapeSubtract, Unsorted);
}

static void panel_layout(Panel *p);
static void panel_repaint(Panel *p);

/* Server grab around a geometry change + repaint, so a compositor
 * never gets a frame with the window already moved/resized but its
 * pixels not yet redrawn (the visible blink when follow_wm_gap=
 * floats/flattens the bar: the move reached the server -- flushed by
 * the edge catcher's XQueryTree round-trip -- a frame or more before
 * the dirty repaint at the end of the main-loop pass). Depth-counted:
 * panel_layout() inside a grabbed refloat can autosize, which grabs
 * again. Held only for one layout+paint, a few ms. */
static int g_server_grab_depth = 0;
static void panel_grab_server(void)
{
    if (g_server_grab_depth++ == 0) {
        XGrabServer(g_dpy);
    }
}
static void panel_ungrab_server(void)
{
    if (--g_server_grab_depth == 0) {
        XUngrabServer(g_dpy);
        XFlush(g_dpy);
    }
}

/* min_pct= (autosize): an edge panel's length along its edge, re-placed
 * by align= exactly like panel_resolve_geometry() places a fixed one. The
 * strut stays the full pct= extent it was set at -- rewriting it on every
 * size change would make the WM recompute its workarea each time for no
 * real gain. */
static void panel_autosize_set_len(Panel *p, int len)
{
    int horizontal = (p->edge == EDGE_TOP || p->edge == EDGE_BOTTOM);
    if (horizontal) {
        p->w = len;
        p->x = p->out_x + panel_edge_margin(p) + panel_align_offset(p, panel_edge_len(p) - len);
        p->hidden_x = p->x;
    } else {
        p->h = len;
        p->y = p->out_y + panel_edge_margin(p) + panel_align_offset(p, panel_edge_len(p) - len);
        p->hidden_y = p->y;
    }
    if (!p->win) {
        return;
    }
    panel_grab_server();
    if (p->mode == MODE_AUTOHIDE && p->ah_state != AH_SHOWN) {
        /* mid-slide: panel_autohide_tick() moves it to the new x/y */
        XResizeWindow(g_dpy, p->win, (unsigned)p->w, (unsigned)p->h);
    } else {
        XMoveResizeWindow(g_dpy, p->win, p->x, p->y, (unsigned)p->w, (unsigned)p->h);
    }
    if (p->sensor_win != None) {
        if (horizontal) {
            XMoveResizeWindow(g_dpy, p->sensor_win, p->x, p->edge == EDGE_TOP ? p->out_y : p->out_y + p->out_h - 1,
                              (unsigned)p->w, 1);
        } else {
            XMoveResizeWindow(g_dpy, p->sensor_win, p->edge == EDGE_LEFT ? p->out_x : p->out_x + p->out_w - 1, p->y,
                              1, (unsigned)p->h);
        }
    }
    panel_update_edge_catcher(p);
    panel_resize_buffers(p);
    panel_ungrab_server();
}

/* follow_wm_gap= just changed what panel_edge_margin() says: re-place the
 * bar the way panel_resolve_geometry() would, move/resize the live window
 * and re-publish the strut (dock mode) -- everything a reload would redo,
 * minus tearing the window down. An autosize panel gets its length back
 * from the next layout pass. */
static void panel_refloat(Panel *p)
{
    panel_resolve_geometry(p);
    if (!p->win) {
        return;
    }
    panel_grab_server();
    if (p->mode == MODE_AUTOHIDE && p->ah_state != AH_SHOWN) {
        /* mid-slide: panel_autohide_tick() moves it to the new x/y */
        XResizeWindow(g_dpy, p->win, (unsigned)p->w, (unsigned)p->h);
    } else {
        XMoveResizeWindow(g_dpy, p->win, p->x, p->y, (unsigned)p->w, (unsigned)p->h);
    }
    if (p->sensor_win != None) {
        if (p->edge == EDGE_TOP || p->edge == EDGE_BOTTOM) {
            XMoveResizeWindow(g_dpy, p->sensor_win, p->x, p->edge == EDGE_TOP ? p->out_y : p->out_y + p->out_h - 1,
                              (unsigned)p->w, 1);
        } else {
            XMoveResizeWindow(g_dpy, p->sensor_win, p->edge == EDGE_LEFT ? p->out_x : p->out_x + p->out_w - 1, p->y,
                              1, (unsigned)p->h);
        }
    }
    panel_update_edge_catcher(p);
    panel_apply_strut(p);
    panel_resize_buffers(p);
    /* Repaint now, still under the grab, instead of leaving it to the
     * dirty pass at the end of the main loop: move+resize+new pixels
     * reach the compositor as one indivisible step. */
    if (p->mapped) {
        panel_layout(p);
        panel_repaint(p);
    }
    p->dirty = 1;
    panel_ungrab_server();
}

/* _KIWM_WINDOW_GAP changed (kiwm started, quit, or a window was maximized
 * with gap_off_when_maximized=): float/flatten every follow_wm_gap= panel
 * whose own output's value moved. */
static void panels_update_wm_gap(void)
{
    for (int i = 0; i < MAX_PANELS; i++) {
        Panel *p = &g_panels[i];
        if (!p->in_use || !p->follow_wm_gap || p->mode == MODE_CONTAINER) {
            continue;
        }
        int gap = panel_read_wm_gap(p);
        if (gap != p->gap_now) {
            p->gap_now = gap;
            panel_refloat(p);
        }
    }
}

/* The length an autosize panel wants for `content` px of real widgets, or
 * 0 if this panel isn't autosize (min_pct unset, or not below pct).
 * Rounded up to whole multiples of the thickness, so a window title or
 * clock text changing by a few pixels doesn't resize the window (and make
 * a compositor rebind its pixmap) every time. */
static int panel_autosize_len(const Panel *p, int content)
{
    if (p->mode == MODE_CONTAINER || p->min_pct <= 0 || p->min_pct >= p->pct) {
        return 0;
    }
    int edge_len = panel_edge_len(p);
    int min_len = edge_len * p->min_pct / 100;
    int max_len = edge_len * p->pct / 100;
    if (p->maxed_now) {
        return max_len; /* max_when_maximized= */
    }
    int step = p->thickness > 0 ? p->thickness : 1;
    int len = (content + step - 1) / step * step;
    if (len < min_len) {
        len = min_len;
    }
    return len > max_len ? max_len : len;
}

/* ------------------------------------------------------------------ */
/* layout + paint                                                       */
/* ------------------------------------------------------------------ */

/* Layout for a container popup: the window is sized to fit its widgets
 * rather than the widgets squeezed into a fixed window. layout=row (the
 * default) is one line along the owner panel's axis, exactly like a bar;
 * layout=grid wraps that line into rows so the popup comes out roughly
 * square -- the target row length is the side of a square with the same
 * area as the whole one-row strip, never shorter than the widest single
 * widget. The gap between widgets and the popup's own outer margin both
 * come from the owner `container` widget's padding= (WIDGET line), when
 * set -- otherwise p->spacing (the popup panel's own THEME spacing=), so
 * an unthemed container popup still looks like before this key existed. */
static void container_layout(Panel *p)
{
    int n = p->n_layout;
    int lens[MAX_WIDGETS];
    int total = 0, max_len = 0;
    for (int i = 0; i < n; i++) {
        PanelWidget *w = p->layout[i];
        int len = 0, min = 0;
        if (w->ops->measure) {
            w->ops->measure(w, p->thickness, &len, &min);
        }
        if (len < 0) {
            len = p->thickness * 2; /* greedy has nothing to be greedy about here */
        }
        lens[i] = len;
        total += len;
        if (len > max_len) {
            max_len = len;
        }
    }

    int padding_cfg = p->owner ? kv_get_int(p->owner->config_kv, "padding", -1) : -1;
    int gap = padding_cfg >= 0 ? padding_cfg : p->spacing;
    int pad = gap;
    int row_len = total + (n > 1 ? gap * (n - 1) : 0);
    if (p->grid && n > 1) {
        double area = (double)row_len * (p->thickness + gap);
        int target = (int)(sqrt(area) + 0.5);
        row_len = target > max_len ? target : max_len;
    }

    int cursor = 0, row = 0, widest = 0;
    for (int i = 0; i < n; i++) {
        PanelWidget *w = p->layout[i];
        if (cursor > 0 && cursor + lens[i] > row_len) {
            row++;
            cursor = 0;
        }
        w->x = pad + cursor;
        w->y = pad + row * (p->thickness + gap);
        w->len = lens[i];
        w->thickness = p->thickness;
        cursor += lens[i] + gap;
        if (cursor - gap > widest) {
            widest = cursor - gap;
        }
    }
    int rows = n > 0 ? row + 1 : 0;
    int content_len = n > 0 ? widest : p->thickness;
    int content_cross = n > 0 ? rows * p->thickness + (rows - 1) * gap : p->thickness;

    int horizontal = (p->edge == EDGE_TOP || p->edge == EDGE_BOTTOM);
    int want_w = (horizontal ? content_len : content_cross) + 2 * pad;
    int want_h = (horizontal ? content_cross : content_len) + 2 * pad;
    if (want_w != p->w || want_h != p->h) {
        panel_set_size(p, want_w, want_h);
    }
}

/* RTL (shared/xis_direction.h): one mirror over the finished LTR layout,
 * for every panel and container popup alike -- no widget lays itself out
 * differently or needs to know. Only the horizontal axis flips: x along
 * a top/bottom bar, the cross axis (y, the rows of a grid popup) on a
 * left/right one, whose top-to-bottom order stays as it is. Hit-testing
 * and popup anchoring read the same w->x/w->y, so they follow along. */
static void panel_mirror_rtl(Panel *p)
{
    if (!xis_direction_is_rtl()) {
        return;
    }
    int horizontal = (p->edge == EDGE_TOP || p->edge == EDGE_BOTTOM);
    for (int i = 0; i < p->n_layout; i++) {
        PanelWidget *w = p->layout[i];
        if (horizontal) {
            w->x = p->w - w->x - w->len;
        } else {
            w->y = p->w - w->y - w->thickness;
        }
    }
}

/* Rebuilds p->layout[] -- see its doc comment in xispanel.h. */
static void panel_build_layout(Panel *p)
{
    p->n_layout = 0;
    if (p->mode == MODE_CONTAINER) {
        for (int i = 0; i < p->n_widgets; i++) {
            if (!p->widgets[i].inlined) {
                p->layout[p->n_layout++] = &p->widgets[i];
            }
        }
        return;
    }
    for (int i = 0; i < p->n_widgets; i++) {
        PanelWidget *w = &p->widgets[p->widget_order[i]];
        Panel *q = panel_container_popup(w);
        /* Inlined popup widgets sit just before their container's
         * chevron, so the arrow still reads as "and more in here". */
        for (int j = 0; q && j < q->n_widgets; j++) {
            if (q->widgets[j].inlined && p->n_layout < MAX_WIDGETS * 2) {
                p->layout[p->n_layout++] = &q->widgets[j];
            }
        }
        if (p->n_layout < MAX_WIDGETS * 2) {
            p->layout[p->n_layout++] = w;
        }
    }
}

static void panel_layout(Panel *p)
{
    /* Rotation hint for every widget about to be measured/painted on
     * this panel (see PanelWidget::rotate_hint). */
    for (int i = 0; i < p->n_widgets; i++) {
        p->widgets[i].rotate_hint = p->rotate;
    }
    panel_build_layout(p);
    for (int i = 0; i < p->n_layout; i++) {
        p->layout[i]->rotate_hint = p->rotate;
    }
    if (p->mode == MODE_CONTAINER) {
        container_layout(p);
        panel_mirror_rtl(p);
        return;
    }
    int lens[MAX_WIDGETS * 2] = { 0 };
    int mins[MAX_WIDGETS * 2] = { 0 };
    char spacer[MAX_WIDGETS * 2] = { 0 };
    int n_greedy = 0;
    int fixed_total = 0;
    int min_total = 0;
    int spacer_total = 0; /* fixed-size spacers only; greedy ones are 0 here anyway */

    for (int i = 0; i < p->n_layout; i++) {
        PanelWidget *w = p->layout[i];
        int out_len = 0;
        int out_min = 0;
        if (w->ops->measure) {
            w->ops->measure(w, p->thickness, &out_len, &out_min);
        }
        lens[i] = out_len;
        spacer[i] = strcmp(w->ops->type_name, "spacer") == 0;
        if (out_len < 0) {
            n_greedy++;
            mins[i] = 0;
        } else {
            fixed_total += out_len;
            mins[i] = out_min < 0 ? 0 : (out_min > out_len ? out_len : out_min);
            min_total += mins[i];
            if (spacer[i]) {
                spacer_total += out_len;
            }
        }
    }

    int spacing_total = p->spacing * (p->n_layout > 0 ? p->n_layout - 1 : 0);
    int auto_len = panel_autosize_len(p, fixed_total - spacer_total + spacing_total);
    int axis_len = (p->edge == EDGE_TOP || p->edge == EDGE_BOTTOM) ? p->w : p->h;
    if (auto_len > 0 && auto_len != axis_len) {
        panel_autosize_set_len(p, auto_len);
        axis_len = auto_len;
    }
    int available = axis_len - spacing_total;
    if (available < 0) {
        available = 0;
    }

    int final_lens[MAX_WIDGETS * 2];

    if (fixed_total <= available) {
        /* Everyone gets their desired size; greedy widgets split whatever
         * is left over. */
        int remaining = available - fixed_total;
        int greedy_each = (n_greedy > 0 && remaining > 0) ? remaining / n_greedy : 0;
        for (int i = 0; i < p->n_layout; i++) {
            final_lens[i] = lens[i] < 0 ? greedy_each : lens[i];
        }

        /* Exactly two spacers (both greedy) with one or more widgets
         * between them: shift the split so that block sits at the panel's
         * true center, but only if both spacers can absorb the shift --
         * every other widget keeps the position the even split gave it. */
        int sp_idx[2] = { 0 };
        int n_sp = 0;
        for (int i = 0; i < p->n_layout; i++) {
            if (spacer[i]) {
                if (n_sp < 2) {
                    sp_idx[n_sp] = i;
                }
                n_sp++;
            }
        }
        if (n_sp == 2 && sp_idx[1] > sp_idx[0] + 1 && lens[sp_idx[0]] < 0 && lens[sp_idx[1]] < 0) {
            int x_left = 0; /* where the left spacer starts */
            for (int i = 0; i < sp_idx[0]; i++) {
                x_left += final_lens[i] + p->spacing;
            }
            int blen = -p->spacing; /* the block between the spacers, gaps included */
            for (int i = sp_idx[0] + 1; i < sp_idx[1]; i++) {
                blen += final_lens[i] + p->spacing;
            }
            int want_x = (axis_len - blen) / 2;
            int new_left = want_x - p->spacing - x_left;
            int both = final_lens[sp_idx[0]] + final_lens[sp_idx[1]];
            int new_right = both - new_left;
            if (new_left >= 0 && new_right >= 0) {
                final_lens[sp_idx[0]] = new_left;
                final_lens[sp_idx[1]] = new_right;
            }
        }
    } else {
        /* Doesn't fit even with every greedy widget at 0: shrink fixed
         * widgets toward their reported minimum, proportionally to how
         * much slack each one has, so no single widget eats the whole
         * squeeze. If even every widget's minimum doesn't fit, this is a
         * panel too small for its content -- everyone just gets their
         * minimum and the last one(s) get slightly clipped, which is the
         * best any layout can do here. Spacers go first, all the way to
         * 0, before any real widget gives up a pixel. */
        int deficit = fixed_total - available;
        int from_spacers = deficit < spacer_total ? deficit : spacer_total;
        deficit -= from_spacers;
        int shrinkable = fixed_total - spacer_total - min_total; /* spacers' mins are 0 */
        if (deficit > shrinkable) {
            deficit = shrinkable;
        }
        for (int i = 0; i < p->n_layout; i++) {
            if (lens[i] < 0) {
                final_lens[i] = 0;
            } else if (spacer[i]) {
                final_lens[i] = lens[i] - (int)((int64_t)from_spacers * lens[i] / spacer_total);
            } else {
                int slack = lens[i] - mins[i];
                int shrink = (shrinkable > 0) ? (int)((int64_t)deficit * slack / shrinkable) : 0;
                final_lens[i] = lens[i] - shrink;
            }
        }
    }

    int full_len = panel_edge_len(p) * p->pct / 100;
    int others_base = full_len - spacing_total - (fixed_total - spacer_total);
    int cursor = 0;
    for (int i = 0; i < p->n_layout; i++) {
        PanelWidget *w = p->layout[i];
        int len = final_lens[i] < 0 ? 0 : final_lens[i];
        w->x = cursor;
        w->y = 0;
        w->len = len;
        w->thickness = p->thickness;
        w->room = others_base + (lens[i] > 0 && !spacer[i] ? lens[i] : 0);
        if (w->room < 1) {
            w->room = 1;
        }
        cursor += len + p->spacing;
    }
    panel_mirror_rtl(p);
}

/* Paints p's full content (background + every widget) into `cr`, with an
 * extra cairo_scale(scale, scale) pushed first -- see this function's own
 * doc comment in xispanel.h. Used for the normal on-screen buffer
 * (scale=1, from panel_repaint() below) and by density.c's auxiliary-
 * pixmap render (scale=density, see TESTS/X-DENSITY.md). */
/* A widget's real, physical, un-rotated on-panel rectangle -- see the
 * rotation comment in panel_paint_content(). */
static void widget_physical_rect(const Panel *p, const PanelWidget *w, int *px, int *py, int *pw, int *ph)
{
    if (p->edge == EDGE_TOP || p->edge == EDGE_BOTTOM) {
        *px = w->x;
        *py = w->y;
        *pw = w->len;
        *ph = w->thickness;
    } else {
        *px = w->y;
        *py = w->x;
        *pw = w->thickness;
        *ph = w->len;
    }
}

static void panel_paint_focus_ring(PanelWidget *w, cairo_t *cr);

void panel_paint_content(Panel *p, cairo_t *cr, double scale)
{
    cairo_save(cr);
    cairo_scale(cr, scale, scale);

    /* Unclipped, unconditional: buf_surface is reused across repaints
     * (only recreated on resize), so any corner pixels a *previous*
     * repaint painted solid -- e.g. while SHAPE was doing the rounding
     * instead of this clip, compositor off -- would otherwise just sit
     * there forever once alpha-clip takes back over below, since a clip
     * only holds back *new* painting, it doesn't erase what's already in
     * the pixels it excludes. Cheap enough not to bother conditioning on
     * corner_alpha_clip actually being active this frame. */
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_rgba(cr, 0, 0, 0, 0);
    cairo_paint(cr);

    /* With an ARGB visual and an actual compositor running (p->corner_
     * alpha_clip -- see panel_apply_shape()'s doc comment for why *both*
     * matter, not just the visual), the rounded corners are cut by
     * clipping the *painted content* to a rounded rect and leaving those
     * pixels transparent -- not by SHAPE-masking p->win (the corners of a
     * SHAPE-bounded window can never be made clickable again, no matter
     * what ShapeInput says). This way p->win keeps its full rectangular
     * hit region and the round look is purely cosmetic, exactly like
     * kiwm's own rounded frames on a composited session. Every other case
     * falls back to panel_apply_shape()'s own SHAPE masking for the
     * visual effect instead, and the corners stay unclickable there --
     * not fixable from this side. */
    int eff_radius = panel_effective_border_radius(p);
    if (eff_radius > 0 && p->corner_alpha_clip) {
        int r = eff_radius;
        int max_r = (p->w < p->h ? p->w : p->h) / 2;
        if (r > max_r) {
            r = max_r;
        }
        panel_trace_rounded_rect(cr, p->w, p->h, r);
        cairo_clip(cr);
    }

    /* Only the single cairo_paint() at the end of panel_repaint() (blitting
     * the finished buffer onto the real, on-screen p->cr/surface) touches
     * the window itself -- painting straight onto the xlib surface instead
     * sent each widget's fills/strokes as its own X request, which a
     * compositor could pick up mid-repaint and show as flicker (worst on
     * tasklist, which repaints on every ~800ms poll tick even with nothing
     * visibly different). */
    cairo_save(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    if (p->bg_image_surface) {
        /* Clear first: the 9-slice draw below is itself CAIRO_OPERATOR_SOURCE
         * per region, but only actually covers the panel rect once (no
         * overlap/gaps by construction), so no separate clear is needed --
         * kept anyway for a defined background on any 1px seam from
         * floating-point scaling error. */
        cairo_set_source_rgba(cr, 0, 0, 0, 0);
        cairo_paint(cr);
        int sw = cairo_image_surface_get_width(p->bg_image_surface);
        int sh = cairo_image_surface_get_height(p->bg_image_surface);
        panel_draw_9slice(cr, p->bg_image_surface, sw, sh, p->bg_slice_l, p->bg_slice_t, p->bg_slice_r,
                           p->bg_slice_b, p->w, p->h);
    } else {
        cairo_set_source_rgba(cr, p->bg_r, p->bg_g, p->bg_b, p->bg_a);
        cairo_paint(cr);
    }
    cairo_restore(cr);

    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
    for (int i = 0; i < p->n_layout; i++) {
        PanelWidget *w = p->layout[i];
        if (w->ops->paint) {
            cairo_save(cr);
            /* This widget's real, physical, un-rotated on-panel rectangle
             * -- same shape widget_get_rect() always used to report
             * before rotation existed. Rotating *about its center* by any
             * multiple of 90 degrees is what lets one formula handle
             * every edge/angle combination: at 0/180 the content shape
             * equals this rect; at 90/270 it's this rect transposed (see
             * widget_get_rect()), and rotating that transposed shape
             * about the same center lands it back on exactly this
             * footprint. Click/tooltip/menu hit-testing never sees any of
             * this -- it works from the panel's real physical layout the
             * whole time, so it's completely unaffected by rotation. */
            int px, py, pw, ph;
            widget_physical_rect(p, w, &px, &py, &pw, &ph);
            if (p->clip_active &&
                (px >= p->hd_x1 || px + pw <= p->hd_x0 || py >= p->hd_y1 || py + ph <= p->hd_y0)) {
                /* Nothing it draws would land inside the partial repaint. */
                cairo_restore(cr);
                continue;
            }
            if (w->ops->handles_rotation) {
                /* Opted out of the rigid rotation: physical slot,
                 * origin at its top-left; the widget reads
                 * rotate_hint and draws in whatever direction it
                 * chooses. */
                cairo_translate(cr, px, py);
            } else {
                double cx = px + pw / 2.0;
                double cy = py + ph / 2.0;
                int transposed = (p->rotate == 90 || p->rotate == 270);
                double content_w = transposed ? ph : pw;
                double content_h = transposed ? pw : ph;
                cairo_translate(cr, cx, cy);
                if (p->rotate) {
                    cairo_rotate(cr, p->rotate * M_PI / 180.0);
                }
                cairo_translate(cr, -content_w / 2.0, -content_h / 2.0);
            }
            w->ops->paint(w, cr);
            panel_paint_focus_ring(w, cr);
            cairo_restore(cr);
        }
    }
    if (g_edit_active && p->mode != MODE_CONTAINER) {
        /* Edit mode: outline every own widget so it reads as draggable;
         * the one being dragged gets a wash on top. */
        for (int i = 0; i < p->n_widgets; i++) {
            PanelWidget *w = &p->widgets[i];
            int px, py, pw, ph;
            widget_physical_rect(p, w, &px, &py, &pw, &ph);
            if (pw <= 0 || ph <= 0) {
                continue;
            }
            if (w == g_edit_drag_widget && g_edit_dragging) {
                cairo_set_source_rgba(cr, p->fg_r, p->fg_g, p->fg_b, 0.25);
                cairo_rectangle(cr, px, py, pw, ph);
                cairo_fill(cr);
            }
            double dash[2] = {4.0, 3.0};
            cairo_set_dash(cr, dash, 2, 0);
            cairo_set_source_rgba(cr, p->fg_r, p->fg_g, p->fg_b, 0.8);
            cairo_set_line_width(cr, 1.5);
            cairo_rectangle(cr, px + 0.75, py + 0.75, pw - 1.5, ph - 1.5);
            cairo_stroke(cr);
            cairo_set_dash(cr, NULL, 0, 0);
        }
    }
    cairo_restore(cr); /* pops the scale pushed at the top */
}

/* Keyboard focus (keynav.c): an outline around the focused item, on top
 * of the widget's own hover highlight -- that wash alone is too faint to
 * find the focus by. Drawn in the widget's content space (same transform
 * its paint() just ran in), so it follows rotate= too. */
static void panel_paint_focus_ring(PanelWidget *w, cairo_t *cr)
{
    int x, len, y, thick;
    if (!keynav_focus_item(w, &x, &len, &y, &thick)) {
        return;
    }
    int ox, oy, cw, ch;
    widget_get_rect(w, &ox, &oy, &cw, &ch);
    double rx = x, ry = y, rw = len, rh = thick;
    if (w->ops->handles_rotation) {
        /* key_item stays main/cross-axis; the ring draws in the
         * physical space paint() just ran in. */
        if (w->panel->edge == EDGE_LEFT || w->panel->edge == EDGE_RIGHT) {
            rx = y;
            ry = x;
            rw = thick;
            rh = len;
        }
    } else if (cw != w->len) { /* content runs along y: see widget_get_rect() */
        rx = y;
        ry = x;
        rw = thick;
        rh = len;
    }
    Panel *p = w->panel;
    cairo_save(cr);
    cairo_set_source_rgba(cr, p->fg_r, p->fg_g, p->fg_b, 0.9);
    cairo_set_line_width(cr, 2.0);
    cairo_rectangle(cr, rx + 1.0, ry + 1.0, rw - 2.0, rh - 2.0);
    cairo_stroke(cr);
    cairo_restore(cr);
}

void panel_foreach(void (*cb)(Panel *p, void *ctx), void *ctx)
{
    for (int i = 0; i < MAX_PANELS; i++) {
        if (g_panels[i].in_use) {
            cb(&g_panels[i], ctx);
        }
    }
}

/* clip: repaint (and blit) only the rectangle a hover change dirtied --
 * panel_paint_content() redraws everything from scratch, so the pixels
 * inside come out exactly as a full repaint would leave them. */
/* XISPANEL_DEBUG_WAKES instrumentation: per-second counters printed
 * to stderr from the main loop. Zero cost beyond increments when the
 * env var is unset. */
static unsigned long g_dbg_iters, g_dbg_repolls, g_dbg_ticks, g_dbg_repaints;
static unsigned long g_dbg_timeout_wakes, g_dbg_fd_wakes, g_dbg_x_events;
static unsigned long g_dbg_ev_by_type[64];
static unsigned long g_dbg_fd_src[8]; /* x sni notif job audio xisguard asyncmd theme */
static int g_dbg_wakes;
static uint64_t g_dbg_last_report_ms;
static unsigned long g_dbg_last_prop_reads;

static void panel_repaint_clip(Panel *p, int clip)
{
    if (!p->cr || !p->buf_cr) {
        return;
    }

    /* Once a cairo_t enters an error state (e.g. CAIRO_STATUS_INVALID_STRING
     * from passing malformed UTF-8 to cairo_show_text -- window titles are
     * supposed to be UTF-8 but not every client is well-behaved), every
     * subsequent call on it becomes a silent no-op *permanently*, even
     * cairo_save()/cairo_restore(). Since these cairo_t's are reused across
     * every repaint rather than recreated each time, one bad frame would
     * otherwise blank the panel forever. Recreate here instead of trusting
     * every current and future widget to never make this mistake. */
    if (cairo_status(p->buf_cr) != CAIRO_STATUS_SUCCESS) {
        fprintf(stderr, "xispanel: panel '%s': cairo error (%s), recreating drawing context\n", p->name,
                cairo_status_to_string(cairo_status(p->buf_cr)));
        cairo_destroy(p->buf_cr);
        p->buf_cr = cairo_create(p->buf_surface);
        if (g_font_face) {
            cairo_set_font_face(p->buf_cr, g_font_face);
        }
        cairo_set_font_size(p->buf_cr, panel_text_size(p));
    }

    /* Dense first: while the compositor shows the dense pixmap the window
     * isn't seen, so painting it too would be the same work twice. */
    if (density_render(p, clip)) {
        p->density_1x_stale = 1;
        p->dirty = 0;
        p->hover_dirty = 0;
        return;
    }
    if (p->density_1x_stale) {
        p->density_1x_stale = 0;
        clip = 0;
    }

    int cx = p->hd_x0, cy = p->hd_y0, cw = p->hd_x1 - p->hd_x0, ch = p->hd_y1 - p->hd_y0;
    if (clip) {
        cairo_save(p->buf_cr);
        cairo_rectangle(p->buf_cr, cx, cy, cw, ch);
        cairo_clip(p->buf_cr);
        p->clip_active = 1;
    }
    panel_paint_content(p, p->buf_cr, 1.0);
    if (clip) {
        p->clip_active = 0;
        cairo_restore(p->buf_cr);
    }
    cairo_surface_flush(p->buf_surface);

    /* p->cr is also used directly by widgets' measure() (cairo_text_extents
     * needs *some* cairo_t with the right font set, and measure() doesn't
     * get one passed in) -- so it can be poisoned by bad UTF-8 same as
     * buf_cr, even though it's mostly just the final blit target here. */
    if (cairo_status(p->cr) != CAIRO_STATUS_SUCCESS) {
        fprintf(stderr, "xispanel: panel '%s': cairo error (%s), recreating drawing context\n", p->name,
                cairo_status_to_string(cairo_status(p->cr)));
        cairo_destroy(p->cr);
        p->cr = cairo_create(p->surface);
        if (g_font_face) {
            cairo_set_font_face(p->cr, g_font_face);
        }
        cairo_set_font_size(p->cr, panel_text_size(p));
    }

    cairo_save(p->cr);
    if (clip) {
        cairo_rectangle(p->cr, cx, cy, cw, ch);
        cairo_clip(p->cr);
    }
    cairo_set_operator(p->cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_surface(p->cr, p->buf_surface, 0, 0);
    cairo_paint(p->cr);
    cairo_restore(p->cr);
    cairo_surface_flush(p->surface);
    XFlush(g_dpy);
    p->dirty = 0;
    p->hover_dirty = 0;
}

static void panel_repaint(Panel *p)
{
    g_dbg_repaints++;
    panel_repaint_clip(p, 0);
}

/* ------------------------------------------------------------------ */
/* autohide state machine                                               */
/* ------------------------------------------------------------------ */

static void panel_autohide_enter(Panel *p)
{
    if (p->mode != MODE_AUTOHIDE) {
        return;
    }
    p->ah_hide_deadline_ms = 0;
    if (p->ah_state == AH_SHOWN || p->ah_state == AH_SHOWING) {
        return;
    }
    p->ah_state = AH_SHOWING;
    p->ah_anim_start_ms = now_ms();
    if (!p->mapped) {
        XMoveWindow(g_dpy, p->win, p->hidden_x, p->hidden_y);
        XMapWindow(g_dpy, p->win);
        XRaiseWindow(g_dpy, p->win);
        p->mapped = 1;
    }
}

static void panel_autohide_leave(Panel *p)
{
    if (p->mode != MODE_AUTOHIDE || g_edit_active) {
        return; /* edit mode holds every panel open */
    }
    if (p->ah_state == AH_SHOWN || p->ah_state == AH_SHOWING) {
        p->ah_hide_deadline_ms = now_ms() + AUTOHIDE_DELAY_MS;
    }
}

static int lerp_int(int from, int to, double t)
{
    return from + (int)((to - from) * t + 0.5);
}

/* Advances one autohide animation step for `p`. Returns 1 if `p` needs to
 * be woken again soon (mid-animation or waiting out the hide delay). */
static int panel_autohide_tick(Panel *p, uint64_t now)
{
    if (p->mode != MODE_AUTOHIDE) {
        return 0;
    }
    if (g_edit_active) {
        p->ah_hide_deadline_ms = 0;
        return 0;
    }

    if (p->ah_hide_deadline_ms && now >= p->ah_hide_deadline_ms) {
        if (g_open_container && g_open_container->owner->panel == p) {
            /* A container popup hanging off this bar is open: the pointer
             * left the bar for the popup, not for good. Hold the bar until
             * the popup closes (container_close() restarts the timer). */
            p->ah_hide_deadline_ms = now + AUTOHIDE_DELAY_MS;
            return 1;
        }
        p->ah_hide_deadline_ms = 0;
        p->ah_state = AH_HIDING;
        p->ah_anim_start_ms = now;
    }

    if (p->ah_state == AH_SHOWING || p->ah_state == AH_HIDING) {
        double t = (double)(now - p->ah_anim_start_ms) / AUTOHIDE_ANIM_MS;
        if (t >= 1.0) {
            t = 1.0;
        }
        int from_x = (p->ah_state == AH_SHOWING) ? p->hidden_x : p->x;
        int from_y = (p->ah_state == AH_SHOWING) ? p->hidden_y : p->y;
        int to_x = (p->ah_state == AH_SHOWING) ? p->x : p->hidden_x;
        int to_y = (p->ah_state == AH_SHOWING) ? p->y : p->hidden_y;
        XMoveWindow(g_dpy, p->win, lerp_int(from_x, to_x, t), lerp_int(from_y, to_y, t));
        if (t >= 1.0) {
            if (p->ah_state == AH_SHOWING) {
                p->ah_state = AH_SHOWN;
            } else {
                p->ah_state = AH_HIDDEN;
                XUnmapWindow(g_dpy, p->win);
                p->mapped = 0;
            }
            return p->ah_hide_deadline_ms != 0;
        }
        return 1;
    }

    return p->ah_hide_deadline_ms != 0;
}

/* ------------------------------------------------------------------ */
/* panel lifecycle                                                      */
/* ------------------------------------------------------------------ */

static void panel_destroy_widgets(Panel *p)
{
    for (int i = 0; i < p->n_widgets; i++) {
        PanelWidget *w = &p->widgets[i];
        if (w->ops->destroy) {
            w->ops->destroy(w);
        }
        free(w->priv);
    }
    p->n_widgets = 0;
}

static void panel_deactivate(Panel *p)
{
    keynav_panel_gone(p);
    panel_destroy_widgets(p);
    density_panel_destroyed(p);
    if (p->bg_image_surface) {
        cairo_surface_destroy(p->bg_image_surface);
        p->bg_image_surface = NULL;
    }
    if (p->btns_image_surface) {
        cairo_surface_destroy(p->btns_image_surface);
        p->btns_image_surface = NULL;
    }
    panel_free_skin(&p->tasks_skin);
    panel_free_skin(&p->button_skin);
    panel_free_skin(&p->menu_skin);
    panel_free_skin(&p->menuitem_skin);
    panel_free_skin(&p->pager_skin);
    panel_free_skin(&p->bar_skin);
    panel_free_theme_icons(p);
    if (p->buf_cr) {
        cairo_destroy(p->buf_cr);
        p->buf_cr = NULL;
    }
    if (p->buf_surface) {
        cairo_surface_destroy(p->buf_surface);
        p->buf_surface = NULL;
    }
    if (p->cr) {
        cairo_destroy(p->cr);
        p->cr = NULL;
    }
    if (p->surface) {
        cairo_surface_destroy(p->surface);
        p->surface = NULL;
    }
    xdnd_panel_gone(p);
    if (p->sensor_win != None) {
        XDestroyWindow(g_dpy, p->sensor_win);
        p->sensor_win = None;
    }
    if (p->edge_win != None) {
        XDestroyWindow(g_dpy, p->edge_win);
        p->edge_win = None;
    }
    if (p->win != None) {
        XDestroyWindow(g_dpy, p->win);
        p->win = None;
    }
    if (p->cmap != None && p->cmap != DefaultColormap(g_dpy, g_screen)) {
        XFreeColormap(g_dpy, p->cmap);
        p->cmap = None;
    }
}

static void panel_activate(Panel *p)
{
    p->gap_now = p->follow_wm_gap && p->mode != MODE_CONTAINER ? panel_read_wm_gap(p) : 0;
    panel_resolve_geometry(p);
    panel_pick_visual(p);
    panel_load_bg_image(p);
    panel_load_btns_image(p);
    panel_load_skins(p);
    panel_load_theme_colors(p);

    int start_x = p->x, start_y = p->y;
    p->ah_state = AH_HIDDEN;
    p->ah_hide_deadline_ms = 0;
    if (p->mode == MODE_AUTOHIDE) {
        start_x = p->hidden_x;
        start_y = p->hidden_y;
    }

    p->win = panel_create_window(p, start_x, start_y, p->w, p->h);
    panel_apply_strut(p);
    panel_apply_shape(p); /* theme's border_radius=, no-op without one */
    panel_update_squared_for_maximized(p); /* square_when_maximized=, no-op unless set */
    panel_create_surface(p);

    for (int i = 0; i < p->n_widgets; i++) {
        p->widgets[i].panel = p;
    }

    if (p->mode == MODE_AUTOHIDE) {
        p->sensor_win = panel_create_sensor(p);
        p->mapped = 0;
    } else if (p->mode == MODE_CONTAINER) {
        p->mapped = 0; /* mapped by container_open() only */
    } else {
        /* Map and paint the empty bar first (background only: no
         * layout yet, so no widget draws), flush, and only then pay
         * for widget init below -- the bar is on screen while the
         * widgets load, instead of after. */
        XMapWindow(g_dpy, p->win);
        XRaiseWindow(g_dpy, p->win);
        p->mapped = 1;
        panel_repaint(p);
        XFlush(g_dpy);
        panel_update_edge_catcher(p);
    }

    for (int i = 0; i < p->n_widgets; i++) {
        PanelWidget *w = &p->widgets[i];
        if (w->ops->init) {
            w->ops->init(w);
        }
    }
    panel_layout(p);
    p->dirty = 1;
}

static Panel *find_panel(const char *name)
{
    for (int i = 0; i < MAX_PANELS; i++) {
        if (g_panels[i].in_use && strcmp(g_panels[i].name, name) == 0) {
            return &g_panels[i];
        }
    }
    return NULL;
}

static Panel *alloc_panel(const char *name, const char *output)
{
    for (int i = 0; i < MAX_PANELS; i++) {
        if (!g_panels[i].in_use) {
            Panel *p = &g_panels[i];
            memset(p, 0, sizeof(*p));
            p->in_use = 1;
            snprintf(p->name, sizeof(p->name), "%s", name);
            snprintf(p->output, sizeof(p->output), "%s", output);
            p->edge = EDGE_TOP;
            p->pct = 100;
            p->thickness_cfg = 32;
            p->mode = MODE_DOCK;
            p->tooltip_delay_ms = 500;
            p->tooltip_close_delay_ms = 300;
            p->tooltip_reuse_window = 1;
            p->bg_r = 0.12;
            p->bg_g = 0.12;
            p->bg_b = 0.12;
            p->bg_a = 0.85;
            p->fg_r = p->fg_g = p->fg_b = 0.93;
            p->fg_a = 1.0;
            /* The colors above are the whole fallback: a THEME line's
             * bg=/fg= (applied later, from load_config()) overrides them,
             * and nothing else is consulted -- xispanel.conf is the only
             * source of truth, no other desktop's config is read. */
            /* 0 = "not configured"; every user of font_size_px treats that
             * as "fall back to my own existing size" (see the field's doc
             * comment in xispanel.h). THEME's font_size= sets it. */
            p->font_size_px = 0;
            p->spacing = 4;
            p->density_num = 1;
            p->density_den = 1;
            return p;
        }
    }
    return NULL;
}

static void panel_add_widget(Panel *p, int order, const char *type, const char *kvline)
{
    /* Layout order itself comes from file order (config lines are already
     * emitted in the desired order), not this number -- but it's still
     * stored on the widget as an identifier: it's the third field of this
     * widget's own WIDGET line, so config_widget_set_key() (tasklist.c's
     * pinned-apps persistence) can find that exact line again later by
     * (panel name, order, type), the same triple that uniquely identifies
     * it in the file. */
    if (p->n_widgets >= MAX_WIDGETS) {
        fprintf(stderr, "xispanel: panel '%s': too many widgets, ignoring '%s'\n", p->name, type);
        return;
    }
    const PanelWidgetOps *ops = find_widget_ops(type);
    if (!ops) {
        fprintf(stderr, "xispanel: panel '%s': unknown widget type '%s'\n", p->name, type);
        return;
    }
    if (p->mode == MODE_CONTAINER && !ops->embeddable) {
        fprintf(stderr, "xispanel: container '%s': widget type '%s' can't be placed inside a container, ignoring\n",
                p->name, type);
        return;
    }
    p->widget_order[p->n_widgets] = p->n_widgets;
    PanelWidget *w = &p->widgets[p->n_widgets++];
    memset(w, 0, sizeof(*w));
    w->ops = ops;
    w->panel = p;
    w->order = order;
    xis_strlcpy(w->config_kv, kvline ? kvline : "", sizeof(w->config_kv));
    if (p->mode == MODE_CONTAINER) {
        char buf[16];
        if (kv_get(w->config_kv, "inline", buf, sizeof(buf))) {
            w->inline_mode = !strcmp(buf, "urgent") ? INLINE_URGENT
                             : (!strcmp(buf, "yes") || !strcmp(buf, "always")) ? INLINE_ALWAYS
                                                                                  : INLINE_NO;
        }
    }
    if (ops->priv_size > 0) {
        w->priv = calloc(1, ops->priv_size);
    }
    /* init() is deferred to panel_activate(), after the empty bar is
     * already mapped and painted: several inits scan .desktop files,
     * load icons or probe the system, and none of that should delay
     * the bar appearing. It also means init() sees the panel's
     * resolved geometry/theme instead of pre-THEME defaults. */
}

/* ------------------------------------------------------------------ */
/* config ($XDG_CONFIG_HOME/xispanel.conf)                              */
/* ------------------------------------------------------------------ */

static enum edge parse_edge(const char *s)
{
    if (!strcmp(s, "bottom")) {
        return EDGE_BOTTOM;
    }
    if (!strcmp(s, "left")) {
        return EDGE_LEFT;
    }
    if (!strcmp(s, "right")) {
        return EDGE_RIGHT;
    }
    return EDGE_TOP;
}

static enum panel_mode parse_mode(const char *s)
{
    if (!strcmp(s, "overlay")) {
        return MODE_OVERLAY;
    }
    if (!strcmp(s, "autohide")) {
        return MODE_AUTOHIDE;
    }
    if (!strcmp(s, "container")) {
        return MODE_CONTAINER;
    }
    return MODE_DOCK;
}

static void apply_panel_kv(Panel *p, const char *kvline)
{
    char buf[64];
    if (kv_get(kvline, "edge", buf, sizeof(buf))) {
        p->edge = parse_edge(buf);
    }
    if (kv_get(kvline, "layout", buf, sizeof(buf))) {
        p->grid = strcmp(buf, "grid") == 0;
    }
    p->pct = kv_get_int(kvline, "pct", p->pct);
    if (p->pct < 1) {
        p->pct = 1;
    }
    if (p->pct > 100) {
        p->pct = 100;
    }
    p->min_pct = kv_get_int(kvline, "min_pct", p->min_pct);
    if (p->min_pct < 0 || p->min_pct > 100) {
        p->min_pct = 0;
    }
    if (kv_get(kvline, "align", buf, sizeof(buf))) {
        p->align = strcmp(buf, "start") == 0 ? PANEL_ALIGN_START
                   : strcmp(buf, "end") == 0 ? PANEL_ALIGN_END
                                             : PANEL_ALIGN_CENTER;
    }
    p->thickness_cfg = kv_get_int(kvline, "thickness", p->thickness_cfg);
    p->follow_wm_gap = kv_get_int(kvline, "follow_wm_gap", p->follow_wm_gap) != 0;
    if (kv_get(kvline, "mode", buf, sizeof(buf))) {
        p->mode = parse_mode(buf);
    }
    if (kv_get(kvline, "rotate", buf, sizeof(buf))) {
        int r = atoi(buf);
        if (r == 0 || r == 90 || r == 180 || r == 270) {
            p->rotate = r;
        } else {
            fprintf(stderr, "xispanel: panel '%s': invalid rotate=%s (must be 0, 90, 180, or 270), ignoring\n",
                    p->name, buf);
        }
    }
    p->tooltip_delay_ms = kv_get_int(kvline, "tooltip_delay", p->tooltip_delay_ms);
    if (p->tooltip_delay_ms < 0) {
        p->tooltip_delay_ms = 0;
    }
    p->tooltip_close_delay_ms = kv_get_int(kvline, "tooltip_close_delay", p->tooltip_close_delay_ms);
    if (p->tooltip_close_delay_ms < 0) {
        p->tooltip_close_delay_ms = 0;
    }
    p->tooltip_reuse_window = kv_get_int(kvline, "tooltip_reuse", p->tooltip_reuse_window) != 0;
    p->tooltip_toast_padding_extra = kv_get_int(kvline, "padding_extra", p->tooltip_toast_padding_extra);
    if (p->tooltip_toast_padding_extra < 0) {
        p->tooltip_toast_padding_extra = 0;
    }
    p->square_when_maximized = kv_get_int(kvline, "square_when_maximized", p->square_when_maximized) != 0;
    p->max_when_maximized = kv_get_int(kvline, "max_when_maximized", p->max_when_maximized) != 0;
}

static void apply_theme_kv(Panel *p, const char *kvline)
{
    char buf[32];
    /* cfg_has_* is what makes the theme folder's `colors` file a
     * *default* rather than an override: panel_load_theme_colors() only
     * fills in what the THEME line left unsaid. */
    if (kv_get(kvline, "bg", buf, sizeof(buf))) {
        p->cfg_has_bg = parse_hex_color(buf, &p->bg_r, &p->bg_g, &p->bg_b, &p->bg_a);
    }
    if (kv_get(kvline, "fg", buf, sizeof(buf))) {
        p->cfg_has_fg = parse_hex_color(buf, &p->fg_r, &p->fg_g, &p->fg_b, &p->fg_a);
    }
    if (kv_get(kvline, "h_color", buf, sizeof(buf))) {
        parse_hex_color(buf, &p->h_r, &p->h_g, &p->h_b, &p->h_a);
        p->has_h_color = 1;
    }
    p->spacing = kv_get_int(kvline, "spacing", p->spacing);
    if (kv_get(kvline, "font_size", buf, sizeof(buf))) {
        p->font_size_px = atof(buf);
        p->cfg_has_font_size = p->font_size_px > 0;
    }
    /* Optional bitmap theme: theme=<folder>, shared with kiwm (same file
     * names, see kiwm/README.md's "Theming" section) -- bg.png+slice (the
     * 9-slice background) and btns.png+btns.slice (winctl's button
     * sprites), each independently optional. Actually loaded by
     * panel_load_bg_image()/panel_load_btns_image(), called from
     * panel_activate() -- not here, since that needs Imlib2/an open X
     * display that may not exist yet while just parsing config text. */
    kv_get(kvline, "theme", p->theme_path, sizeof(p->theme_path));
}

/* Directory containing the config file (same place write_default_config_
 * if_missing() creates xispanel.conf in) -- tasklist.c places its
 * pinned-apps sidecar file (fixed_list=, see tasklist_persist_pinned())
 * alongside it when the user hasn't given an absolute path. Returns 0 if
 * g_configpath somehow has no '/' in it (shouldn't happen -- it's always
 * built from an absolute XDG dir in main()), leaving `out` untouched. */
int config_dir(char *out, size_t outsz)
{
    const char *slash = strrchr(g_configpath, '/');
    if (!slash) {
        return 0;
    }
    size_t len = (size_t)(slash - g_configpath);
    if (len >= outsz) {
        len = outsz - 1;
    }
    memcpy(out, g_configpath, len);
    out[len] = 0;
    return 1;
}

/* True if `raw` (one line of the config file, not yet trimmed) is a
 * WIDGET line for exactly (panel_name, order, type_name) -- tokenizes a
 * scratch copy the same whitespace-run-insensitive way load_config()'s
 * own field splitter does, so this matches regardless of whether the
 * line uses tabs, spaces, or a mix. */
static int widget_line_matches(const char *raw, const char *panel_name, int order, const char *type_name)
{
    char buf[LINE_MAX_LEN];
    snprintf(buf, sizeof(buf), "%s", raw);
    char *save = NULL;
    char *tok = strtok_r(buf, " \t\r\n", &save);
    if (!tok || strcmp(tok, "WIDGET") != 0) {
        return 0;
    }
    tok = strtok_r(NULL, " \t\r\n", &save);
    if (!tok || strcmp(tok, panel_name) != 0) {
        return 0;
    }
    tok = strtok_r(NULL, " \t\r\n", &save);
    if (!tok || atoi(tok) != order) {
        return 0;
    }
    tok = strtok_r(NULL, " \t\r\n", &save);
    return tok && strcmp(tok, type_name) == 0;
}

/* Appends " key=value" to one WIDGET line's own kv tail, identified by
 * (panel_name, order, type_name) exactly as widget_line_matches() above
 * matches -- this is the ONLY kind of write-back xispanel ever does to
 * its own config (see this file's top-of-file doc comment on config
 * persistence), deliberately narrow: one widget's own fixed_list= key,
 * written once, so a pinned-apps sidecar file survives a restart without
 * needing general "persist any runtime change" config-mutation
 * infrastructure. Rewrites the whole file to a sibling .tmp path (no
 * in-place text insert into a line-oriented file) and renames it over
 * the original, so a crash/power-loss mid-write can't leave a half-
 * written config behind; every line is copied through unchanged except
 * the one WIDGET line that matches. Returns 0 (leaving the original file
 * untouched) if the config can't be read/rewritten, or no matching line
 * was found -- the caller treats that as "this pin just won't survive a
 * restart", not a fatal error. */
int config_widget_set_key(const char *panel_name, int order, const char *type_name, const char *key,
                           const char *value)
{
    FILE *in = xis_fopen_read(g_configpath, xis_check_usable);
    if (!in) {
        return 0;
    }
    char tmppath[PATH_MAX + 8]; /* path + ".tmp" */
    snprintf(tmppath, sizeof(tmppath), "%s.tmp", g_configpath);
    FILE *out = xis_write_open(tmppath, g_configpath);
    if (!out) {
        fclose(in);
        return 0;
    }

    char line[LINE_MAX_LEN];
    int found = 0;
    while (fgets(line, sizeof(line), in)) {
        if (!found && widget_line_matches(line, panel_name, order, type_name)) {
            found = 1;
            size_t len = strlen(line);
            while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
                line[--len] = 0;
            }
            fprintf(out, "%s %s=%s\n", line, key, value);
        } else {
            fputs(line, out);
        }
    }
    fclose(in);
    int sf_rc = xis_write_commit(out, tmppath, g_configpath, xis_check_lines);

    if (!found || sf_rc != 0) {
        if (found) {
            fprintf(stderr, "xispanel: could not update config %s: %s\n", g_configpath, strerror(errno));
        }
        remove(tmppath);
        return 0;
    }
    return 1;
}

/* Surveys every "PANEL <name> <output> ..." line's output= token (an
 * edid: id or a literal connector name alike -- xis_build_output_rename_map()
 * sorts out which apply to it) for feeding into that shared rename-map
 * builder. Same reasoning as xisback's own equivalent: outputs get
 * renamed by drivers/re-plugging often enough that a saved "HDMI-1"
 * panel can silently stop matching anything on the next boot, and
 * panel_resolve_geometry() then falls back to full-screen for it,
 * stacking every per-output panel on top of each other on whatever
 * output happens to come first. */
static int collect_saved_output_ids(const char *path, char ids[][XIS_OUTPUT_STR_LEN], int max)
{
    FILE *f = fopen(path, "r");
    if (!f) {
        return 0;
    }
    int n = 0;
    char line[LINE_MAX_LEN];
    while (n < max && fgets(line, sizeof(line), f)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = 0;
        }
        char *p = line;
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (strncmp(p, "PANEL", 5) != 0 || (p[5] != ' ' && p[5] != '\t')) {
            continue;
        }
        p += 5;
        char *tok[3] = {NULL, NULL, NULL};
        for (int i = 0; i < 3; i++) {
            while (*p == ' ' || *p == '\t') {
                p++;
            }
            if (!*p) {
                break;
            }
            tok[i] = p;
            while (*p && *p != ' ' && *p != '\t') {
                p++;
            }
            if (*p) {
                *p++ = 0;
            }
        }
        const char *output = tok[1]; /* PANEL <name> <output> ... */
        if (output) {
            snprintf(ids[n], XIS_OUTPUT_STR_LEN, "%s", output);
            n++;
        }
    }
    fclose(f);
    return n;
}

static void load_config(void)
{
    char saved_ids[MAX_PANELS][XIS_OUTPUT_STR_LEN];
    int n_saved = collect_saved_output_ids(g_configpath, saved_ids, MAX_PANELS);
    const char *saved_ptrs[MAX_PANELS] = { NULL };
    for (int i = 0; i < n_saved; i++) {
        saved_ptrs[i] = saved_ids[i];
    }
    XisOutputRename rename_map[MAX_PANELS];
    int n_rename = xis_build_output_rename_map(g_dpy, saved_ptrs, n_saved, rename_map, MAX_PANELS);

    FILE *f = xis_fopen_read(g_configpath, xis_check_usable);
    if (!f) {
        return;
    }
    char line[LINE_MAX_LEN];
    while (fgets(line, sizeof(line), f)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = 0;
        }
        if (len == 0 || line[0] == '#') {
            continue;
        }

        /* Splits on any run of spaces/tabs (not just tab) -- join_fields()
         * below always reassembles the kv-value tail with single spaces
         * between tokens regardless of how many pieces it was split into,
         * so this is a lossless normalization, not a behavior change: a
         * config line can now be hand-edited with plain spaces instead of
         * requiring literal tabs between fields. */
        char *fields[48];
        int nf = 0;
        char *p = line;
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (*p) {
            fields[nf++] = p;
        }
        while (nf < 48) {
            while (*p && *p != ' ' && *p != '\t') {
                p++;
            }
            if (!*p) {
                break;
            }
            *p = 0;
            p++;
            while (*p == ' ' || *p == '\t') {
                p++;
            }
            if (!*p) {
                break;
            }
            fields[nf++] = p;
        }
        if (nf == 0) {
            continue; /* line was whitespace-only after trimming */
        }

        if (strcmp(fields[0], "PANEL") == 0 && nf >= 3) {
            const char *output = xis_apply_output_rename(rename_map, n_rename, fields[2]);
            Panel *pan = alloc_panel(fields[1], output);
            if (!pan) {
                fprintf(stderr, "xispanel: config: too many panels, ignoring '%s'\n", fields[1]);
                continue;
            }
            char kvline[LINE_MAX_LEN];
            join_fields(fields, 3, nf, kvline, sizeof(kvline));
            apply_panel_kv(pan, kvline);
        } else if (strcmp(fields[0], "WIDGET") == 0 && nf >= 4) {
            Panel *pan = find_panel(fields[1]);
            if (!pan) {
                fprintf(stderr, "xispanel: config: WIDGET references unknown panel '%s'\n", fields[1]);
                continue;
            }
            char kvline[LINE_MAX_LEN];
            join_fields(fields, 4, nf, kvline, sizeof(kvline));
            panel_add_widget(pan, atoi(fields[2]), fields[3], kvline);
        } else if (strcmp(fields[0], "THEME") == 0 && nf >= 2) {
            Panel *pan = find_panel(fields[1]);
            if (!pan) {
                fprintf(stderr, "xispanel: config: THEME references unknown panel '%s'\n", fields[1]);
                continue;
            }
            char kvline[LINE_MAX_LEN];
            join_fields(fields, 2, nf, kvline, sizeof(kvline));
            apply_theme_kv(pan, kvline);
        } else {
            fprintf(stderr, "xispanel: config: skipping unknown line: '%s'\n", line);
        }
    }
    fclose(f);
}

static void link_containers(void);
static void schedule_widget_repoll(uint64_t at_ms);
static void schedule_type_repoll(uint64_t at_ms, const char *type_name);

/* PANEL lines' focus_key= -- one keyboard-navigation hotkey for the whole
 * daemon (it picks the bar under the pointer), so the first line that
 * sets it wins. "" = not set anywhere, keynav_configure()'s default. */
static void config_focus_key(char *out, size_t outsz)
{
    out[0] = 0;
    FILE *f = xis_fopen_read(g_configpath, xis_check_usable);
    if (!f) {
        return;
    }
    char line[1024];
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0; /* kv_get() would keep it in a last-key value */
        if (strncmp(line, "PANEL", 5) == 0 && kv_get(line, "focus_key", out, outsz)) {
            break;
        }
    }
    fclose(f);
}

static void edit_mode_teardown(void);

static void reload_all_panels(void)
{
    edit_mode_teardown(); /* a reload invalidates every Panel* edit mode holds */
    keynav_stop();
    a11y_reset();
    panel_container_close_all(); /* releases its grab; the Panel is about to go away */
    panel_menu_close(); /* about to invalidate every Panel/PanelWidget it could reference */
    tooltip_close();
    for (int i = 0; i < MAX_PANELS; i++) {
        if (g_panels[i].in_use) {
            panel_deactivate(&g_panels[i]);
        }
    }
    memset(g_panels, 0, sizeof(g_panels));
    /* The central theme may have been picked (or changed) in kiconf
     * since startup: forget the cached resolution so this RELOAD
     * re-reads kiconfd.conf's theme= instead of keeping the empty
     * answer from before it was chosen. */
    g_central_theme_resolved = 0;
    g_central_theme_dir[0] = '\0';
    load_config();
    link_containers();
    for (int i = 0; i < MAX_PANELS; i++) {
        if (g_panels[i].in_use) {
            panel_activate(&g_panels[i]);
        }
    }
    char focus_key[64];
    config_focus_key(focus_key, sizeof(focus_key));
    keynav_configure(focus_key);
}


/* ------------------------------------------------------------------ */
/* edit mode                                                            */
/* ------------------------------------------------------------------ */

/* "Configurar paineis" enters this instead of opening kiconf: widgets
 * stop receiving clicks and can be dragged to reorder within their own
 * panel (not between panels yet), each panel gets a floating
 * four-arrows handle to drag it to another screen edge, and one central
 * window applies (write config + RELOAD), cancels (RELOAD from the
 * untouched config) or opens kiconf's Paineis tab without leaving the
 * mode. The bar's + button births an empty panel on the first free
 * edge. Everything before apply is memory-only: widget order lives in
 * Panel::widget_order, panel position in edge/align. Containers are
 * ignored; autohide panels are held open. Esc during a drag (the drag
 * grabs pointer+keyboard) restores that drag's starting state. */

#define EDIT_HANDLE_SIZE 28
#define EDIT_BAR_BTN 44
#define EDIT_BAR_PAD 8
#define EDIT_DRAG_THRESHOLD 6

static void edit_mode_teardown(void);
static void edit_grab(Window win);
static void edit_ungrab(void);
static void edit_place_handle(Panel *p);
static Panel *find_panel_by_window(Window win, int *is_sensor);

static int edit_panel_index(const Panel *p)
{
    for (int i = 0; i < MAX_PANELS; i++) {
        if (&g_panels[i] == p) {
            return i;
        }
    }
    return -1;
}

static Window edit_create_window(Panel *theme, int x, int y, int w, int h)
{
    XSetWindowAttributes attrs;
    memset(&attrs, 0, sizeof(attrs));
    attrs.override_redirect = True;
    attrs.colormap = theme->cmap;
    attrs.border_pixel = 0;
    attrs.background_pixel = 0;
    attrs.event_mask = ButtonPressMask | ButtonReleaseMask | PointerMotionMask | ExposureMask;
    Window win = XCreateWindow(g_dpy, g_root, x, y, (unsigned)w, (unsigned)h, 0, theme->depth, InputOutput,
                               theme->visual,
                               CWOverrideRedirect | CWColormap | CWBorderPixel | CWBackPixel | CWEventMask, &attrs);
    XMapWindow(g_dpy, win);
    XRaiseWindow(g_dpy, win);
    return win;
}

/* The themed plate every edit-mode window sits on, into an existing
 * context -- the add-widget list paints it into its off-screen buffer
 * instead of straight onto the window (see edit_paint_list()). */
static void edit_paint_bg_cr(Panel *theme, cairo_t *cr, int w, int h)
{
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_rgba(cr, theme->bg_r, theme->bg_g, theme->bg_b, theme->bg_a > 0.9 ? theme->bg_a : 0.95);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
    cairo_set_source_rgba(cr, theme->fg_r, theme->fg_g, theme->fg_b, 1.0);
    cairo_set_line_width(cr, 1.5);
    cairo_rectangle(cr, 0.75, 0.75, w - 1.5, h - 1.5);
    cairo_stroke(cr);
}

static void edit_paint_bg(Panel *theme, Window win, int w, int h)
{
    cairo_surface_t *surf = cairo_xlib_surface_create(g_dpy, win, theme->visual, w, h);
    cairo_t *cr = cairo_create(surf);
    edit_paint_bg_cr(theme, cr, w, h);
    cairo_destroy(cr);
    cairo_surface_destroy(surf);
}

/* Four-arrows move glyph centered in a size x size box. */
static void edit_paint_handle(Panel *p, Window win)
{
    edit_paint_bg(p, win, EDIT_HANDLE_SIZE, EDIT_HANDLE_SIZE);
    cairo_surface_t *surf = cairo_xlib_surface_create(g_dpy, win, p->visual, EDIT_HANDLE_SIZE, EDIT_HANDLE_SIZE);
    cairo_t *cr = cairo_create(surf);
    double c = EDIT_HANDLE_SIZE / 2.0, r = EDIT_HANDLE_SIZE / 2.0 - 5.0, a = 4.0;
    cairo_set_source_rgba(cr, p->fg_r, p->fg_g, p->fg_b, 1.0);
    cairo_set_line_width(cr, 2.0);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_move_to(cr, c - r, c);
    cairo_line_to(cr, c + r, c);
    cairo_move_to(cr, c, c - r);
    cairo_line_to(cr, c, c + r);
    cairo_stroke(cr);
    const double dirs[4][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};
    for (int i = 0; i < 4; i++) {
        double tx = c + dirs[i][0] * r, ty = c + dirs[i][1] * r;
        double px = dirs[i][1], py = dirs[i][0]; /* perpendicular */
        cairo_move_to(cr, tx, ty);
        cairo_line_to(cr, tx - dirs[i][0] * a + px * a * 0.7, ty - dirs[i][1] * a + py * a * 0.7);
        cairo_move_to(cr, tx, ty);
        cairo_line_to(cr, tx - dirs[i][0] * a - px * a * 0.7, ty - dirs[i][1] * a - py * a * 0.7);
        cairo_stroke(cr);
    }
    cairo_destroy(cr);
    cairo_surface_destroy(surf);
    XFlush(g_dpy);
}

/* Red trash can: the remove button beside the handle. */
static void edit_paint_close(Panel *p, Window win)
{
    edit_paint_bg(p, win, EDIT_HANDLE_SIZE, EDIT_HANDLE_SIZE);
    cairo_surface_t *surf = cairo_xlib_surface_create(g_dpy, win, p->visual, EDIT_HANDLE_SIZE, EDIT_HANDLE_SIZE);
    cairo_t *cr = cairo_create(surf);
    double c = EDIT_HANDLE_SIZE / 2.0;
    cairo_set_source_rgba(cr, 0.85, 0.3, 0.3, 1.0);
    cairo_set_line_width(cr, 2.0);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    /* Lid handle and lid. */
    cairo_move_to(cr, c - 3.0, 6.0);
    cairo_line_to(cr, c - 3.0, 4.0);
    cairo_line_to(cr, c + 3.0, 4.0);
    cairo_line_to(cr, c + 3.0, 6.0);
    cairo_move_to(cr, c - 8.0, 8.0);
    cairo_line_to(cr, c + 8.0, 8.0);
    cairo_stroke(cr);
    /* Tapered body. */
    cairo_move_to(cr, c - 6.5, 10.5);
    cairo_line_to(cr, c - 5.0, 23.0);
    cairo_line_to(cr, c + 5.0, 23.0);
    cairo_line_to(cr, c + 6.5, 10.5);
    cairo_stroke(cr);
    /* Ribs. */
    for (int i = -1; i <= 1; i++) {
        cairo_move_to(cr, c + i * 3.2, 13.0);
        cairo_line_to(cr, c + i * 2.7, 20.5);
    }
    cairo_stroke(cr);
    cairo_destroy(cr);
    cairo_surface_destroy(surf);
    XFlush(g_dpy);
}

/* ---- add-widget list ---------------------------------------------------
 * The per-panel + button opens this list: every built-in widget type
 * that makes sense dropped on a bar with no further questions, in
 * kiconf's own type order (WIDGET_TYPE_NAMES in kiconf/tabs/panels.c),
 * then the installed widget modules (kiremote and friends) discovered
 * fresh at open from their <type>.widget files -- the same contract
 * kiconf reads, see widget_modules_discover() in modules.c. Built-in
 * labels reuse keynav.c's friendly names where it has them; a module
 * shows its .widget [Widget] Name when it has one, else its type name,
 * like kiconf's combo. The kv defaults are exactly what kiconf's
 * "Adicionar widget" dialog writes when accepted untouched -- every
 * schema field whose default is non-empty and not the magic "none"
 * (see open_widget_dialog()). For modules those are read from the
 * .widget at open; for built-ins they are transcribed from the
 * *_FIELDS tables in kiconf/tabs/panels.c, the one place they can
 * drift from kiconf: a schema default changed there must be changed
 * here too (there is no shared source to read from: the built-in
 * schema lives in kiconf's GTK2 tab code, and xispanel must not grow
 * a parser for it just for this list).
 *
 * Deliberately absent:
 *  - container: its name= must name an existing mode=container panel;
 *    birthing the popup panel too is a bigger gesture, kiconf's job.
 *    Inlined/container popups likewise get no + (edit mode only puts
 *    handles on real bars). Discovery doesn't change this: a module
 *    type is a leaf widget, never a container.
 *  - a module .so with no .widget beside it: it still runs from a
 *    hand-written WIDGET line, but with no name or defaults to offer
 *    it stays out, exactly as in kiconf.
 * Two types need a word:
 *  - launcher ships with no cmd=/icon=/name= (kiconf's own defaults
 *    too): it lands as an inert placeholder until configured in
 *    kiconf, same as adding it there untouched.
 *  - folder's path= has no kiconf default and an empty one leaves the
 *    widget blank, so it is born pointing at $HOME (kv NULL below). */
typedef struct {
    const char *type;
    const char *label; /* N_() literal, or a proper name used as-is */
    const char *kv;    /* defaults line, NULL = computed (folder) */
} EditWidgetType;

static const EditWidgetType EDIT_WIDGET_TYPES[] = {
    {"spacer", N_("Espacador"), "size=0"},
    {"clock", N_("Relogio"), "format=%H:%M capitalize=yes font_size=0 cmd=xisserve"},
    {"tasklist", N_("Lista de tarefas"),
     "mode=wide show_desktop_badge=no running_indicator_size=3 running_indicator_side=near "
     "same_desktop=no same_output=no minimized_only=no icon_padding=0 show_thumbs=no "
     "live_thumbs=no group=no fixed_first=yes launch_feedback=no recent_max=5"},
    {"pager", N_("Area de trabalho"), "same_output_only=yes show_windows=no"},
    {"monitor", N_("Monitor"), "metric=cpu style=text orientation=vertical width=0 interval=1000 font_size=0"},
    {"winctl", N_("Janela ativa"),
     "buttons=min,max,close show=maximized side=end same_desktop=no same_output=no "
     "fallback_format=%H:%M collapse_buttons=no"},
    {"tray", N_("Bandeja"), "icon_padding=0 rows=1"},
    {"launcher", N_("Lancador"), "interval=5000"},
    {"volume", N_("Volume"), "step=5 cmd_edit=pavucontrol"},
    {"energy", N_("Energia"), "interval=10000"},
    {"network", N_("Rede"), ""},
    {"storage", N_("Armazenamento"), ""},
    {"clipboard", N_("Area de transferencia"), "for_active=no"},
    {"lockkeys", N_("Teclas de trava"), "keys=caps,num urgent=caps interval=250"},
    {"notif", N_("Notificacoes"), "corner=bottom-right timeout=5000"},
    {"globalmenu", N_("Menu global"), "mode=closed keep=no same_desktop=no same_output=no focused_only=no"},
    {"folder", N_("Pasta"), NULL},
    {"xisserve", N_("Menu de programas"), "cmd=xisserve name=Applications power_buttons=icons"},
    {"xisguard", "XisGuard", ""},
};
#define EDIT_N_WIDGET_TYPES ((int)(sizeof(EDIT_WIDGET_TYPES) / sizeof(EDIT_WIDGET_TYPES[0])))
#define EDIT_LIST_MIN_COLS 2
#define EDIT_LIST_MAX_COLS 4
#define EDIT_LIST_PAD 8
#define EDIT_LIST_HEADER_H 26
#define EDIT_LIST_ROW_H 30
#define EDIT_LIST_FONT 13.0

/* One row of the open list: a built-in (pointing into the table above,
 * label a msgid) or a discovered module (pointing into
 * g_edit_list_mods, label shown as-is). Assembled at open, freed at
 * close -- nothing here exists outside the popup. */
typedef struct {
    const char *type;
    const char *label;
    const char *kv; /* defaults line, NULL = computed (folder) */
    int label_msgid;
} EditListEntry;

static EditListEntry *g_edit_list_entries = NULL;
static int g_edit_list_n = 0;
static WidgetModuleInfo *g_edit_list_mods = NULL;
static int g_edit_list_n_mods = 0;

/* Green + beside the size button; dimmed when the panel is full. */
static void edit_paint_add(Panel *p, Window win)
{
    edit_paint_bg(p, win, EDIT_HANDLE_SIZE, EDIT_HANDLE_SIZE);
    cairo_surface_t *surf = cairo_xlib_surface_create(g_dpy, win, p->visual, EDIT_HANDLE_SIZE, EDIT_HANDLE_SIZE);
    cairo_t *cr = cairo_create(surf);
    double c = EDIT_HANDLE_SIZE / 2.0, r = 7.0;
    double alpha = p->n_widgets >= MAX_WIDGETS ? 0.3 : 1.0;
    cairo_set_source_rgba(cr, 0.25, 0.75, 0.35, alpha);
    cairo_set_line_width(cr, 3.0);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_move_to(cr, c - r, c);
    cairo_line_to(cr, c + r, c);
    cairo_move_to(cr, c, c - r);
    cairo_line_to(cr, c, c + r);
    cairo_stroke(cr);
    cairo_destroy(cr);
    cairo_surface_destroy(surf);
    XFlush(g_dpy);
}

static int edit_list_rows(void)
{
    return (g_edit_list_n + g_edit_list_cols - 1) / g_edit_list_cols;
}

/* Item index at list-local (x, y), or -1 (header, gaps, outside). */
static int edit_list_item_at(int x, int y)
{
    int lx = x - EDIT_LIST_PAD, ly = y - EDIT_LIST_PAD - EDIT_LIST_HEADER_H;
    if (lx < 0 || ly < 0) {
        return -1;
    }
    int col = lx / (g_edit_list_col_w + EDIT_LIST_PAD);
    int row = ly / EDIT_LIST_ROW_H;
    if (col >= g_edit_list_cols || row >= g_edit_list_rows_vis) {
        return -1;
    }
    if (lx - col * (g_edit_list_col_w + EDIT_LIST_PAD) >= g_edit_list_col_w) {
        return -1; /* the gap between columns */
    }
    int idx = (g_edit_list_scroll + row) * g_edit_list_cols + col;
    return idx < g_edit_list_n ? idx : -1;
}

/* Presents the off-screen frame whole, the same "draw behind, one
 * atomic blit" shape panel_repaint_clip() uses for the bar itself:
 * painting straight onto the window made every hover change flicker
 * (background, then highlight, then text, each its own round trip). */
static void edit_list_present(void)
{
    Panel *p = g_edit_list_panel;
    if (!p || g_edit_list_win == None || !g_edit_list_buf) {
        return;
    }
    cairo_surface_flush(g_edit_list_buf);
    cairo_surface_t *surf = cairo_xlib_surface_create(g_dpy, g_edit_list_win, p->visual, g_edit_list_w,
                                                      g_edit_list_h);
    cairo_t *cr = cairo_create(surf);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_surface(cr, g_edit_list_buf, 0, 0);
    cairo_paint(cr);
    cairo_destroy(cr);
    cairo_surface_destroy(surf);
    XFlush(g_dpy);
}

static void edit_paint_list(void)
{
    Panel *p = g_edit_list_panel;
    if (!p || g_edit_list_win == None || !g_edit_list_buf) {
        return;
    }
    cairo_t *cr = cairo_create(g_edit_list_buf);
    edit_paint_bg_cr(p, cr, g_edit_list_w, g_edit_list_h);
    cairo_set_source_rgba(cr, p->fg_r, p->fg_g, p->fg_b, 1.0);
    double tw;
    pango_text_extents_panel(cr, _("Adicionar widget"), EDIT_LIST_FONT + 1.0, 0, &tw, NULL, p);
    pango_show_text_boxed_bold(cr, (g_edit_list_w - tw) / 2.0, EDIT_LIST_PAD, EDIT_LIST_HEADER_H, 0,
                               EDIT_LIST_FONT + 1.0, _("Adicionar widget"), 1, NULL, p);
    int rows = edit_list_rows();
    for (int row = 0; row < g_edit_list_rows_vis && g_edit_list_scroll + row < rows; row++) {
        for (int col = 0; col < g_edit_list_cols; col++) {
            int i = (g_edit_list_scroll + row) * g_edit_list_cols + col;
            if (i >= g_edit_list_n) {
                break;
            }
            int ix = EDIT_LIST_PAD + col * (g_edit_list_col_w + EDIT_LIST_PAD);
            int iy = EDIT_LIST_PAD + EDIT_LIST_HEADER_H + row * EDIT_LIST_ROW_H;
            if (i == g_edit_list_hover) {
                cairo_set_source_rgba(cr, p->fg_r, p->fg_g, p->fg_b, 0.18);
                cairo_rectangle(cr, ix, iy, g_edit_list_col_w, EDIT_LIST_ROW_H);
                cairo_fill(cr);
            }
            cairo_set_source_rgba(cr, p->fg_r, p->fg_g, p->fg_b, 1.0);
            const EditListEntry *e = &g_edit_list_entries[i];
            pango_show_text_boxed(cr, ix + 10, iy, EDIT_LIST_ROW_H, g_edit_list_col_w - 16, EDIT_LIST_FONT,
                                  e->label_msgid ? _(e->label) : e->label, NULL, p);
        }
    }
    if (rows > g_edit_list_rows_vis) {
        /* Scroll thumb on the right edge: where the visible rows sit
         * in the whole list. The wheel moves it (see the ButtonPress
         * handling); there is no drag on it. */
        int track_y = EDIT_LIST_PAD + EDIT_LIST_HEADER_H;
        int track_h = g_edit_list_rows_vis * EDIT_LIST_ROW_H;
        int thumb_h = track_h * g_edit_list_rows_vis / rows;
        int thumb_y = track_y + (track_h - thumb_h) * g_edit_list_scroll / (rows - g_edit_list_rows_vis);
        cairo_set_source_rgba(cr, p->fg_r, p->fg_g, p->fg_b, 0.35);
        cairo_rectangle(cr, g_edit_list_w - EDIT_LIST_PAD + 2, thumb_y, 3, thumb_h);
        cairo_fill(cr);
    }
    cairo_destroy(cr);
    edit_list_present();
}

/* Wheel over the open list: one row per notch, clamped. Returns 1
 * when the scroll actually moved (and repainted). */
static int edit_list_wheel(int button)
{
    int rows = edit_list_rows();
    int max_scroll = rows - g_edit_list_rows_vis;
    if (max_scroll <= 0) {
        return 0;
    }
    int scroll = g_edit_list_scroll + (button == Button5 ? 1 : -1);
    if (scroll < 0) {
        scroll = 0;
    }
    if (scroll > max_scroll) {
        scroll = max_scroll;
    }
    if (scroll == g_edit_list_scroll) {
        return 0;
    }
    g_edit_list_scroll = scroll;
    g_edit_list_hover = -1; /* the item under the pointer just changed */
    edit_paint_list();
    return 1;
}

/* Tears the popup down without touching the grabs: edit_list_close()
 * for the normal path, edit_mode_teardown() (which ungrabs itself)
 * for the rest. */
static void edit_list_destroy(void)
{
    if (g_edit_list_win != None) {
        XDestroyWindow(g_dpy, g_edit_list_win);
        g_edit_list_win = None;
    }
    if (g_edit_list_buf) {
        cairo_surface_destroy(g_edit_list_buf);
        g_edit_list_buf = NULL;
    }
    free(g_edit_list_entries);
    g_edit_list_entries = NULL;
    g_edit_list_n = 0;
    widget_modules_discover_free(g_edit_list_mods, g_edit_list_n_mods);
    g_edit_list_mods = NULL;
    g_edit_list_n_mods = 0;
    g_edit_list_panel = NULL;
    g_edit_list_hover = -1;
    g_edit_list_scroll = 0;
}

static void edit_list_close(void)
{
    edit_list_destroy();
    edit_ungrab();
    XFlush(g_dpy);
}

/* Births one widget of type t at the end of p, live: panel_add_widget()
 * appends the slot (widget_order identity, so it is immediately
 * draggable to reorder like any other), then init() runs by hand --
 * the deferred init in panel_activate() only happens at load. Its
 * order= is one past the panel's current maximum, keeping the
 * (panel, order, type) triple unique for the line apply will write.
 * Memory-only until apply, like everything else in edit mode. */
static void edit_add_widget(Panel *p, const EditListEntry *t)
{
    int idx = edit_panel_index(p);
    if (idx < 0 || p->n_widgets >= MAX_WIDGETS) {
        return;
    }
    char kv[1024];
    if (t->kv) {
        snprintf(kv, sizeof(kv), "%s", t->kv);
    } else { /* folder: point it at $HOME */
        const char *home = getenv("HOME");
        if (!home || !*home) {
            home = "/";
        }
        if (strpbrk(home, " \t\"")) {
            snprintf(kv, sizeof(kv), "path=\"%s\"", home);
        } else {
            snprintf(kv, sizeof(kv), "path=%s", home);
        }
    }
    int order = 0;
    for (int i = 0; i < p->n_widgets; i++) {
        if (p->widgets[i].order >= order) {
            order = p->widgets[i].order + 1;
        }
    }
    int slot = p->n_widgets;
    panel_add_widget(p, order, t->type, kv);
    if (p->n_widgets != slot + 1) {
        return; /* refused (unknown type / container rule): nothing born */
    }
    g_edit_added[idx][slot] = 1;
    PanelWidget *w = &p->widgets[slot];
    if (w->ops->init) {
        w->ops->init(w);
    }
    panel_layout(p);
    p->dirty = 1;
    edit_place_handle(p); /* autosize may have moved the buttons */
    edit_paint_add(p, g_edit_add_win[idx]); /* may have just filled up */
    XFlush(g_dpy);
}

/* Opens the list anchored at p's + button, growing toward the screen
 * center and clamped to p's output. Pointer+keyboard grabbed like the
 * remove confirmation: a click on an item adds it (the list stays
 * open, so several widgets can be added in a row -- it closes when
 * the panel fills), Esc or a click anywhere else closes it. Entries
 * are assembled here -- built-ins, then the modules discovered fresh
 * -- so a module installed while xispanel runs is offered without a
 * restart. Two columns while they fit the output's height (the common
 * case, unchanged), then three or four; still too tall, the list
 * shows what fits and the wheel scrolls the rest. */
static void edit_list_open(Panel *p)
{
    int idx = edit_panel_index(p);
    if (idx < 0 || g_edit_list_win != None || p->n_widgets >= MAX_WIDGETS) {
        return;
    }
    const char *builtin[EDIT_N_WIDGET_TYPES + 2];
    for (int i = 0; i < EDIT_N_WIDGET_TYPES; i++) {
        builtin[i] = EDIT_WIDGET_TYPES[i].type;
    }
    builtin[EDIT_N_WIDGET_TYPES] = "container"; /* never offered, see above */
    builtin[EDIT_N_WIDGET_TYPES + 1] = NULL;
    g_edit_list_n_mods = widget_modules_discover(builtin, &g_edit_list_mods);
    g_edit_list_n = EDIT_N_WIDGET_TYPES + g_edit_list_n_mods;
    g_edit_list_entries = calloc((size_t)g_edit_list_n, sizeof(EditListEntry));
    if (!g_edit_list_entries) {
        widget_modules_discover_free(g_edit_list_mods, g_edit_list_n_mods);
        g_edit_list_mods = NULL;
        g_edit_list_n_mods = 0;
        g_edit_list_n = 0;
        return;
    }
    for (int i = 0; i < EDIT_N_WIDGET_TYPES; i++) {
        g_edit_list_entries[i].type = EDIT_WIDGET_TYPES[i].type;
        g_edit_list_entries[i].label = EDIT_WIDGET_TYPES[i].label;
        g_edit_list_entries[i].kv = EDIT_WIDGET_TYPES[i].kv;
        g_edit_list_entries[i].label_msgid = 1;
    }
    for (int i = 0; i < g_edit_list_n_mods; i++) {
        EditListEntry *e = &g_edit_list_entries[EDIT_N_WIDGET_TYPES + i];
        e->type = g_edit_list_mods[i].type;
        e->label = g_edit_list_mods[i].label;
        e->kv = g_edit_list_mods[i].kv;
        e->label_msgid = 0;
    }
    int max_rows = (p->out_h - EDIT_LIST_PAD * 2 - EDIT_LIST_HEADER_H) / EDIT_LIST_ROW_H;
    if (max_rows < 1) {
        max_rows = 1;
    }
    g_edit_list_cols = EDIT_LIST_MIN_COLS;
    while (g_edit_list_cols < EDIT_LIST_MAX_COLS && edit_list_rows() > max_rows) {
        g_edit_list_cols++;
    }
    g_edit_list_rows_vis = edit_list_rows() < max_rows ? edit_list_rows() : max_rows;
    g_edit_list_scroll = 0;
    cairo_surface_t *scratch = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
    cairo_t *cr = cairo_create(scratch);
    double max_tw = 0;
    for (int i = 0; i < g_edit_list_n; i++) {
        const EditListEntry *e = &g_edit_list_entries[i];
        double tw;
        pango_text_extents_panel(cr, e->label_msgid ? _(e->label) : e->label, EDIT_LIST_FONT, 0, &tw, NULL, p);
        if (tw > max_tw) {
            max_tw = tw;
        }
    }
    cairo_destroy(cr);
    cairo_surface_destroy(scratch);
    g_edit_list_col_w = (int)max_tw + 24;
    g_edit_list_w = EDIT_LIST_PAD * 2 + g_edit_list_col_w * g_edit_list_cols +
                    EDIT_LIST_PAD * (g_edit_list_cols - 1);
    if (g_edit_list_w > p->out_w) { /* narrow output: labels ellipsize */
        g_edit_list_w = p->out_w;
        g_edit_list_col_w = (g_edit_list_w - EDIT_LIST_PAD * (g_edit_list_cols + 1)) / g_edit_list_cols;
    }
    g_edit_list_h = EDIT_LIST_PAD * 2 + EDIT_LIST_HEADER_H + g_edit_list_rows_vis * EDIT_LIST_ROW_H;
    int ax = g_edit_add_x[idx], ay = g_edit_add_y[idx];
    int x = ax + EDIT_HANDLE_SIZE / 2 - g_edit_list_w / 2;
    int y;
    switch (p->edge) {
    case EDGE_TOP:
        y = ay + EDIT_HANDLE_SIZE + 4;
        break;
    case EDGE_BOTTOM:
        y = ay - g_edit_list_h - 4;
        break;
    case EDGE_LEFT:
        x = ax + EDIT_HANDLE_SIZE + 4;
        y = ay + EDIT_HANDLE_SIZE / 2 - g_edit_list_h / 2;
        break;
    default: /* EDGE_RIGHT */
        x = ax - g_edit_list_w - 4;
        y = ay + EDIT_HANDLE_SIZE / 2 - g_edit_list_h / 2;
        break;
    }
    if (x < p->out_x) {
        x = p->out_x;
    }
    if (y < p->out_y) {
        y = p->out_y;
    }
    if (x + g_edit_list_w > p->out_x + p->out_w) {
        x = p->out_x + p->out_w - g_edit_list_w;
    }
    if (y + g_edit_list_h > p->out_y + p->out_h) {
        y = p->out_y + p->out_h - g_edit_list_h;
    }
    g_edit_list_panel = p;
    g_edit_list_x = x;
    g_edit_list_y = y;
    g_edit_list_hover = -1;
    g_edit_list_buf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, g_edit_list_w, g_edit_list_h);
    g_edit_list_win = edit_create_window(p, x, y, g_edit_list_w, g_edit_list_h);
    edit_paint_list();
    edit_grab(g_edit_list_win);
}

/* Size buttons are wider than the handle/trash: arrows showing the
 * drag direction plus the current value beside them ("32", "100%"). */
#define EDIT_SIZE_H 32
#define EDIT_SIZE_FONT 13.0

static int edit_panel_autosize(const Panel *p)
{
    return p->min_pct > 0 && p->min_pct < p->pct;
}

static void edit_size_label(const Panel *p, int is_pct, char *buf, size_t bufsz)
{
    if (is_pct) {
        snprintf(buf, bufsz, "%d%%", p->pct);
    } else {
        snprintf(buf, bufsz, "%d", p->thickness_cfg);
    }
}

static int edit_size_btn_w(Panel *p, int is_pct)
{
    char label[16];
    edit_size_label(p, is_pct, label, sizeof(label));
    cairo_surface_t *scratch = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
    cairo_t *cr = cairo_create(scratch);
    double tw;
    pango_text_extents_panel(cr, label, EDIT_SIZE_FONT, 0, &tw, NULL, p);
    cairo_destroy(cr);
    cairo_surface_destroy(scratch);
    /* arrows box + gap + text + padding */
    return 22 + 4 + (int)(tw + 0.5) + 8;
}

/* Double-headed arrow in a 22px box at the button's left, pointing
 * along the drag direction: thickness drags perpendicular to the
 * edge, pct drags along it. */
static void edit_paint_size(Panel *p, Window win, int is_pct)
{
    if (win == None) {
        return;
    }
    int w = edit_size_btn_w(p, is_pct);
    edit_paint_bg(p, win, w, EDIT_SIZE_H);
    cairo_surface_t *surf = cairo_xlib_surface_create(g_dpy, win, p->visual, w, EDIT_SIZE_H);
    cairo_t *cr = cairo_create(surf);
    int horiz = (p->edge == EDGE_TOP || p->edge == EDGE_BOTTOM);
    int vertical_arrow = is_pct ? !horiz : horiz;
    double cx = 11.0, cy = EDIT_SIZE_H / 2.0, r = 7.0, a = 4.0;
    cairo_set_source_rgba(cr, p->fg_r, p->fg_g, p->fg_b, 1.0);
    cairo_set_line_width(cr, 2.0);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    const double dirs[2][2] = {{1, 0}, {-1, 0}};
    const double vdirs[2][2] = {{0, 1}, {0, -1}};
    if (vertical_arrow) {
        cairo_move_to(cr, cx, cy - r);
        cairo_line_to(cr, cx, cy + r);
    } else {
        cairo_move_to(cr, cx - r, cy);
        cairo_line_to(cr, cx + r, cy);
    }
    cairo_stroke(cr);
    for (int i = 0; i < 2; i++) {
        double dx = vertical_arrow ? vdirs[i][0] : dirs[i][0];
        double dy = vertical_arrow ? vdirs[i][1] : dirs[i][1];
        double tx = cx + dx * r, ty = cy + dy * r;
        cairo_move_to(cr, tx, ty);
        cairo_line_to(cr, tx - dx * a + dy * a * 0.7, ty - dy * a + dx * a * 0.7);
        cairo_move_to(cr, tx, ty);
        cairo_line_to(cr, tx - dx * a - dy * a * 0.7, ty - dy * a - dx * a * 0.7);
        cairo_stroke(cr);
    }
    char label[16];
    edit_size_label(p, is_pct, label, sizeof(label));
    pango_show_text_boxed(cr, 26, 0, EDIT_SIZE_H, 0, EDIT_SIZE_FONT, label, NULL, p);
    cairo_destroy(cr);
    cairo_surface_destroy(surf);
    XFlush(g_dpy);
}

/* Handle sits just inside the screen from the panel's midpoint, the
 * remove (trash), thickness and add-widget (+) buttons right beside
 * it along the panel's axis; the pct button sits at the panel's
 * final end on the same inner row/column (hidden on autosize
 * panels, where dragging would move the pct= ceiling, not the
 * visible length). Called after every refloat while editing, so all
 * five follow edge/monitor/size changes. */
static void edit_place_handle(Panel *p)
{
    int idx = edit_panel_index(p);
    if (idx < 0 || g_edit_handle_win[idx] == None) {
        return;
    }
    int horiz = (p->edge == EDGE_TOP || p->edge == EDGE_BOTTOM);
    int x, y;
    switch (p->edge) {
    case EDGE_TOP:
        x = p->x + p->w / 2 - EDIT_HANDLE_SIZE / 2;
        y = p->y + p->h + 4;
        break;
    case EDGE_BOTTOM:
        x = p->x + p->w / 2 - EDIT_HANDLE_SIZE / 2;
        y = p->y - EDIT_HANDLE_SIZE - 4;
        break;
    case EDGE_LEFT:
        x = p->x + p->w + 4;
        y = p->y + p->h / 2 - EDIT_HANDLE_SIZE / 2;
        break;
    default: /* EDGE_RIGHT */
        x = p->x - EDIT_HANDLE_SIZE - 4;
        y = p->y + p->h / 2 - EDIT_HANDLE_SIZE / 2;
        break;
    }
    XMoveWindow(g_dpy, g_edit_handle_win[idx], x, y);
    XRaiseWindow(g_dpy, g_edit_handle_win[idx]);
    if (g_edit_close_win[idx] != None) {
        XMoveWindow(g_dpy, g_edit_close_win[idx], horiz ? x + EDIT_HANDLE_SIZE + 4 : x,
                    horiz ? y : y + EDIT_HANDLE_SIZE + 4);
        XRaiseWindow(g_dpy, g_edit_close_win[idx]);
    }
    if (g_edit_thick_win[idx] != None) {
        int bw = edit_size_btn_w(p, 0);
        /* After the trash along the axis, centered on the handle row. */
        int bx = horiz ? x + (EDIT_HANDLE_SIZE + 4) * 2 : x - (bw - EDIT_HANDLE_SIZE) / 2;
        int by = horiz ? y - (EDIT_SIZE_H - EDIT_HANDLE_SIZE) / 2 : y + (EDIT_HANDLE_SIZE + 4) * 2;
        XMoveResizeWindow(g_dpy, g_edit_thick_win[idx], bx, by, (unsigned)bw, EDIT_SIZE_H);
        XRaiseWindow(g_dpy, g_edit_thick_win[idx]);
        edit_paint_size(p, g_edit_thick_win[idx], 0);
    }
    if (g_edit_add_win[idx] != None) {
        int bw = edit_size_btn_w(p, 0);
        int bx = horiz ? x + (EDIT_HANDLE_SIZE + 4) * 2 + bw + 4 : x;
        int by = horiz ? y : y + (EDIT_HANDLE_SIZE + 4) * 2 + EDIT_SIZE_H + 4;
        g_edit_add_x[idx] = bx;
        g_edit_add_y[idx] = by;
        XMoveWindow(g_dpy, g_edit_add_win[idx], bx, by);
        XRaiseWindow(g_dpy, g_edit_add_win[idx]);
        edit_paint_add(p, g_edit_add_win[idx]);
    }
    if (g_edit_pct_win[idx] != None) {
        if (edit_panel_autosize(p)) {
            XUnmapWindow(g_dpy, g_edit_pct_win[idx]);
        } else {
            int bw = edit_size_btn_w(p, 1);
            /* Final end of the panel, on the handle row/column. */
            int bx = horiz ? p->x + p->w - bw : x - (bw - EDIT_HANDLE_SIZE) / 2;
            int by = horiz ? y - (EDIT_SIZE_H - EDIT_HANDLE_SIZE) / 2 : p->y + p->h - EDIT_SIZE_H;
            XMoveResizeWindow(g_dpy, g_edit_pct_win[idx], bx, by, (unsigned)bw, EDIT_SIZE_H);
            XMapWindow(g_dpy, g_edit_pct_win[idx]);
            XRaiseWindow(g_dpy, g_edit_pct_win[idx]);
            edit_paint_size(p, g_edit_pct_win[idx], 1);
        }
    }
}

/* First edge with no panel on it, for the + button of bar copy
 * `bar`, or -1 when all four are taken on that copy's output. Only
 * the + is per-monitor: it creates the new panel on the output whose
 * bar was clicked, so occupancy is judged there -- an output=* panel
 * blocks its edge everywhere, a per-output panel only on its own
 * output (matched by either spelling, edid id or connector name).
 * The fallback copy (no RandR outputs) keeps the origin panel's
 * output, so on an output=* origin the new panel is output=* too and
 * any panel blocks its edge. Removed-marked panels and containers
 * don't block. */
static int edit_free_edge(int bar)
{
    if (bar < 0 || bar >= g_edit_bar_n) {
        return -1;
    }
    const char *out = g_edit_bar_output[bar];
    const char *name = g_edit_bar_name[bar];
    static const enum edge order[4] = {EDGE_BOTTOM, EDGE_TOP, EDGE_LEFT, EDGE_RIGHT};
    for (int k = 0; k < 4; k++) {
        int taken = 0;
        for (int i = 0; i < MAX_PANELS && !taken; i++) {
            Panel *q = &g_panels[i];
            if (!q->in_use || q->mode == MODE_CONTAINER || g_edit_removed[i] || q->edge != order[k]) {
                continue;
            }
            if (strcmp(out, "*") == 0 || strcmp(q->output, "*") == 0 ||
                strcmp(q->output, out) == 0 || (name[0] && strcmp(q->output, name) == 0)) {
                taken = 1;
            }
        }
        if (!taken) {
            return order[k];
        }
    }
    return -1;
}

static int edit_can_add_panel(int bar)
{
    if (edit_free_edge(bar) < 0) {
        return 0;
    }
    for (int i = 0; i < MAX_PANELS; i++) {
        if (!g_panels[i].in_use) {
            return 1;
        }
    }
    return 0;
}

#define EDIT_BAR_NBTN 4 /* apply, add panel, kiconf, cancel */

static int edit_bar_w(void)
{
    return EDIT_BAR_PAD * 2 + EDIT_BAR_BTN * EDIT_BAR_NBTN + EDIT_BAR_PAD * (EDIT_BAR_NBTN - 1);
}
static int edit_bar_h(void)
{
    return EDIT_BAR_PAD * 2 + EDIT_BAR_BTN;
}

/* Central window, one per output, centered on each screen: check
 * (apply), plus (new panel), wrench (kiconf), cross (cancel).
 * Apply/wrench/cancel are one action whichever copy is clicked;
 * only the plus is per-monitor -- it creates the panel on that
 * copy's output, and dims per copy, by that output's free edges. */
static int edit_bar_index(Window win)
{
    for (int i = 0; i < g_edit_bar_n; i++) {
        if (win == g_edit_bar_win[i]) {
            return i;
        }
    }
    return -1;
}

static int edit_is_bar_window(Window win)
{
    return edit_bar_index(win) >= 0;
}

static void edit_paint_one_bar(int bar)
{
    Panel *p = g_edit_origin;
    Window win = g_edit_bar_win[bar];
    int w = edit_bar_w(), h = edit_bar_h();
    edit_paint_bg(p, win, w, h);
    cairo_surface_t *surf = cairo_xlib_surface_create(g_dpy, win, p->visual, w, h);
    cairo_t *cr = cairo_create(surf);
    cairo_set_line_width(cr, 3.0);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    for (int i = 0; i < EDIT_BAR_NBTN; i++) {
        double bx = EDIT_BAR_PAD + i * (EDIT_BAR_BTN + EDIT_BAR_PAD);
        double by = EDIT_BAR_PAD;
        double c = EDIT_BAR_BTN / 2.0;
        /* button outline */
        cairo_set_source_rgba(cr, p->fg_r, p->fg_g, p->fg_b, 0.35);
        cairo_set_line_width(cr, 1.5);
        cairo_rectangle(cr, bx + 0.75, by + 0.75, EDIT_BAR_BTN - 1.5, EDIT_BAR_BTN - 1.5);
        cairo_stroke(cr);
        cairo_set_line_width(cr, 3.0);
        if (i == 0) { /* check, green-ish via fg at full alpha + tick shape */
            cairo_set_source_rgba(cr, 0.25, 0.8, 0.35, 1.0);
            cairo_move_to(cr, bx + c - 11, by + c + 1);
            cairo_line_to(cr, bx + c - 3, by + c + 10);
            cairo_line_to(cr, bx + c + 12, by + c - 10);
            cairo_stroke(cr);
        } else if (i == 1) { /* plus: new empty panel on a free edge */
            double alpha = edit_can_add_panel(bar) ? 1.0 : 0.3; /* per copy: this output's free edges */
            cairo_set_source_rgba(cr, p->fg_r, p->fg_g, p->fg_b, alpha);
            cairo_move_to(cr, bx + c - 11, by + c);
            cairo_line_to(cr, bx + c + 11, by + c);
            cairo_move_to(cr, bx + c, by + c - 11);
            cairo_line_to(cr, bx + c, by + c + 11);
            cairo_stroke(cr);
        } else if (i == 2) { /* wrench: ring + handle */
            cairo_set_source_rgba(cr, p->fg_r, p->fg_g, p->fg_b, 1.0);
            cairo_arc(cr, bx + c - 5, by + c - 6, 8.0, 0.6, 5.6);
            cairo_stroke(cr);
            cairo_move_to(cr, bx + c + 1, by + c);
            cairo_line_to(cr, bx + c + 11, by + c + 12);
            cairo_stroke(cr);
        } else { /* cross */
            cairo_set_source_rgba(cr, 0.85, 0.3, 0.3, 1.0);
            cairo_move_to(cr, bx + c - 9, by + c - 9);
            cairo_line_to(cr, bx + c + 9, by + c + 9);
            cairo_move_to(cr, bx + c + 9, by + c - 9);
            cairo_line_to(cr, bx + c - 9, by + c + 9);
            cairo_stroke(cr);
        }
    }
    cairo_destroy(cr);
    cairo_surface_destroy(surf);
}

static void edit_paint_bar(void)
{
    if (!g_edit_origin) {
        return;
    }
    for (int i = 0; i < g_edit_bar_n; i++) {
        edit_paint_one_bar(i);
    }
    XFlush(g_dpy);
}

static void edit_mode_teardown(void)
{
    if (!g_edit_active) {
        return;
    }
    g_edit_active = 0;
    g_edit_drag_widget = NULL;
    g_edit_drag_panel = NULL;
    g_edit_size_panel = NULL;
    g_edit_dragging = 0;
    g_edit_confirm_panel = NULL;
    if (g_edit_confirm_win != None) {
        XDestroyWindow(g_dpy, g_edit_confirm_win);
        g_edit_confirm_win = None;
    }
    edit_list_destroy();
    XUngrabPointer(g_dpy, CurrentTime);
    XUngrabKeyboard(g_dpy, CurrentTime);
    for (int i = 0; i < g_edit_bar_n; i++) {
        XDestroyWindow(g_dpy, g_edit_bar_win[i]);
        g_edit_bar_win[i] = None;
        g_edit_bar_output[i][0] = '\0';
        g_edit_bar_name[i][0] = '\0';
    }
    g_edit_bar_n = 0;
    for (int i = 0; i < MAX_PANELS; i++) {
        if (g_edit_handle_win[i] != None) {
            XDestroyWindow(g_dpy, g_edit_handle_win[i]);
            g_edit_handle_win[i] = None;
        }
        if (g_edit_close_win[i] != None) {
            XDestroyWindow(g_dpy, g_edit_close_win[i]);
            g_edit_close_win[i] = None;
        }
        if (g_edit_thick_win[i] != None) {
            XDestroyWindow(g_dpy, g_edit_thick_win[i]);
            g_edit_thick_win[i] = None;
        }
        if (g_edit_pct_win[i] != None) {
            XDestroyWindow(g_dpy, g_edit_pct_win[i]);
            g_edit_pct_win[i] = None;
        }
        if (g_edit_add_win[i] != None) {
            XDestroyWindow(g_dpy, g_edit_add_win[i]);
            g_edit_add_win[i] = None;
        }
        memset(g_edit_added[i], 0, sizeof(g_edit_added[i]));
        g_edit_removed[i] = 0;
        g_edit_created[i] = 0;
    }
    g_edit_origin = NULL;
    XFlush(g_dpy);
}

static void edit_create_handles(int i, Panel *p)
{
    g_edit_handle_win[i] = edit_create_window(p, 0, 0, EDIT_HANDLE_SIZE, EDIT_HANDLE_SIZE);
    g_edit_close_win[i] = edit_create_window(p, 0, 0, EDIT_HANDLE_SIZE, EDIT_HANDLE_SIZE);
    g_edit_thick_win[i] = edit_create_window(p, 0, 0, edit_size_btn_w(p, 0), EDIT_SIZE_H);
    g_edit_pct_win[i] = edit_create_window(p, 0, 0, edit_size_btn_w(p, 1), EDIT_SIZE_H);
    g_edit_add_win[i] = edit_create_window(p, 0, 0, EDIT_HANDLE_SIZE, EDIT_HANDLE_SIZE);
    edit_place_handle(p);
    edit_paint_handle(p, g_edit_handle_win[i]);
    edit_paint_close(p, g_edit_close_win[i]);
    edit_paint_add(p, g_edit_add_win[i]);
}

/* The bar's + button: an empty panel (alloc_panel defaults: pct=100,
 * thickness=32, mode=dock, central theme) on the first free edge of
 * the output whose bar copy was clicked -- born on that monitor, not
 * the origin's and not output=* (the no-RandR fallback copy keeps
 * the origin's output, "*" included). Named like kiconf's new-panel
 * default ("novo-painel", then -2, -3, ... without colliding). A side
 * edge births it rotated by the same rule a drag there would apply
 * from an unadjusted rotate= (right 90, left 270); entry_rotate stays
 * 0 so later drags keep following that rule instead of latching.
 * Memory-only until apply appends its PANEL line; cancel's reload
 * deactivates it with everything else. */
static void edit_add_panel(int bar)
{
    int edge = edit_free_edge(bar);
    if (edge < 0 || !g_edit_origin) {
        return;
    }
    char name[32];
    for (int n = 1;; n++) {
        if (n == 1) {
            snprintf(name, sizeof(name), "novo-painel");
        } else {
            snprintf(name, sizeof(name), "novo-painel-%d", n);
        }
        if (!find_panel(name)) {
            break;
        }
    }
    Panel *p = alloc_panel(name, g_edit_bar_output[bar]);
    if (!p) {
        return; /* MAX_PANELS reached; the + was dimmed for this too */
    }
    int idx = edit_panel_index(p);
    p->edge = (enum edge)edge;
    p->rotate = edge == EDGE_RIGHT ? 90 : edge == EDGE_LEFT ? 270 : 0;
    g_edit_created[idx] = 1;
    g_edit_removed[idx] = 0;
    g_edit_entry_rotate[idx] = 0;
    g_edit_entry_thickness[idx] = p->thickness_cfg;
    g_edit_entry_pct[idx] = p->pct;
    panel_activate(p);
    edit_create_handles(idx, p);
    p->dirty = 1;
    edit_paint_bar(); /* the + may have just taken the last free edge */
    XFlush(g_dpy);
}

void panel_edit_mode_enter(Panel *origin)
{
    if (g_edit_active || !origin) {
        return;
    }
    if (origin->mode == MODE_CONTAINER && origin->owner) {
        origin = origin->owner->panel;
    }
    panel_menu_close();
    tooltip_close();
    panel_container_close_all();
    g_edit_active = 1;
    g_edit_origin = origin;
    for (int i = 0; i < MAX_PANELS; i++) {
        Panel *p = &g_panels[i];
        g_edit_handle_win[i] = None;
        g_edit_close_win[i] = None;
        g_edit_thick_win[i] = None;
        g_edit_pct_win[i] = None;
        g_edit_add_win[i] = None;
        memset(g_edit_added[i], 0, sizeof(g_edit_added[i]));
        g_edit_removed[i] = 0;
        g_edit_created[i] = 0;
        g_edit_entry_rotate[i] = p->rotate;
        g_edit_entry_thickness[i] = p->thickness_cfg;
        g_edit_entry_pct[i] = p->pct;
        if (!p->in_use || p->mode == MODE_CONTAINER) {
            continue;
        }
        if (p->mode == MODE_AUTOHIDE) {
            panel_autohide_enter(p);
            p->ah_state = AH_SHOWN;
            p->ah_hide_deadline_ms = 0;
            if (!p->mapped) {
                XMapWindow(g_dpy, p->win);
                p->mapped = 1;
            }
            XMoveWindow(g_dpy, p->win, p->x, p->y);
        }
        edit_create_handles(i, p);
        p->dirty = 1;
    }
    /* One bar centered on every output, not just the origin's, so
     * apply/cancel/+ are reachable from whichever screen the user is
     * looking at. Each copy remembers its output: its + creates the
     * new panel there (stable edid id when there is one, like a
     * cross-monitor drag saves) and dims by that output's edges.
     * Mirrored outputs share a rectangle and get one bar between
     * them -- the first enumerated one's, whose output its + then
     * creates on. No RandR outputs at all (extension missing): fall
     * back to the origin panel's own rectangle and output, as
     * before. A hotplug mid-edit reloads every panel and tears edit mode down
     * with it (reload_all_panels), so the set never needs updating
     * while the mode is up. */
    int bw = edit_bar_w(), bh = edit_bar_h();
    g_edit_bar_n = 0;
    XisOutput outs[XIS_MAX_OUTPUTS];
    int n_outs = xis_list_outputs(g_dpy, outs, XIS_MAX_OUTPUTS, 0);
    struct { int x, y, w, h; } seen[XIS_MAX_OUTPUTS];
    int n_seen = 0;
    for (int i = 0; i < n_outs; i++) {
        int ox, oy, ow, oh;
        double hz;
        if (!resolve_output_geometry(outs[i].name, &ox, &oy, &ow, &oh, &hz)) {
            continue;
        }
        int dup = 0;
        for (int j = 0; j < n_seen; j++) {
            if (seen[j].x == ox && seen[j].y == oy && seen[j].w == ow && seen[j].h == oh) {
                dup = 1;
                break;
            }
        }
        if (dup) {
            continue;
        }
        seen[n_seen].x = ox;
        seen[n_seen].y = oy;
        seen[n_seen].w = ow;
        seen[n_seen].h = oh;
        n_seen++;
        snprintf(g_edit_bar_output[g_edit_bar_n], sizeof(g_edit_bar_output[0]), "%.63s",
                 outs[i].id[0] ? outs[i].id : outs[i].name);
        snprintf(g_edit_bar_name[g_edit_bar_n], sizeof(g_edit_bar_name[0]), "%.63s", outs[i].name);
        g_edit_bar_win[g_edit_bar_n++] =
            edit_create_window(origin, ox + (ow - bw) / 2, oy + (oh - bh) / 2, bw, bh);
    }
    if (g_edit_bar_n == 0) {
        snprintf(g_edit_bar_output[0], sizeof(g_edit_bar_output[0]), "%s", origin->output);
        if (!panel_resolve_output_name(origin->output, g_edit_bar_name[0],
                                       sizeof(g_edit_bar_name[0]))) {
            g_edit_bar_name[0][0] = '\0';
        }
        g_edit_bar_win[g_edit_bar_n++] = edit_create_window(
            origin, origin->out_x + (origin->out_w - bw) / 2,
            origin->out_y + (origin->out_h - bh) / 2, bw, bh);
    }
    edit_paint_bar();
    XFlush(g_dpy);
}

/* ---- config write-back ---- */

static const char *edit_edge_name(enum edge e)
{
    return e == EDGE_BOTTOM ? "bottom" : e == EDGE_LEFT ? "left" : e == EDGE_RIGHT ? "right" : "top";
}
static const char *edit_align_name(int a)
{
    return a == PANEL_ALIGN_START ? "start" : a == PANEL_ALIGN_END ? "end" : "center";
}

/* Replaces key=value's value in a config line, or appends it. Returns a
 * malloc'd line (no trailing newline). */
static char *edit_set_kv(const char *line, const char *key, const char *value)
{
    size_t keylen = strlen(key);
    const char *p = line;
    while (*p) {
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        const char *tok = p;
        int in_quotes = 0;
        while (*p && (in_quotes || (*p != ' ' && *p != '\t'))) {
            if (*p == '"') {
                in_quotes = !in_quotes;
            }
            p++;
        }
        if ((size_t)(p - tok) > keylen && tok[keylen] == '=' && strncmp(tok, key, keylen) == 0) {
            size_t pre = (size_t)(tok - line) + keylen + 1;
            size_t post = strlen(p);
            char *out = malloc(pre + strlen(value) + post + 1);
            if (!out) {
                return NULL;
            }
            memcpy(out, line, pre);
            strcpy(out + pre, value);
            strcat(out, p);
            return out;
        }
    }
    size_t len = strlen(line);
    char *out = malloc(len + keylen + strlen(value) + 3);
    if (!out) {
        return NULL;
    }
    snprintf(out, len + keylen + strlen(value) + 3, "%s %s=%s", line, key, value);
    return out;
}

/* Replaces the third whitespace field (PANEL <name> <output> ...) of a
 * config line, preserving everything else. Malloc'd, no newline. */
static char *edit_set_output_field(const char *line, const char *value)
{
    const char *p = line;
    for (int field = 0; field < 3; field++) {
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (!*p) {
            return NULL;
        }
        if (field == 2) {
            const char *end = p;
            while (*end && *end != ' ' && *end != '\t') {
                end++;
            }
            size_t pre = (size_t)(p - line);
            char *out = malloc(pre + strlen(value) + strlen(end) + 1);
            if (!out) {
                return NULL;
            }
            memcpy(out, line, pre);
            strcpy(out + pre, value);
            strcat(out, end);
            return out;
        }
        while (*p && *p != ' ' && *p != '\t') {
            p++;
        }
    }
    return NULL;
}

/* First three whitespace fields of a line, copied out. Returns count. */
static int edit_line_fields(const char *line, char f0[32], char f1[64], char f2[64], char f3[64])
{
    char buf[LINE_MAX_LEN];
    snprintf(buf, sizeof(buf), "%s", line);
    char *save = NULL;
    char *toks[4] = {f0, f1, f2, f3};
    size_t sizes[4] = {32, 64, 64, 64};
    int n = 0;
    for (char *tok = strtok_r(buf, " \t\r\n", &save); tok && n < 4; tok = strtok_r(NULL, " \t\r\n", &save)) {
        snprintf(toks[n], sizes[n], "%s", tok);
        n++;
    }
    return n;
}

/* Inserts `line` (taken over; NULL makes a placeholder the caller
 * fills or marks dropped) at position pos of the lines/drop pair,
 * growing both together -- cap is their shared capacity. 0 on OOM,
 * arrays untouched then. */
static int edit_lines_insert(char ***lines_p, char **drop_p, int *n_p, int *cap_p, int pos, char *line)
{
    if (pos < 0 || pos > *n_p) {
        return 0;
    }
    if (*n_p >= *cap_p) {
        int cap = *cap_p ? *cap_p * 2 : 128;
        char **grown = realloc(*lines_p, (size_t)cap * sizeof(char *));
        if (!grown) {
            return 0;
        }
        *lines_p = grown;
        char *grown_drop = realloc(*drop_p, (size_t)cap);
        if (!grown_drop) {
            return 0; /* lines grew, cap not yet: harmless slack */
        }
        memset(grown_drop + *n_p, 0, (size_t)(cap - *n_p));
        *drop_p = grown_drop;
        *cap_p = cap;
    }
    memmove(&(*lines_p)[pos + 1], &(*lines_p)[pos], (size_t)(*n_p - pos) * sizeof(char *));
    memmove(&(*drop_p)[pos + 1], &(*drop_p)[pos], (size_t)(*n_p - pos));
    (*lines_p)[pos] = line;
    (*drop_p)[pos] = 0;
    (*n_p)++;
    return 1;
}

/* The WIDGET line for a widget born in edit mode, malloc'd. */
static char *edit_new_widget_line(Panel *p, PanelWidget *w)
{
    char buf[LINE_MAX_LEN];
    if (w->config_kv[0]) {
        snprintf(buf, sizeof(buf), "WIDGET\t%s\t%d\t%s\t%s\n", p->name, w->order, w->ops->type_name,
                 w->config_kv);
    } else {
        snprintf(buf, sizeof(buf), "WIDGET\t%s\t%d\t%s\n", p->name, w->order, w->ops->type_name);
    }
    return strdup(buf);
}

/* Writes widget order + panel edge/align back, preserving every other
 * line byte for byte. A panel's WIDGET lines are permuted among their
 * own line positions, matched to in-memory widgets by the same
 * (panel, order, type) triple config_widget_set_key() uses; if the
 * counts or identities don't line up (a widget type this build dropped
 * at load, say), that panel's widget lines are left untouched rather
 * than guessed at. 1 on success. */
static int edit_save_config(void)
{
    FILE *in = xis_fopen_read(g_configpath, xis_check_usable);
    if (!in) {
        return 0;
    }
    char **lines = NULL;
    int n_lines = 0, cap = 0;
    char buf[LINE_MAX_LEN];
    while (fgets(buf, sizeof(buf), in)) {
        if (n_lines >= cap) {
            cap = cap ? cap * 2 : 128;
            char **grown = realloc(lines, (size_t)cap * sizeof(char *));
            if (!grown) {
                for (int li = 0; li < n_lines; li++) {
                    free(lines[li]);
                }
                free(lines);
                fclose(in);
                return 0;
            }
            lines = grown;
        }
        lines[n_lines] = strdup(buf);
        if (!lines[n_lines]) {
            for (int li = 0; li < n_lines; li++) {
                free(lines[li]);
            }
            free(lines);
            fclose(in);
            return 0;
        }
        n_lines++;
    }
    fclose(in);

    /* Panels marked removed in edit mode: their whole block (PANEL +
     * WIDGET + THEME lines naming them, plus the blocks of containers
     * they own) is dropped. A name that doesn't match exactly one
     * PANEL line is left untouched and warned about, same spirit as
     * the widget-order mismatch below. */
    char *drop = calloc((size_t)(cap > 0 ? cap : 1), 1);
    if (!drop) {
        for (int li = 0; li < n_lines; li++) {
            free(lines[li]);
        }
        free(lines);
        return 0;
    }
    for (int i = 0; i < MAX_PANELS; i++) {
        Panel *p = &g_panels[i];
        if (!p->in_use || !g_edit_removed[i] || g_edit_created[i]) {
            continue; /* created-then-removed: never reached the file */
        }
        /* p itself, then every container it owns. */
        for (int pass = -1; pass < MAX_PANELS; pass++) {
            Panel *q = pass < 0 ? p : &g_panels[pass];
            if (pass >= 0 && (!q->in_use || q->mode != MODE_CONTAINER || !q->owner ||
                              q->owner->panel != p)) {
                continue;
            }
            int n_panel_lines = 0;
            for (int li = 0; li < n_lines; li++) {
                char f0[32], f1[64], f2[64], f3[64];
                if (edit_line_fields(lines[li], f0, f1, f2, f3) >= 2 && strcmp(f0, "PANEL") == 0 &&
                    strcmp(f1, q->name) == 0) {
                    n_panel_lines++;
                }
            }
            if (n_panel_lines != 1) {
                fprintf(stderr,
                        "xispanel: edit mode: panel '%s' matches %d PANEL lines; leaving it in %s\n",
                        q->name, n_panel_lines, g_configpath);
                continue;
            }
            for (int li = 0; li < n_lines; li++) {
                char f0[32], f1[64], f2[64], f3[64];
                if (edit_line_fields(lines[li], f0, f1, f2, f3) >= 2 && strcmp(f1, q->name) == 0 &&
                    (strcmp(f0, "PANEL") == 0 || strcmp(f0, "WIDGET") == 0 || strcmp(f0, "THEME") == 0)) {
                    drop[li] = 1;
                }
            }
        }
    }

    for (int i = 0; i < MAX_PANELS; i++) {
        Panel *p = &g_panels[i];
        if (!p->in_use || p->mode == MODE_CONTAINER || g_edit_removed[i] || g_edit_created[i]) {
            continue; /* created panels are appended below, not edited in place */
        }
        /* PANEL line: output field + edge=/align= */
        for (int li = 0; li < n_lines; li++) {
            char f0[32], f1[64], f2[64], f3[64];
            if (edit_line_fields(lines[li], f0, f1, f2, f3) >= 2 && strcmp(f0, "PANEL") == 0 &&
                strcmp(f1, p->name) == 0) {
                char *stripped = strdup(lines[li]);
                if (!stripped) {
                    break;
                }
                size_t len = strlen(stripped);
                while (len > 0 && (stripped[len - 1] == '\n' || stripped[len - 1] == '\r')) {
                    stripped[--len] = 0;
                }
                /* output=* panels keep their Screen-wide field as-is. */
                char *o = strcmp(p->output, "*") == 0 ? strdup(stripped)
                                                       : edit_set_output_field(stripped, p->output);
                char *a = o ? edit_set_kv(o, "edge", edit_edge_name(p->edge)) : NULL;
                char *b = a ? edit_set_kv(a, "align", edit_align_name(p->align)) : NULL;
                /* rotate= only when the drag actually changed it from
                 * the saved value edit mode was entered with: an
                 * untouched panel (or one dragged back to its saved
                 * rotation) keeps its line exactly as it was, key or
                 * no key. A changed one gets the key written/added. */
                if (b && p->rotate != g_edit_entry_rotate[i]) {
                    char rbuf[8];
                    snprintf(rbuf, sizeof(rbuf), "%d", p->rotate);
                    char *c = edit_set_kv(b, "rotate", rbuf);
                    free(b);
                    b = c;
                }
                /* thickness=/pct= likewise: only when a size drag
                 * changed them from the saved entry values. */
                if (b && p->thickness_cfg != g_edit_entry_thickness[i]) {
                    char rbuf[8];
                    snprintf(rbuf, sizeof(rbuf), "%d", p->thickness_cfg);
                    char *c = edit_set_kv(b, "thickness", rbuf);
                    free(b);
                    b = c;
                }
                if (b && p->pct != g_edit_entry_pct[i]) {
                    char rbuf[8];
                    snprintf(rbuf, sizeof(rbuf), "%d", p->pct);
                    char *c = edit_set_kv(b, "pct", rbuf);
                    free(b);
                    b = c;
                }
                if (b) {
                    free(lines[li]);
                    lines[li] = malloc(strlen(b) + 2);
                    if (lines[li]) {
                        sprintf(lines[li], "%s\n", b);
                    }
                }
                free(stripped);
                free(o);
                free(a);
                free(b);
                break;
            }
        }
        /* WIDGET lines: the panel's final display order, written into
         * its existing line positions plus, for widgets born in edit
         * mode, fresh lines inserted right after its last WIDGET line
         * (or after its PANEL line when it had none). Existing widgets
         * keep their original line text, matched by (panel, order,
         * type); if those don't line up (a widget type this build
         * dropped at load, say), order is left unsaved as before, but
         * the new widgets' lines are still appended after the block
         * rather than lost. */
        int pos[MAX_WIDGETS], n_pos = 0, panel_pos = -1;
        for (int li = 0; li < n_lines; li++) {
            char f0[32], f1[64], f2[64], f3[64];
            int nf = edit_line_fields(lines[li], f0, f1, f2, f3);
            if (nf >= 2 && strcmp(f0, "PANEL") == 0 && strcmp(f1, p->name) == 0) {
                panel_pos = li;
            }
            if (nf >= 4 && n_pos < MAX_WIDGETS && strcmp(f0, "WIDGET") == 0 &&
                strcmp(f1, p->name) == 0) {
                pos[n_pos++] = li;
            }
        }
        int n_added = 0;
        for (int wi = 0; wi < p->n_widgets; wi++) {
            if (g_edit_added[i][wi]) {
                n_added++;
            }
        }
        char *seq[MAX_WIDGETS] = {0};
        int used[MAX_WIDGETS] = {0};
        int ok = n_pos == p->n_widgets - n_added;
        for (int wi = 0; wi < p->n_widgets && ok; wi++) {
            int slot = p->widget_order[wi];
            PanelWidget *w = &p->widgets[slot];
            if (g_edit_added[i][slot]) {
                seq[wi] = edit_new_widget_line(p, w);
                ok = seq[wi] != NULL;
                continue;
            }
            for (int k = 0; k < n_pos; k++) {
                if (!used[k] && widget_line_matches(lines[pos[k]], p->name, w->order, w->ops->type_name)) {
                    used[k] = 1;
                    seq[wi] = lines[pos[k]];
                    break;
                }
            }
            ok = seq[wi] != NULL;
        }
        if (!ok) {
            for (int wi = 0; wi < p->n_widgets; wi++) {
                if (g_edit_added[i][p->widget_order[wi]]) {
                    free(seq[wi]);
                }
            }
            if (n_pos > 0 || n_added > 0) {
                fprintf(stderr,
                        "xispanel: edit mode: panel '%s' has %d WIDGET lines but %d pre-existing "
                        "widgets loaded; leaving its widget order unsaved\n",
                        p->name, n_pos, p->n_widgets - n_added);
            }
            /* Still append the new widgets after the block. */
            int insert_at = n_pos > 0 ? pos[n_pos - 1] + 1 : panel_pos + 1;
            if (insert_at > 0) {
                for (int wi = 0; wi < p->n_widgets; wi++) {
                    int slot = p->widget_order[wi];
                    if (!g_edit_added[i][slot]) {
                        continue;
                    }
                    char *line = edit_new_widget_line(p, &p->widgets[slot]);
                    if (!line || !edit_lines_insert(&lines, &drop, &n_lines, &cap, insert_at, line)) {
                        free(line);
                        break;
                    }
                    insert_at++;
                }
            }
            continue;
        }
        int insert_at = n_pos > 0 ? pos[n_pos - 1] + 1 : panel_pos + 1;
        int inserted = 0;
        if (insert_at > 0) {
            for (int k = 0; k < n_added; k++) {
                if (!edit_lines_insert(&lines, &drop, &n_lines, &cap, insert_at + k, NULL)) {
                    break;
                }
                inserted++;
            }
        }
        if (inserted != n_added) {
            /* OOM or no PANEL line to anchor to: leave the file's
             * existing lines exactly as they were; placeholders
             * inserted so far are marked dropped. */
            for (int k = 0; k < inserted; k++) {
                drop[insert_at + k] = 1;
            }
            for (int wi = 0; wi < p->n_widgets; wi++) {
                if (g_edit_added[i][p->widget_order[wi]]) {
                    free(seq[wi]);
                }
            }
            fprintf(stderr, "xispanel: edit mode: could not save new widgets of panel '%s'\n", p->name);
            continue;
        }
        /* Positions in file order: the old ones, then the inserted. */
        int all_pos[MAX_WIDGETS], n_all = 0;
        for (int k = 0; k < n_pos; k++) {
            all_pos[n_all++] = pos[k];
        }
        for (int k = 0; k < n_added; k++) {
            all_pos[n_all++] = insert_at + k;
        }
        for (int wi = 0; wi < n_all; wi++) {
            lines[all_pos[wi]] = seq[wi];
        }
    }

    /* Panels born in edit mode (+ button): append one PANEL line
     * each, followed by WIDGET lines for whatever was added to it
     * from the per-panel + list, in display order. Current
     * edge/align/pct/thickness as dragged/resized; rotate= only when
     * nonzero, like an untouched saved panel keeps no key. */
    for (int i = 0; i < MAX_PANELS; i++) {
        Panel *p = &g_panels[i];
        if (!p->in_use || !g_edit_created[i] || g_edit_removed[i]) {
            continue;
        }
        char line[256];
        if (p->rotate != 0) {
            snprintf(line, sizeof(line),
                     "PANEL\t%s\t%s\tedge=%s\talign=%s\tpct=%d\tthickness=%d\tmode=dock\trotate=%d\n",
                     p->name, p->output, edit_edge_name(p->edge), edit_align_name(p->align), p->pct,
                     p->thickness_cfg, p->rotate);
        } else {
            snprintf(line, sizeof(line), "PANEL\t%s\t%s\tedge=%s\talign=%s\tpct=%d\tthickness=%d\tmode=dock\n",
                     p->name, p->output, edit_edge_name(p->edge), edit_align_name(p->align), p->pct,
                     p->thickness_cfg);
        }
        char *dup = strdup(line);
        if (!dup || !edit_lines_insert(&lines, &drop, &n_lines, &cap, n_lines, dup)) {
            free(dup);
            for (int li = 0; li < n_lines; li++) {
                free(lines[li]);
            }
            free(lines);
            free(drop);
            return 0;
        }
        for (int wi = 0; wi < p->n_widgets; wi++) {
            char *wline = edit_new_widget_line(p, &p->widgets[p->widget_order[wi]]);
            if (!wline || !edit_lines_insert(&lines, &drop, &n_lines, &cap, n_lines, wline)) {
                free(wline);
                for (int li = 0; li < n_lines; li++) {
                    free(lines[li]);
                }
                free(lines);
                free(drop);
                return 0;
            }
        }
    }

    char tmppath[PATH_MAX + 8];
    snprintf(tmppath, sizeof(tmppath), "%s.tmp", g_configpath);
    FILE *out = xis_write_open(tmppath, g_configpath);
    int ok = out != NULL;
    if (ok) {
        int wrote = 0;
        for (int li = 0; li < n_lines; li++) {
            if (!drop[li] && lines[li]) {
                fputs(lines[li], out);
                wrote = 1;
            }
        }
        if (!wrote) {
            /* Every panel removed: a lone comment keeps the file a
             * valid, loadable config (zero panels) instead of an
             * empty file the safe-write check would refuse. */
            fputs("# xispanel: no panels\n", out);
        }
        ok = xis_write_commit(out, tmppath, g_configpath, xis_check_lines) == 0;
        if (!ok) {
            remove(tmppath);
        }
    }
    for (int li = 0; li < n_lines; li++) {
        free(lines[li]);
    }
    free(lines);
    free(drop);
    return ok;
}


/* ---- remove-panel confirmation ---- */

#define EDIT_CONFIRM_PAD 16
#define EDIT_CONFIRM_BTN_W 110
#define EDIT_CONFIRM_BTN_H 34
#define EDIT_CONFIRM_FONT 14.0

static void edit_confirm_texts(Panel *p, char *title, size_t tsz, const char **warn)
{
    snprintf(title, tsz, _("Remover o painel '%s'?"), p->name);
    *warn = _("Os widgets dele tamb\xc3\xa9m ser\xc3\xa3o apagados.");
}

static void edit_paint_confirm(void)
{
    Panel *p = g_edit_confirm_panel;
    if (!p || g_edit_confirm_win == None) {
        return;
    }
    int w = g_edit_confirm_w, h = g_edit_confirm_h;
    edit_paint_bg(p, g_edit_confirm_win, w, h);
    cairo_surface_t *surf = cairo_xlib_surface_create(g_dpy, g_edit_confirm_win, p->visual, w, h);
    cairo_t *cr = cairo_create(surf);
    char title[128];
    const char *warn;
    edit_confirm_texts(p, title, sizeof(title), &warn);
    double tw, th;
    cairo_set_source_rgba(cr, p->fg_r, p->fg_g, p->fg_b, 1.0);
    pango_text_extents_panel(cr, title, EDIT_CONFIRM_FONT, 0, &tw, &th, p);
    pango_show_text_boxed(cr, (w - tw) / 2.0, EDIT_CONFIRM_PAD, 22, 0, EDIT_CONFIRM_FONT, title, NULL, p);
    pango_text_extents_panel(cr, warn, EDIT_CONFIRM_FONT, 0, &tw, &th, p);
    pango_show_text_boxed(cr, (w - tw) / 2.0, EDIT_CONFIRM_PAD + 24, 22, 0, EDIT_CONFIRM_FONT, warn, NULL, p);
    const char *labels[2] = {_("Remover"), _("Cancelar")};
    for (int i = 0; i < 2; i++) {
        double bx = w / 2.0 + (i == 0 ? -EDIT_CONFIRM_BTN_W - 6 : 6);
        double by = h - EDIT_CONFIRM_PAD - EDIT_CONFIRM_BTN_H;
        cairo_set_source_rgba(cr, p->fg_r, p->fg_g, p->fg_b, 0.35);
        cairo_set_line_width(cr, 1.5);
        cairo_rectangle(cr, bx + 0.75, by + 0.75, EDIT_CONFIRM_BTN_W - 1.5, EDIT_CONFIRM_BTN_H - 1.5);
        cairo_stroke(cr);
        if (i == 0) {
            cairo_set_source_rgba(cr, 0.85, 0.3, 0.3, 1.0);
        } else {
            cairo_set_source_rgba(cr, p->fg_r, p->fg_g, p->fg_b, 1.0);
        }
        pango_text_extents_panel(cr, labels[i], EDIT_CONFIRM_FONT, 0, &tw, &th, p);
        pango_show_text_boxed(cr, bx + (EDIT_CONFIRM_BTN_W - tw) / 2.0, by, EDIT_CONFIRM_BTN_H, 0,
                              EDIT_CONFIRM_FONT, labels[i], NULL, p);
    }
    cairo_destroy(cr);
    cairo_surface_destroy(surf);
    XFlush(g_dpy);
}

static void edit_confirm_close(void)
{
    if (g_edit_confirm_win != None) {
        XDestroyWindow(g_dpy, g_edit_confirm_win);
        g_edit_confirm_win = None;
    }
    g_edit_confirm_panel = NULL;
    edit_ungrab();
    XFlush(g_dpy);
}

/* Marks p removed in memory only: window, sensor, handle and X hide
 * now (strut zeroed so the workarea frees up), but the config block is
 * only deleted by edit_save_config() on apply -- cancel reloads the
 * untouched config and the panel is back. Containers owned by p hide
 * with it and their blocks go too. */
static void edit_mark_removed(Panel *p)
{
    int idx = edit_panel_index(p);
    if (idx < 0 || g_edit_removed[idx]) {
        return;
    }
    g_edit_removed[idx] = 1;
    if (p->win != None) {
        long zero[12] = {0};
        XChangeProperty(g_dpy, p->win, g_atom_wm_strut_partial, XA_CARDINAL, 32, PropModeReplace,
                        (unsigned char *)zero, 12);
        XChangeProperty(g_dpy, p->win, g_atom_wm_strut, XA_CARDINAL, 32, PropModeReplace,
                        (unsigned char *)zero, 4);
        XUnmapWindow(g_dpy, p->win);
    }
    if (p->sensor_win != None) {
        XUnmapWindow(g_dpy, p->sensor_win);
    }
    if (p->edge_win != None) {
        XUnmapWindow(g_dpy, p->edge_win);
    }
    p->mapped = 0;
    if (g_edit_handle_win[idx] != None) {
        XUnmapWindow(g_dpy, g_edit_handle_win[idx]);
    }
    if (g_edit_close_win[idx] != None) {
        XUnmapWindow(g_dpy, g_edit_close_win[idx]);
    }
    if (g_edit_thick_win[idx] != None) {
        XUnmapWindow(g_dpy, g_edit_thick_win[idx]);
    }
    if (g_edit_pct_win[idx] != None) {
        XUnmapWindow(g_dpy, g_edit_pct_win[idx]);
    }
    if (g_edit_add_win[idx] != None) {
        XUnmapWindow(g_dpy, g_edit_add_win[idx]);
    }
    if (g_edit_list_panel == p) {
        edit_list_close();
    }
    for (int i = 0; i < MAX_PANELS; i++) {
        Panel *q = &g_panels[i];
        if (q->in_use && q->mode == MODE_CONTAINER && q->owner && q->owner->panel == p && q->win != None) {
            XUnmapWindow(g_dpy, q->win);
            q->mapped = 0;
            q->open = 0;
        }
    }
    edit_paint_bar(); /* a freed edge may light the + back up */
    XFlush(g_dpy);
}

static void edit_confirm_open(Panel *p)
{
    if (g_edit_confirm_win != None) {
        return;
    }
    char title[128];
    const char *warn;
    edit_confirm_texts(p, title, sizeof(title), &warn);
    /* Measure on a scratch image surface before sizing the window. */
    cairo_surface_t *scratch = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
    cairo_t *cr = cairo_create(scratch);
    double tw1, tw2, th;
    pango_text_extents_panel(cr, title, EDIT_CONFIRM_FONT, 0, &tw1, &th, p);
    pango_text_extents_panel(cr, warn, EDIT_CONFIRM_FONT, 0, &tw2, &th, p);
    cairo_destroy(cr);
    cairo_surface_destroy(scratch);
    double need = tw1 > tw2 ? tw1 : tw2;
    int w = (int)need + EDIT_CONFIRM_PAD * 2;
    int min_w = EDIT_CONFIRM_BTN_W * 2 + 12 + EDIT_CONFIRM_PAD * 2;
    if (w < min_w) {
        w = min_w;
    }
    int h = EDIT_CONFIRM_PAD * 2 + 24 + 22 + 14 + EDIT_CONFIRM_BTN_H;
    g_edit_confirm_panel = p;
    g_edit_confirm_w = w;
    g_edit_confirm_h = h;
    int x = p->out_x + (p->out_w - w) / 2;
    int y = p->out_y + (p->out_h - h) / 2;
    g_edit_confirm_win = edit_create_window(p, x, y, w, h);
    edit_paint_confirm();
    edit_grab(g_edit_confirm_win);
}

static void edit_apply(void)
{
    if (!edit_save_config()) {
        fprintf(stderr, "xispanel: edit mode: could not save %s; staying in edit mode\n", g_configpath);
        return;
    }
    edit_mode_teardown();
    reload_all_panels();
}

static void edit_cancel(void)
{
    edit_mode_teardown();
    reload_all_panels();
}

/* ---- drags ---- */

static void edit_grab(Window win)
{
    XGrabPointer(g_dpy, win, False, ButtonPressMask | ButtonReleaseMask | PointerMotionMask, GrabModeAsync,
                 GrabModeAsync, None, None, CurrentTime);
    XGrabKeyboard(g_dpy, win, False, GrabModeAsync, GrabModeAsync, CurrentTime);
}

static void edit_ungrab(void)
{
    XUngrabPointer(g_dpy, CurrentTime);
    XUngrabKeyboard(g_dpy, CurrentTime);
}

/* Reorders p's widget_order so the dragged widget sits where the
 * pointer's axis position says, by neighbor centers. Works in visual
 * order, then maps back through RTL mirroring. */
static void edit_widget_drag_motion(Panel *p, int axis_pos)
{
    int horiz = (p->edge == EDGE_TOP || p->edge == EDGE_BOTTOM);
    (void)horiz;
    int seq[MAX_WIDGETS];
    int n = p->n_widgets;
    for (int i = 0; i < n; i++) {
        seq[i] = p->widget_order[i];
    }
    if (xis_direction_is_rtl()) {
        for (int i = 0; i < n / 2; i++) {
            int t = seq[i];
            seq[i] = seq[n - 1 - i];
            seq[n - 1 - i] = t;
        }
    }
    int cur = -1;
    for (int i = 0; i < n; i++) {
        if (&p->widgets[seq[i]] == g_edit_drag_widget) {
            cur = i;
            break;
        }
    }
    if (cur < 0) {
        return;
    }
    int target = cur;
    while (target + 1 < n) {
        PanelWidget *next = &p->widgets[seq[target + 1]];
        if (axis_pos > next->x + next->len / 2) {
            target++;
        } else {
            break;
        }
    }
    while (target > 0) {
        PanelWidget *prev = &p->widgets[seq[target - 1]];
        if (axis_pos < prev->x + prev->len / 2) {
            target--;
        } else {
            break;
        }
    }
    if (target == cur) {
        return;
    }
    int moved = seq[cur];
    if (target > cur) {
        memmove(&seq[cur], &seq[cur + 1], (size_t)(target - cur) * sizeof(int));
    } else {
        memmove(&seq[target + 1], &seq[target], (size_t)(cur - target) * sizeof(int));
    }
    seq[target] = moved;
    if (xis_direction_is_rtl()) {
        for (int i = 0; i < n / 2; i++) {
            int t = seq[i];
            seq[i] = seq[n - 1 - i];
            seq[n - 1 - i] = t;
        }
    }
    memcpy(p->widget_order, seq, (size_t)n * sizeof(int));
    panel_layout(p);
    p->dirty = 1;
}

/* Rotation a panel takes when dragged to edge e, from the rotate=
 * saved when edit mode was entered (not the in-drag value, so
 * successive drags in one session don't latch): top/bottom always
 * 0; a side edge takes 90 (right) / 270 (left) only when the user
 * had not already adjusted it (saved 0/180) -- a saved 90/270 is
 * kept on either side, never flipped. */
static int edit_rotate_for_edge(int entry_rotate, enum edge e)
{
    if (e == EDGE_TOP || e == EDGE_BOTTOM) {
        return 0;
    }
    if (entry_rotate == 90 || entry_rotate == 270) {
        return entry_rotate;
    }
    return e == EDGE_RIGHT ? 90 : 270;
}

/* Panel follows the pointer to the nearest edge; align comes from
 * which third of that edge the pointer is in. A panel with a specific
 * output snaps to the edges of every connected monitor and crosses
 * over (output changes in memory, saved on apply); an output=* panel
 * only ever snaps to the whole Screen's four edges and never gains a
 * specific output. */
static void edit_panel_drag_motion(Panel *p, int root_x, int root_y)
{
    /* Candidate rectangles: every monitor, or just the Screen. */
    struct { char id[64]; char name[64]; int x, y, w, h; } cands[XIS_MAX_OUTPUTS];
    int n_cands = 0;
    if (strcmp(p->output, "*") == 0) {
        cands[0].id[0] = cands[0].name[0] = '\0';
        cands[0].x = 0;
        cands[0].y = 0;
        cands[0].w = DisplayWidth(g_dpy, g_screen);
        cands[0].h = DisplayHeight(g_dpy, g_screen);
        n_cands = 1;
    } else {
        XisOutput outs[XIS_MAX_OUTPUTS];
        int n = xis_list_outputs(g_dpy, outs, XIS_MAX_OUTPUTS, 0);
        for (int i = 0; i < n; i++) {
            double hz;
            if (!resolve_output_geometry(outs[i].name, &cands[n_cands].x, &cands[n_cands].y,
                                         &cands[n_cands].w, &cands[n_cands].h, &hz)) {
                continue;
            }
            /* Save the stable EDID id when there is one, like kiconf. */
            snprintf(cands[n_cands].id, sizeof(cands[n_cands].id), "%.63s",
                     outs[i].id[0] ? outs[i].id : outs[i].name);
            snprintf(cands[n_cands].name, sizeof(cands[n_cands].name), "%.63s", outs[i].name);
            n_cands++;
        }
        if (n_cands == 0) {
            return; /* every output vanished mid-drag: stay put */
        }
    }

    int best = 0, best_dist = 0;
    enum edge e = EDGE_TOP;
    for (int i = 0; i < n_cands; i++) {
        int d[4] = {root_y - cands[i].y, cands[i].y + cands[i].h - root_y,
                    root_x - cands[i].x, cands[i].x + cands[i].w - root_x};
        /* Distance to the edge segment, not just its line: a monitor
         * the pointer is nowhere near must not win on one axis. */
        int dx = root_x < cands[i].x ? cands[i].x - root_x
                 : root_x > cands[i].x + cands[i].w ? root_x - (cands[i].x + cands[i].w) : 0;
        int dy = root_y < cands[i].y ? cands[i].y - root_y
                 : root_y > cands[i].y + cands[i].h ? root_y - (cands[i].y + cands[i].h) : 0;
        for (int k = 0; k < 4; k++) {
            /* d[k] is signed (negative past the edge): distance is its
             * magnitude, else the farthest edge of the whole Screen
             * always wins. */
            int dist = (d[k] < 0 ? -d[k] : d[k]) + dx + dy;
            if (i == 0 && k == 0) {
                best_dist = dist;
            } else if (dist < best_dist) {
                best_dist = dist;
                best = i;
                e = k == 0 ? EDGE_TOP : k == 1 ? EDGE_BOTTOM : k == 2 ? EDGE_LEFT : EDGE_RIGHT;
            }
        }
    }
    double frac;
    if (e == EDGE_TOP || e == EDGE_BOTTOM) {
        frac = cands[best].w > 0 ? (double)(root_x - cands[best].x) / cands[best].w : 0.5;
    } else {
        frac = cands[best].h > 0 ? (double)(root_y - cands[best].y) / cands[best].h : 0.5;
    }
    int align = frac < 1.0 / 3 ? PANEL_ALIGN_START : frac > 2.0 / 3 ? PANEL_ALIGN_END : PANEL_ALIGN_CENTER;

    /* Same monitor as now (by resolved name)? Keep the saved spelling
     * (plain name vs edid: id) untouched. */
    char cur_name[64] = "";
    int same_output = cands[best].name[0] == '\0' ||
                      (panel_resolve_output_name(p->output, cur_name, sizeof(cur_name)) &&
                       strcmp(cur_name, cands[best].name) == 0);
    int rotate = edit_rotate_for_edge(g_edit_entry_rotate[edit_panel_index(p)], e);
    if (e == p->edge && align == p->align && same_output && rotate == p->rotate) {
        return;
    }
    if (!same_output) {
        snprintf(p->output, sizeof(p->output), "%s", cands[best].id);
    }
    p->edge = e;
    p->align = align;
    p->rotate = rotate;
    panel_refloat(p);
    edit_place_handle(p);
    edit_paint_handle(p, g_edit_handle_win[edit_panel_index(p)]);
    edit_paint_bar(); /* edge occupancy changed: per-copy + dimming follows */
}

/* Size-button drag: absolute from the press point, so the button
 * following the panel (it is re-placed after every refloat) never
 * feeds back into the value. Thickness grows toward the screen
 * center; pct grows along the axis, snapped to whole percent, with
 * align=center compensated x2 so the final end -- where the button
 * sits -- tracks the pointer instead of moving at half speed. */
static void edit_size_drag_motion(Panel *p, int root_x, int root_y)
{
    int dx = root_x - g_edit_press_root_x;
    int dy = root_y - g_edit_press_root_y;
    int horiz = (p->edge == EDGE_TOP || p->edge == EDGE_BOTTOM);
    if (!g_edit_size_is_pct) {
        int delta = p->edge == EDGE_TOP ? dy : p->edge == EDGE_BOTTOM ? -dy
                    : p->edge == EDGE_LEFT ? dx : -dx;
        int v = g_edit_saved_thickness + delta;
        if (v < 4) {
            v = 4; /* kiconf's thickness range: 4-500 */
        }
        if (v > 500) {
            v = 500;
        }
        if (v == p->thickness_cfg) {
            return;
        }
        p->thickness_cfg = v;
    } else {
        int delta = horiz ? dx : dy;
        if (p->align == PANEL_ALIGN_CENTER) {
            delta *= 2;
        }
        int edge_len = panel_edge_len(p);
        if (edge_len <= 0) {
            return;
        }
        int v = g_edit_saved_pct + (int)lround((double)delta * 100.0 / edge_len);
        if (v < 1) {
            v = 1; /* kiconf's pct range: 1-100 */
        }
        if (v > 100) {
            v = 100;
        }
        if (v == p->pct) {
            return;
        }
        p->pct = v;
    }
    panel_refloat(p);
    edit_place_handle(p);
}

/* Returns 1 when the event was edit mode's. Called from the main loop
 * before widget dispatch, so widgets never see clicks while editing. */
static int edit_handle_event(const XEvent *ev)
{
    if (!g_edit_active) {
        return 0;
    }
    if (ev->type == Expose) {
        if (edit_is_bar_window(ev->xexpose.window)) {
            edit_paint_bar();
            return 1;
        }
        if (ev->xexpose.window == g_edit_confirm_win) {
            edit_paint_confirm();
            return 1;
        }
        if (g_edit_list_win != None && ev->xexpose.window == g_edit_list_win) {
            edit_list_present(); /* the frame is already drawn; just blit */
            return 1;
        }
        for (int i = 0; i < MAX_PANELS; i++) {
            if (ev->xexpose.window == g_edit_handle_win[i] && g_panels[i].in_use) {
                edit_paint_handle(&g_panels[i], g_edit_handle_win[i]);
                return 1;
            }
            if (ev->xexpose.window == g_edit_close_win[i] && g_panels[i].in_use) {
                edit_paint_close(&g_panels[i], g_edit_close_win[i]);
                return 1;
            }
            if (ev->xexpose.window == g_edit_thick_win[i] && g_panels[i].in_use) {
                edit_paint_size(&g_panels[i], g_edit_thick_win[i], 0);
                return 1;
            }
            if (ev->xexpose.window == g_edit_pct_win[i] && g_panels[i].in_use) {
                edit_paint_size(&g_panels[i], g_edit_pct_win[i], 1);
                return 1;
            }
            if (ev->xexpose.window == g_edit_add_win[i] && g_panels[i].in_use) {
                edit_paint_add(&g_panels[i], g_edit_add_win[i]);
                return 1;
            }
        }
        return 0;
    }
    if (ev->type == KeyPress && g_edit_list_win != None) {
        XKeyEvent key = ev->xkey;
        if (XLookupKeysym(&key, 0) == XK_Escape) {
            edit_list_close();
        }
        return 1;
    }
    if (ev->type == MotionNotify && g_edit_list_win != None) {
        int hover = edit_list_item_at(ev->xmotion.x, ev->xmotion.y);
        if (hover != g_edit_list_hover) {
            g_edit_list_hover = hover;
            edit_paint_list();
        }
        return 1;
    }
    if (ev->type == ButtonPress && g_edit_list_win != None) {
        /* Pointer is grabbed to the list: an item click adds that
         * widget and keeps the list open for another (closing when
         * the panel fills); the wheel scrolls a list too tall for
         * the output; any other click closes it. */
        if (ev->xbutton.button == Button4 || ev->xbutton.button == Button5) {
            edit_list_wheel((int)ev->xbutton.button);
            return 1;
        }
        int item = ev->xbutton.button == Button1 ? edit_list_item_at(ev->xbutton.x, ev->xbutton.y) : -1;
        if (item >= 0 && g_edit_list_panel) {
            Panel *p = g_edit_list_panel;
            edit_add_widget(p, &g_edit_list_entries[item]);
            if (p->n_widgets >= MAX_WIDGETS) {
                edit_list_close();
            } else {
                edit_paint_list();
            }
        } else {
            edit_list_close();
        }
        return 1;
    }
    if (ev->type == ButtonRelease && g_edit_list_win != None) {
        return 1;
    }
    if (ev->type == KeyPress && g_edit_confirm_win != None) {
        XKeyEvent key = ev->xkey;
        if (XLookupKeysym(&key, 0) == XK_Escape) {
            edit_confirm_close(); /* Esc = don't remove */
        }
        return 1;
    }
    if (ev->type == KeyPress && (g_edit_drag_widget || g_edit_drag_panel || g_edit_size_panel)) {
        XKeyEvent key = ev->xkey;
        if (XLookupKeysym(&key, 0) == XK_Escape) {
            if (g_edit_drag_widget) {
                Panel *p = g_edit_drag_widget->panel;
                memcpy(p->widget_order, g_edit_saved_order, (size_t)p->n_widgets * sizeof(int));
                panel_layout(p);
                p->dirty = 1;
            }
            if (g_edit_drag_panel) {
                g_edit_drag_panel->edge = g_edit_saved_edge;
                g_edit_drag_panel->align = g_edit_saved_align;
                g_edit_drag_panel->rotate = g_edit_saved_rotate;
                snprintf(g_edit_drag_panel->output, sizeof(g_edit_drag_panel->output), "%s",
                         g_edit_saved_output);
                panel_refloat(g_edit_drag_panel);
                edit_place_handle(g_edit_drag_panel);
                edit_paint_bar(); /* occupancy reverted with the panel */
            }
            if (g_edit_size_panel) {
                g_edit_size_panel->thickness_cfg = g_edit_saved_thickness;
                g_edit_size_panel->pct = g_edit_saved_pct;
                panel_refloat(g_edit_size_panel);
                edit_place_handle(g_edit_size_panel);
            }
            g_edit_drag_widget = NULL;
            g_edit_drag_panel = NULL;
            g_edit_size_panel = NULL;
            g_edit_dragging = 0;
            edit_ungrab();
            return 1;
        }
        return 1;
    }
    if (ev->type == ButtonPress && g_edit_confirm_win != None) {
        /* Pointer is grabbed to the confirm window: a click on Remover
         * marks the panel removed, anything else (Cancelar, or
         * outside the window) keeps it. */
        int bx0 = g_edit_confirm_w / 2 - EDIT_CONFIRM_BTN_W - 6;
        int bx1 = g_edit_confirm_w / 2 + 6;
        int by = g_edit_confirm_h - EDIT_CONFIRM_PAD - EDIT_CONFIRM_BTN_H;
        int on_remove = ev->xbutton.button == Button1 && ev->xbutton.x >= bx0 &&
                        ev->xbutton.x < bx0 + EDIT_CONFIRM_BTN_W && ev->xbutton.y >= by &&
                        ev->xbutton.y < by + EDIT_CONFIRM_BTN_H;
        int on_cancel = ev->xbutton.button == Button1 && ev->xbutton.x >= bx1 &&
                        ev->xbutton.x < bx1 + EDIT_CONFIRM_BTN_W && ev->xbutton.y >= by &&
                        ev->xbutton.y < by + EDIT_CONFIRM_BTN_H;
        Panel *p = g_edit_confirm_panel;
        if (on_remove || on_cancel || ev->xbutton.x < 0 || ev->xbutton.y < 0 ||
            ev->xbutton.x >= g_edit_confirm_w || ev->xbutton.y >= g_edit_confirm_h) {
            edit_confirm_close();
            if (on_remove && p) {
                edit_mark_removed(p);
            }
        }
        return 1;
    }
    if (ev->type == ButtonPress && ev->xbutton.button == Button1) {
        Window win = ev->xbutton.window;
        if (edit_is_bar_window(win)) {
            int i = (ev->xbutton.x - EDIT_BAR_PAD) / (EDIT_BAR_BTN + EDIT_BAR_PAD);
            int within = ev->xbutton.x >= EDIT_BAR_PAD &&
                         (ev->xbutton.x - EDIT_BAR_PAD) % (EDIT_BAR_BTN + EDIT_BAR_PAD) < EDIT_BAR_BTN &&
                         ev->xbutton.y >= EDIT_BAR_PAD && ev->xbutton.y < EDIT_BAR_PAD + EDIT_BAR_BTN;
            if (within && i >= 0 && i < EDIT_BAR_NBTN) {
                if (i == 0) {
                    edit_apply();
                } else if (i == 1) {
                    edit_add_panel(edit_bar_index(win)); /* + acts on this copy's output */
                } else if (i == 2) {
                    run_detached("kiconf --tab Paineis");
                } else {
                    edit_cancel();
                }
            }
            return 1;
        }
        for (int i = 0; i < MAX_PANELS; i++) {
            if (win == g_edit_close_win[i] && g_panels[i].in_use && !g_edit_removed[i]) {
                edit_confirm_open(&g_panels[i]);
                return 1;
            }
            if ((win == g_edit_thick_win[i] || win == g_edit_pct_win[i]) && g_panels[i].in_use &&
                !g_edit_removed[i]) {
                g_edit_size_panel = &g_panels[i];
                g_edit_size_is_pct = win == g_edit_pct_win[i];
                g_edit_saved_thickness = g_panels[i].thickness_cfg;
                g_edit_saved_pct = g_panels[i].pct;
                g_edit_dragging = 0;
                g_edit_press_root_x = ev->xbutton.x_root;
                g_edit_press_root_y = ev->xbutton.y_root;
                edit_grab(win);
                return 1;
            }
            if (win == g_edit_add_win[i] && g_panels[i].in_use && !g_edit_removed[i]) {
                edit_list_open(&g_panels[i]);
                return 1;
            }
            if (win == g_edit_handle_win[i] && g_panels[i].in_use) {
                g_edit_drag_panel = &g_panels[i];
                g_edit_saved_edge = g_panels[i].edge;
                g_edit_saved_align = g_panels[i].align;
                g_edit_saved_rotate = g_panels[i].rotate;
                snprintf(g_edit_saved_output, sizeof(g_edit_saved_output), "%s", g_panels[i].output);
                g_edit_dragging = 0;
                g_edit_press_root_x = ev->xbutton.x_root;
                g_edit_press_root_y = ev->xbutton.y_root;
                edit_grab(win);
                return 1;
            }
        }
        int is_sensor = 0;
        Panel *p = find_panel_by_window(win, &is_sensor);
        if (p && !is_sensor && p->mode != MODE_CONTAINER) {
            int horiz = (p->edge == EDGE_TOP || p->edge == EDGE_BOTTOM);
            int axis = horiz ? ev->xbutton.x : ev->xbutton.y;
            int cross = horiz ? ev->xbutton.y : ev->xbutton.x;
            PanelWidget *w = panel_widget_at(p, axis, cross);
            /* Only this panel's own widgets drag; inlined container
             * widgets belong to their popup panel. */
            if (w && w->panel == p && w >= p->widgets && w < p->widgets + p->n_widgets) {
                g_edit_drag_widget = w;
                memcpy(g_edit_saved_order, p->widget_order, (size_t)p->n_widgets * sizeof(int));
                g_edit_dragging = 0;
                g_edit_press_root_x = ev->xbutton.x_root;
                g_edit_press_root_y = ev->xbutton.y_root;
                edit_grab(p->win);
            }
            return 1;
        }
        return 0;
    }
    if (ev->type == MotionNotify && (g_edit_drag_widget || g_edit_drag_panel || g_edit_size_panel)) {
        int dx = ev->xmotion.x_root - g_edit_press_root_x;
        int dy = ev->xmotion.y_root - g_edit_press_root_y;
        /* Size drags apply from the first pixel: the value is
         * absolute from the press point, so no threshold jump. */
        if (!g_edit_size_panel && !g_edit_dragging &&
            dx * dx + dy * dy < EDIT_DRAG_THRESHOLD * EDIT_DRAG_THRESHOLD) {
            return 1;
        }
        g_edit_dragging = 1;
        if (g_edit_size_panel) {
            edit_size_drag_motion(g_edit_size_panel, ev->xmotion.x_root, ev->xmotion.y_root);
        } else if (g_edit_drag_widget) {
            Panel *p = g_edit_drag_widget->panel;
            int horiz = (p->edge == EDGE_TOP || p->edge == EDGE_BOTTOM);
            int axis = horiz ? ev->xmotion.x_root - p->x : ev->xmotion.y_root - p->y;
            edit_widget_drag_motion(p, axis);
            p->dirty = 1;
        } else {
            edit_panel_drag_motion(g_edit_drag_panel, ev->xmotion.x_root, ev->xmotion.y_root);
        }
        return 1;
    }
    if (ev->type == ButtonRelease && ev->xbutton.button == Button1 &&
        (g_edit_drag_widget || g_edit_drag_panel || g_edit_size_panel)) {
        if (g_edit_drag_widget) {
            g_edit_drag_widget->panel->dirty = 1;
        }
        if (g_edit_drag_panel) {
            edit_paint_bar(); /* edge occupancy may have changed */
        }
        g_edit_drag_widget = NULL;
        g_edit_drag_panel = NULL;
        g_edit_size_panel = NULL;
        g_edit_dragging = 0;
        edit_ungrab();
        return 1;
    }
    /* Swallow other button presses/releases and motion over panels so
     * widgets, hover and tooltips stay inert while editing. */
    if (ev->type == ButtonPress || ev->type == ButtonRelease) {
        int is_sensor = 0;
        Panel *p = find_panel_by_window(ev->xbutton.window, &is_sensor);
        if (p && p->mode != MODE_CONTAINER) {
            return 1;
        }
    }
    if (ev->type == MotionNotify) {
        int is_sensor = 0;
        Panel *p = find_panel_by_window(ev->xmotion.window, &is_sensor);
        if (p && p->mode != MODE_CONTAINER) {
            return 1;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* IPC (line-JSON over $XDG_RUNTIME_DIR/xispanel-ctl.sock)              */
/* ------------------------------------------------------------------ */

/* sockaddr_un.sun_path is only 108 bytes on Linux, well short of PATH_MAX
 * -- an unusually long $XDG_RUNTIME_DIR would otherwise get silently
 * truncated by snprintf, and two differently-long paths could then
 * collide on the same truncated socket name. Fail loudly instead. */
static int build_sockaddr_un(struct sockaddr_un *addr, const char *path)
{
    memset(addr, 0, sizeof(*addr));
    addr->sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(addr->sun_path)) {
        fprintf(stderr, "xispanel: socket path too long (>%zu bytes): %s\n", sizeof(addr->sun_path) - 1, path);
        return -1;
    }
    memcpy(addr->sun_path, path, strlen(path) + 1);
    return 0;
}

/* Same minimal flat-JSON helpers as xisguard-ctl -- good enough for the
 * request shapes this protocol actually needs, no parser dependency. */
static int json_get_int(const char *msg, const char *key, int *out)
{
    char needle[64];
    snprintf(needle, sizeof(needle), "\"%s\":", key);
    const char *p = strstr(msg, needle);
    if (!p) {
        return 0;
    }
    p += strlen(needle);
    while (*p == ' ') {
        p++;
    }
    char *end;
    long v = strtol(p, &end, 10);
    if (end == p) {
        return 0;
    }
    *out = (int)v;
    return 1;
}

static int json_get_str(const char *msg, const char *key, char *dst, size_t dst_sz)
{
    dst[0] = 0;
    char needle[64];
    snprintf(needle, sizeof(needle), "\"%s\":", key);
    const char *p = strstr(msg, needle);
    if (!p) {
        return 0;
    }
    p += strlen(needle);
    while (*p == ' ') {
        p++;
    }
    if (*p != '"') {
        return 0;
    }
    p++;
    const char *end = strchr(p, '"');
    if (!end) {
        return 0;
    }
    size_t len = (size_t)(end - p);
    if (len >= dst_sz) {
        len = dst_sz - 1;
    }
    memcpy(dst, p, len);
    dst[len] = 0;
    return 1;
}

/* Escapes `in` for safe embedding inside a JSON string literal -- just
 * enough for text a notification sender controls (summary/body/app_name):
 * '"', '\\', and the control characters JSON forbids literally. Anything
 * else (UTF-8 multibyte sequences included) passes through untouched, so
 * this only ever grows the string, never reinterprets it. Truncates
 * (rather than overflowing) if `out` is too small for the worst case. */
static void json_escape(const char *in, char *out, size_t out_sz)
{
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p && o + 2 < out_sz; p++) {
        switch (*p) {
        case '"': out[o++] = '\\'; out[o++] = '"'; break;
        case '\\': out[o++] = '\\'; out[o++] = '\\'; break;
        case '\n': out[o++] = '\\'; out[o++] = 'n'; break;
        case '\r': out[o++] = '\\'; out[o++] = 'r'; break;
        case '\t': out[o++] = '\\'; out[o++] = 't'; break;
        default:
            if (*p < 0x20) {
                break; /* drop other control bytes rather than emit invalid JSON */
            }
            out[o++] = (char)*p;
        }
    }
    out[o] = 0;
}

static void handle_ipc_message(const char *req, char *resp, size_t resp_sz)
{
    char cmd[32];
    json_get_str(req, "cmd", cmd, sizeof(cmd));

    if (strcmp(cmd, "PING") == 0) {
        snprintf(resp, resp_sz, "{\"ok\":true,\"pong\":true}\n");
    } else if (strcmp(cmd, "GET_STATUS") == 0) {
        int n_panels = 0;
        for (int i = 0; i < MAX_PANELS; i++) {
            if (g_panels[i].in_use) {
                n_panels++;
            }
        }
        snprintf(resp, resp_sz, "{\"ok\":true,\"version\":\"%s\",\"panels\":%d}\n", XISPANEL_VERSION, n_panels);
    } else if (strcmp(cmd, "RELOAD") == 0) {
        reload_all_panels();
        snprintf(resp, resp_sz, "{\"ok\":true}\n");
    } else if (strcmp(cmd, "OSD") == 0) {
        /* Lets a process outside xispanel (xiskeys today; kiconfd next --
         * see toast_show_osd()'s own doc comment in xispanel.h) show a
         * toast without linking against xispanel or reimplementing the
         * popup itself. Every field but "summary" is optional. */
        char icon_name[128] = "", summary[NOTIFD_SUMMARY_MAX] = "", body[NOTIFD_BODY_MAX] = "";
        char urgency_str[16] = "", tag[32] = "";
        json_get_str(req, "icon", icon_name, sizeof(icon_name));
        json_get_str(req, "summary", summary, sizeof(summary));
        json_get_str(req, "body", body, sizeof(body));
        json_get_str(req, "urgency", urgency_str, sizeof(urgency_str));
        /* Optional -- see toast_show_osd()'s own doc comment on `tag`.
         * Lets a repeat caller (xiskeys holding a brightness key down,
         * say) update one popup instead of stacking a new one per call. */
        json_get_str(req, "tag", tag, sizeof(tag));
        int level = -1, timeout_ms = 0;
        json_get_int(req, "level", &level);
        json_get_int(req, "timeout_ms", &timeout_ms);

        ToastUrgency urgency = TOAST_URGENCY_NORMAL;
        if (!strcmp(urgency_str, "low")) {
            urgency = TOAST_URGENCY_LOW;
        } else if (!strcmp(urgency_str, "critical")) {
            urgency = TOAST_URGENCY_CRITICAL;
        }

        /* 40px matches toast.c's own TOAST_ICON. xispanel_first_panel_icon()
         * is the "no Panel* of my own" lookup -- see its own doc comment. */
        cairo_surface_t *icon = icon_name[0] ? xispanel_first_panel_icon(icon_name, 40) : NULL;
        toast_show_osd(icon, summary, body, level, urgency, timeout_ms, tag);
        snprintf(resp, resp_sz, "{\"ok\":true}\n");
    } else if (strcmp(cmd, "GET_NOTIFICATIONS") == 0) {
        /* xisserve's --notifications page (see xisserve/PROTOCOL.md): the
         * ring buffer lives here (notifd.c), not in xisserve's process, so
         * this is the one query that hands the whole history out over the
         * socket in one shot -- there's no paging, NOTIFD_MAX (50) is
         * small enough that it never needs one. Newest first, matching
         * the inline panel-menu history the notif widget's right click
         * already shows. */
        int n = notifd_count();
        size_t o = (size_t)snprintf(resp, resp_sz, "{\"ok\":true,\"count\":%d,\"notifications\":[", n);
        for (int i = n - 1; i >= 0 && o < resp_sz; i--) {
            const NotifEntry *e = notifd_get(i);
            if (!e) {
                continue;
            }
            char app_esc[NOTIFD_APP_NAME_MAX * 2], sum_esc[NOTIFD_SUMMARY_MAX * 2], body_esc[NOTIFD_BODY_MAX * 2];
            json_escape(e->app_name, app_esc, sizeof(app_esc));
            json_escape(e->summary, sum_esc, sizeof(sum_esc));
            json_escape(e->body, body_esc, sizeof(body_esc));
            o += (size_t)snprintf(resp + o, o < resp_sz ? resp_sz - o : 0,
                                   "%s{\"id\":%u,\"app_name\":\"%s\",\"summary\":\"%s\",\"body\":\"%s\","
                                   "\"received_ms\":%llu,\"read\":%s,\"closed\":%s,\"actions\":[",
                                   i == n - 1 ? "" : ",", e->id, app_esc, sum_esc, body_esc,
                                   (unsigned long long)e->received_ms, e->read ? "true" : "false",
                                   e->closed ? "true" : "false");
            for (int k = 0; k < e->n_actions; k++) {
                char key_esc[sizeof(e->actions[k].key) * 2], label_esc[sizeof(e->actions[k].label) * 2];
                json_escape(e->actions[k].key, key_esc, sizeof(key_esc));
                json_escape(e->actions[k].label, label_esc, sizeof(label_esc));
                o += (size_t)snprintf(resp + o, o < resp_sz ? resp_sz - o : 0, "%s{\"key\":\"%s\",\"label\":\"%s\"}",
                                       k ? "," : "", key_esc, label_esc);
            }
            o += (size_t)snprintf(resp + o, o < resp_sz ? resp_sz - o : 0, "]}");
        }
        if (o < resp_sz) {
            o += (size_t)snprintf(resp + o, resp_sz - o, "]}\n");
        }
    } else if (strcmp(cmd, "DELETE_NOTIFICATION") == 0) {
        int id = 0;
        json_get_int(req, "id", &id);
        notifd_remove((unsigned int)id);
        snprintf(resp, resp_sz, "{\"ok\":true}\n");
    } else if (strcmp(cmd, "INVOKE_NOTIFICATION_ACTION") == 0) {
        int id = 0;
        char key[sizeof(((NotifAction *)0)->key)] = "";
        json_get_int(req, "id", &id);
        json_get_str(req, "key", key, sizeof(key));
        snprintf(resp, resp_sz, "{\"ok\":%s}\n", notifd_invoke_action((unsigned int)id, key) ? "true" : "false");
    } else if (strcmp(cmd, "CLEAR_NOTIFICATIONS") == 0) {
        notifd_clear();
        snprintf(resp, resp_sz, "{\"ok\":true}\n");
    } else if (strcmp(cmd, "GET_JOBS") == 0) {
        /* Running jobs (jobviewd.c) for xisserve's --notifications page;
         * small and changing fast, so it's its own query, polled often
         * only while there are any. */
        int n = jobviewd_count();
        size_t o = (size_t)snprintf(resp, resp_sz, "{\"ok\":true,\"count\":%d,\"jobs\":[", n);
        for (int i = 0; i < n && o < resp_sz; i++) {
            const JobEntry *e = jobviewd_get(i);
            if (!e) {
                continue;
            }
            char app[NOTIFD_APP_NAME_MAX * 2], icon[256], title[NOTIFD_SUMMARY_MAX * 2], info[NOTIFD_SUMMARY_MAX * 2];
            char l1[128], v1[512], l2[128], v2[512];
            json_escape(e->app_name, app, sizeof(app));
            json_escape(e->app_icon, icon, sizeof(icon));
            json_escape(e->title, title, sizeof(title));
            json_escape(e->info, info, sizeof(info));
            json_escape(e->label1, l1, sizeof(l1));
            json_escape(e->value1, v1, sizeof(v1));
            json_escape(e->label2, l2, sizeof(l2));
            json_escape(e->value2, v2, sizeof(v2));
            o += (size_t)snprintf(resp + o, o < resp_sz ? resp_sz - o : 0,
                                   "%s{\"id\":%u,\"app_name\":\"%s\",\"app_icon\":\"%s\",\"title\":\"%s\","
                                   "\"info\":\"%s\",\"label1\":\"%s\",\"value1\":\"%s\",\"label2\":\"%s\","
                                   "\"value2\":\"%s\",\"percent\":%d,\"speed\":%llu,\"processed_bytes\":%llu,"
                                   "\"total_bytes\":%llu,\"processed_files\":%llu,\"total_files\":%llu,"
                                   "\"killable\":%s,\"suspendable\":%s,\"suspended\":%s}",
                                   i ? "," : "", e->id, app, icon, title, info, l1, v1, l2, v2, e->percent,
                                   (unsigned long long)e->speed, (unsigned long long)e->processed_bytes,
                                   (unsigned long long)e->total_bytes, (unsigned long long)e->processed_files,
                                   (unsigned long long)e->total_files, e->killable ? "true" : "false",
                                   e->suspendable ? "true" : "false", e->suspended ? "true" : "false");
        }
        if (o < resp_sz) {
            o += (size_t)snprintf(resp + o, resp_sz - o, "]}\n");
        }
    } else if (strcmp(cmd, "JOB_ACTION") == 0) {
        int id = 0;
        char action[16] = "";
        json_get_int(req, "id", &id);
        json_get_str(req, "action", action, sizeof(action));
        snprintf(resp, resp_sz, "{\"ok\":%s}\n", jobviewd_action((unsigned int)id, action) ? "true" : "false");
    } else if (strcmp(cmd, "EDIT_MODE") == 0) {
        /* External entry into panel edit mode (kifiles --desktop-menu's
         * "Configure Panels..."), same state the panel menu enters.
         * Already editing is success, not a reset: the caller only
         * wants the mode up. No panel to originate from (empty config)
         * is the one failure, so the caller can fall back. */
        if (!g_edit_active) {
            for (int i = 0; i < MAX_PANELS; i++) {
                if (g_panels[i].in_use && g_panels[i].mode != MODE_CONTAINER) {
                    panel_edit_mode_enter(&g_panels[i]);
                    break;
                }
            }
        }
        snprintf(resp, resp_sz, "{\"ok\":%s}\n", g_edit_active ? "true" : "false");
    } else if (strcmp(cmd, "FOCUS") == 0) {
        keynav_start(NULL);
        snprintf(resp, resp_sz, "{\"ok\":%s}\n", keynav_active() ? "true" : "false");
    } else if (strcmp(cmd, "QUIT") == 0) {
        g_quit = 1;
        snprintf(resp, resp_sz, "{\"ok\":true}\n");
    } else {
        snprintf(resp, resp_sz, "{\"ok\":false,\"error\":\"unknown command\"}\n");
    }
}

static int ipc_client_request(const char *sockpath, const char *req)
{
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        perror("xispanel: socket");
        return 1;
    }
    struct sockaddr_un addr;
    if (build_sockaddr_un(&addr, sockpath) != 0) {
        close(fd);
        return 1;
    }
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        fprintf(stderr, "xispanel: could not connect to daemon (%s)\n", sockpath);
        close(fd);
        return 1;
    }
    if (write(fd, req, strlen(req)) < 0) {
        perror("xispanel: write");
    }
    shutdown(fd, SHUT_WR);

    char buf[IPC_MAX_LEN];
    ssize_t n;
    int ok = 1;
    while ((n = read(fd, buf, sizeof(buf) - 1)) > 0) {
        buf[n] = 0;
        fputs(buf, stdout);
        /* A daemon that answered {"ok":false} refused the command;
         * callers scripting --edit-mode/--focus need that in the exit
         * status, not only in the printed line. */
        if (strstr(buf, "\"ok\":false")) {
            ok = 0;
        }
    }
    close(fd);
    return ok ? 0 : 1;
}

/* ------------------------------------------------------------------ */
/* main loop                                                            */
/* ------------------------------------------------------------------ */

static void handle_signal(int sig)
{
    (void)sig;
    g_quit = 1;
}

/* xispanel constantly queries properties/attributes of *other*
 * processes' windows (tasklist/winctl polling every open window's
 * title/icon/state, thumb.c's live captures, ...), any of which can
 * close between being listed and being queried -- Xlib's default error
 * handler calls exit() on any X protocol error, which would take down
 * the whole panel daemon over what's actually a routine, expected race,
 * not a bug. Every well-behaved WM/panel/taskbar installs a permissive
 * handler for exactly this reason; this just logs and continues. thumb.c
 * additionally swaps in its own temporary handler around composite calls
 * (to detect *its own* failures without logging noise for the common
 * "window isn't redirected" case), but always restores this one
 * afterward -- this is the actual default for the rest of the process. */
static int x_error_handler(Display *dpy, XErrorEvent *ev)
{
    char text[64];
    XGetErrorText(dpy, ev->error_code, text, sizeof(text));
    fprintf(stderr, "xispanel: ignoring X error: %s (request %d.%d, resource 0x%lx)\n", text, ev->request_code,
            ev->minor_code, ev->resourceid);
    return 0;
}

/* Turns a pointer event on a panel's edge catcher (see
 * panel_update_edge_catcher()) into the same event on the bar itself, its
 * position clamped onto the bar while it's within the catcher. Returns 1
 * to drop the event: the pointer crossing between catcher and bar is one
 * continuous hover, not a leave + enter (which would close the tooltip). */
static int edge_catcher_filter(XEvent *ev)
{
    Window *win;
    int *x, *y, *x_root, *y_root;
    switch (ev->type) {
    case ButtonPress:
    case ButtonRelease:
        win = &ev->xbutton.window;
        x = &ev->xbutton.x, y = &ev->xbutton.y, x_root = &ev->xbutton.x_root, y_root = &ev->xbutton.y_root;
        break;
    case MotionNotify:
        win = &ev->xmotion.window;
        x = &ev->xmotion.x, y = &ev->xmotion.y, x_root = &ev->xmotion.x_root, y_root = &ev->xmotion.y_root;
        break;
    case EnterNotify:
    case LeaveNotify:
        win = &ev->xcrossing.window;
        x = &ev->xcrossing.x, y = &ev->xcrossing.y, x_root = &ev->xcrossing.x_root, y_root = &ev->xcrossing.y_root;
        break;
    default:
        return 0;
    }
    for (int i = 0; i < MAX_PANELS; i++) {
        Panel *p = &g_panels[i];
        if (!p->in_use || p->edge_win == None) {
            continue;
        }
        int rx = *x_root, ry = *y_root;
        int in_edge = rx >= p->edge_x && ry >= p->edge_y && rx < p->edge_x + p->edge_w && ry < p->edge_y + p->edge_h;
        int in_bar = rx >= p->x && ry >= p->y && rx < p->x + p->w && ry < p->y + p->h;
        if (*win == p->win) {
            return ev->type == LeaveNotify && ev->xcrossing.mode == NotifyNormal && in_edge;
        }
        if (*win != p->edge_win) {
            continue;
        }
        if (ev->type == LeaveNotify && in_bar) {
            return 1;
        }
        if (in_edge) {
            rx = rx < p->x ? p->x : rx >= p->x + p->w ? p->x + p->w - 1 : rx;
            ry = ry < p->y ? p->y : ry >= p->y + p->h ? p->y + p->h - 1 : ry;
        }
        *win = p->win;
        *x = rx - p->x;
        *y = ry - p->y;
        return 0;
    }
    return 0;
}

static Panel *find_panel_by_window(Window win, int *is_sensor)
{
    for (int i = 0; i < MAX_PANELS; i++) {
        if (!g_panels[i].in_use) {
            continue;
        }
        if (g_panels[i].win == win) {
            *is_sensor = 0;
            return &g_panels[i];
        }
        if (g_panels[i].sensor_win == win) {
            *is_sensor = 1;
            return &g_panels[i];
        }
    }
    return NULL;
}

Panel *panel_find_by_window(Window win, int *is_sensor)
{
    return find_panel_by_window(win, is_sensor);
}

/* density_handle_property() (density.c) needs the Panel a PropertyNotify's
 * window belongs to, which find_panel_by_window() above is only known to
 * this file -- 0 if the event isn't on any panel's own window (or is its
 * autohide sensor window, which never gets a density request). */
static int density_property_dispatch(const XPropertyEvent *ev)
{
    int is_sensor = 0;
    Panel *p = find_panel_by_window(ev->window, &is_sensor);
    if (!p || is_sensor) {
        return 0;
    }
    return density_handle_property(p, ev);
}

/* ------------------------------------------------------------------ */
/* container popups                                                     */
/* ------------------------------------------------------------------ */

Panel *panel_container_popup(PanelWidget *w)
{
    for (int i = 0; i < MAX_PANELS; i++) {
        if (g_panels[i].in_use && g_panels[i].mode == MODE_CONTAINER && g_panels[i].owner == w) {
            return &g_panels[i];
        }
    }
    return NULL;
}

/* Glues the popup to the owner panel's outer edge, centered on the owner
 * widget (plasmashell centers its system-tray popup on the icon the same
 * way), then clamps it onto the output. */
static void container_place(Panel *q)
{
    Panel *o = q->owner->panel;
    PanelWidget *ow = q->owner;
    int x, y;
    if (o->edge == EDGE_TOP || o->edge == EDGE_BOTTOM) {
        x = o->x + ow->x + (ow->len - q->w) / 2;
        y = (o->edge == EDGE_TOP) ? o->y + o->h : o->y - q->h;
    } else {
        y = o->y + ow->x + (ow->len - q->h) / 2;
        x = (o->edge == EDGE_LEFT) ? o->x + o->w : o->x - q->w;
    }
    if (x + q->w > o->out_x + o->out_w) {
        x = o->out_x + o->out_w - q->w;
    }
    if (y + q->h > o->out_y + o->out_h) {
        y = o->out_y + o->out_h - q->h;
    }
    if (x < o->out_x) {
        x = o->out_x;
    }
    if (y < o->out_y) {
        y = o->out_y;
    }
    q->x = x;
    q->y = y;
    XMoveWindow(g_dpy, q->win, x, y);
}

/* How an open container popup lives with the rest of the screen.
 *
 * It holds no pointer grab. A grab made the popup swallow the first click
 * on a xisserve window opened from it (and any hover before that), when
 * the point of opening one from the popup is to use it with the popup
 * still there. Instead the popup watches, passively:
 *
 *   - XInput2 raw presses (containerwatch.c): a press that lands on
 *     neither one of our own windows nor a xisserve window closes it;
 *   - the root's map/unmap events: a xisserve window that appeared while
 *     the popup was open is remembered, and the popup closes when that
 *     window goes -- xisserve dismisses itself when it loses the focus, so
 *     the two end together.
 *
 * Without XInput2 (no libxi at build time) the old active pointer grab
 * with owner_events=True is the fallback: events over our own windows are
 * delivered normally, and a click that lands on nothing of ours comes
 * back reported against the popup with coordinates outside it (see
 * container_handle_event()). The keyboard grab stays (Escape closes the
 * popup) until a xisserve window shows up, which needs the keyboard for
 * itself. Once a xisserve window is being followed, outside clicks no
 * longer close the popup by themselves -- the window's own focus-out
 * does, and the popup with it. */
static int g_cw_ok;
static Window g_cont_xis = None;   /* the xisserve frame the popup follows */
static long g_cont_root_mask_added;

static void container_grab(Panel *q)
{
    if (!g_cw_ok) {
        XGrabPointer(g_dpy, q->win, True, ButtonPressMask, GrabModeAsync, GrabModeAsync, None, None, CurrentTime);
    }
    if (g_cont_xis == None) {
        XGrabKeyboard(g_dpy, q->win, True, GrabModeAsync, GrabModeAsync, CurrentTime);
    }
}

/* 1 = one of our own windows, 2 = a xisserve window, 0 = anything else.
 * `top` is a child of the root, so possibly a WM frame: its own class
 * first, then its children's. */
static int window_kind(Window top)
{
    Window rw, parent, *kids = NULL;
    unsigned int n = 0;
    Window cand[16];
    int nc = 0;
    cand[nc++] = top;
    if (XQueryTree(g_dpy, top, &rw, &parent, &kids, &n) && kids) {
        for (unsigned int i = 0; i < n && nc < 16; i++) {
            cand[nc++] = kids[i];
        }
        XFree(kids);
    }
    for (int i = 0; i < nc; i++) {
        XClassHint ch = {0};
        if (!XGetClassHint(g_dpy, cand[i], &ch)) {
            continue;
        }
        int kind = 0;
        if ((ch.res_name && !strcasecmp(ch.res_name, "xispanel")) ||
            (ch.res_class && !strcasecmp(ch.res_class, "xispanel"))) {
            kind = 1;
        } else if ((ch.res_name && !strcasecmp(ch.res_name, "xisserve")) ||
                   (ch.res_class && !strcasecmp(ch.res_class, "xisserve"))) {
            kind = 2;
        }
        if (ch.res_name) XFree(ch.res_name);
        if (ch.res_class) XFree(ch.res_class);
        if (kind) {
            return kind;
        }
    }
    return 0;
}

static void container_follow_xisserve(Window frame)
{
    g_cont_xis = frame;
    if (!keynav_active()) {
        XUngrabKeyboard(g_dpy, CurrentTime);
    }
}

static void container_watch_start(void)
{
    if (!g_cw_ok) {
        return;
    }
    cwatch_select(g_dpy, g_root, 1);
    XWindowAttributes wa;
    if (XGetWindowAttributes(g_dpy, g_root, &wa) && !(wa.your_event_mask & SubstructureNotifyMask)) {
        g_cont_root_mask_added = SubstructureNotifyMask;
        XSelectInput(g_dpy, g_root, wa.your_event_mask | SubstructureNotifyMask);
    }
}

static void container_watch_stop(void)
{
    g_cont_xis = None;
    if (!g_cw_ok) {
        return;
    }
    cwatch_select(g_dpy, g_root, 0);
    if (g_cont_root_mask_added) {
        XWindowAttributes wa;
        if (XGetWindowAttributes(g_dpy, g_root, &wa)) {
            XSelectInput(g_dpy, g_root, wa.your_event_mask & ~g_cont_root_mask_added);
        }
        g_cont_root_mask_added = 0;
    }
}

static void container_close(Panel *q);

/* The watch's half of the event loop; see the comment above. Returns 1 if
 * the event was a raw press (its cookie is consumed here). */
static int container_watch_event(XEvent *ev)
{
    if (!g_cw_ok) {
        return 0;
    }
    if (cwatch_is_press(g_dpy, ev)) {
        Panel *q = g_open_container;
        if (!q || panel_menu_is_open()) {
            return 1; /* a menu has its own grab and dismissal */
        }
        Window rw, child;
        int rx, ry, wx, wy;
        unsigned int mask;
        if (!XQueryPointer(g_dpy, g_root, &rw, &child, &rx, &ry, &wx, &wy, &mask) || child == None) {
            container_close(q);
            return 1;
        }
        int kind = window_kind(child);
        if (kind == 2) {
            container_follow_xisserve(child);
        } else if (kind == 0 && g_cont_xis == None) {
            container_close(q);
        } /* else: our own window, or the popup is following a xisserve
           * window and goes when it does (it closes itself on focus loss);
           * for ours -- its own handlers decide, see container_handle_event() */
        return 1;
    }
    Panel *q = g_open_container;
    if (!q) {
        return 0;
    }
    if (ev->type == MapNotify && ev->xmap.event == g_root) {
        /* (Whatever its size yet: a GTK window is mapped first and sized
         * after. The latest one wins, which is the page, not xisserve's
         * 10x10 helper that is mapped before it.) */
        if (window_kind(ev->xmap.window) == 2) {
            container_follow_xisserve(ev->xmap.window);
        }
    } else if (ev->type == UnmapNotify && ev->xunmap.event == g_root && ev->xunmap.window == g_cont_xis) {
        container_close(q);
    } else if (ev->type == DestroyNotify && ev->xdestroywindow.event == g_root &&
               ev->xdestroywindow.window == g_cont_xis) {
        container_close(q);
    }
    return 0;
}

static void container_close(Panel *q)
{
    if (!q->open) {
        return;
    }
    q->open = 0;
    if (g_open_container == q) {
        g_open_container = NULL;
    }
    panel_menu_close(); /* a child widget's menu can't outlive the popup it hangs off of */
    tooltip_close();
    XUngrabKeyboard(g_dpy, CurrentTime);
    if (!g_cw_ok) {
        XUngrabPointer(g_dpy, CurrentTime);
    }
    container_watch_stop();
    XUnmapWindow(g_dpy, q->win);
    q->mapped = 0;
    q->hover_widget = NULL;

    Panel *o = q->owner->panel;
    o->dirty = 1;
    /* The owner bar's hide timer was held off while the popup was up
     * (see panel_autohide_tick()); if the pointer isn't actually over the
     * bar now, start it. No LeaveNotify is coming to do that for us. */
    if (o->mode == MODE_AUTOHIDE && o->mapped) {
        Window rw, cw;
        int rx, ry, wx, wy;
        unsigned int mask;
        if (XQueryPointer(g_dpy, g_root, &rw, &cw, &rx, &ry, &wx, &wy, &mask) &&
            !(rx >= o->x && rx < o->x + o->w && ry >= o->y && ry < o->y + o->h)) {
            panel_autohide_leave(o);
        }
    }
    schedule_type_repoll(now_ms(), "notif"); /* re-reads panel_free_area() right away */
    XFlush(g_dpy);
}

static void container_open(Panel *q)
{
    if (!q->owner || q->win == None || q->open) {
        return;
    }
    if (g_open_container) {
        container_close(g_open_container);
    }
    panel_menu_close();
    tooltip_close();
    q->open = 1;
    g_open_container = q;
    panel_layout(q); /* sizes the window to its content */
    container_place(q);
    XMapWindow(g_dpy, q->win);
    XRaiseWindow(g_dpy, q->win);
    q->mapped = 1;
    q->dirty = 1;
    panel_repaint(q); /* paint before the first Expose can show a blank frame */
    container_watch_start();
    container_grab(q);
    q->owner->panel->dirty = 1;
    schedule_type_repoll(now_ms(), "notif"); /* re-reads panel_free_area() right away */
}

void panel_container_toggle(Panel *popup)
{
    if (popup->open) {
        container_close(popup);
    } else {
        container_open(popup);
    }
}

void panel_container_close_all(void)
{
    if (g_open_container) {
        container_close(g_open_container);
    }
}

void panel_free_area(const Panel *p, int *out_x, int *out_y, int *out_w, int *out_h)
{
    int ox = p->out_x, oy = p->out_y, ow = p->out_w, oh = p->out_h;
    int strip[4] = {0}; /* indexed by enum edge */
    for (int i = 0; i < MAX_PANELS; i++) {
        const Panel *b = &g_panels[i];
        if (!b->in_use || b->mode != MODE_DOCK || b->out_x != ox || b->out_y != oy || b->out_w != ow ||
            b->out_h != oh) {
            continue;
        }
        int s = (b->edge == EDGE_TOP)      ? b->y + b->h - oy
                : (b->edge == EDGE_BOTTOM) ? oy + oh - b->y
                : (b->edge == EDGE_LEFT)   ? b->x + b->w - ox
                                           : ox + ow - b->x;
        if (s > strip[b->edge]) {
            strip[b->edge] = s;
        }
    }
    const Panel *q = g_open_container;
    if (q && q->owner) {
        const Panel *b = q->owner->panel;
        if (b->mode == MODE_DOCK && b->out_x == ox && b->out_y == oy && b->out_w == ow && b->out_h == oh) {
            int s = (b->edge == EDGE_TOP)      ? q->y + q->h - oy
                    : (b->edge == EDGE_BOTTOM) ? oy + oh - q->y
                    : (b->edge == EDGE_LEFT)   ? q->x + q->w - ox
                                               : ox + ow - q->x;
            if (s > strip[b->edge]) {
                strip[b->edge] = s;
            }
        }
    }
    *out_x = ox + strip[EDGE_LEFT];
    *out_y = oy + strip[EDGE_TOP];
    *out_w = ow - strip[EDGE_LEFT] - strip[EDGE_RIGHT];
    *out_h = oh - strip[EDGE_TOP] - strip[EDGE_BOTTOM];
    if (*out_w < 1) {
        *out_w = 1;
    }
    if (*out_h < 1) {
        *out_h = 1;
    }
}

void panel_container_menu_closed(void)
{
    if (g_open_container) {
        container_grab(g_open_container);
    }
    keynav_menu_closed(panel_menu_closing_by_selection());
}

Panel *panel_open_container(void)
{
    return g_open_container;
}

/* Returns 1 if `ev` was consumed on behalf of the open popup: Escape
 * closes it; a click reported outside it (nothing of ours under the
 * pointer, see container_grab()) closes it; a click on any *other* panel
 * closes it too, and is swallowed when it landed on the owner icon
 * itself -- otherwise that icon's on_button() would just reopen what
 * the click meant to close. A click on another panel's other widgets
 * still goes through, so the bar stays usable with the popup up. */
static int container_handle_event(const XEvent *ev)
{
    Panel *q = g_open_container;
    if (!q) {
        return 0;
    }
    if (ev->type == KeyPress) {
        XKeyEvent key = ev->xkey;
        if (XLookupKeysym(&key, 0) == XK_Escape) {
            container_close(q);
            return 1;
        }
        return 0;
    }
    if (ev->type != ButtonPress) {
        return 0;
    }
    if (ev->xbutton.window == q->win) {
        int x = ev->xbutton.x, y = ev->xbutton.y;
        if (x < 0 || y < 0 || x >= q->w || y >= q->h) {
            container_close(q);
            return 1;
        }
        return 0;
    }
    int is_sensor = 0;
    Panel *p = find_panel_by_window(ev->xbutton.window, &is_sensor);
    if (!p || is_sensor) {
        return 0;
    }
    int horiz = (p->edge == EDGE_TOP || p->edge == EDGE_BOTTOM);
    int on_owner = panel_widget_at(p, horiz ? ev->xbutton.x : ev->xbutton.y, horiz ? ev->xbutton.y : ev->xbutton.x) ==
                   q->owner;
    container_close(q);
    return on_owner;
}

/* Resolves every mode=container PANEL to the `container` widget whose
 * name= names it. Runs once per (re)load, after every line has been read,
 * so the file order of the two lines doesn't matter. A container panel
 * nothing links to can't ever open -- rather than exist invisibly it
 * falls back to a plain overlay bar (so the mistake is at least visible
 * and fixable from the config), steered onto an edge of its output no
 * other bar already occupies when its own edge= is taken. */
static void link_containers(void)
{
    for (int i = 0; i < MAX_PANELS; i++) {
        Panel *q = &g_panels[i];
        if (!q->in_use || q->mode != MODE_CONTAINER) {
            continue;
        }
        q->owner = NULL;
        for (int j = 0; j < MAX_PANELS && !q->owner; j++) {
            Panel *p = &g_panels[j];
            if (!p->in_use || p->mode == MODE_CONTAINER) {
                continue;
            }
            for (int k = 0; k < p->n_widgets; k++) {
                PanelWidget *w = &p->widgets[k];
                char name[64];
                if (strcmp(w->ops->type_name, "container") == 0 && kv_get(w->config_kv, "name", name, sizeof(name)) &&
                    strcmp(name, q->name) == 0) {
                    q->owner = w;
                    break;
                }
            }
        }
        if (q->owner) {
            continue;
        }
        fprintf(stderr, "xispanel: container '%s': no container widget has name=%s, showing it as an overlay panel\n",
                q->name, q->name);
        q->mode = MODE_OVERLAY;
        int taken[4] = {0};
        for (int j = 0; j < MAX_PANELS; j++) {
            Panel *p = &g_panels[j];
            if (p->in_use && p != q && p->mode != MODE_CONTAINER && strcmp(p->output, q->output) == 0) {
                taken[p->edge] = 1;
            }
        }
        if (taken[q->edge]) {
            const enum edge order[4] = {EDGE_TOP, EDGE_BOTTOM, EDGE_LEFT, EDGE_RIGHT};
            for (int e = 0; e < 4; e++) {
                if (!taken[order[e]]) {
                    q->edge = order[e];
                    break;
                }
            }
        }
    }
}

/* Moves each container-popup widget between the popup and its owner bar
 * as its inline= asks: inline=yes lives on the bar permanently,
 * inline=urgent only while its is_urgent() says so. Both panels relayout
 * on a change; the popup resizes with it next time it's laid out. Runs
 * once per main-loop pass (after the widgets' own ticks, so is_urgent()
 * sees fresh state). */
static void containers_update_inline(void)
{
    for (int i = 0; i < MAX_PANELS; i++) {
        Panel *q = &g_panels[i];
        if (!q->in_use || q->mode != MODE_CONTAINER || !q->owner) {
            continue;
        }
        Panel *bar = q->owner->panel;
        for (int j = 0; j < q->n_widgets; j++) {
            PanelWidget *w = &q->widgets[j];
            int want = w->inline_mode == INLINE_ALWAYS ||
                       (w->inline_mode == INLINE_URGENT && w->ops->is_urgent && w->ops->is_urgent(w));
            if (want == w->inlined) {
                continue;
            }
            tooltip_close(); /* may be describing this very widget where it no longer is */
            w->inlined = want;
            w->panel = want ? bar : q;
            bar->dirty = 1;
            q->dirty = 1;
            if (bar->hover_widget == w || q->hover_widget == w) {
                bar->hover_widget = NULL;
                q->hover_widget = NULL;
            }
        }
    }
}

/* Press awaiting its release: panel items react on release, not press. */
static Window g_press_win = None;
static unsigned int g_press_button = 0;

/* Button1 drag inside one widget (PanelWidgetOps::drag_begin): where the
 * press landed, and the widget once it accepted the drag. */
#define PANEL_DRAG_THRESHOLD 6
static int g_press_axis, g_press_cross;
static PanelWidget *g_drag_widget = NULL;
static int g_drag_refused; /* drag_begin said no (or there is none): stop asking until the next press */

/* g_drag_widget, if it still belongs to p's layout (a reload in between
 * frees it). */
static PanelWidget *panel_drag_widget(Panel *p)
{
    for (int i = 0; p && g_drag_widget && i < p->n_layout; i++) {
        if (p->layout[i] == g_drag_widget) {
            return g_drag_widget;
        }
    }
    return NULL;
}

static int panel_drag_local(const PanelWidget *w, int axis_pos)
{
    int lx = axis_pos - w->x;
    return lx < 0 ? 0 : lx >= w->len ? w->len - 1 : lx;
}

/* Motion with Button1 held since a press on p: starts a widget drag past
 * the threshold, or feeds the one in progress. 1 if the motion is the
 * drag's (no hover/tooltip tracking for it). */
static int panel_drag_motion(Panel *p, int axis_pos)
{
    PanelWidget *w = panel_drag_widget(p);
    if (w) {
        w->ops->drag_motion(w, panel_drag_local(w, axis_pos));
        return 1;
    }
    if (g_drag_refused || g_press_button != Button1 || abs(axis_pos - g_press_axis) < PANEL_DRAG_THRESHOLD) {
        return 0;
    }
    w = panel_widget_at(p, g_press_axis, g_press_cross);
    if (!w || !w->ops->drag_begin || !w->ops->drag_begin(w, g_press_axis - w->x)) {
        g_drag_refused = 1; /* the press stays an ordinary click, as before */
        return 0;
    }
    g_drag_widget = w;
    tooltip_close();
    w->ops->drag_motion(w, panel_drag_local(w, axis_pos));
    return 1;
}

static void dispatch_button(Panel *p, int button, int x, int y, int root_x, int root_y)
{
    int axis_pos = (p->edge == EDGE_TOP || p->edge == EDGE_BOTTOM) ? x : y;
    int cross_pos = (p->edge == EDGE_TOP || p->edge == EDGE_BOTTOM) ? y : x;
    PanelWidget *w = panel_widget_at(p, axis_pos, cross_pos);
    int handled = 0;
    if (w && w->ops->on_button) {
        int lx, ly;
        widget_local_coords(w, axis_pos, cross_pos, &lx, &ly);
        handled = w->ops->on_button(w, button, lx, ly, root_x, root_y);
    }
    if (!handled && button == Button3) {
        /* Nothing else claimed this right-click -- no widget under it at
         * all (blank panel space: a spacer, the gap between two widgets,
         * past the last one, inside a widget's own unused space like
         * tasklist's tail past the last button), a widget with no
         * on_button op (monitor, spacer), or one whose on_button doesn't
         * handle Button3 (every widget's own 0-for-unhandled convention,
         * e.g. globalmenu/pager/clock/energy/xisserve/container/folder/
         * network/storage) -- every one of those gets a context menu too,
         * same as a widget with its own (tray/tasklist/winctl/notif):
         * panel_menu_open() always appends "Configurar paineis" as the
         * menu's last item (see menu.c), so this never opens truly empty,
         * just that one entry at minimum. Anchored on the widget's own
         * span when there is one (matching every widget that opens its
         * own menu this same way, e.g. winctl_on_button()), or on the
         * click's own panel-relative position when there's no widget at
         * all (see panel_menu_open_tree_lazy()'s owner_widget-may-be-NULL
         * handling). */
        if (w) {
            panel_menu_open(p, w, 0, w->len, NULL, 0, NULL, NULL);
        } else {
            panel_menu_open(p, NULL, axis_pos, 0, NULL, 0, NULL, NULL);
        }
    }
}

/* Updates p's generic hover-highlight state (see panel_widget_hover_local_x()/
 * panel_widget_hover_local_y() in xispanel.h) from a MotionNotify's axis/
 * cross-axis position -- same widget lookup dispatch_button() uses for
 * clicks. Only marks the panel dirty when the hovered widget or its
 * local_x/local_y actually changed, so a stream of MotionNotify events
 * over the *same* spot (X can resend these) isn't a repaint each time. */
/* Adds w's physical rectangle (a couple of pixels of slack for any
 * highlight drawn right on its edge) to the hover-dirty area. */
static void panel_mark_hover_dirty(Panel *p, const PanelWidget *w)
{
    if (!w) {
        return;
    }
    int x, y, ww, hh;
    widget_physical_rect(p, w, &x, &y, &ww, &hh);
    int x0 = x - 2 < 0 ? 0 : x - 2, y0 = y - 2 < 0 ? 0 : y - 2;
    int x1 = x + ww + 2 > p->w ? p->w : x + ww + 2, y1 = y + hh + 2 > p->h ? p->h : y + hh + 2;
    if (!p->hover_dirty) {
        p->hd_x0 = x0;
        p->hd_y0 = y0;
        p->hd_x1 = x1;
        p->hd_y1 = y1;
        p->hover_dirty = 1;
        return;
    }
    if (x0 < p->hd_x0) p->hd_x0 = x0;
    if (y0 < p->hd_y0) p->hd_y0 = y0;
    if (x1 > p->hd_x1) p->hd_x1 = x1;
    if (y1 > p->hd_y1) p->hd_y1 = y1;
}

static void panel_update_hover(Panel *p, int axis_pos, int cross_pos)
{
    PanelWidget *hit = panel_widget_at(p, axis_pos, cross_pos);
    int local_x = 0, local_y = 0;
    if (hit) {
        widget_local_coords(hit, axis_pos, cross_pos, &local_x, &local_y);
    }
    if (hit != p->hover_widget || (hit && (local_x != p->hover_local_x || local_y != p->hover_local_y))) {
        panel_mark_hover_dirty(p, p->hover_widget);
        panel_mark_hover_dirty(p, hit);
        p->hover_widget = hit;
        p->hover_local_x = local_x;
        p->hover_local_y = local_y;
    }
}

/* Clears p's hover-highlight state (pointer left the panel entirely) --
 * called from LeaveNotify, alongside tooltip_notice_leave(). */
static void panel_clear_hover(Panel *p)
{
    if (p->hover_widget) {
        panel_mark_hover_dirty(p, p->hover_widget);
        p->hover_widget = NULL;
    }
}

void panel_hover_set(Panel *p, PanelWidget *w, int local_x, int local_y)
{
    if (!w) {
        panel_clear_hover(p);
        return;
    }
    panel_update_hover(p, w->x + local_x, w->y + local_y);
}

void panel_click_at(Panel *p, int button, int axis_pos, int cross_pos)
{
    int horiz = (p->edge == EDGE_TOP || p->edge == EDGE_BOTTOM);
    int x = horiz ? axis_pos : cross_pos;
    int y = horiz ? cross_pos : axis_pos;
    tooltip_close();
    dispatch_button(p, button, x, y, p->x + x, p->y + y);
}

void panel_autohide_hold(Panel *p, int hold)
{
    if (hold) {
        panel_autohide_enter(p);
    } else {
        panel_autohide_leave(p);
    }
}

int panel_list(Panel **out, int max)
{
    int n = 0;
    for (int i = 0; i < MAX_PANELS && n < max; i++) {
        if (g_panels[i].in_use) {
            out[n++] = &g_panels[i];
        }
    }
    return n;
}

/* A drag entering/moving over/leaving p (xdnd.c) -- the crossing and
 * motion events a drag's pointer grab keeps from reaching the panel. */
void panel_dnd_enter(Panel *p)
{
    panel_autohide_enter(p);
}

void panel_dnd_hover(Panel *p, int axis_pos, int cross_pos)
{
    panel_update_hover(p, axis_pos, cross_pos);
}

void panel_dnd_leave(Panel *p)
{
    panel_autohide_leave(p);
    panel_clear_hover(p);
}

/* How long to coalesce a stream of ConfigureNotify (window move/resize)
 * events before re-polling the widgets -- a drag emits one per pointer
 * motion, and only the window's *resting* output actually matters, so
 * rebuilding the task list on every motion would be pure waste. See the
 * ConfigureNotify handling in the main loop. */
#define WATCH_GEOMETRY_DEBOUNCE_MS 200

/* Lowers every ticking widget's next tick to at_ms (never raises it), so
 * the existing tick loop re-polls them at that time and each reports
 * whether anything it draws actually changed. Turns a WM property or
 * geometry change into an immediate (at_ms = now) or debounced (at_ms =
 * now + WATCH_GEOMETRY_DEBOUNCE_MS) re-poll without any extra timer, since
 * next_tick_ms already feeds the main loop's soonest-wake computation. */
enum repoll_filter { REPOLL_ALL, REPOLL_WM, REPOLL_ASYNCMD, REPOLL_TYPE };
static void schedule_repoll_filtered(uint64_t at_ms, enum repoll_filter filter, const char *type_name)
{
    g_dbg_repolls++;
    for (int i = 0; i < MAX_PANELS; i++) {
        if (!g_panels[i].in_use) {
            continue;
        }
        for (int j = 0; j < g_panels[i].n_widgets; j++) {
            PanelWidget *w = &g_panels[i].widgets[j];
            if (filter == REPOLL_WM && !w->ops->wm_state) {
                continue;
            }
            if (filter == REPOLL_ASYNCMD && !w->ops->asyncmd_user) {
                continue;
            }
            if (filter == REPOLL_TYPE && strcmp(w->ops->type_name, type_name) != 0) {
                continue;
            }
            if (w->ops->on_tick && w->next_tick_ms != 0 && w->next_tick_ms > at_ms) {
                w->next_tick_ms = at_ms;
            }
        }
    }
}

/* WM property/geometry events: only window-state widgets care. */
static void schedule_widget_repoll(uint64_t at_ms)
{
    schedule_repoll_filtered(at_ms, REPOLL_WM, NULL);
}

static void schedule_asyncmd_repoll(uint64_t at_ms)
{
    schedule_repoll_filtered(at_ms, REPOLL_ASYNCMD, NULL);
}

static void schedule_type_repoll(uint64_t at_ms, const char *type_name)
{
    schedule_repoll_filtered(at_ms, REPOLL_TYPE, type_name);
}

/* 1 if envvar `name` is set to anything other than "" or "0" -- used
 * below by a handful of XISPANEL_DISABLE_* debug toggles, one per
 * subsystem that keeps running/polling in the background regardless of
 * which widgets are configured (some, notably ewmh_watch_init()'s
 * property/geometry watching, run even with zero panels at all). Meant
 * for bisecting a CPU-usage report by process of elimination (run with
 * one disabled at a time, see which one it was), not for end-user
 * configuration -- there's no config-file equivalent on purpose. */
static int env_flag(const char *name)
{
    const char *v = getenv(name);
    return v && v[0] && strcmp(v, "0") != 0;
}

static int run_as_daemon(const char *sockpath)
{
    int disable_ewmh_watch = env_flag("XISPANEL_DISABLE_EWMH_WATCH");
    int disable_modtap = env_flag("XISPANEL_DISABLE_MODTAP");
    int disable_sni = env_flag("XISPANEL_DISABLE_SNI");
    int disable_mpris = env_flag("XISPANEL_DISABLE_MPRIS");
    int disable_notifd = env_flag("XISPANEL_DISABLE_NOTIFD");
    g_dbg_wakes = env_flag("XISPANEL_DEBUG_WAKES");
    if (disable_ewmh_watch || disable_modtap || disable_sni || disable_mpris || disable_notifd) {
        fprintf(stderr,
                "xispanel: debug subsystem disable flags active:%s%s%s%s%s\n",
                disable_ewmh_watch ? " EWMH_WATCH" : "", disable_modtap ? " MODTAP" : "",
                disable_sni ? " SNI" : "", disable_mpris ? " MPRIS" : "", disable_notifd ? " NOTIFD" : "");
    }

    g_dpy = XOpenDisplay(NULL);
    if (!g_dpy) {
        fprintf(stderr, "xispanel: could not open the X display\n");
        return 1;
    }
    XSetErrorHandler(x_error_handler);
    g_cw_ok = cwatch_init(g_dpy);
    g_screen = DefaultScreen(g_dpy);
    g_root = RootWindow(g_dpy, g_screen);

    imlib_context_set_display(g_dpy);
    imlib_context_set_visual(DefaultVisual(g_dpy, g_screen));
    imlib_context_set_colormap(DefaultColormap(g_dpy, g_screen));
    imlib_context_set_anti_alias(1);
    imlib_context_set_dither(1);
    /* Every decode is copied into a cairo surface and freed right away
     * (xis_icon_load_image()), so Imlib2's own decoded-image cache (4 MB by
     * default) would only ever hold dead pixels. */
    imlib_set_cache_size(0);

    ewmh_init_atoms();
    density_init();     /* X-DENSITY (see TESTS/X-DENSITY.md) -- must come after g_screen/g_root are set above */
    panel_compositor_watch_init(); /* live _NET_WM_CM_S<screen> tracking, see its own doc comment */
    if (!disable_modtap) {
        modtap_init(); /* bare-modifier ("tap Meta alone") hotkeys, see hotkey.c/modtap.c */
    }
    toast_init(); /* wires notifd.c's arrived callback to the toast popups, see toast.c */
    xdnd_init();  /* before reload_all_panels(): panel windows get XdndAware at creation */
    g_atom_net_wm_state = XInternAtom(g_dpy, "_NET_WM_STATE", False);
    g_atom_net_wm_state_skip_taskbar = XInternAtom(g_dpy, "_NET_WM_STATE_SKIP_TASKBAR", False);
    g_atom_net_wm_state_skip_pager = XInternAtom(g_dpy, "_NET_WM_STATE_SKIP_PAGER", False);
    g_atom_net_wm_desktop = XInternAtom(g_dpy, "_NET_WM_DESKTOP", False);

    int rr_error_base;
    if (!XRRQueryExtension(g_dpy, &g_rr_event_base, &rr_error_base)) {
        fprintf(stderr, "xispanel: RandR extension unavailable, named outputs won't work\n");
        g_rr_event_base = -1;
    } else {
        XRRSelectInput(g_dpy, g_root, RRScreenChangeNotifyMask);
    }

    /* Lock-key state changes (Caps/Num) as events, so the lockkeys
     * widget does not have to poll XkbGetState() four times a second:
     * XkbStateNotify re-polls the ticking widgets, same as a WM
     * property change, and the widget's own tick is just a fallback. */
    {
        int xkb_opcode, xkb_error, xkb_major = XkbMajorVersion, xkb_minor = XkbMinorVersion;
        if (XkbQueryExtension(g_dpy, &xkb_opcode, &g_xkb_event_base, &xkb_error, &xkb_major, &xkb_minor)) {
            XkbSelectEventDetails(g_dpy, XkbUseCoreKbd, XkbStateNotify,
                                  XkbModifierStateMask, XkbModifierStateMask);
        } else {
            g_xkb_event_base = -1;
        }
    }

    unlink(sockpath);
    int listenfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_un addr;
    if (build_sockaddr_un(&addr, sockpath) != 0) {
        return 1;
    }
    if (bind(listenfd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(listenfd, 16) != 0) {
        perror("xispanel: bind/listen");
        return 1;
    }
    chmod(sockpath, 0600);

    signal(SIGINT, handle_signal);
    signal(SIGTERM, handle_signal);
    signal(SIGPIPE, SIG_IGN);
    /* run_detached()'s children (launcher widget clicks) are never
     * waitpid()'d -- ignoring SIGCHLD makes the kernel reap them itself
     * instead of leaving zombies, same pattern xisback uses. */
    signal(SIGCHLD, SIG_IGN);
    fcntl(listenfd, F_SETFD, FD_CLOEXEC);
    fcntl(ConnectionNumber(g_dpy), F_SETFD, FD_CLOEXEC);

    write_default_config_if_missing();
    /* Font/icon theme come out of the config file itself, so this has to
     * follow write_default_config_if_missing() (there may not have been a
     * file to scan before it) and precede reload_all_panels() (widgets
     * measure their text at creation time). */
    config_scan_globals();
    if (init_font(g_font_family) != 0) {
        fprintf(stderr, "xispanel: could not resolve a default font via fontconfig\n");
    } else if (g_font_family[0]) {
        fprintf(stderr, "xispanel: using configured font '%s'\n", g_font_family);
    }
    pango_text_init(g_font_family);

    /* One forced poll before the very first resolve_output_geometry()
     * call (inside reload_all_panels() below): the X server's own RandR
     * cache can still be missing/stale EDID data this early in a fresh
     * session, with no CRTC/topology change ever generated to say so --
     * see xis_list_outputs()'s own doc comment on `forced`, and
     * resolve_output_geometry()'s comment on why its own per-call
     * lookup deliberately stays uncached-forcing. One forced read here
     * is enough for the rest of the session -- it updates the
     * server-wide cache (not per-client), and this program's own
     * RandR-change-event reaction (see XRRSelectInput() above) keeps it
     * current after that. */
    {
        XisOutput warm[XIS_MAX_OUTPUTS];
        xis_list_outputs(g_dpy, warm, XIS_MAX_OUTPUTS, 1);
    }

    reload_all_panels();
    theme_watch_init();
    a11y_init(); /* after the panels exist: the bridge may query them right away */
    /* Watch the root + every client window for the properties the polling
     * widgets (tasklist/winctl/globalmenu) care about, so they re-poll the
     * instant one changes rather than only on their slow fallback tick --
     * see ewmh_watch_init() and the PropertyNotify handling below. */
    if (!disable_ewmh_watch) {
        ewmh_watch_init();
    }
    XFlush(g_dpy);

    int xfd = ConnectionNumber(g_dpy);
    int modtapfd = modtap_fd();
    while (!g_quit) {
        fd_set rfds;
        FD_ZERO(&rfds);
        fd_set efds; /* exceptional set: only storage_events' mountinfo fd */
        FD_ZERO(&efds);
        FD_SET(listenfd, &rfds);
        FD_SET(xfd, &rfds);
        int maxfd = listenfd > xfd ? listenfd : xfd;
        if (modtapfd >= 0) {
            FD_SET(modtapfd, &rfds);
            if (modtapfd > maxfd) {
                maxfd = modtapfd;
            }
        }
        /* Re-read each iteration, unlike the fds above: the tray's bus
         * connection is established lazily inside the first sni_poll(),
         * so this is -1 for the first few passes and valid afterwards. */
        int snifd = disable_sni ? -1 : sni_fd();
        if (snifd >= 0) {
            FD_SET(snifd, &rfds);
            if (snifd > maxfd) {
                maxfd = snifd;
            }
        }
        int notifdfd = disable_notifd ? -1 : notifd_fd();
        if (notifdfd >= 0) {
            FD_SET(notifdfd, &rfds);
            if (notifdfd > maxfd) {
                maxfd = notifdfd;
            }
        }
        /* Job progress is part of the notification side: same flag. */
        int jobfd = disable_notifd ? -1 : jobviewd_fd();
        if (jobfd >= 0) {
            FD_SET(jobfd, &rfds);
            if (jobfd > maxfd) {
                maxfd = jobfd;
            }
        }
        /* Same "re-read every iteration" reasoning as snifd above: -1
         * until pactl subscribe is actually running, which only happens
         * lazily (and gets re-tried on its own backoff after a crash --
         * see audio_events_fd()). */
        int audiofd = audio_events_fd();
        if (audiofd >= 0) {
            FD_SET(audiofd, &rfds);
            if (audiofd > maxfd) {
                maxfd = audiofd;
            }
        }
        if (g_theme_watch_fd >= 0) {
            FD_SET(g_theme_watch_fd, &rfds);
            if (g_theme_watch_fd > maxfd) {
                maxfd = g_theme_watch_fd;
            }
        }
        int xgfd = xisguard_events_fd();
        if (xgfd >= 0) {
            FD_SET(xgfd, &rfds);
            if (xgfd > maxfd) {
                maxfd = xgfd;
            }
        }
        /* Whatever external commands the widgets currently have in
         * flight (asyncmd.c) -- a varying set each iteration, so this
         * adds them wholesale rather than tracking individual fds here. */
        maxfd = asyncmd_fds(&rfds, maxfd);
        /* Removable-device events: inotify on /dev into rfds,
         * mountinfo into efds (see storage_events.c). */
        maxfd = storage_events_fds(&rfds, &efds, maxfd);

        uint64_t now = now_ms();
        long timeout_ms = -1;
        int any_animating = 0;
        uint64_t soonest_tick = 0;

        for (int i = 0; i < MAX_PANELS; i++) {
            Panel *p = &g_panels[i];
            if (!p->in_use) {
                continue;
            }
            if (p->mode == MODE_AUTOHIDE && (p->ah_state == AH_SHOWING || p->ah_state == AH_HIDING || p->ah_hide_deadline_ms)) {
                any_animating = 1;
            }
            for (int j = 0; j < p->n_widgets; j++) {
                uint64_t t = p->widgets[j].next_tick_ms;
                if (t != 0 && (soonest_tick == 0 || t < soonest_tick)) {
                    soonest_tick = t;
                }
            }
        }
        if (any_animating) {
            timeout_ms = 33;
        }
        if (soonest_tick != 0) {
            long delta = (long)(soonest_tick > now ? soonest_tick - now : 0);
            if (timeout_ms < 0 || delta < timeout_ms) {
                timeout_ms = delta;
            }
        }
        uint64_t tooltip_wake = tooltip_next_wake_ms();
        if (tooltip_wake != 0) {
            long delta = (long)(tooltip_wake > now ? tooltip_wake - now : 0);
            if (timeout_ms < 0 || delta < timeout_ms) {
                timeout_ms = delta;
            }
        }
        uint64_t menu_wake = panel_menu_next_wake_ms();
        if (menu_wake != 0) {
            long delta = (long)(menu_wake > now ? menu_wake - now : 0);
            if (timeout_ms < 0 || delta < timeout_ms) {
                timeout_ms = delta;
            }
        }
        uint64_t toast_wake = toast_next_wake_ms();
        if (toast_wake != 0) {
            long delta = (long)(toast_wake > now ? toast_wake - now : 0);
            if (timeout_ms < 0 || delta < timeout_ms) {
                timeout_ms = delta;
            }
        }
        uint64_t launchfx_wake = launchfx_next_wake_ms();
        if (launchfx_wake != 0) {
            long delta = (long)(launchfx_wake > now ? launchfx_wake - now : 0);
            if (timeout_ms < 0 || delta < timeout_ms) {
                timeout_ms = delta;
            }
        }
        uint64_t xdnd_wake = xdnd_next_wake_ms();
        if (xdnd_wake != 0) {
            long delta = (long)(xdnd_wake > now ? xdnd_wake - now : 0);
            if (timeout_ms < 0 || delta < timeout_ms) {
                timeout_ms = delta;
            }
        }

        if (g_rr_reload_due != 0) {
            long delta = (long)(g_rr_reload_due > now ? g_rr_reload_due - now : 0);
            if (timeout_ms < 0 || delta < timeout_ms) {
                timeout_ms = delta;
            }
        }
        if (g_theme_reload_due != 0) {
            long delta = (long)(g_theme_reload_due > now ? g_theme_reload_due - now : 0);
            if (timeout_ms < 0 || delta < timeout_ms) {
                timeout_ms = delta;
            }
        }
        uint64_t storage_wake = storage_events_next_wake_ms();
        if (storage_wake != 0) {
            long delta = (long)(storage_wake > now ? storage_wake - now : 0);
            if (timeout_ms < 0 || delta < timeout_ms) {
                timeout_ms = delta;
            }
        }

        /* The bus pollers declare retry wakes while their fd is -1
         * (not connected / not owning the name yet -- once the fd
         * exists, bus traffic wakes select() itself), same folding
         * as storage_wake above. */
        {
            uint64_t wakes[3];
            wakes[0] = disable_sni ? 0 : sni_next_wake_ms();
            wakes[1] = disable_notifd ? 0 : notifd_next_wake_ms();
            wakes[2] = disable_notifd ? 0 : jobviewd_next_wake_ms();
            for (int i = 0; i < 3; i++) {
                if (wakes[i] != 0) {
                    long delta = (long)(wakes[i] > now ? wakes[i] - now : 0);
                    if (timeout_ms < 0 || delta < timeout_ms) {
                        timeout_ms = delta;
                    }
                }
            }
        }

        /* Safety net only: everything that needs a periodic wake now
         * declares one above, so this just bounds how long a missed
         * path could starve (the original 1000ms version existed
         * because the bus pollers had no fd in the select() set and a
         * real Notify() timed out against a spacer-only panel). 12s
         * keeps that bound without waking an idle panel every second. */
        if (timeout_ms < 0) {
            timeout_ms = 12000;
        }
        maxfd = a11y_fds(&rfds, maxfd, &timeout_ms);
        /* A round-trip made since the last drain (a property read, a
         * widget tick) may have pulled events into Xlib's own queue,
         * leaving the socket empty: select() would sleep on them until
         * some unrelated event arrived (a click's release, say). */
        int x_queued = XEventsQueued(g_dpy, QueuedAlready) > 0;
        if (x_queued) {
            timeout_ms = 0;
        }

        struct timeval tv;
        struct timeval *tvp = NULL;
        if (timeout_ms >= 0) {
            tv.tv_sec = timeout_ms / 1000;
            tv.tv_usec = (timeout_ms % 1000) * 1000;
            tvp = &tv;
        }

        int r = select(maxfd + 1, &rfds, NULL, &efds, tvp);
        if (r == 0) {
            g_dbg_timeout_wakes++;
        } else if (r > 0) {
            g_dbg_fd_wakes++;
            if (g_dbg_wakes) {
                if (FD_ISSET(xfd, &rfds)) g_dbg_fd_src[0]++;
                if (snifd >= 0 && FD_ISSET(snifd, &rfds)) g_dbg_fd_src[1]++;
                if (notifdfd >= 0 && FD_ISSET(notifdfd, &rfds)) g_dbg_fd_src[2]++;
                if (jobfd >= 0 && FD_ISSET(jobfd, &rfds)) g_dbg_fd_src[3]++;
                if (audiofd >= 0 && FD_ISSET(audiofd, &rfds)) g_dbg_fd_src[4]++;
                if (xgfd >= 0 && FD_ISSET(xgfd, &rfds)) g_dbg_fd_src[5]++;
                if (g_theme_watch_fd >= 0 && FD_ISSET(g_theme_watch_fd, &rfds)) g_dbg_fd_src[7]++;
            }
        }
        a11y_dispatch(r > 0 ? &rfds : NULL);
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }

        if (r > 0 && g_theme_watch_fd >= 0 && FD_ISSET(g_theme_watch_fd, &rfds)) {
            theme_watch_drain();
        }
        if (g_theme_reload_due != 0 && now_ms() >= g_theme_reload_due && !XPending(g_dpy)) {
            g_theme_reload_due = 0;
            g_central_theme_resolved = 0;
            g_central_theme_dir[0] = '\0';
            config_scan_globals();
            init_font(g_font_family);
            pango_text_init(g_font_family);
            reload_all_panels();
            theme_watch_arm();
            XFlush(g_dpy);
        }
        if (g_rr_reload_due != 0 && now_ms() >= g_rr_reload_due && !XPending(g_dpy)) {
            g_rr_reload_due = 0;
            reload_all_panels();
            XFlush(g_dpy);
        }

        if (r > 0 && FD_ISSET(listenfd, &rfds)) {
            int cfd = accept(listenfd, NULL, NULL);
            if (cfd >= 0) {
                struct timeval tvto = {5, 0};
                setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tvto, sizeof(tvto));
                setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tvto, sizeof(tvto));
                char reqbuf[IPC_MAX_LEN];
                ssize_t n = read(cfd, reqbuf, sizeof(reqbuf) - 1);
                if (n > 0) {
                    reqbuf[n] = 0;
                    char resp[IPC_MAX_LEN];
                    handle_ipc_message(reqbuf, resp, sizeof(resp));
                    /* GET_NOTIFICATIONS can fill tens of KB -- a single
                     * write() to a stream socket is allowed to send less
                     * than asked, so this has to loop until it's all out
                     * (or the client's gone) rather than assuming one call
                     * covers it, unlike every other command's tiny reply. */
                    size_t resp_len = strlen(resp);
                    size_t sent = 0;
                    while (sent < resp_len) {
                        ssize_t w = write(cfd, resp + sent, resp_len - sent);
                        if (w < 0) {
                            if (errno == EINTR) {
                                continue;
                            }
                            perror("xispanel: write");
                            break;
                        }
                        sent += (size_t)w;
                    }
                }
                close(cfd);
            }
        }

        if ((r > 0 && FD_ISSET(xfd, &rfds)) || x_queued) {
            while (XPending(g_dpy)) {
                XEvent ev;
                XNextEvent(g_dpy, &ev);
                g_dbg_x_events++;
                if (g_dbg_wakes && ev.type >= 0 && ev.type < 64) {
                    g_dbg_ev_by_type[ev.type]++;
                }
                if (g_dbg_wakes && ev.type == ClientMessage) {
                    char *an = XGetAtomName(g_dpy, ev.xclient.message_type);
                    fprintf(stderr, "xispanel clientmsg: win=0x%lx type=%s\n", ev.xclient.window, an ? an : "?");
                    if (an) {
                        XFree(an);
                    }
                }
                if (g_dbg_wakes && ev.type == PropertyNotify) {
                    char *an = XGetAtomName(g_dpy, ev.xproperty.atom);
                    fprintf(stderr, "xispanel prop: win=0x%lx atom=%s\n", ev.xproperty.window, an ? an : "?");
                    if (an) {
                        XFree(an);
                    }
                }
                if (container_watch_event(&ev)) {
                    /* a raw press seen for the open container -- see container_watch_event() */
                } else if (edge_catcher_filter(&ev)) {
                    /* catcher <-> bar crossing -- see edge_catcher_filter() */
                } else if (g_xkb_event_base >= 0 && ev.type == g_xkb_event_base) {
                    /* lock-key/modifier state changed -- see the
                     * XkbSelectEventDetails() at startup */
                    schedule_type_repoll(now_ms(), "lockkeys");
                } else if (g_rr_event_base >= 0 && ev.type == g_rr_event_base + RRScreenChangeNotify) {
                    XRRUpdateConfiguration(&ev);
                    g_rr_reload_due = now_ms() + RR_RELOAD_SETTLE_MS;
                } else if (density_handle_xfixes_event(&ev)) {
                    /* the _X_DENSITY_MANAGER_S<screen> selection appeared/
                     * disappeared -- see density.c/TESTS/X-DENSITY.md */
                } else if (panel_compositor_handle_xfixes_event(&ev)) {
                    /* _NET_WM_CM_S<screen> appeared/disappeared -- every
                     * panel's corner-rounding method may need to switch,
                     * see panel_compositor_handle_xfixes_event()'s doc
                     * comment above panel_compositor_watch_init() */
                } else if (hotkey_handle_event(&ev)) {
                    /* consumed by a registered global hotkey -- see hotkey.c */
                } else if (thumb_handle_event(&ev)) {
                    /* an XDamage notification for a watched thumbnail window --
                     * see thumb.c/tooltip.c's tooltip_tick() */
                } else if (panel_menu_handle_event(&ev)) {
                    /* consumed by the open context menu */
                } else if (edit_handle_event(&ev)) {
                    /* edit mode: drags, central window, swallowed panel clicks */
                } else if (keynav_handle_event(&ev)) {
                    /* keyboard navigation of a panel -- see keynav.c */
                } else if (container_handle_event(&ev)) {
                    /* Escape / click-outside / owner-icon click closed the
                     * open container popup -- see container_handle_event() */
                } else if (tooltip_handle_event(&ev)) {
                    /* consumed by the tooltip popup (just Expose -- it
                     * takes no grab and never handles clicks) */
                } else if (toast_handle_event(&ev)) {
                    /* consumed by a toast popup (click-to-dismiss, Expose) */
                } else if (launchfx_handle_event(&ev)) {
                    /* consumed by the launch-feedback zoom+fade popup (Expose only) */
                } else if (xdnd_handle_event(&ev)) {
                    /* a drag passing over a panel -- see xdnd.c */
                } else if (ev.type == ButtonPress) {
                    int is_sensor = 0;
                    Panel *p = find_panel_by_window(ev.xbutton.window, &is_sensor);
                    if (p && !is_sensor) {
                        tooltip_close();
                        unsigned int b = ev.xbutton.button;
                        if (b >= 4 && b <= 7) {
                            /* wheel: X reports each notch as a press, there is no "release" gesture */
                            dispatch_button(p, (int)b, ev.xbutton.x, ev.xbutton.y, ev.xbutton.x_root, ev.xbutton.y_root);
                        } else {
                            /* real buttons fire on release (see ButtonRelease below) */
                            g_press_win = ev.xbutton.window;
                            g_press_button = b;
                            int horiz = (p->edge == EDGE_TOP || p->edge == EDGE_BOTTOM);
                            g_press_axis = horiz ? ev.xbutton.x : ev.xbutton.y;
                            g_press_cross = horiz ? ev.xbutton.y : ev.xbutton.x;
                            g_drag_widget = NULL;
                            g_drag_refused = 0;
                        }
                    }
                } else if (ev.type == ButtonRelease) {
                    Window pw = g_press_win;
                    unsigned int pb = g_press_button;
                    g_press_win = None;
                    g_press_button = 0;
                    int is_sensor = 0;
                    Panel *p = find_panel_by_window(ev.xbutton.window, &is_sensor);
                    PanelWidget *dw = panel_drag_widget(p);
                    g_drag_widget = NULL;
                    if (dw) {
                        dw->ops->drag_end(dw);
                    } else if (p && !is_sensor && pw == ev.xbutton.window && pb == ev.xbutton.button &&
                        ev.xbutton.x >= 0 && ev.xbutton.y >= 0 && ev.xbutton.x < p->w && ev.xbutton.y < p->h) {
                        dispatch_button(p, (int)pb, ev.xbutton.x, ev.xbutton.y, ev.xbutton.x_root, ev.xbutton.y_root);
                    }
                } else if (ev.type == MotionNotify) {
                    int is_sensor = 0;
                    Panel *p = find_panel_by_window(ev.xmotion.window, &is_sensor);
                    if (p && !is_sensor) {
                        int axis_pos = (p->edge == EDGE_TOP || p->edge == EDGE_BOTTOM) ? ev.xmotion.x : ev.xmotion.y;
                        int cross_pos = (p->edge == EDGE_TOP || p->edge == EDGE_BOTTOM) ? ev.xmotion.y : ev.xmotion.x;
                        if (!((ev.xmotion.state & Button1Mask) && g_press_win == ev.xmotion.window &&
                              panel_drag_motion(p, axis_pos))) {
                            tooltip_notice_motion(p, axis_pos, cross_pos);
                            panel_update_hover(p, axis_pos, cross_pos);
                        }
                    }
                } else if (ev.type == EnterNotify) {
                    int is_sensor = 0;
                    Panel *p = find_panel_by_window(ev.xcrossing.window, &is_sensor);
                    if (p) {
                        panel_autohide_enter(p);
                    }
                    /* Also (re)establish the hover state from the crossing
                     * event's own coordinates, instead of waiting for the
                     * next MotionNotify: after the implicit grab of a
                     * click ends, X delivers an EnterNotify(NotifyUngrab)
                     * and *no* motion event if the pointer hasn't moved,
                     * so anything drawn only while hovered (winctl's
                     * collapse_buttons=) would otherwise stay hidden until
                     * the pointer was jiggled. */
                    if (p && !is_sensor) {
                        int horiz = (p->edge == EDGE_TOP || p->edge == EDGE_BOTTOM);
                        panel_update_hover(p, horiz ? ev.xcrossing.x : ev.xcrossing.y,
                                           horiz ? ev.xcrossing.y : ev.xcrossing.x);
                    }
                } else if (ev.type == LeaveNotify) {
                    int is_sensor = 0;
                    Panel *p = find_panel_by_window(ev.xcrossing.window, &is_sensor);
                    /* NotifyGrab/NotifyUngrab crossings are the pointer
                     * grab a click implicitly takes and releases, not the
                     * pointer actually leaving the panel -- treating them
                     * as a real leave dropped the hover state on every
                     * click. */
                    if (p && !is_sensor && ev.xcrossing.mode == NotifyNormal) {
                        panel_autohide_leave(p);
                        tooltip_notice_leave(p);
                        panel_clear_hover(p);
                    }
                } else if (ev.type == Expose) {
                    int is_sensor = 0;
                    Panel *p = find_panel_by_window(ev.xexpose.window, &is_sensor);
                    if (p && !is_sensor) {
                        p->dirty = 1;
                    }
                } else if (ev.type == PropertyNotify && density_property_dispatch(&ev.xproperty)) {
                    /* consumed: _X_DENSITY_REQUESTED on one of our own panel
                     * windows -- see density.c/TESTS/X-DENSITY.md */
                } else if (ev.type == PropertyNotify && ewmh_is_kiwm_window_gap_event(&ev.xproperty)) {
                    ewmh_cache_invalidate(ev.xproperty.window, ev.xproperty.atom);
                    panels_update_wm_gap();
                } else if (ev.type == PropertyNotify) {
                    ewmh_cache_invalidate(ev.xproperty.window, ev.xproperty.atom);
                    /* A WM property the polling widgets depend on changed
                     * (active window, client list, current desktop, or a
                     * window's title/max/min state/desktop) -- re-poll every
                     * ticking widget this iteration instead of waiting out
                     * its fallback interval. Each on_tick still returns
                     * "changed?" so a spurious event that doesn't actually
                     * alter anything drawn costs a cheap re-read, not a
                     * repaint. See ewmh_watch_init(). */
                    int client_list_changed = 0;
                    if (ewmh_property_event_is_relevant(&ev.xproperty, &client_list_changed)) {
                        if (client_list_changed) {
                            ewmh_watch_windows(); /* start watching any newly-mapped windows */
                        }
                        schedule_widget_repoll(now_ms());
                        /* Same trigger tasklist/winctl re-poll on: a window's
                         * maximize state (or the client list/current desktop)
                         * may have just changed, which is exactly what
                         * square_when_maximized= needs to re-check. */
                        for (int pi = 0; pi < MAX_PANELS; pi++) {
                            if (g_panels[pi].in_use) {
                                panel_update_squared_for_maximized(&g_panels[pi]);
                            }
                        }
                    }
                } else if (ev.type == ConfigureNotify) {
                    /* A top-level window moved/resized (SubstructureNotify on
                     * root) -- the only signal for a window changing output,
                     * which has no property to watch. Debounced: a drag emits
                     * a continuous stream, and only the resting position's
                     * output matters, so coalesce into at most one re-poll
                     * per WATCH_GEOMETRY_DEBOUNCE_MS. */
                    schedule_widget_repoll(now_ms() + WATCH_GEOMETRY_DEBOUNCE_MS);
                    /* a restack (fullscreen window raised over the bar)
                     * arrives as this too: keep the catcher under the bar */
                    if (ev.xconfigure.event == g_root) {
                        for (int pi = 0; pi < MAX_PANELS; pi++) {
                            if (g_panels[pi].in_use && g_panels[pi].edge_win != None &&
                                ev.xconfigure.window != g_panels[pi].edge_win) {
                                panel_restack_edge_catcher(&g_panels[pi]);
                            }
                        }
                    }
                }
            }
        }

        if (modtapfd >= 0 && r > 0 && FD_ISSET(modtapfd, &rfds)) {
            modtap_process();
        }

        now = now_ms();
        tooltip_tick(now);
        panel_menu_tick(now);
        toast_tick(now);
        launchfx_tick(now);
        xdnd_tick(now);
        /* mpris feeds tooltips only (no widget paints it), so it doesn't
         * mark panels dirty. sni feeds the tray widget's paint, so a
         * change there does -- and since any panel could host a tray
         * widget, mark them all (tray changes are rare, so the occasional
         * repaint of a tray-less panel is cheaper than tracking which
         * panel owns the tray). notifd's badge latency is covered by the
         * notif widget's own on_tick polling unread count. */
        if (snifd >= 0 && r > 0 && FD_ISSET(snifd, &rfds)) {
            sni_wake();
        }
        if (audiofd >= 0 && r > 0 && FD_ISSET(audiofd, &rfds)) {
            audio_events_poll();
            /* The event invalidated the pulse snapshot; re-poll the
             * widgets so the volume icon follows now instead of on
             * its 5s fallback tick. The fresh snapshot lands via
             * asyncmd, whose completion re-polls again. */
            schedule_type_repoll(now, "volume");
            schedule_type_repoll(now, "tasklist"); /* per-window audio indicator */
        }
        if (xgfd >= 0 && r > 0 && FD_ISSET(xgfd, &rfds)) {
            uint64_t xg_gen = xisguard_events_get()->generation;
            xisguard_events_poll();
            if (xisguard_events_get()->generation != xg_gen) {
                schedule_type_repoll(now, "xisguard");
            }
        }
        int tray_changed = disable_sni ? 0 : sni_poll(now);
        if (!disable_notifd) {
            if (notifdfd >= 0 && r > 0 && FD_ISSET(notifdfd, &rfds)) {
                notifd_wake();
            }
            notifd_poll(now);
            if (jobfd >= 0 && r > 0 && FD_ISSET(jobfd, &rfds)) {
                jobviewd_wake();
            }
            jobviewd_poll(now);
        }
        /* Before the widget ticks below, so a command that finished this
         * iteration is already published when they ask for it. A
         * completed run means some widget's data changed, but asyncmd.c
         * has no idea which -- so nudge them all to re-tick now instead
         * of letting the new value sit unpainted until each widget's next
         * natural tick (same mechanism a geometry change uses). */
        if (asyncmd_poll(now)) {
            schedule_asyncmd_repoll(now);
        }
        storage_events_poll(now, r > 0 ? &rfds : NULL, r > 0 ? &efds : NULL);
        g_dbg_iters++;
        if (g_dbg_wakes && now - g_dbg_last_report_ms >= 1000) {
            fprintf(stderr,
                    "xispanel wakes/s: iters=%lu timeout=%lu fd=%lu xevents=%lu repolls=%lu ticks=%lu prop_reads=%lu\n",
                    g_dbg_iters, g_dbg_timeout_wakes, g_dbg_fd_wakes, g_dbg_x_events, g_dbg_repolls, g_dbg_ticks,
                    g_dbg_prop_reads - g_dbg_last_prop_reads);
            g_dbg_iters = g_dbg_repolls = g_dbg_ticks = g_dbg_repaints = 0;
            if (g_dbg_wakes) {
                for (int t = 0; t < 64; t++) {
                    if (g_dbg_ev_by_type[t]) {
                        fprintf(stderr, "xispanel evtype %d: %lu/s\n", t, g_dbg_ev_by_type[t]);
                        g_dbg_ev_by_type[t] = 0;
                    }
                }
            }
            if (g_dbg_wakes) {
                fprintf(stderr, "xispanel fdsrc/s: x=%lu sni=%lu notif=%lu job=%lu audio=%lu xisguard=%lu theme=%lu\n",
                        g_dbg_fd_src[0], g_dbg_fd_src[1], g_dbg_fd_src[2], g_dbg_fd_src[3], g_dbg_fd_src[4],
                        g_dbg_fd_src[5], g_dbg_fd_src[7]);
                memset(g_dbg_fd_src, 0, sizeof(g_dbg_fd_src));
            }
            g_dbg_timeout_wakes = g_dbg_fd_wakes = g_dbg_x_events = 0;
            g_dbg_last_prop_reads = g_dbg_prop_reads;
            g_dbg_last_report_ms = now;
        }
        for (int i = 0; i < MAX_PANELS; i++) {
            Panel *p = &g_panels[i];
            if (!p->in_use) {
                continue;
            }
            if (tray_changed) {
                p->dirty = 1;
            }
            panel_autohide_tick(p, now);
            for (int j = 0; j < p->n_widgets; j++) {
                PanelWidget *w = &p->widgets[j];
                if (w->next_tick_ms != 0 && now >= w->next_tick_ms && w->ops->on_tick) {
                    g_dbg_ticks++;
                    if (w->ops->on_tick(w, now)) {
                        w->panel->dirty = 1; /* the bar it's inlined on, if it is */
                    }
                }
            }
        }
        containers_update_inline();
        for (int i = 0; i < MAX_PANELS; i++) {
            Panel *p = &g_panels[i];
            if (p->in_use && (p->dirty || p->hover_dirty) && p->mapped) {
                /* Hover alone: repaint only the area it dirtied -- unless
                 * relaying out moved or resized anything (a widget may
                 * grow while hovered), which needs the whole panel. */
                int partial = !p->dirty;
                if (partial) {
                    int n = p->n_layout, geo[MAX_WIDGETS * 2][4];
                    for (int k = 0; k < n; k++) {
                        geo[k][0] = p->layout[k]->x;
                        geo[k][1] = p->layout[k]->y;
                        geo[k][2] = p->layout[k]->len;
                        geo[k][3] = p->layout[k]->thickness;
                    }
                    int old_w = p->w, old_h = p->h;
                    panel_layout(p);
                    partial = p->n_layout == n && p->w == old_w && p->h == old_h; /* min_pct= autosize */
                    for (int k = 0; partial && k < n; k++) {
                        partial = geo[k][0] == p->layout[k]->x && geo[k][1] == p->layout[k]->y &&
                                  geo[k][2] == p->layout[k]->len && geo[k][3] == p->layout[k]->thickness;
                    }
                } else {
                    panel_layout(p);
                }
                panel_repaint_clip(p, partial);
            }
        }
        /* Autohide's XMoveWindow/XMapWindow/XUnmapWindow calls above (and
         * panel_autohide_enter()'s, from the event-handling block earlier
         * in this iteration) are buffered by Xlib until something flushes
         * them. Xlib only auto-flushes from XPending()/XNextEvent(), which
         * we only call when the X fd is already readable -- without this,
         * a pure animation/timeout-driven tick (no incoming X event) could
         * sit in the client buffer indefinitely, waiting for unrelated
         * server traffic to nudge it out. */
        XFlush(g_dpy);
    }

    notifd_shutdown();
    panel_container_close_all();
    panel_menu_close();
    tooltip_close();
    for (int i = 0; i < MAX_PANELS; i++) {
        if (g_panels[i].in_use) {
            panel_deactivate(&g_panels[i]);
        }
    }
    close(listenfd);
    unlink(sockpath);
    if (g_font_face) {
        cairo_font_face_destroy(g_font_face);
    }
    if (g_ft_face) {
        FT_Done_Face(g_ft_face);
    }
    if (g_ft_lib) {
        FT_Done_FreeType(g_ft_lib);
    }
    XCloseDisplay(g_dpy);
    return 0;
}

/* ------------------------------------------------------------------ */
/* entry point                                                          */
/* ------------------------------------------------------------------ */

static void usage(const char *prog)
{
    fprintf(stderr, _("usage: %s [options]\n"
            "\n"
            "  --reload    tell the running daemon to reload its config\n"
            "  --quit      stop the running daemon\n"
            "  --focus     focus the panel under the pointer for keyboard navigation\n"
            "  --edit-mode enter panel edit mode in the running daemon\n"
            "  --version   print version and exit\n"
            "\n"
            "With no options, runs as the daemon (or does nothing but report\n"
            "'already running' if one is active). Panels/widgets/theme are\n"
            "configured in $XDG_CONFIG_HOME/xispanel.conf -- see PROTOCOL.md.\n"),
            prog);
}

int main(int argc, char **argv)
{
    /* xis_i18n_init()'s setlocale(LC_ALL, "") covers LC_TIME too, which
     * affects strftime()'s %A/%B (full weekday/month names) -- clock's
     * short "%H:%M" panel format is locale-independent, but its
     * tooltip's full "weekday, day de month de year" isn't. */
    xis_i18n_init("xispanel");

    /* A fixed threshold disables glibc's dynamic one, which rises to the
     * size of any mmapped chunk once it's freed -- after one big transient
     * (a 1024px pixmap decoded just to become a 24px icon) every later
     * multi-MB popup/thumbnail buffer lands in the brk heap and fragments
     * it for good instead of going back to the kernel on free. Measured
     * ~2 MB less RSS with no behaviour change. */
    mallopt(M_MMAP_THRESHOLD, 128 * 1024);

    const char *rundir = getenv("XDG_RUNTIME_DIR");
    if (!rundir || !*rundir) {
        rundir = "/tmp";
    }
    char sockpath[PATH_MAX];
    char lockpath[PATH_MAX];
    snprintf(sockpath, sizeof(sockpath), "%s/xispanel-ctl.sock", rundir);
    snprintf(lockpath, sizeof(lockpath), "%s/xispanel.lock", rundir);

    const char *xdg_config = getenv("XDG_CONFIG_HOME");
    if (xdg_config && *xdg_config) {
        mkdir(xdg_config, 0700);
        snprintf(g_configpath, sizeof(g_configpath), "%s/xispanel.conf", xdg_config);
    } else {
        const char *home = getenv("HOME");
        if (!home || !*home) {
            home = "/tmp";
        }
        char configdir[PATH_MAX - 64]; /* room for "/xispanel.conf" after it */
        snprintf(configdir, sizeof(configdir), "%s/.config", home);
        mkdir(configdir, 0700);
        snprintf(g_configpath, sizeof(g_configpath), "%s/xispanel.conf", configdir);
    }

    if (argc > 1) {
        if (!strcmp(argv[1], "--version")) {
            printf("xispanel %s\n", XISPANEL_VERSION);
            return 0;
        }
        if (!strcmp(argv[1], "-h") || !strcmp(argv[1], "--help")) {
            usage(argv[0]);
            return 0;
        }
        if (!strcmp(argv[1], "--quit")) {
            return ipc_client_request(sockpath, "{\"cmd\":\"QUIT\"}\n");
        }
        if (!strcmp(argv[1], "--focus")) {
            return ipc_client_request(sockpath, "{\"cmd\":\"FOCUS\"}\n");
        }
        if (!strcmp(argv[1], "--edit-mode")) {
            return ipc_client_request(sockpath, "{\"cmd\":\"EDIT_MODE\"}\n");
        }
        if (!strcmp(argv[1], "--reload")) {
            return ipc_client_request(sockpath, "{\"cmd\":\"RELOAD\"}\n");
        }
        fprintf(stderr, _("xispanel: unknown option '%s'\n"), argv[1]);
        usage(argv[0]);
        return 1;
    }

    /* O_CLOEXEC matters here specifically: without it, this fd leaks into
     * every child run_detached() forks (launcher/tasklist/xisserve clicks)
     * and, via exec(), into whatever program they launch -- and since an
     * flock() is held by the open file description, not by a process, a
     * launched GUI app that never closes an inherited fd (most don't
     * bother) keeps this lock held even after xispanel itself has been
     * killed, making a relaunch report "already running" until every
     * program it ever launched also exits. */
    int lockfd = open(lockpath, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (lockfd < 0) {
        perror("xispanel: open lock");
        return 1;
    }
    if (flock(lockfd, LOCK_EX | LOCK_NB) != 0) {
        close(lockfd);
        fprintf(stderr, _("xispanel: already running\n"));
        return 1;
    }

    return run_as_daemon(sockpath);
}
