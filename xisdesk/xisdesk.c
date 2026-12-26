/*
 * xisdesk - desktop-icon layer for KiDesktop.
 *
 * A separate program from xisback (the wallpaper daemon): xisdesk puts
 * one transparent, sticky _NET_WM_WINDOW_TYPE_DESKTOP window over each
 * enabled output and draws a folder's contents on it, in a column-flow
 * grid with kifiles' icon-view metrics. Keeping it separate means the
 * wallpaper daemon stays a wallpaper daemon, and the icon layer can be
 * restarted (or not run at all) without touching the wallpaper.
 *
 * Which outputs get icons, and which folder each shows, is config
 * (~/.config/xisdesk.conf): by default only the primary output shows
 * the XDG Desktop folder, exactly like 0.0.1; `outputs = all`, an
 * explicit output list, and [output:<id>] sections (connector name or
 * the stable "edid:..." identity shared/xis_outputs resolves, the same
 * ids xisback/xispanel configs carry) turn more monitors on, each
 * optionally with its own folder and icon size.
 *
 * The grid avoids panels/docks: _NET_WORKAREA cannot be trusted for
 * this on multi-monitor (kiwm, like other WMs, publishes one rectangle
 * for the whole screen -- the bounding box of every output's usable
 * area, which contains the strip under another output's panel), so
 * xisdesk reads the dock windows themselves (_NET_WM_WINDOW_TYPE_DOCK
 * + _NET_WM_STRUT_PARTIAL, attributed to the output the dock sits on,
 * the way kiwm's compute_output_workarea does) and keeps each grid out
 * of the reserved edges of its own output. Dock map/unmap/move/resize
 * and strut changes are subscribed, so moving a panel reorganizes the
 * icons live.
 *
 * Stacking is deliberately not xisdesk's problem: xisback lowers every
 * layer window right after mapping it, so a restarted xisback lands
 * under the icons on its own, and a restarted xisdesk is stacked by
 * the WM above the desktop layer that is already there. There is no
 * watcher and no restack logic here on purpose -- see README.md.
 *
 * Clicks only land on the icons: each window's input shape is exactly
 * the union of its icon cells, so a click on empty desktop passes
 * through to xisback and its click actions keep working. The price is
 * no rubber-band selection and no empty-area menu; both would need
 * the fullscreen window to eat clicks that are not xisdesk's to eat.
 *
 * Transparency needs a compositor (a 32-bit ARGB window blended over
 * the wallpaper). Without one, the bounding shape is cut to the
 * drawn pixels' alpha mask instead, so the wallpaper still shows
 * around icons and labels; semi-transparent edges fringe a little in
 * that mode, which is the accepted cost of the fallback.
 *
 * No toolkit: Xlib + cairo + Pango, icons through shared/xis_icon --
 * the same themed resolution xispanel uses, so an app looks the same
 * on the desktop as in the panel. What GIO would have provided (mime
 * type -> icon name) is a small extension heuristic here; it covers
 * what realistically sits in a Desktop folder and degrades to
 * text-x-generic for the rest.
 *
 * Colors and font follow the session theme, live: the selection is
 * kitheme's selection_bg/selection_fg/accent (libkitheme compiled in,
 * like kiconf), the label font is xisdesk.conf's font=, else the
 * central KiDesktop theme's colors font=/font_size= (kiconfd.conf's
 * theme=, the file kiwm titlebars read), else kiconfd.conf's
 * font_general=, else Sans; an unset icon_theme= likewise falls back
 * to kiconfd.conf's. kitheme.conf, kiconfd.conf and the central
 * colors file are watched with inotify, so changing the theme in
 * kiconf repaints the desktop without a restart.
 */

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/Xfixes.h>
#include <X11/extensions/Xrandr.h>
#include <X11/extensions/shape.h>
#include <X11/keysym.h>

#include <cairo/cairo-xlib.h>
#include <cairo/cairo.h>
#include <pango/pangocairo.h>

#include "../shared/xis_icon.h"
#include "../shared/xis_launchfx.h"
#include "../kitheme/core/kitheme.h"
#include "../shared/xis_outputs.h"
#include "../shared/xis_spawn.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define XISDESK_VERSION "0.0.3"
#define MAX_ITEMS 512
#define MAX_OUTPUT_CFGS 32
#define DOUBLE_CLICK_MS 400
#define GRID_MARGIN 6 /* kifiles icon view: margin 6, spacing 2, row 4, column 2 */
#define GRID_COL_SPACING 2
#define GRID_ROW_SPACING 4
#define DOCK_RESCAN_DEBOUNCE_MS 50
#define THEME_RELOAD_DEBOUNCE_MS 150
#define FONT_DESC_LEN 256

typedef struct {
    char *filename; /* basename, identity across reloads */
    char *path;     /* full path */
    char *label;    /* display name (.desktop Name=, else filename) */
    char *icon;     /* themed icon name or absolute path */
    char *exec;     /* .desktop Exec=, or NULL */
    char *url;      /* .desktop Type=Link URL=, or NULL */
    int is_dir;     /* follows symlinks: a link to a folder sorts/opens as one */
    int is_link;
    int is_desktop;
} Item;

typedef struct {
    char *key; /* icon size + fallback flag + icon name/path as resolved */
    cairo_surface_t *surf; /* NULL is a cached miss */
} IconCacheEntry;

/* One [output:<id>] config section. id is a connector name or an
 * "edid:..." identity, matched with xis_output_matches(). */
typedef struct {
    char id[XIS_OUTPUT_STR_LEN];
    int has_enabled;
    int enabled;
    char desktop_dir[PATH_MAX]; /* "" = inherit the global folder */
    int icon_size;              /* 0 = inherit the global size */
    char font[FONT_DESC_LEN];   /* "" = inherit (global, then theme) */
} OutputCfg;

/* A connected output as RandR + xis_outputs see it right now. */
typedef struct {
    XisOutput xo; /* connector name + EDID identity ("" if none) */
    int x, y, w, h;
    int primary;
} RealOutput;

typedef struct App App;

/* Everything one enabled output owns: its window, grid, folder items,
 * selection and inotify watch. Config, icon cache and the dock list
 * are shared in App. */
typedef struct {
    char name[XIS_OUTPUT_STR_LEN]; /* connector name, for title/diagnostics */
    char id[XIS_OUTPUT_STR_LEN];   /* EDID id, or "" -- identity across rebuilds */
    int x, y, w, h;                /* output rectangle, root coordinates */
    int primary;
    char desktop_dir[PATH_MAX];
    int icon_size;
    char font[FONT_DESC_LEN]; /* resolved label font description */
    int font_px;             /* explicit label size, 0 = icon-derived */
    int font_from_theme;     /* font came from the session theme, so a
                                theme reload re-resolves it */

    Item *items;
    int n_items;
    int selected; /* index into items, -1 = none */

    Window win;
    Colormap colormap;
    cairo_surface_t *win_surf;
    cairo_surface_t *scene; /* offscreen render, also the shape-mask source */
    int win_x, win_y, win_w, win_h;

    /* grid geometry, window-relative */
    int grid_x, grid_y, grid_w, grid_h;
    int cell_w, cell_h, rows, cols, visible;

    int inotify_wd;
    uint64_t reload_due_ms; /* 0 = no pending reload */
    uint64_t shape_hash;    /* last applied shapes; 0 = none applied yet */
    int last_click_item;
    uint64_t last_click_ms;

    /* Last missing/empty-folder diagnostic printed, so a reload loop
     * does not repeat it: the folder + state it was about. */
    char warned_dir[PATH_MAX];
    int warned_state; /* 0 = none, 1 = missing, 2 = empty */
} OutputState;

/* A mapped dock/panel window and the screen edge it reserves.
 * Struts are screen-absolute by spec; ranges are the _PARTIAL
 * start/end spans along the edge (only meaningful with has_partial). */
typedef struct {
    Window win;
    int x, y, w, h; /* root coordinates */
    long strut[4];  /* left, right, top, bottom */
    long range[8];  /* l_start_y, l_end_y, r_start_y, r_end_y,
                       t_start_x, t_end_x, b_start_x, b_end_x */
    int has_partial;
} Dock;

/* One watched theme file: its parent directory is watched (the file
 * itself may be atomically replaced, created or deleted), events
 * filtered by basename. When the parent does not exist yet, its own
 * parent is watched for the directory appearing instead. */
typedef struct {
    char path[PATH_MAX]; /* file we care about, "" = none */
    char dir[PATH_MAX];  /* directory actually watched */
    char name[256];      /* basename events must match */
    int wd;
} ThemeWatch;

struct App {
    /* config */
    int icon_size;
    char icon_theme[128];     /* xisdesk.conf's, "" = unset */
    char eff_icon_theme[128]; /* icon_theme, else kiconfd.conf's */
    char font[FONT_DESC_LEN]; /* xisdesk.conf's global font=, "" = unset */
    char desktop_dir[PATH_MAX]; /* global folder, resolved */
    enum { OUTPUTS_PRIMARY, OUTPUTS_ALL, OUTPUTS_LIST } outputs_mode;
    char outputs_list[MAX_OUTPUT_CFGS][XIS_OUTPUT_STR_LEN];
    int n_outputs_list;
    OutputCfg cfgs[MAX_OUTPUT_CFGS];
    int n_cfgs;

    IconCacheEntry *cache;
    int n_cache, cap_cache;

    Display *dpy;
    int screen;
    Window root;
    Visual *visual;
    int depth;
    int argb_mode; /* compositor + 32-bit visual: real transparency */

    OutputState *outs;
    int n_outs, cap_outs;
    int n_real; /* connected outputs at last enumeration (workarea fallback) */

    Dock *docks;
    int n_docks, cap_docks;
    uint64_t dock_due_ms; /* pending dock rescan, 0 = none */
    int x_trapped;        /* an X error was swallowed while scanning */

    int rr_event_base;
    int xfixes_event_base;
    Atom atom_cm;        /* _NET_WM_CM_S<screen> */
    Atom atom_workarea;  /* _NET_WORKAREA */
    Atom atom_wm_type;   /* _NET_WM_WINDOW_TYPE */
    Atom atom_type_dock; /* _NET_WM_WINDOW_TYPE_DOCK */
    Atom atom_strut;     /* _NET_WM_STRUT */
    Atom atom_strut_partial;

    int inotify_fd;

    /* session theme (kitheme colors + central/kiconfd font), reloaded
     * live when the files below change */
    KtTheme theme;
    char theme_font[FONT_DESC_LEN]; /* central colors / font_general */
    int theme_font_px;             /* 0 = no explicit size */
    ThemeWatch watch_kitheme;
    ThemeWatch watch_kiconfd;
    ThemeWatch watch_central; /* <central theme dir>/colors */
    uint64_t theme_due_ms;    /* pending theme reload, 0 = none */
};

static volatile sig_atomic_t g_stop;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static char *xstrdup(const char *s)
{
    char *p = strdup(s ? s : "");
    if (!p) {
        fprintf(stderr, "xisdesk: out of memory\n");
        exit(1);
    }
    return p;
}

static void *xrealloc(void *p, size_t n)
{
    void *q = realloc(p, n);
    if (!q) {
        fprintf(stderr, "xisdesk: out of memory\n");
        exit(1);
    }
    return q;
}

static void trim(char *s)
{
    char *end;
    while (*s && isspace((unsigned char)*s))
        memmove(s, s + 1, strlen(s));
    end = s + strlen(s);
    while (end > s && isspace((unsigned char)end[-1]))
        *--end = '\0';
}

static int clamp_icon_size(int n)
{
    return n < 16 ? 16 : n > 128 ? 128 : n;
}

/* ------------------------------------------------------------------ */
/* config + desktop dir                                                */
/* ------------------------------------------------------------------ */

static void config_path(char *out, size_t outsz)
{
    const char *xdg = getenv("XDG_CONFIG_HOME");
    const char *home = getenv("HOME");
    if (xdg && xdg[0] == '/')
        snprintf(out, outsz, "%s/xisdesk.conf", xdg);
    else
        snprintf(out, outsz, "%s/.config/xisdesk.conf", home && *home ? home : "/tmp");
}

/* Expand a leading ~/ (or a bare ~) in a configured folder. */
static void expand_home(const char *in, char *out, size_t outsz)
{
    const char *home = getenv("HOME");
    if (home && *home && in[0] == '~' && (in[1] == '/' || in[1] == '\0'))
        snprintf(out, outsz, "%s%s", home, in + 1);
    else
        snprintf(out, outsz, "%s", in);
}

/* XDG_DESKTOP_DIR from user-dirs.dirs, the file xdg-user-dirs writes;
 * values there are quoted and may reference $HOME. */
static int desktop_dir_from_user_dirs(char *out, size_t outsz)
{
    char path[PATH_MAX];
    const char *xdg = getenv("XDG_CONFIG_HOME");
    const char *home = getenv("HOME");
    if (!home || !*home)
        return 0;
    if (xdg && xdg[0] == '/')
        snprintf(path, sizeof(path), "%s/user-dirs.dirs", xdg);
    else
        snprintf(path, sizeof(path), "%s/.config/user-dirs.dirs", home);

    FILE *f = fopen(path, "r");
    if (!f)
        return 0;
    char line[PATH_MAX + 64];
    int found = 0;
    while (!found && fgets(line, sizeof(line), f)) {
        char *eq = strchr(line, '=');
        if (!eq)
            continue;
        *eq = '\0';
        trim(line);
        if (strcmp(line, "XDG_DESKTOP_DIR") != 0)
            continue;
        char *val = eq + 1;
        trim(val);
        size_t len = strlen(val);
        if (len >= 2 && val[0] == '"' && val[len - 1] == '"') {
            val[len - 1] = '\0';
            val++;
        }
        if (strncmp(val, "$HOME", 5) == 0 && (val[5] == '/' || val[5] == '\0'))
            snprintf(out, outsz, "%s%s", home, val + 5);
        else if (val[0] == '/')
            snprintf(out, outsz, "%s", val);
        else
            continue;
        found = out[0] != '\0';
    }
    fclose(f);
    return found;
}

static int parse_bool(const char *val)
{
    return atoi(val) != 0 || strcasecmp(val, "true") == 0 ||
           strcasecmp(val, "yes") == 0 || strcasecmp(val, "on") == 0;
}

/* outputs = primary | all | HDMI-1,edid:LGD:5a07:00000001,... */
static void parse_outputs_value(App *app, const char *val)
{
    app->n_outputs_list = 0;
    if (strcasecmp(val, "primary") == 0 || !*val) {
        app->outputs_mode = OUTPUTS_PRIMARY;
        return;
    }
    if (strcasecmp(val, "all") == 0) {
        app->outputs_mode = OUTPUTS_ALL;
        return;
    }
    app->outputs_mode = OUTPUTS_LIST;
    char buf[2048];
    snprintf(buf, sizeof(buf), "%s", val);
    for (char *tok = strtok(buf, ","); tok && app->n_outputs_list < MAX_OUTPUT_CFGS;
         tok = strtok(NULL, ",")) {
        trim(tok);
        if (*tok)
            snprintf(app->outputs_list[app->n_outputs_list++],
                     XIS_OUTPUT_STR_LEN, "%s", tok);
    }
    if (app->n_outputs_list == 0)
        app->outputs_mode = OUTPUTS_PRIMARY;
}

static OutputCfg *cfg_for_section(App *app, const char *id)
{
    for (int i = 0; i < app->n_cfgs; i++)
        if (strcmp(app->cfgs[i].id, id) == 0)
            return &app->cfgs[i];
    if (app->n_cfgs >= MAX_OUTPUT_CFGS)
        return NULL;
    OutputCfg *c = &app->cfgs[app->n_cfgs++];
    memset(c, 0, sizeof(*c));
    snprintf(c->id, sizeof(c->id), "%.*s", (int)sizeof(c->id) - 1, id);
    return c;
}

static void load_config(App *app)
{
    app->icon_size = 48;
    app->icon_theme[0] = '\0';
    app->eff_icon_theme[0] = '\0';
    app->font[0] = '\0';
    app->desktop_dir[0] = '\0';
    app->outputs_mode = OUTPUTS_PRIMARY;
    app->n_outputs_list = 0;
    app->n_cfgs = 0;

    char path[PATH_MAX];
    config_path(path, sizeof(path));
    FILE *f = fopen(path, "r");
    if (f) {
        char line[PATH_MAX + 128];
        OutputCfg *section = NULL; /* NULL = global keys */
        int in_unknown_section = 0;
        while (fgets(line, sizeof(line), f)) {
            char *hash = strchr(line, '#');
            if (hash)
                *hash = '\0';
            trim(line);
            if (!*line)
                continue;
            if (line[0] == '[') {
                section = NULL;
                in_unknown_section = 1;
                size_t len = strlen(line);
                if (len > 9 && line[len - 1] == ']' &&
                    strncmp(line, "[output:", 8) == 0) {
                    line[len - 1] = '\0';
                    char *id = line + 8;
                    trim(id);
                    if (*id) {
                        section = cfg_for_section(app, id);
                        in_unknown_section = section == NULL;
                    }
                }
                continue;
            }
            if (in_unknown_section)
                continue;
            char *eq = strchr(line, '=');
            if (!eq)
                continue;
            *eq = '\0';
            char *key = line, *val = eq + 1;
            trim(key);
            trim(val);
            if (section) {
                if (strcmp(key, "enabled") == 0) {
                    section->has_enabled = 1;
                    section->enabled = parse_bool(val);
                } else if (strcmp(key, "desktop_dir") == 0)
                    expand_home(val, section->desktop_dir,
                                sizeof(section->desktop_dir));
                else if (strcmp(key, "icon_size") == 0)
                    section->icon_size = clamp_icon_size(atoi(val));
                else if (strcmp(key, "font") == 0)
                    snprintf(section->font, sizeof(section->font), "%s", val);
            } else if (strcmp(key, "icon_size") == 0)
                app->icon_size = atoi(val);
            else if (strcmp(key, "icon_theme") == 0)
                snprintf(app->icon_theme, sizeof(app->icon_theme), "%s", val);
            else if (strcmp(key, "desktop_dir") == 0)
                expand_home(val, app->desktop_dir, sizeof(app->desktop_dir));
            else if (strcmp(key, "outputs") == 0)
                parse_outputs_value(app, val);
            else if (strcmp(key, "font") == 0)
                snprintf(app->font, sizeof(app->font), "%s", val);
        }
        fclose(f);
    }

    app->icon_size = clamp_icon_size(app->icon_size);

    if (!app->desktop_dir[0] && !desktop_dir_from_user_dirs(app->desktop_dir, sizeof(app->desktop_dir))) {
        const char *home = getenv("HOME");
        snprintf(app->desktop_dir, sizeof(app->desktop_dir), "%s/Desktop", home && *home ? home : "/tmp");
    }
}


/* ------------------------------------------------------------------ */
/* session theme: kitheme colors, central theme / kiconfd font        */
/* ------------------------------------------------------------------ */

/* $XDG_CONFIG_HOME/<name>, else ~/.config/<name> -- the resolution
 * kiwm/xispanel use for kiconfd.conf. */
static void xdg_config_path(const char *name, char *out, size_t outsz)
{
    const char *xdg = getenv("XDG_CONFIG_HOME");
    const char *home = getenv("HOME");
    if (xdg && *xdg)
        snprintf(out, outsz, "%s/%s", xdg, name);
    else
        snprintf(out, outsz, "%s/.config/%s", home && *home ? home : "/tmp", name);
}

/* Plain key=value reader for files xisdesk does not own (kiconfd.conf,
 * a central theme's colors): first occurrence of each wanted key wins,
 * '#' comment lines and missing file/keys just leave the buffer empty.
 * Unlike xisdesk.conf's own parser, '#' inside a value is kept (theme
 * colors are hex), only whole-line comments are skipped. */
typedef struct {
    const char *key;
    char *out;
    size_t outsz;
} KvWant;

static void read_kv_file(const char *path, KvWant *wants, int n_wants)
{
    for (int i = 0; i < n_wants; i++)
        if (wants[i].outsz)
            wants[i].out[0] = '\0';
    FILE *f = fopen(path, "r");
    if (!f)
        return;
    char line[PATH_MAX + 128];
    while (fgets(line, sizeof(line), f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t')
            p++;
        if (*p == '#' || *p == '\n' || *p == '\0')
            continue;
        char *eq = strchr(p, '=');
        if (!eq)
            continue;
        *eq = '\0';
        trim(p);
        char *val = eq + 1;
        trim(val);
        for (int i = 0; i < n_wants; i++)
            if (!wants[i].out[0] && strcmp(p, wants[i].key) == 0)
                snprintf(wants[i].out, wants[i].outsz, "%s", val);
    }
    fclose(f);
}

/* Resolves a bare central-theme name (kiconfd.conf's theme=) to its
 * folder, trying the same spots in the same order as kiwm's
 * resolve_theme_dir() (kiwm/decoration.c) and xispanel's copy: the
 * install location, the user's themes, then the source-tree-relative
 * fallbacks. First existing directory wins. */
static int resolve_central_theme_dir(const char *name, char *out, size_t outsz)
{
    if (!name[0] || strchr(name, '/'))
        return 0;
    char home_base[PATH_MAX];
    const char *home = getenv("HOME");
    snprintf(home_base, sizeof(home_base), "%s/.local/share/kidesktop/themes",
             home ? home : "");
    const char *bases[] = {
        "/usr/share/kidesktop/themes", home_base, "../themes", "./themes", "themes",
    };
    for (size_t i = 0; i < sizeof(bases) / sizeof(bases[0]); i++) {
        snprintf(out, outsz, "%s/%s", bases[i], name);
        struct stat st;
        if (stat(out, &st) == 0 && S_ISDIR(st.st_mode))
            return 1;
    }
    out[0] = '\0';
    return 0;
}

static int clamp_font_px(double px)
{
    int n = (int)(px + 0.5);
    return n < 9 ? 9 : n > 20 ? 20 : n;
}

/* A Pango description's size is in points; labels are laid out in
 * pixels. Convert at the usual 96dpi, so kiconf's default
 * font_general "Sans 10" lands on 13px -- the size labels already
 * had at the default 48px icon. 0 when the description has no size. */
static int font_desc_px(const char *desc_str)
{
    if (!desc_str[0])
        return 0;
    PangoFontDescription *desc = pango_font_description_from_string(desc_str);
    int size = pango_font_description_get_size(desc);
    int absolute = pango_font_description_get_size_is_absolute(desc);
    pango_font_description_free(desc);
    if (size <= 0)
        return 0;
    double v = (double)size / PANGO_SCALE;
    return clamp_font_px(absolute ? v : v * 96.0 / 72.0);
}

/* font_weight=/font_style= words from a central theme's colors file,
 * appended to its font= family to make one Pango description. Only
 * words Pango actually understands as weight/style are passed on --
 * anything else would be parsed as part of the family name. */
static int font_word_ok(const char *w)
{
    static const char *words[] = {
        "thin", "ultralight", "light", "semilight", "book", "normal",
        "medium", "semibold", "demibold", "bold", "ultrabold",
        "extrabold", "heavy", "ultraheavy", "italic", "oblique",
    };
    for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); i++)
        if (strcasecmp(w, words[i]) == 0)
            return 1;
    return 0;
}

/* (Re)read the whole session theme: kitheme colors, the label font
 * (central theme colors first, then kiconfd.conf's font_general) and
 * the effective icon theme. Also records the central colors path so
 * the watch setup knows what to watch. Missing files are fine at
 * every step -- kitheme falls back to oxygen/claro, the font to
 * Sans, the icon theme to the hardcoded roots. */
static void load_theme_state(App *app)
{
    kt_theme_load_user(&app->theme);

    char kiconfd[PATH_MAX];
    xdg_config_path("kiconfd.conf", kiconfd, sizeof(kiconfd));
    char theme_name[128], font_general[FONT_DESC_LEN], session_icon_theme[128];
    KvWant wants[] = {
        { "theme", theme_name, sizeof(theme_name) },
        { "font_general", font_general, sizeof(font_general) },
        { "icon_theme", session_icon_theme, sizeof(session_icon_theme) },
    };
    read_kv_file(kiconfd, wants, 3);

    snprintf(app->eff_icon_theme, sizeof(app->eff_icon_theme), "%s",
             app->icon_theme[0] ? app->icon_theme : session_icon_theme);

    app->theme_font[0] = '\0';
    app->theme_font_px = 0;
    app->watch_central.path[0] = '\0';

    char dir[PATH_MAX];
    if (resolve_central_theme_dir(theme_name, dir, sizeof(dir))) {
        char colors[PATH_MAX];
        snprintf(colors, sizeof(colors), "%.*s/colors",
                 (int)sizeof(colors) - 8, dir);
        snprintf(app->watch_central.path, sizeof(app->watch_central.path),
                 "%s", colors);
        char family[FONT_DESC_LEN], size[32], weight[32], style[32];
        KvWant cwants[] = {
            { "font", family, sizeof(family) },
            { "font_size", size, sizeof(size) },
            { "font_weight", weight, sizeof(weight) },
            { "font_style", style, sizeof(style) },
        };
        read_kv_file(colors, cwants, 4);
        if (family[0]) {
            /* font= is a family in the colors file (kiwm treats it
             * that way); weight/style ride along as description
             * words when the theme gives them. */
            snprintf(app->theme_font, sizeof(app->theme_font),
                     "%.*s%s%s%s%s", (int)sizeof(app->theme_font) - 66,
                     family,
                     font_word_ok(weight) ? " " : "",
                     font_word_ok(weight) ? weight : "",
                     font_word_ok(style) ? " " : "",
                     font_word_ok(style) ? style : "");
            /* font_size= is pixels there (kiwm sets it absolute),
             * unlike a description size; it wins over any size the
             * family string itself carried. */
            double v = atof(size);
            app->theme_font_px = v > 0 ? clamp_font_px(v)
                                       : font_desc_px(app->theme_font);
        }
    }
    if (!app->theme_font[0] && font_general[0]) {
        snprintf(app->theme_font, sizeof(app->theme_font), "%s", font_general);
        app->theme_font_px = font_desc_px(font_general);
    }
}

/* The label font one output actually uses, by precedence: its
 * [output:] section's font=, the global font=, the session theme
 * font, Sans. An explicit size only travels with the description it
 * came from; without one the size derives from the icon size. */
static void resolve_output_font(App *app, const OutputCfg *cfg, OutputState *out)
{
    const char *desc = NULL;
    int px = 0;
    if (cfg && cfg->font[0]) {
        desc = cfg->font;
        px = font_desc_px(desc);
    } else if (app->font[0]) {
        desc = app->font;
        px = font_desc_px(desc);
    } else if (app->theme_font[0]) {
        desc = app->theme_font;
        px = app->theme_font_px;
    }
    snprintf(out->font, sizeof(out->font), "%s", desc ? desc : "Sans");
    out->font_px = px;
    out->font_from_theme = !(cfg && cfg->font[0]) && !app->font[0];
}

/* Watch one theme file through its parent directory: kiconf and
 * kitheme save atomically (write + rename), which replaces the inode
 * a direct file watch would be pinned to, and the file may not exist
 * yet at all. If the parent directory is missing too, watch the
 * grandparent for it appearing; the reload that event triggers
 * re-arms the watch one level closer. */
static void arm_theme_watch(App *app, ThemeWatch *w, const char *path)
{
    if (app->inotify_fd >= 0 && w->wd >= 0)
        inotify_rm_watch(app->inotify_fd, w->wd);
    w->wd = -1;
    w->dir[0] = '\0';
    w->name[0] = '\0';
    if (path != w->path)
        snprintf(w->path, sizeof(w->path), "%s", path ? path : "");
    if (!w->path[0] || app->inotify_fd < 0)
        return;

    char dir[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s", w->path);
    char *slash = strrchr(dir, '/');
    if (!slash)
        return;
    *slash = '\0';
    snprintf(w->name, sizeof(w->name), "%s", slash + 1);
    if (!dir[0])
        snprintf(dir, sizeof(dir), "/");

    struct stat st;
    if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
        /* Parent missing: watch its parent for the directory itself
         * (e.g. ~/.config for ~/.config/kitheme/kitheme.conf). */
        char *up = strrchr(dir, '/');
        if (!up)
            return;
        snprintf(w->name, sizeof(w->name), "%s", up + 1);
        *up = '\0';
        if (!dir[0])
            snprintf(dir, sizeof(dir), "/");
        if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode))
            return;
    }
    snprintf(w->dir, sizeof(w->dir), "%s", dir);
    w->wd = inotify_add_watch(app->inotify_fd, dir,
                              IN_MODIFY | IN_CLOSE_WRITE | IN_MOVED_TO |
                                  IN_CREATE | IN_DELETE | IN_ATTRIB |
                                  IN_MOVE_SELF | IN_DELETE_SELF);
}

static void arm_theme_watches(App *app)
{
    char path[PATH_MAX];
    kt_user_conf_path(path, sizeof(path));
    arm_theme_watch(app, &app->watch_kitheme, path);
    xdg_config_path("kiconfd.conf", path, sizeof(path));
    arm_theme_watch(app, &app->watch_kiconfd, path);
    /* watch_central.path was resolved by load_theme_state(); empty
     * when there is no central theme -- kiconfd.conf changing is
     * what brings one into being, and that reload re-arms this. */
    arm_theme_watch(app, &app->watch_central, app->watch_central.path);
}

static int theme_watch_hit(const ThemeWatch *w, const struct inotify_event *iev)
{
    if (w->wd < 0 || iev->wd != w->wd)
        return 0;
    if (iev->mask & (IN_MOVE_SELF | IN_DELETE_SELF))
        return 1; /* the watched directory itself went away */
    return iev->len > 0 && strcmp(iev->name, w->name) == 0;
}

/* ------------------------------------------------------------------ */
/* items                                                               */
/* ------------------------------------------------------------------ */

static void free_items(OutputState *out)
{
    for (int i = 0; i < out->n_items; i++) {
        free(out->items[i].filename);
        free(out->items[i].path);
        free(out->items[i].label);
        free(out->items[i].icon);
        free(out->items[i].exec);
        free(out->items[i].url);
    }
    free(out->items);
    out->items = NULL;
    out->n_items = 0;
}

/* The locale suffixes a .desktop Name[<locale>] may use, most specific
 * first: "pt_BR" then "pt", from LC_ALL/LANG minus encoding/modifier. */
static void locale_suffixes(char full[32], char lang[16])
{
    const char *loc = getenv("LC_ALL");
    if (!loc || !*loc)
        loc = getenv("LANG");
    full[0] = lang[0] = '\0';
    if (!loc || !*loc || strcmp(loc, "C") == 0 || strncmp(loc, "C.", 2) == 0)
        return;
    snprintf(full, 32, "%s", loc);
    char *cut = strpbrk(full, ".@");
    if (cut)
        *cut = '\0';
    snprintf(lang, 16, "%s", full);
    cut = strchr(lang, '_');
    if (cut)
        *cut = '\0';
    if (strcmp(full, lang) == 0)
        full[0] = '\0'; /* only the bare language form is worth trying */
}

/* Parse the [Desktop Entry] group of a .desktop file. Only the keys
 * xisdesk acts on; everything else in the file is somebody else's. */
static void parse_desktop_file(Item *it)
{
    FILE *f = fopen(it->path, "r");
    if (!f)
        return;
    char loc_full[32], loc_lang[16];
    locale_suffixes(loc_full, loc_lang);
    char key_name_full[64] = "", key_name_lang[64] = "";
    if (loc_full[0])
        snprintf(key_name_full, sizeof(key_name_full), "Name[%s]", loc_full);
    if (loc_lang[0])
        snprintf(key_name_lang, sizeof(key_name_lang), "Name[%s]", loc_lang);

    char *name = NULL, *name_loc = NULL, *icon = NULL, *exec = NULL, *url = NULL, *type = NULL;
    int in_entry = 0;
    char line[2048];
    while (fgets(line, sizeof(line), f)) {
        trim(line);
        if (line[0] == '[') {
            in_entry = strcmp(line, "[Desktop Entry]") == 0;
            continue;
        }
        if (!in_entry)
            continue;
        char *eq = strchr(line, '=');
        if (!eq)
            continue;
        *eq = '\0';
        char *key = line, *val = eq + 1;
        trim(key);
        trim(val);
        if (!*val)
            continue;
        if (key_name_full[0] && strcmp(key, key_name_full) == 0) {
            free(name_loc);
            name_loc = xstrdup(val);
        } else if (key_name_lang[0] && strcmp(key, key_name_lang) == 0 && !name_loc) {
            name_loc = xstrdup(val);
        } else if (strcmp(key, "Name") == 0 && !name) {
            name = xstrdup(val);
        } else if (strcmp(key, "Icon") == 0 && !icon) {
            icon = xstrdup(val);
        } else if (strcmp(key, "Exec") == 0 && !exec) {
            exec = xstrdup(val);
        } else if (strcmp(key, "URL") == 0 && !url) {
            url = xstrdup(val);
        } else if (strcmp(key, "Type") == 0 && !type) {
            type = xstrdup(val);
        }
    }
    fclose(f);

    if (name_loc || name) {
        free(it->label);
        it->label = name_loc ? name_loc : name;
        if (name_loc)
            free(name);
    }
    if (icon) {
        free(it->icon);
        it->icon = icon;
    }
    it->exec = exec;
    if (type && strcmp(type, "Link") == 0)
        it->url = url;
    else
        free(url);
    free(type);
}

static const struct {
    const char *ext;
    const char *icon;
} kExtIcons[] = {
    { "png", "image-x-generic" },  { "jpg", "image-x-generic" },  { "jpeg", "image-x-generic" },
    { "gif", "image-x-generic" },  { "webp", "image-x-generic" }, { "bmp", "image-x-generic" },
    { "svg", "image-x-svg" },      { "mp3", "audio-x-generic" },  { "ogg", "audio-x-generic" },
    { "flac", "audio-x-generic" }, { "wav", "audio-x-generic" },  { "mp4", "video-x-generic" },
    { "mkv", "video-x-generic" },  { "webm", "video-x-generic" }, { "avi", "video-x-generic" },
    { "pdf", "application-pdf" },  { "txt", "text-x-generic" },   { "md", "text-x-generic" },
    { "log", "text-x-generic" },   { "zip", "package-x-generic" }, { "tar", "package-x-generic" },
    { "gz", "package-x-generic" }, { "xz", "package-x-generic" }, { "bz2", "package-x-generic" },
    { "7z", "package-x-generic" }, { "rar", "package-x-generic" }, { "deb", "package-x-generic" },
    { "odt", "x-office-document" }, { "doc", "x-office-document" }, { "docx", "x-office-document" },
    { "ods", "x-office-spreadsheet" }, { "xls", "x-office-spreadsheet" },
    { "xlsx", "x-office-spreadsheet" }, { "odp", "x-office-presentation" },
    { "ppt", "x-office-presentation" }, { "pptx", "x-office-presentation" },
    { "html", "text-html" },       { "htm", "text-html" },        { "sh", "application-x-shellscript" },
    { "iso", "application-x-cd-image" }, { "img", "application-x-cd-image" },
};

static const char *icon_for_extension(const char *filename)
{
    const char *dot = strrchr(filename, '.');
    if (!dot || dot == filename || !dot[1])
        return NULL;
    const char *ext = dot + 1;
    for (size_t i = 0; i < sizeof(kExtIcons) / sizeof(kExtIcons[0]); i++)
        if (strcasecmp(ext, kExtIcons[i].ext) == 0)
            return kExtIcons[i].icon;
    return NULL;
}

static int has_suffix_ci(const char *s, const char *suffix)
{
    size_t ls = strlen(s), lx = strlen(suffix);
    return ls > lx && strcasecmp(s + ls - lx, suffix) == 0;
}

static int item_cmp(const void *a, const void *b)
{
    const Item *ia = a, *ib = b;
    if (ia->is_dir != ib->is_dir)
        return ia->is_dir ? -1 : 1; /* folders first, like kifiles' default */
    int c = strcasecmp(ia->label, ib->label);
    return c ? c : strcmp(ia->filename, ib->filename);
}

/* A missing or empty folder means a transparent window with nothing
 * on it -- say so, naming the folder, instead of failing silently.
 * Once per (folder, state): reloads that change nothing stay quiet,
 * and the warning re-arms once items appear. */
static void warn_folder_state(OutputState *out, int state)
{
    if (state == 0) {
        out->warned_state = 0;
        out->warned_dir[0] = '\0';
        return;
    }
    if (out->warned_state == state &&
        strcmp(out->warned_dir, out->desktop_dir) == 0)
        return;
    out->warned_state = state;
    snprintf(out->warned_dir, sizeof(out->warned_dir), "%s", out->desktop_dir);
    fprintf(stderr, "xisdesk: %s: desktop folder %s %s; no icons there\n",
            out->name[0] ? out->name : "?", out->desktop_dir,
            state == 1 ? "does not exist or cannot be read" : "is empty");
}

static void load_items(OutputState *out)
{
    char *keep_selected = NULL;
    if (out->selected >= 0 && out->selected < out->n_items)
        keep_selected = xstrdup(out->items[out->selected].filename);
    free_items(out);
    out->selected = -1;

    DIR *dir = opendir(out->desktop_dir);
    if (!dir) {
        warn_folder_state(out, 1);
        free(keep_selected);
        return;
    }
    int cap = 0;
    struct dirent *de;
    while ((de = readdir(dir)) != NULL && out->n_items < MAX_ITEMS) {
        if (de->d_name[0] == '.')
            continue; /* hidden files and . / .. stay off the desktop */
        char path[PATH_MAX];
        if (snprintf(path, sizeof(path), "%s/%s", out->desktop_dir, de->d_name) >= (int)sizeof(path))
            continue;
        struct stat lst, st;
        if (lstat(path, &lst) != 0)
            continue;
        int is_link = S_ISLNK(lst.st_mode);
        int have_stat = stat(path, &st) == 0; /* follows the link */
        int is_dir = have_stat && S_ISDIR(st.st_mode);

        if (out->n_items == cap) {
            cap = cap ? cap * 2 : 32;
            out->items = xrealloc(out->items, (size_t)cap * sizeof(Item));
        }
        Item *it = &out->items[out->n_items];
        memset(it, 0, sizeof(*it));
        it->filename = xstrdup(de->d_name);
        it->path = xstrdup(path);
        it->label = xstrdup(de->d_name);
        it->is_dir = is_dir;
        it->is_link = is_link;
        it->is_desktop = !is_dir && has_suffix_ci(de->d_name, ".desktop");

        if (is_dir)
            it->icon = xstrdup("folder");
        else if (it->is_desktop)
            it->icon = xstrdup("application-x-desktop");
        else {
            const char *by_ext = icon_for_extension(de->d_name);
            if (by_ext)
                it->icon = xstrdup(by_ext);
            else if (have_stat && S_ISREG(st.st_mode) && (st.st_mode & 0111))
                it->icon = xstrdup("application-x-executable");
            else
                it->icon = xstrdup("text-x-generic");
        }
        if (it->is_desktop)
            parse_desktop_file(it);
        out->n_items++;
    }
    closedir(dir);

    if (out->n_items > 1)
        qsort(out->items, (size_t)out->n_items, sizeof(Item), item_cmp);
    if (keep_selected) {
        for (int i = 0; i < out->n_items; i++)
            if (strcmp(out->items[i].filename, keep_selected) == 0)
                out->selected = i;
        free(keep_selected);
    }
    warn_folder_state(out, out->n_items == 0 ? 2 : 0);
}

/* Resolved surfaces are cached by icon name/path and size (outputs
 * may use different sizes) for the process lifetime, misses included,
 * so a folder of 50 text files resolves once. */
static cairo_surface_t *icon_surface_fallback(App *app, OutputState *out,
                                              const char *icon, int fallback)
{
    char cache_key[PATH_MAX + 16];
    snprintf(cache_key, sizeof(cache_key), "%d%c%s", out->icon_size,
             fallback ? 'f' : 'n', icon);
    for (int i = 0; i < app->n_cache; i++)
        if (strcmp(app->cache[i].key, cache_key) == 0)
            return app->cache[i].surf;

    /* 2x fetch headroom, like xispanel: the draw-time fit downscales
     * crisply instead of upscaling a just-big-enough bitmap. */
    int fetch = out->icon_size * 2;
    cairo_surface_t *surf;
    if (icon[0] == '/')
        surf = xis_icon_load_file(icon, fetch);
    else
        surf = xis_icon_resolve_theme(icon, fetch, app->eff_icon_theme);
    if (fallback && !surf && strcmp(icon, "text-x-generic") != 0)
        surf = xis_icon_resolve_theme("text-x-generic", fetch, app->eff_icon_theme);
    if (fallback && !surf)
        surf = xis_icon_resolve_theme("unknown", fetch, app->eff_icon_theme);

    if (app->n_cache == app->cap_cache) {
        app->cap_cache = app->cap_cache ? app->cap_cache * 2 : 32;
        app->cache = xrealloc(app->cache, (size_t)app->cap_cache * sizeof(IconCacheEntry));
    }
    app->cache[app->n_cache].key = xstrdup(cache_key);
    app->cache[app->n_cache].surf = surf;
    app->n_cache++;
    return surf;
}

static cairo_surface_t *icon_surface(App *app, OutputState *out, const char *icon)
{
    return icon_surface_fallback(app, out, icon, 1);
}

/* The cache is keyed by name+size only, so an icon-theme change has
 * to drop it whole; the next redraw re-resolves against the new
 * theme. */
static void clear_icon_cache(App *app)
{
    for (int i = 0; i < app->n_cache; i++) {
        free(app->cache[i].key);
        if (app->cache[i].surf)
            cairo_surface_destroy(app->cache[i].surf);
    }
    free(app->cache);
    app->cache = NULL;
    app->n_cache = app->cap_cache = 0;
}

/* ------------------------------------------------------------------ */
/* layout + drawing                                                    */
/* ------------------------------------------------------------------ */

static int label_font_px(const OutputState *out)
{
    if (out->font_px > 0)
        return out->font_px;
    int px = out->icon_size * 13 / 48;
    return px < 11 ? 11 : px > 16 ? 16 : px;
}

/* The output's resolved label font at its label size. The size is
 * set absolute (pixels), overriding whatever the description said:
 * resolve_output_font() already converted that to font_px. */
static PangoFontDescription *label_font_desc(const OutputState *out)
{
    PangoFontDescription *desc =
        pango_font_description_from_string(out->font[0] ? out->font : "Sans");
    pango_font_description_set_absolute_size(desc,
                                             label_font_px(out) * PANGO_SCALE);
    return desc;
}

/* Cell metrics mirror kifiles' icon view: item width = icon + 40,
 * label wrapped to item width - 8, centered. The label gets two lines
 * (Pango ellipsizes past that), so every cell is the same height and
 * the grid stays a grid. */
static void compute_layout(OutputState *out)
{
    out->cell_w = out->icon_size + 40;

    cairo_surface_t *tmp = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
    cairo_t *cr = cairo_create(tmp);
    PangoLayout *layout = pango_cairo_create_layout(cr);
    PangoFontDescription *desc = label_font_desc(out);
    pango_layout_set_font_description(layout, desc);
    pango_layout_set_text(layout, "Ag", -1);
    int line_h = 0;
    pango_layout_get_pixel_size(layout, NULL, &line_h);
    pango_font_description_free(desc);
    g_object_unref(layout);
    cairo_destroy(cr);
    cairo_surface_destroy(tmp);

    out->cell_h = out->icon_size + 4 + line_h * 2;

    int avail_w = out->grid_w - GRID_MARGIN * 2;
    int avail_h = out->grid_h - GRID_MARGIN * 2;
    out->rows = (avail_h + GRID_ROW_SPACING) / (out->cell_h + GRID_ROW_SPACING);
    out->cols = (avail_w + GRID_COL_SPACING) / (out->cell_w + GRID_COL_SPACING);
    if (out->rows < 1)
        out->rows = 1;
    if (out->cols < 1)
        out->cols = 1;
    out->visible = out->rows * out->cols;
    if (out->visible > out->n_items)
        out->visible = out->n_items;
}

/* Column flow, top to bottom then next column -- the classic desktop
 * arrangement, and what makes arrow-key movement predictable. */
static void cell_rect(const OutputState *out, int idx, int *x, int *y)
{
    int col = idx / out->rows;
    int row = idx % out->rows;
    *x = out->grid_x + GRID_MARGIN + col * (out->cell_w + GRID_COL_SPACING);
    *y = out->grid_y + GRID_MARGIN + row * (out->cell_h + GRID_ROW_SPACING);
}

static void rounded_rect(cairo_t *cr, double x, double y, double w, double h, double r)
{
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -1.5707963, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, 1.5707963);
    cairo_arc(cr, x + r, y + h - r, r, 1.5707963, 3.1415927);
    cairo_arc(cr, x + r, y + r, r, 3.1415927, 4.7123890);
    cairo_close_path(cr);
}

static void draw_label(App *app, OutputState *out, cairo_t *cr, const char *text,
                       int cell_x, int cell_y, int selected)
{
    PangoLayout *layout = pango_cairo_create_layout(cr);
    PangoFontDescription *desc = label_font_desc(out);
    pango_layout_set_font_description(layout, desc);
    pango_layout_set_width(layout, (out->cell_w - 8) * PANGO_SCALE);
    pango_layout_set_wrap(layout, PANGO_WRAP_WORD_CHAR);
    pango_layout_set_alignment(layout, PANGO_ALIGN_CENTER);
    pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_END);
    pango_layout_set_height(layout, -2); /* at most two lines */
    pango_layout_set_text(layout, text, -1);

    double lx = cell_x + 4;
    double ly = cell_y + out->icon_size + 4;
    if (selected) {
        /* kitheme's selection_fg on the selection fill. A light fg
         * still gets a soft shadow -- the fill is translucent, so a
         * bright wallpaper shows through it; a dark fg (dark text
         * on a light selection) reads clean without one. */
        KtColor fg = app->theme.selection_fg;
        if (kt_luma(fg) > 0.55) {
            cairo_set_source_rgba(cr, 0, 0, 0, 0.45);
            cairo_move_to(cr, lx + 1, ly + 1);
            pango_cairo_show_layout(cr, layout);
        }
        cairo_set_source_rgba(cr, fg.r, fg.g, fg.b, 1);
    } else {
        /* Shadow first, offset a pixel: white text has to survive a
         * white wallpaper, and the shadow is what does that work. */
        cairo_set_source_rgba(cr, 0, 0, 0, 0.65);
        cairo_move_to(cr, lx + 1, ly + 1);
        pango_cairo_show_layout(cr, layout);
        cairo_set_source_rgba(cr, 1, 1, 1, 1);
    }
    cairo_move_to(cr, lx, ly);
    pango_cairo_show_layout(cr, layout);

    pango_font_description_free(desc);
    g_object_unref(layout);
}

static void render_scene(App *app, OutputState *out, cairo_t *cr)
{
    cairo_save(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
    cairo_paint(cr);
    cairo_restore(cr);

    for (int i = 0; i < out->visible; i++) {
        Item *it = &out->items[i];
        int cx, cy;
        cell_rect(out, i, &cx, &cy);

        if (i == out->selected) {
            /* kitheme's selection colors, at desktop translucency:
             * the fill is selection_bg at 0.55 alpha (times the
             * theme's own alpha) so the wallpaper still reads
             * through it, ringed by a 1px accent border that keeps
             * the cell edge defined on any wallpaper. Corner radius
             * follows the theme (classic's 0 stays square). */
            const KtTheme *t = &app->theme;
            double radius = t->radius > 0 ? t->radius + 2 : 0;
            if (radius > 12)
                radius = 12;
            rounded_rect(cr, cx + 1, cy + 1, out->cell_w - 2, out->cell_h - 2,
                         radius);
            cairo_set_source_rgba(cr, t->selection_bg.r, t->selection_bg.g,
                                  t->selection_bg.b, 0.55 * t->selection_bg.a);
            cairo_fill_preserve(cr);
            cairo_set_source_rgba(cr, t->accent.r, t->accent.g, t->accent.b,
                                  0.9 * t->accent.a);
            cairo_set_line_width(cr, 1);
            cairo_stroke(cr);
        }

        cairo_surface_t *surf = icon_surface(app, out, it->icon);
        double ix = cx + (out->cell_w - out->icon_size) / 2.0;
        xis_icon_draw_scaled(cr, surf, ix, cy, out->icon_size);

        if (it->is_link) {
            /* Symlink emblem, bottom-right at ~40% of the icon, the
             * way file managers mark a link without hiding its target. */
            int esz = out->icon_size * 2 / 5;
            cairo_surface_t *emblem = icon_surface_fallback(app, out, "emblem-symbolic-link", 0);
            if (!emblem)
                emblem = icon_surface_fallback(app, out, "inode-symlink", 0);
            if (emblem)
                xis_icon_draw_scaled(cr, emblem, ix + out->icon_size - esz,
                                     cy + out->icon_size - esz, esz);
        }

        draw_label(app, out, cr, it->label, cx, cy, i == out->selected);
    }
}

/* Input shape = the icon cells, nothing else: clicks elsewhere fall
 * through to xisback. In the no-compositor fallback the bounding
 * shape is additionally cut to the scene's alpha, so the window
 * itself only exists where something is drawn. */
static uint64_t fnv1a(uint64_t h, const void *data, size_t len)
{
    const unsigned char *p = data;
    for (size_t i = 0; i < len; i++) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static void apply_shapes(App *app, OutputState *out)
{
    if (out->win == None)
        return;

    XRectangle *rects = NULL;
    if (out->visible > 0) {
        rects = malloc((size_t)out->visible * sizeof(XRectangle));
        if (!rects)
            return;
        for (int i = 0; i < out->visible; i++) {
            int cx, cy;
            cell_rect(out, i, &cx, &cy);
            rects[i].x = (short)cx;
            rects[i].y = (short)cy;
            rects[i].width = (unsigned short)out->cell_w;
            rects[i].height = (unsigned short)out->cell_h;
        }
    }

    /* Bounding mask bits, fallback mode only. */
    unsigned char *bits = NULL;
    int stride = 0;
    if (!app->argb_mode && out->scene) {
        int w = out->win_w, h = out->win_h;
        stride = (w + 7) / 8;
        bits = calloc((size_t)stride, (size_t)h);
        if (bits) {
            cairo_surface_flush(out->scene);
            unsigned char *data = cairo_image_surface_get_data(out->scene);
            int sstride = cairo_image_surface_get_stride(out->scene);
            for (int y = 0; y < h; y++) {
                uint32_t *row = (uint32_t *)(void *)(data + y * sstride);
                for (int x = 0; x < w; x++) {
                    /* Threshold well above zero: faint shadow/selection
                     * alpha would fringe against the black the 24-bit
                     * window shows where the shape lets a pixel through. */
                    if ((row[x] >> 24) > 96)
                        bits[y * stride + x / 8] |= (unsigned char)(1u << (x % 8));
                }
            }
        }
    }

    /* Reapplying an identical shape still generates Expose events,
     * and Expose triggers redraw -- without this check the fallback
     * mode would repaint forever. */
    uint64_t hash = 1469598103934665603ULL;
    hash = fnv1a(hash, &app->argb_mode, sizeof(app->argb_mode));
    hash = fnv1a(hash, &out->visible, sizeof(out->visible));
    if (rects)
        hash = fnv1a(hash, rects, (size_t)out->visible * sizeof(XRectangle));
    if (bits)
        hash = fnv1a(hash, bits, (size_t)stride * (size_t)out->win_h);
    if (hash == out->shape_hash) {
        free(rects);
        free(bits);
        return;
    }
    out->shape_hash = hash;

    XShapeCombineRectangles(app->dpy, out->win, ShapeInput, 0, 0, rects, out->visible,
                            ShapeSet, Unsorted);
    free(rects);

    if (app->argb_mode || !bits) {
        XShapeCombineMask(app->dpy, out->win, ShapeBounding, 0, 0, None, ShapeSet);
        free(bits);
        return;
    }
    Pixmap mask = XCreatePixmap(app->dpy, out->win, (unsigned)out->win_w,
                                (unsigned)out->win_h, 1);
    GC gc = XCreateGC(app->dpy, mask, 0, NULL);
    /* XYBitmap PutImage paints 1-bits with the GC foreground and
     * 0-bits with the background; the defaults invert the mask. */
    XSetForeground(app->dpy, gc, 1);
    XSetBackground(app->dpy, gc, 0);
    XImage *img = XCreateImage(app->dpy, app->visual, 1, XYBitmap, 0, (char *)bits,
                               (unsigned)out->win_w, (unsigned)out->win_h, 8, stride);
    if (img) {
        img->byte_order = LSBFirst;
        img->bitmap_bit_order = LSBFirst;
        XPutImage(app->dpy, mask, gc, img, 0, 0, 0, 0,
                  (unsigned)out->win_w, (unsigned)out->win_h);
        img->data = NULL; /* bits stays ours */
        XDestroyImage(img);
    }
    XShapeCombineMask(app->dpy, out->win, ShapeBounding, 0, 0, mask, ShapeSet);
    XFreeGC(app->dpy, gc);
    XFreePixmap(app->dpy, mask);
    free(bits);
}

static void redraw(App *app, OutputState *out)
{
    if (out->win == None || !out->win_surf)
        return;
    if (!out->scene || cairo_image_surface_get_width(out->scene) != out->win_w ||
        cairo_image_surface_get_height(out->scene) != out->win_h) {
        if (out->scene)
            cairo_surface_destroy(out->scene);
        out->scene = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, out->win_w, out->win_h);
    }
    cairo_t *cr = cairo_create(out->scene);
    render_scene(app, out, cr);
    cairo_destroy(cr);

    /* Shapes before painting: changing the bounding shape exposes
     * newly-visible regions, which the server fills with the window
     * background -- painting first would have that fill land on top
     * of the icons. */
    apply_shapes(app, out);
    cr = cairo_create(out->win_surf);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_surface(cr, out->scene, 0, 0);
    cairo_paint(cr);
    cairo_destroy(cr);
    cairo_surface_flush(out->win_surf);
    XFlush(app->dpy);
}

/* A watched theme file changed: re-read the session theme and
 * repaint every output in place. Selection, items and windows are
 * untouched; only colors, the theme-sourced label font (cell height
 * may change with it) and, when it changed, the icon theme move. */
static void apply_theme_reload(App *app)
{
    char old_icon_theme[128];
    snprintf(old_icon_theme, sizeof(old_icon_theme), "%s", app->eff_icon_theme);
    load_theme_state(app);
    arm_theme_watches(app); /* central theme may have moved/appeared */
    if (strcmp(old_icon_theme, app->eff_icon_theme) != 0)
        clear_icon_cache(app);
    for (int i = 0; i < app->n_outs; i++) {
        OutputState *out = &app->outs[i];
        if (out->font_from_theme) {
            snprintf(out->font, sizeof(out->font), "%s",
                     app->theme_font[0] ? app->theme_font : "Sans");
            out->font_px = app->theme_font[0] ? app->theme_font_px : 0;
        }
        compute_layout(out);
        redraw(app, out);
    }
}

/* ------------------------------------------------------------------ */
/* outputs                                                             */
/* ------------------------------------------------------------------ */

/* Connected outputs with geometry and primary flag. Identity (name +
 * EDID id) comes from shared/xis_outputs, the same listing xisback
 * resolves its layers against; geometry/primary from RandR directly,
 * matched by connector name. No RandR outputs at all (headless,
 * ancient server): one synthetic "*" output covering the screen. */
static int list_real_outputs(App *app, RealOutput *real, int max, int forced)
{
    XisOutput outs[XIS_MAX_OUTPUTS];
    int n = xis_list_outputs(app->dpy, outs, XIS_MAX_OUTPUTS, forced);
    if (n > max)
        n = max;
    for (int i = 0; i < n; i++) {
        memset(&real[i], 0, sizeof(real[i]));
        real[i].xo = outs[i];
    }

    XRRScreenResources *res = forced ? XRRGetScreenResources(app->dpy, app->root)
                                     : XRRGetScreenResourcesCurrent(app->dpy, app->root);
    if (res) {
        RROutput primary = XRRGetOutputPrimary(app->dpy, app->root);
        for (int i = 0; i < res->noutput; i++) {
            XRROutputInfo *oi = XRRGetOutputInfo(app->dpy, res, res->outputs[i]);
            if (!oi)
                continue;
            if (oi->connection == RR_Connected && oi->crtc) {
                XRRCrtcInfo *ci = XRRGetCrtcInfo(app->dpy, res, oi->crtc);
                if (ci) {
                    for (int j = 0; j < n; j++) {
                        if (strcmp(real[j].xo.name, oi->name) == 0) {
                            real[j].x = ci->x;
                            real[j].y = ci->y;
                            real[j].w = (int)ci->width;
                            real[j].h = (int)ci->height;
                            real[j].primary = primary && res->outputs[i] == primary;
                        }
                    }
                    XRRFreeCrtcInfo(ci);
                }
            }
            XRRFreeOutputInfo(oi);
        }
        XRRFreeScreenResources(res);
    }
    /* Drop any the geometry pass could not place (raced a hotplug). */
    int kept = 0;
    for (int i = 0; i < n; i++)
        if (real[i].w > 0 && real[i].h > 0)
            real[kept++] = real[i];
    n = kept;

    if (n == 0) {
        memset(&real[0], 0, sizeof(real[0]));
        snprintf(real[0].xo.name, sizeof(real[0].xo.name), "*");
        real[0].w = DisplayWidth(app->dpy, app->screen);
        real[0].h = DisplayHeight(app->dpy, app->screen);
        real[0].primary = 1;
        return 1;
    }
    int any_primary = 0;
    for (int i = 0; i < n; i++)
        any_primary |= real[i].primary;
    if (!any_primary)
        real[0].primary = 1;
    return n;
}

static const OutputCfg *cfg_matching(App *app, const XisOutput *xo)
{
    for (int i = 0; i < app->n_cfgs; i++)
        if (xis_output_matches(xo, app->cfgs[i].id))
            return &app->cfgs[i];
    return NULL;
}

/* Whether this output gets icons. An explicit enabled= in its section
 * wins either way (enabled=1 turns a non-primary output on even under
 * outputs=primary; enabled=0 keeps one off even under outputs=all). */
static int output_enabled(App *app, const RealOutput *r, const OutputCfg *cfg)
{
    if (cfg && cfg->has_enabled)
        return cfg->enabled;
    switch (app->outputs_mode) {
    case OUTPUTS_ALL:
        return 1;
    case OUTPUTS_LIST:
        for (int i = 0; i < app->n_outputs_list; i++)
            if (xis_output_matches(&r->xo, app->outputs_list[i]))
                return 1;
        return 0;
    case OUTPUTS_PRIMARY:
    default:
        return r->primary;
    }
}

/* ------------------------------------------------------------------ */
/* dock/panel avoidance                                                */
/* ------------------------------------------------------------------ */

/* Scanning other clients' windows races their destruction: a window
 * can vanish between XQueryTree and the property read. Swallow X
 * errors while a scan is in flight (and only then -- elsewhere an
 * error is a bug worth hearing about, though a daemon still should
 * not die of one, so report and carry on). */
static App *g_app_for_errors;

static int x_error_handler(Display *dpy, XErrorEvent *ev)
{
    (void)dpy;
    if (g_app_for_errors && g_app_for_errors->x_trapped >= 0) {
        g_app_for_errors->x_trapped++;
        return 0;
    }
    fprintf(stderr, "xisdesk: X error %d (request %d.%d) on 0x%lx\n",
            ev->error_code, ev->request_code, ev->minor_code,
            (unsigned long)ev->resourceid);
    return 0;
}

static int read_cardinals(App *app, Window win, Atom atom, long *out, int want)
{
    Atom type;
    int format;
    unsigned long n, after;
    unsigned char *prop = NULL;
    if (XGetWindowProperty(app->dpy, win, atom, 0, want, False, XA_CARDINAL,
                           &type, &format, &n, &after, &prop) != Success ||
        !prop || format != 32 || n < (unsigned long)want) {
        if (prop)
            XFree(prop);
        return 0;
    }
    long *v = (long *)(void *)prop;
    for (int i = 0; i < want; i++)
        out[i] = v[i];
    XFree(prop);
    return 1;
}

static int window_is_dock(App *app, Window win)
{
    Atom type;
    int format;
    unsigned long n, after;
    unsigned char *prop = NULL;
    int dock = 0;
    if (XGetWindowProperty(app->dpy, win, app->atom_wm_type, 0, 16, False, XA_ATOM,
                           &type, &format, &n, &after, &prop) == Success &&
        prop && format == 32) {
        Atom *atoms = (Atom *)(void *)prop;
        for (unsigned long i = 0; i < n; i++)
            if (atoms[i] == app->atom_type_dock)
                dock = 1;
    }
    if (prop)
        XFree(prop);
    return dock;
}

static int is_own_window(App *app, Window win)
{
    for (int i = 0; i < app->n_outs; i++)
        if (app->outs[i].win == win)
            return 1;
    return 0;
}

/* Rebuild the dock list from the root's children. Only mapped docks
 * reserve space: an autohidden panel that unmaps gives its edge back,
 * and one that stays mapped with a zero strut reserves nothing either
 * way. Each dock found gets PropertyChange+StructureNotify selected
 * on it, so strut edits and moves/resizes trigger a rescan without
 * waiting for the root-level events (which a reparenting WM may
 * deliver against the frame instead). */
static void scan_docks(App *app)
{
    Window root_ret, parent_ret, *children = NULL;
    unsigned int n_children = 0;
    app->n_docks = 0;

    app->x_trapped = 0;
    if (!XQueryTree(app->dpy, app->root, &root_ret, &parent_ret,
                    &children, &n_children) || !children) {
        app->x_trapped = -1;
        if (children)
            XFree(children);
        return;
    }
    for (unsigned int i = 0; i < n_children; i++) {
        Window win = children[i];
        if (win == app->root || is_own_window(app, win))
            continue;
        if (!window_is_dock(app, win))
            continue;
        XWindowAttributes attrs;
        if (!XGetWindowAttributes(app->dpy, win, &attrs))
            continue;
        if (attrs.map_state != IsViewable)
            continue;
        Dock d;
        memset(&d, 0, sizeof(d));
        d.win = win;
        /* attrs.x/y are parent-relative (the WM frame, when there is
         * one); the strut math wants root coordinates. */
        int rx = attrs.x, ry = attrs.y;
        Window child_ret;
        if (XTranslateCoordinates(app->dpy, win, app->root, 0, 0,
                                  &rx, &ry, &child_ret)) {
            d.x = rx;
            d.y = ry;
        } else {
            d.x = attrs.x;
            d.y = attrs.y;
        }
        d.w = attrs.width;
        d.h = attrs.height;
        long v[12];
        if (read_cardinals(app, win, app->atom_strut_partial, v, 12)) {
            d.has_partial = 1;
            memcpy(d.strut, v, sizeof(d.strut));
            memcpy(d.range, v + 4, sizeof(d.range));
        } else if (read_cardinals(app, win, app->atom_strut, v, 4)) {
            memcpy(d.strut, v, sizeof(d.strut));
        } else {
            continue; /* a dock reserving nothing reserves nothing */
        }
        if (d.strut[0] <= 0 && d.strut[1] <= 0 && d.strut[2] <= 0 && d.strut[3] <= 0)
            continue;
        XSelectInput(app->dpy, win, PropertyChangeMask | StructureNotifyMask);
        if (app->n_docks == app->cap_docks) {
            app->cap_docks = app->cap_docks ? app->cap_docks * 2 : 8;
            app->docks = xrealloc(app->docks, (size_t)app->cap_docks * sizeof(Dock));
        }
        app->docks[app->n_docks++] = d;
    }
    XFree(children);
    XSync(app->dpy, False); /* collect any trapped BadWindow before untrapping */
    app->x_trapped = -1;
}

/* Which output a dock belongs to: the one its center is inside, else
 * the nearest -- kiwm's output_index_for_point() rule, and the reason
 * one monitor's panel cannot eat into another's grid just for sharing
 * a screen row/column with it. */
static int dock_output_index(App *app, const Dock *d, const RealOutput *real, int n_real)
{
    (void)app;
    int cx = d->x + d->w / 2, cy = d->y + d->h / 2;
    int best = -1;
    long best_d2 = 0;
    for (int i = 0; i < n_real; i++) {
        long dx = cx < real[i].x ? real[i].x - cx
                  : cx >= real[i].x + real[i].w ? cx - (real[i].x + real[i].w - 1) : 0;
        long dy = cy < real[i].y ? real[i].y - cy
                  : cy >= real[i].y + real[i].h ? cy - (real[i].y + real[i].h - 1) : 0;
        long d2 = dx * dx + dy * dy;
        if (d2 == 0)
            return i;
        if (best < 0 || d2 < best_d2) {
            best = i;
            best_d2 = d2;
        }
    }
    return best;
}

/* Grid area for one output: its rectangle minus the reserved edges
 * of the docks attributed to it, mirroring kiwm's
 * compute_output_workarea() -- struts are screen-absolute, so an
 * output only loses space where its own rect overlaps the margin.
 * _PARTIAL ranges are honored: a left strut spanning only the top
 * half of the screen does not push icons on an output below it.
 * Returns 1 when the grid rectangle changed. */
static int update_grid_area(App *app, OutputState *out,
                            const RealOutput *real, int n_real)
{
    int screen_w = DisplayWidth(app->dpy, app->screen);
    int screen_h = DisplayHeight(app->dpy, app->screen);
    long sl = 0, sr = 0, st = 0, sb = 0;

    int my_index = -1;
    for (int i = 0; i < n_real; i++)
        if (strcmp(real[i].xo.name, out->name) == 0)
            my_index = i;

    for (int i = 0; i < app->n_docks; i++) {
        const Dock *d = &app->docks[i];
        if (my_index >= 0 && dock_output_index(app, d, real, n_real) != my_index)
            continue;
        /* Range spans: left/right run along y, top/bottom along x.
         * No _PARTIAL (or a zero span) means the full edge. */
        if (d->strut[0] > sl &&
            (!d->has_partial || d->range[1] <= d->range[0] ||
             (d->range[0] < out->y + out->h && d->range[1] >= out->y)))
            sl = d->strut[0];
        if (d->strut[1] > sr &&
            (!d->has_partial || d->range[3] <= d->range[2] ||
             (d->range[2] < out->y + out->h && d->range[3] >= out->y)))
            sr = d->strut[1];
        if (d->strut[2] > st &&
            (!d->has_partial || d->range[5] <= d->range[4] ||
             (d->range[4] < out->x + out->w && d->range[5] >= out->x)))
            st = d->strut[2];
        if (d->strut[3] > sb &&
            (!d->has_partial || d->range[7] <= d->range[6] ||
             (d->range[6] < out->x + out->w && d->range[7] >= out->x)))
            sb = d->strut[3];
    }

    int ux = out->x > sl ? out->x : (int)sl;
    int uy = out->y > st ? out->y : (int)st;
    int right_edge = screen_w - (int)sr;
    int bottom_edge = screen_h - (int)sb;
    int orx = out->x + out->w < right_edge ? out->x + out->w : right_edge;
    int ory = out->y + out->h < bottom_edge ? out->y + out->h : bottom_edge;

    /* No dock windows at all but the WM publishes a workarea (it
     * reserves space some other way): trust it only when there is a
     * single output, the one case where the published rectangle is
     * this output's and not every output's bounding box. */
    if (app->n_docks == 0 && n_real == 1) {
        long v[4];
        if (read_cardinals(app, app->root, app->atom_workarea, v, 4)) {
            if (v[0] > ux)
                ux = (int)v[0];
            if (v[1] > uy)
                uy = (int)v[1];
            if (v[0] + v[2] < orx)
                orx = (int)(v[0] + v[2]);
            if (v[1] + v[3] < ory)
                ory = (int)(v[1] + v[3]);
        }
    }

    int gx = ux - out->x, gy = uy - out->y;
    int gw = orx > ux ? orx - ux : 0;
    int gh = ory > uy ? ory - uy : 0;
    if (gw <= 0 || gh <= 0) { /* struts ate the output; keep a sliver */
        gx = 0;
        gy = 0;
        gw = out->w;
        gh = out->h;
    }
    int changed = gx != out->grid_x || gy != out->grid_y ||
                  gw != out->grid_w || gh != out->grid_h;
    out->grid_x = gx;
    out->grid_y = gy;
    out->grid_w = gw;
    out->grid_h = gh;
    return changed;
}

/* Rescan docks and reorganize every grid they affect. */
static void refresh_docks(App *app)
{
    scan_docks(app);
    RealOutput real[XIS_MAX_OUTPUTS];
    int n_real = list_real_outputs(app, real, XIS_MAX_OUTPUTS, 0);
    app->n_real = n_real;
    for (int i = 0; i < app->n_outs; i++) {
        OutputState *out = &app->outs[i];
        if (update_grid_area(app, out, real, n_real)) {
            compute_layout(out);
            redraw(app, out);
        }
    }
}

static void schedule_dock_rescan(App *app)
{
    /* Debounce: a panel animating, or a session starting twenty
     * windows at once, is one rescan, not twenty. */
    if (!app->dock_due_ms)
        app->dock_due_ms = now_ms() + DOCK_RESCAN_DEBOUNCE_MS;
}

/* ------------------------------------------------------------------ */
/* windows                                                             */
/* ------------------------------------------------------------------ */

static int compositor_present(App *app)
{
    return XGetSelectionOwner(app->dpy, app->atom_cm) != None;
}

static Visual *find_argb_visual(App *app)
{
    XVisualInfo tmpl;
    tmpl.screen = app->screen;
    tmpl.depth = 32;
    tmpl.class = TrueColor;
    int n = 0;
    XVisualInfo *infos = XGetVisualInfo(app->dpy, VisualScreenMask | VisualDepthMask | VisualClassMask,
                                        &tmpl, &n);
    Visual *v = NULL;
    if (infos && n > 0)
        v = infos[0].visual;
    if (infos)
        XFree(infos);
    return v;
}

static void destroy_output_window(App *app, OutputState *out)
{
    if (out->win_surf) {
        cairo_surface_destroy(out->win_surf);
        out->win_surf = NULL;
    }
    if (out->scene) {
        cairo_surface_destroy(out->scene);
        out->scene = NULL;
    }
    if (out->win != None) {
        XDestroyWindow(app->dpy, out->win);
        out->win = None;
    }
    if (out->colormap) {
        XFreeColormap(app->dpy, out->colormap);
        out->colormap = 0;
    }
    out->shape_hash = 0;
}

static void create_output_window(App *app, OutputState *out)
{
    destroy_output_window(app, out);
    out->win_x = out->x;
    out->win_y = out->y;
    out->win_w = out->w;
    out->win_h = out->h;

    XSetWindowAttributes attrs;
    memset(&attrs, 0, sizeof(attrs));
    attrs.background_pixel = 0;
    attrs.border_pixel = 0;
    attrs.override_redirect = False;
    unsigned long mask = CWBackPixel | CWBorderPixel | CWOverrideRedirect;
    if (app->argb_mode) {
        out->colormap = XCreateColormap(app->dpy, app->root, app->visual, AllocNone);
        attrs.colormap = out->colormap;
        mask |= CWColormap;
    }
    out->win = XCreateWindow(app->dpy, app->root, out->x, out->y,
                             (unsigned)out->w, (unsigned)out->h, 0,
                             app->depth, InputOutput, app->visual, mask, &attrs);

    char title[128];
    snprintf(title, sizeof(title), "xisdesk:%s", out->name);
    XStoreName(app->dpy, out->win, title);
    XClassHint ch = { (char *)"xisdesk", (char *)"xisdesk" };
    XSetClassHint(app->dpy, out->win, &ch);

    Atom wm_type_desktop = XInternAtom(app->dpy, "_NET_WM_WINDOW_TYPE_DESKTOP", False);
    XChangeProperty(app->dpy, out->win, app->atom_wm_type, XA_ATOM, 32, PropModeReplace,
                    (unsigned char *)&wm_type_desktop, 1);
    Atom wm_desktop = XInternAtom(app->dpy, "_NET_WM_DESKTOP", False);
    long sticky = 0xFFFFFFFFL;
    XChangeProperty(app->dpy, out->win, wm_desktop, XA_CARDINAL, 32, PropModeReplace,
                    (unsigned char *)&sticky, 1);
    /* Prefer not to bypass the compositor, same as xisback: an
     * output-sized window is exactly what unredirect heuristics eat,
     * and this one's transparency only works composited. */
    Atom bypass = XInternAtom(app->dpy, "_NET_WM_BYPASS_COMPOSITOR", False);
    long bypass_val = 2;
    XChangeProperty(app->dpy, out->win, bypass, XA_CARDINAL, 32, PropModeReplace,
                    (unsigned char *)&bypass_val, 1);

    XWMHints hints;
    memset(&hints, 0, sizeof(hints));
    hints.flags = InputHint;
    hints.input = True;
    XSetWMHints(app->dpy, out->win, &hints);

    XSelectInput(app->dpy, out->win,
                 ButtonPressMask | KeyPressMask | ExposureMask | StructureNotifyMask);

    out->win_surf = cairo_xlib_surface_create(app->dpy, out->win, app->visual,
                                              out->w, out->h);
    compute_layout(out);
    XMapWindow(app->dpy, out->win);
    redraw(app, out);
}

static void watch_output_dir(App *app, OutputState *out)
{
    out->inotify_wd = -1;
    if (app->inotify_fd < 0)
        return;
    out->inotify_wd = inotify_add_watch(app->inotify_fd, out->desktop_dir,
                                        IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO |
                                            IN_MODIFY | IN_ATTRIB | IN_DELETE_SELF | IN_MOVE_SELF);
}

static void free_output_state(App *app, OutputState *out)
{
    destroy_output_window(app, out);
    free_items(out);
    if (app->inotify_fd >= 0 && out->inotify_wd >= 0)
        inotify_rm_watch(app->inotify_fd, out->inotify_wd);
}

/* Identity for carrying state across a rebuild: the EDID id when the
 * monitor has one (it survives connector renames), else the name. */
static int same_output(const OutputState *out, const RealOutput *r)
{
    if (out->id[0] && r->xo.id[0])
        return strcmp(out->id, r->xo.id) == 0;
    return strcmp(out->name, r->xo.name) == 0;
}

/* (Re)build the enabled-output list from the live RandR state: at
 * startup, on RandR changes (hotplug, primary change, geometry), and
 * when the compositor comes or goes (the visual/depth may have to
 * change, which means new windows). Outputs that survive with the
 * same rectangle and mode keep their window, items and selection;
 * selection is also carried by filename across a recreated window. */
static void rebuild_outputs(App *app, int forced)
{
    Visual *argb = find_argb_visual(app);
    int want_argb = argb && compositor_present(app);
    int mode_changed = want_argb != app->argb_mode;
    app->argb_mode = want_argb;
    app->visual = app->argb_mode ? argb : DefaultVisual(app->dpy, app->screen);
    app->depth = app->argb_mode ? 32 : DefaultDepth(app->dpy, app->screen);

    RealOutput real[XIS_MAX_OUTPUTS];
    int n_real = list_real_outputs(app, real, XIS_MAX_OUTPUTS, forced);
    app->n_real = n_real;
    scan_docks(app);

    OutputState *old = app->outs;
    int n_old = app->n_outs;
    app->outs = NULL;
    app->n_outs = 0;
    app->cap_outs = 0;

    for (int i = 0; i < n_real; i++) {
        const OutputCfg *cfg = cfg_matching(app, &real[i].xo);
        if (!output_enabled(app, &real[i], cfg))
            continue;

        OutputState out;
        memset(&out, 0, sizeof(out));
        out.selected = -1;
        out.last_click_item = -1;
        out.inotify_wd = -1;
        snprintf(out.name, sizeof(out.name), "%s", real[i].xo.name);
        snprintf(out.id, sizeof(out.id), "%s", real[i].xo.id);
        out.x = real[i].x;
        out.y = real[i].y;
        out.w = real[i].w;
        out.h = real[i].h;
        out.primary = real[i].primary;
        snprintf(out.desktop_dir, sizeof(out.desktop_dir), "%s",
                 cfg && cfg->desktop_dir[0] ? cfg->desktop_dir : app->desktop_dir);
        out.icon_size = cfg && cfg->icon_size ? cfg->icon_size : app->icon_size;
        resolve_output_font(app, cfg, &out);

        /* Carry the previous state for this output, if any. */
        OutputState *prev = NULL;
        for (int j = 0; j < n_old; j++)
            if (same_output(&old[j], &real[i])) {
                prev = &old[j];
                break;
            }
        int keep_window = 0;
        if (prev) {
            out.items = prev->items;
            out.n_items = prev->n_items;
            out.selected = prev->selected;
            out.last_click_item = prev->last_click_item;
            out.last_click_ms = prev->last_click_ms;
            out.warned_state = prev->warned_state;
            snprintf(out.warned_dir, sizeof(out.warned_dir), "%s", prev->warned_dir);
            prev->items = NULL;
            prev->n_items = 0;
            prev->selected = -1;
            if (!mode_changed && prev->win != None &&
                prev->win_x == out.x && prev->win_y == out.y &&
                prev->win_w == out.w && prev->win_h == out.h &&
                strcmp(prev->desktop_dir, out.desktop_dir) == 0 &&
                prev->icon_size == out.icon_size &&
                strcmp(prev->font, out.font) == 0 &&
                prev->font_px == out.font_px) {
                keep_window = 1;
                out.win = prev->win;
                out.colormap = prev->colormap;
                out.win_surf = prev->win_surf;
                out.scene = prev->scene;
                out.win_x = prev->win_x;
                out.win_y = prev->win_y;
                out.win_w = prev->win_w;
                out.win_h = prev->win_h;
                out.grid_x = prev->grid_x;
                out.grid_y = prev->grid_y;
                out.grid_w = prev->grid_w;
                out.grid_h = prev->grid_h;
                out.shape_hash = prev->shape_hash;
                out.inotify_wd = prev->inotify_wd;
                prev->win = None;
                prev->colormap = 0;
                prev->win_surf = NULL;
                prev->scene = NULL;
                prev->inotify_wd = -1;
            }
        }

        if (app->n_outs == app->cap_outs) {
            app->cap_outs = app->cap_outs ? app->cap_outs * 2 : 4;
            app->outs = xrealloc(app->outs, (size_t)app->cap_outs * sizeof(OutputState));
        }
        app->outs[app->n_outs] = out;
        OutputState *o = &app->outs[app->n_outs];
        app->n_outs++;

        if (!keep_window) {
            load_items(o); /* also restores selection by filename */
            watch_output_dir(app, o);
            update_grid_area(app, o, real, n_real);
            create_output_window(app, o);
        } else if (update_grid_area(app, o, real, n_real)) {
            compute_layout(o);
            redraw(app, o);
        }
    }

    for (int j = 0; j < n_old; j++)
        free_output_state(app, &old[j]);
    free(old);
}

/* ------------------------------------------------------------------ */
/* launching                                                           */
/* ------------------------------------------------------------------ */

static char *shell_quote(const char *s)
{
    size_t cap = strlen(s) * 4 + 3;
    char *out = malloc(cap);
    if (!out)
        return xstrdup("''");
    char *p = out;
    *p++ = '\'';
    for (const char *c = s; *c; c++) {
        if (*c == '\'') {
            memcpy(p, "'\\''", 4);
            p += 4;
        } else {
            *p++ = *c;
        }
    }
    *p++ = '\'';
    *p = '\0';
    return out;
}

/* Strip freedesktop Exec field codes (%f %F %u %U %i %c %k ...):
 * xisdesk launches the app itself, with no file/URL/icon argument to
 * substitute, so every code is simply removed; %% is a literal %. */
static char *strip_field_codes(const char *exec)
{
    char *out = xstrdup(exec);
    char *w = out;
    for (const char *r = exec; *r; r++) {
        if (*r == '%' && r[1]) {
            if (r[1] == '%')
                *w++ = '%';
            r++;
            continue;
        }
        *w++ = *r;
    }
    *w = '\0';
    return out;
}

static void launch_item(App *app, OutputState *out, int idx)
{
    if (idx < 0 || idx >= out->n_items)
        return;
    Item *it = &out->items[idx];

    char cmd[PATH_MAX + 512];
    if (it->url) {
        char *q = shell_quote(it->url);
        snprintf(cmd, sizeof(cmd), "xdg-open %s", q);
        free(q);
    } else if (it->exec) {
        char *stripped = strip_field_codes(it->exec);
        snprintf(cmd, sizeof(cmd), "%s", stripped);
        free(stripped);
    } else if (it->is_dir) {
        char *q = shell_quote(it->path);
        snprintf(cmd, sizeof(cmd), "kifiles %s", q);
        free(q);
    } else {
        char *q = shell_quote(it->path);
        snprintf(cmd, sizeof(cmd), "xdg-open %s", q);
        free(q);
    }
    if (!cmd[0])
        return;

    /* Launch feedback over the icon, same as the panel's launchers;
     * silently a no-op without a compositor. */
    if (idx < out->visible) {
        int cx, cy;
        cell_rect(out, idx, &cx, &cy);
        cairo_surface_t *surf = icon_surface(app, out, it->icon);
        if (surf)
            xis_launchfx_trigger(app->dpy, app->screen, surf,
                                 out->win_x + cx + out->cell_w / 2,
                                 out->win_y + cy + out->icon_size / 2, out->icon_size);
    }
    xis_spawn_detached(cmd);
}

/* ------------------------------------------------------------------ */
/* events                                                              */
/* ------------------------------------------------------------------ */

static OutputState *output_for_window(App *app, Window win)
{
    for (int i = 0; i < app->n_outs; i++)
        if (app->outs[i].win == win)
            return &app->outs[i];
    return NULL;
}

static int item_at(OutputState *out, int x, int y)
{
    for (int i = 0; i < out->visible; i++) {
        int cx, cy;
        cell_rect(out, i, &cx, &cy);
        if (x >= cx && x < cx + out->cell_w && y >= cy && y < cy + out->cell_h)
            return i;
    }
    return -1;
}

static void handle_button(App *app, OutputState *out, XButtonEvent *ev)
{
    if (ev->button != Button1)
        return;
    int idx = item_at(out, ev->x, ev->y);
    if (idx < 0)
        return;
    /* Keyboard focus follows the click, like xisback's layer: arrow
     * keys and Enter only mean something once an icon is selected. */
    XSetInputFocus(app->dpy, out->win, RevertToParent, CurrentTime);
    uint64_t now = now_ms();
    int dbl = idx == out->last_click_item && now - out->last_click_ms <= DOUBLE_CLICK_MS;
    out->last_click_item = idx;
    out->last_click_ms = now;
    out->selected = idx;
    redraw(app, out);
    if (dbl)
        launch_item(app, out, idx);
}

static void handle_key(App *app, OutputState *out, XKeyEvent *ev)
{
    KeySym ks = XLookupKeysym(ev, 0);
    int sel = out->selected;
    switch (ks) {
    case XK_Up:
        sel = sel > 0 ? sel - 1 : 0;
        break;
    case XK_Down:
        sel = sel < out->visible - 1 ? sel + 1 : sel;
        if (sel < 0 && out->visible > 0)
            sel = 0;
        break;
    case XK_Left:
        sel = sel - out->rows >= 0 ? sel - out->rows : sel;
        break;
    case XK_Right:
        sel = sel + out->rows < out->visible ? sel + out->rows : sel;
        if (sel < 0 && out->visible > 0)
            sel = 0;
        break;
    case XK_Return:
    case XK_KP_Enter:
        launch_item(app, out, out->selected);
        return;
    case XK_Escape:
        out->selected = -1;
        redraw(app, out);
        return;
    default:
        return;
    }
    if (sel >= 0 && sel < out->visible && sel != out->selected) {
        out->selected = sel;
        redraw(app, out);
    }
}

static void handle_event(App *app, XEvent *ev)
{
    if (xis_launchfx_handle_event(ev))
        return;

    if (app->rr_event_base && ev->type == app->rr_event_base + RRScreenChangeNotify) {
        XRRUpdateConfiguration(ev);
        rebuild_outputs(app, 1);
        return;
    }
    if (app->xfixes_event_base && ev->type == app->xfixes_event_base + XFixesSelectionNotify) {
        XFixesSelectionNotifyEvent *sev = (XFixesSelectionNotifyEvent *)ev;
        if (sev->selection == app->atom_cm) {
            /* Compositor came or went: the windows' visual/depth may
             * have to change with it, which means new windows. */
            int want_argb = find_argb_visual(app) && compositor_present(app);
            if (want_argb != app->argb_mode)
                rebuild_outputs(app, 0);
        }
        return;
    }

    switch (ev->type) {
    case Expose: {
        OutputState *out = output_for_window(app, ev->xexpose.window);
        if (out && ev->xexpose.count == 0)
            redraw(app, out);
        break;
    }
    case ButtonPress: {
        OutputState *out = output_for_window(app, ev->xbutton.window);
        if (out)
            handle_button(app, out, &ev->xbutton);
        break;
    }
    case KeyPress: {
        OutputState *out = output_for_window(app, ev->xkey.window);
        if (out)
            handle_key(app, out, &ev->xkey);
        break;
    }
    case ConfigureNotify: {
        OutputState *out = output_for_window(app, ev->xconfigure.window);
        if (out) {
            if (ev->xconfigure.width != out->win_w ||
                ev->xconfigure.height != out->win_h ||
                ev->xconfigure.x != out->win_x ||
                ev->xconfigure.y != out->win_y) {
                out->win_x = ev->xconfigure.x;
                out->win_y = ev->xconfigure.y;
                out->win_w = ev->xconfigure.width;
                out->win_h = ev->xconfigure.height;
                out->x = out->win_x;
                out->y = out->win_y;
                out->w = out->win_w;
                out->h = out->win_h;
                if (out->win_surf)
                    cairo_xlib_surface_set_size(out->win_surf, out->win_w, out->win_h);
                RealOutput real[XIS_MAX_OUTPUTS];
                int n_real = list_real_outputs(app, real, XIS_MAX_OUTPUTS, 0);
                update_grid_area(app, out, real, n_real);
                compute_layout(out);
                redraw(app, out);
            }
        } else if (ev->xconfigure.window != app->root) {
            /* Some other top-level window moved/resized: it might be
             * a dock (or a frame around one). Cheap filter: only a
             * window whose type we have not checked costs a rescan,
             * and the rescan itself is debounced. */
            schedule_dock_rescan(app);
        }
        break;
    }
    case MapNotify:
    case UnmapNotify:
    case DestroyNotify:
        /* A dock appearing, autohiding or going away changes the
         * reserved edges. Our own windows are not docks. */
        if (!is_own_window(app, ev->xmap.window))
            schedule_dock_rescan(app);
        break;
    case PropertyNotify:
        if (ev->xproperty.window == app->root &&
            ev->xproperty.atom == app->atom_workarea) {
            schedule_dock_rescan(app);
        } else if (ev->xproperty.atom == app->atom_strut_partial ||
                   ev->xproperty.atom == app->atom_strut ||
                   ev->xproperty.atom == app->atom_wm_type) {
            /* Selected on dock windows in scan_docks(); a panel
             * editing its strut (floating/gap flips, autohide
             * thickness) reorganizes the grid without moving. */
            schedule_dock_rescan(app);
        }
        break;
    default:
        break;
    }
}

/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */

static void usage(FILE *out)
{
    fprintf(out,
            "usage: xisdesk [--desktop-dir PATH] [--icon-size N]\n"
            "               [--dump-items] [--help] [--version]\n"
            "\n"
            "Desktop-icon layer over xisback, one window per enabled\n"
            "output. Config: ~/.config/xisdesk.conf (icon_size,\n"
            "icon_theme, desktop_dir, font, outputs, [output:<id>]\n"
            "sections). Selection colors follow kitheme, the label\n"
            "font the session theme, both reloaded live.\n"
            "--desktop-dir/--icon-size override the global values;\n"
            "per-output sections still win for their output.\n"
            "--dump-items prints output<TAB>label<TAB>icon<TAB>path\n"
            "per item of every enabled output, then exits.\n"
            "See README.md.\n");
}

/* --dump-items without a display: the enabled set cannot be resolved
 * against RandR, so name outputs as the config does (the primary is
 * just "primary"). With a display, real connector names are used. */
static int dump_items_no_display(App *app)
{
    typedef struct {
        char name[XIS_OUTPUT_STR_LEN];
        const OutputCfg *cfg;
    } DumpOut;
    DumpOut list[MAX_OUTPUT_CFGS];
    int n = 0;
    if (app->outputs_mode == OUTPUTS_LIST) {
        for (int i = 0; i < app->n_outputs_list && n < MAX_OUTPUT_CFGS; i++) {
            snprintf(list[n].name, sizeof(list[n].name), "%s", app->outputs_list[i]);
            list[n].cfg = NULL;
            for (int j = 0; j < app->n_cfgs; j++)
                if (strcmp(app->cfgs[j].id, list[n].name) == 0)
                    list[n].cfg = &app->cfgs[j];
            if (!list[n].cfg || !list[n].cfg->has_enabled || list[n].cfg->enabled)
                n++;
        }
    } else {
        snprintf(list[0].name, sizeof(list[0].name), "%s",
                 app->outputs_mode == OUTPUTS_ALL ? "all" : "primary");
        list[0].cfg = NULL;
        n = 1;
    }
    for (int j = 0; j < app->n_cfgs && n < MAX_OUTPUT_CFGS; j++) {
        const OutputCfg *c = &app->cfgs[j];
        if (!c->has_enabled || !c->enabled)
            continue;
        int dup = 0;
        for (int i = 0; i < n; i++)
            if (strcmp(list[i].name, c->id) == 0)
                dup = 1;
        if (!dup) {
            snprintf(list[n].name, sizeof(list[n].name), "%s", c->id);
            list[n].cfg = c;
            n++;
        }
    }

    for (int i = 0; i < n; i++) {
        OutputState out;
        memset(&out, 0, sizeof(out));
        out.selected = -1;
        out.inotify_wd = -1;
        snprintf(out.name, sizeof(out.name), "%.*s", (int)sizeof(out.name) - 1, list[i].name);
        snprintf(out.desktop_dir, sizeof(out.desktop_dir), "%s",
                 list[i].cfg && list[i].cfg->desktop_dir[0]
                     ? list[i].cfg->desktop_dir : app->desktop_dir);
        out.icon_size = app->icon_size;
        load_items(&out);
        for (int k = 0; k < out.n_items; k++)
            printf("%s\t%s\t%s\t%s\n", out.name, out.items[k].label,
                   out.items[k].icon, out.items[k].path);
        free_items(&out);
    }
    return 0;
}

static int dump_items(App *app)
{
    app->dpy = XOpenDisplay(NULL);
    if (!app->dpy)
        return dump_items_no_display(app);
    app->screen = DefaultScreen(app->dpy);
    app->root = RootWindow(app->dpy, app->screen);

    RealOutput real[XIS_MAX_OUTPUTS];
    int n_real = list_real_outputs(app, real, XIS_MAX_OUTPUTS, 1);
    for (int i = 0; i < n_real; i++) {
        const OutputCfg *cfg = cfg_matching(app, &real[i].xo);
        if (!output_enabled(app, &real[i], cfg))
            continue;
        OutputState out;
        memset(&out, 0, sizeof(out));
        out.selected = -1;
        out.inotify_wd = -1;
        snprintf(out.name, sizeof(out.name), "%s", real[i].xo.name);
        snprintf(out.desktop_dir, sizeof(out.desktop_dir), "%s",
                 cfg && cfg->desktop_dir[0] ? cfg->desktop_dir : app->desktop_dir);
        out.icon_size = app->icon_size;
        load_items(&out);
        for (int k = 0; k < out.n_items; k++)
            printf("%s\t%s\t%s\t%s\n", out.name, out.items[k].label,
                   out.items[k].icon, out.items[k].path);
        free_items(&out);
    }
    XCloseDisplay(app->dpy);
    return 0;
}

int main(int argc, char **argv)
{
    App app;
    memset(&app, 0, sizeof(app));
    app.inotify_fd = -1;
    app.x_trapped = -1;
    app.watch_kitheme.wd = -1;
    app.watch_kiconfd.wd = -1;
    app.watch_central.wd = -1;
    load_config(&app);
    load_theme_state(&app);

    int do_dump = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage(stdout);
            return 0;
        } else if (strcmp(argv[i], "--version") == 0) {
            printf("xisdesk %s\n", XISDESK_VERSION);
            return 0;
        } else if (strcmp(argv[i], "--dump-items") == 0) {
            do_dump = 1;
        } else if (strcmp(argv[i], "--desktop-dir") == 0 && i + 1 < argc) {
            expand_home(argv[++i], app.desktop_dir, sizeof(app.desktop_dir));
        } else if (strcmp(argv[i], "--icon-size") == 0 && i + 1 < argc) {
            app.icon_size = clamp_icon_size(atoi(argv[++i]));
        } else {
            fprintf(stderr, "xisdesk: unknown option %s\n", argv[i]);
            usage(stderr);
            return 1;
        }
    }

    if (do_dump)
        return dump_items(&app);

    /* One instance per session, flock'd like xisback's lock. A second
     * invocation has nothing useful to say to the first (no protocol
     * yet), so it just reports and exits. */
    const char *rundir = getenv("XDG_RUNTIME_DIR");
    if (!rundir || !*rundir)
        rundir = "/tmp";
    char lockpath[PATH_MAX];
    snprintf(lockpath, sizeof(lockpath), "%s/xisdesk.lock", rundir);
    int lockfd = open(lockpath, O_CREAT | O_RDWR, 0600);
    if (lockfd < 0) {
        perror("xisdesk: open lock");
        return 1;
    }
    if (flock(lockfd, LOCK_EX | LOCK_NB) != 0) {
        fprintf(stderr, "xisdesk: already running\n");
        close(lockfd);
        return 1;
    }

    app.dpy = XOpenDisplay(NULL);
    if (!app.dpy) {
        fprintf(stderr, "xisdesk: cannot open display\n");
        return 1;
    }
    app.screen = DefaultScreen(app.dpy);
    app.root = RootWindow(app.dpy, app.screen);
    g_app_for_errors = &app;
    XSetErrorHandler(x_error_handler);
    char cm_name[64];
    snprintf(cm_name, sizeof(cm_name), "_NET_WM_CM_S%d", app.screen);
    app.atom_cm = XInternAtom(app.dpy, cm_name, False);
    app.atom_workarea = XInternAtom(app.dpy, "_NET_WORKAREA", False);
    app.atom_wm_type = XInternAtom(app.dpy, "_NET_WM_WINDOW_TYPE", False);
    app.atom_type_dock = XInternAtom(app.dpy, "_NET_WM_WINDOW_TYPE_DOCK", False);
    app.atom_strut = XInternAtom(app.dpy, "_NET_WM_STRUT", False);
    app.atom_strut_partial = XInternAtom(app.dpy, "_NET_WM_STRUT_PARTIAL", False);

    int rr_error_base = 0;
    if (XRRQueryExtension(app.dpy, &app.rr_event_base, &rr_error_base))
        XRRSelectInput(app.dpy, app.root, RRScreenChangeNotifyMask);
    int xfixes_error_base = 0;
    if (XFixesQueryExtension(app.dpy, &app.xfixes_event_base, &xfixes_error_base))
        XFixesSelectSelectionInput(app.dpy, app.root, app.atom_cm,
                                   XFixesSetSelectionOwnerNotifyMask |
                                       XFixesSelectionWindowDestroyNotifyMask |
                                       XFixesSelectionClientCloseNotifyMask);
    /* PropertyChange for _NET_WORKAREA; SubstructureNotify so dock
     * windows mapping/unmapping/moving (panels appearing, autohiding,
     * being dragged to another edge) trigger a strut rescan. This
     * fires for every top-level window, hence the debounce and the
     * cheap filters in handle_event(). */
    XSelectInput(app.dpy, app.root, PropertyChangeMask | SubstructureNotifyMask);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGCHLD, SIG_IGN);

    app.inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    arm_theme_watches(&app);
    rebuild_outputs(&app, 1);

    int xfd = ConnectionNumber(app.dpy);
    while (!g_stop) {
        while (XPending(app.dpy) > 0) {
            XEvent ev;
            XNextEvent(app.dpy, &ev);
            handle_event(&app, &ev);
            if (g_stop)
                break;
        }
        if (g_stop)
            break;

        uint64_t now = now_ms();
        if (app.theme_due_ms && now >= app.theme_due_ms) {
            app.theme_due_ms = 0;
            apply_theme_reload(&app);
            continue;
        }
        if (app.dock_due_ms && now >= app.dock_due_ms) {
            app.dock_due_ms = 0;
            refresh_docks(&app);
            continue;
        }
        int reloaded = 0;
        for (int i = 0; i < app.n_outs; i++) {
            OutputState *out = &app.outs[i];
            if (out->reload_due_ms && now >= out->reload_due_ms) {
                out->reload_due_ms = 0;
                load_items(out);
                compute_layout(out);
                redraw(&app, out);
                reloaded = 1;
            }
        }
        if (reloaded)
            continue;
        xis_launchfx_tick(now);

        int timeout_ms = -1;
        uint64_t wake = xis_launchfx_next_wake_ms();
        if (wake) {
            timeout_ms = wake > now ? (int)(wake - now) : 0;
            if (timeout_ms > 33)
                timeout_ms = 33;
        }
        uint64_t due = app.dock_due_ms;
        if (app.theme_due_ms && (!due || app.theme_due_ms < due))
            due = app.theme_due_ms;
        for (int i = 0; i < app.n_outs; i++)
            if (app.outs[i].reload_due_ms &&
                (!due || app.outs[i].reload_due_ms < due))
                due = app.outs[i].reload_due_ms;
        if (due) {
            int t = due > now ? (int)(due - now) : 0;
            if (timeout_ms < 0 || t < timeout_ms)
                timeout_ms = t;
        }

        struct pollfd fds[2];
        fds[0].fd = xfd;
        fds[0].events = POLLIN;
        fds[0].revents = 0;
        int nfds = 1;
        if (app.inotify_fd >= 0) {
            fds[1].fd = app.inotify_fd;
            fds[1].events = POLLIN;
            fds[1].revents = 0;
            nfds = 2;
        }
        XFlush(app.dpy);
        int r = poll(fds, nfds, timeout_ms);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (nfds == 2 && (fds[1].revents & POLLIN)) {
            char buf[4096];
            ssize_t nread;
            while ((nread = read(app.inotify_fd, buf, sizeof(buf))) > 0) {
                for (char *p = buf; p < buf + nread;) {
                    struct inotify_event *iev = (struct inotify_event *)(void *)p;
                    for (int i = 0; i < app.n_outs; i++)
                        if (app.outs[i].inotify_wd == iev->wd)
                            /* Debounce: copying ten files in is one
                             * reload, not ten. */
                            app.outs[i].reload_due_ms = now_ms() + 100;
                    if (theme_watch_hit(&app.watch_kitheme, iev) ||
                        theme_watch_hit(&app.watch_kiconfd, iev) ||
                        theme_watch_hit(&app.watch_central, iev))
                        /* kiconf writes several files in a row when
                         * a theme is applied; settle, then reload
                         * once. */
                        app.theme_due_ms = now_ms() + THEME_RELOAD_DEBOUNCE_MS;
                    p += sizeof(struct inotify_event) + iev->len;
                }
            }
        }
    }

    for (int i = 0; i < app.n_outs; i++)
        free_output_state(&app, &app.outs[i]);
    free(app.outs);
    free(app.docks);
    if (app.inotify_fd >= 0)
        close(app.inotify_fd);
    XCloseDisplay(app.dpy);
    close(lockfd);
    return 0;
}
