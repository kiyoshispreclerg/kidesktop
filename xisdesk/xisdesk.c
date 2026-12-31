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
 * Thumbnails are read from the freedesktop cache, never generated
 * here: when the shared ki-thumbnails.conf (kiconf's Miniaturas
 * tab, the file kifiles applies) allows a file's type and a valid
 * thumbnail is in ~/.cache/thumbnails/normal, that 128px PNG is
 * drawn instead of the theme icon -- same decode cost as an icon,
 * no generator, no toolkit. Cache misses are handed to kifiles in
 * one batch (`kifiles --thumbnail`, the same delegation as the
 * menu and the trash): generating decodes the full-size picture,
 * and that cost belongs in a process that dies and gives the
 * memory back. A stale thumbnail or a type turned off shows the
 * icon; the cache dir and the config are watched, so generated
 * thumbnails and kiconf toggles both apply live.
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
 *
 * Selection is a set on one output at a time: Ctrl+click toggles,
 * Shift+click ranges from the anchor, Ctrl+A takes the visible
 * grid. Right-clicking an icon (or Menu/Shift+F10) delegates to
 * kifiles --context-menu, and Delete to kifiles --trash, acting on
 * the whole selection: file operations are kifiles'. When kifiles
 * cannot start, a small kitheme-drawn menu (Open / Move to trash)
 * and the hand-done freedesktop trash with confirmation through
 * `xisserve --question` take over, so the desktop stays usable
 * without kifiles. kisession starts xisdesk as a supervised
 * service by default (SERVICE xisdesk 0 turns it off).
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
#include "../shared/xis_double_click.h"
#include "../shared/xis_i18n.h"
#include "../shared/xis_thumbs_conf.h"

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
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define XISDESK_VERSION "0.2.6"
#define MAX_ITEMS 512
#define MAX_OUTPUT_CFGS 32
/* Grid defaults mirror kifiles' icon view (margin 6, column spacing
 * 2, row spacing 4); margin=/spacing= in the config override them. */
#define DEFAULT_GRID_MARGIN 6
#define DEFAULT_GRID_SPACING_X 2
#define DEFAULT_GRID_SPACING_Y 4
#define MAX_GRID_SPACING 128
#define MAX_GRID_MARGIN 256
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
    int sel;        /* in the selection set (one output holds it) */
    time_t mtime;   /* target's, for thumbnail cache validation */
    const char *mime; /* from the extension table, NULL = no thumbnail */
    /* Cached freedesktop thumbnail, resolved lazily at draw time and
     * owned by the item (freed with it on reload). thumb_size /
     * thumb_conf_gen / thumb_cache_gen record what the surface (or
     * the miss) was resolved against: any of them moving
     * re-resolves (a cache clear drops back to icons, a thumbnail
     * generated later replaces the icon). */
    cairo_surface_t *thumb;
    int thumb_size;
    unsigned thumb_conf_gen;
    unsigned thumb_cache_gen;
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
    int spacing, spacing_x, spacing_y, margin; /* -1 = unset */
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
    int spacing_x, spacing_y, margin; /* resolved grid spacing/margin */
    char font[FONT_DESC_LEN]; /* resolved label font description */
    int font_px;             /* explicit label size, 0 = icon-derived */
    int font_from_theme;     /* font came from the session theme, so a
                                theme reload re-resolves it */

    Item *items;
    int n_items;
    int selected; /* keyboard cursor index, -1 = none; the set
                     itself is Item.sel. Cursor may sit on an
                     unselected item (Ctrl+arrows / toggle-off). */
    int anchor;   /* range-selection anchor index, -1 = none */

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

/* One selected item, identity copied out of the output (which may
 * reload under the menu/confirmation). */
typedef struct {
    char *path, *filename, *label;
} SelTarget;

/* The icon context menu, when open (win == None when closed). The
 * selection it acts on is copied out of the output. */
typedef struct {
    Window win;
    Colormap colormap;
    cairo_surface_t *surf;
    int x, y, w, h;
    int item_h, sep_h, pad;
    int hover; /* action index, -1 = none */
    int open_x, open_y; /* root coords of the opening click */
    uint64_t open_ms;
    SelTarget *targets; /* the selection the actions apply to */
    int n_targets;
    char *icon; /* clicked/cursor item's, for the Open row */
    char out_name[XIS_OUTPUT_STR_LEN];
    char out_id[XIS_OUTPUT_STR_LEN];
    char desktop_dir[PATH_MAX];
    char font[FONT_DESC_LEN];
    int font_px;
} MenuState;

/* A pending trash confirmation (xisserve --question child + its
 * stdout pipe). pid < 0 = none; only one at a time. */
typedef struct {
    pid_t pid;
    int pipe_fd;
    SelTarget *targets;
    int n_targets;
    char desktop_dir[PATH_MAX];
    char out_name[XIS_OUTPUT_STR_LEN];
    char out_id[XIS_OUTPUT_STR_LEN];
    char buf[64];
    size_t len;
} ConfirmState;

/* A delegated kifiles child (--context-menu or --trash), pid < 0 =
 * none. The selection and where it came from are kept so a child
 * that never opened (exec failed, or kifiles exited 2) can fall
 * back to the built-in menu / confirmed trash. One at a time: a
 * second right-click while one is pending is ignored. */
typedef struct {
    pid_t pid;
    int trash; /* 0 = context menu, 1 = trash */
    SelTarget *targets;
    int n_targets;
    int idx;   /* clicked/cursor item, for the fallback menu */
    int rx, ry;
    char desktop_dir[PATH_MAX];
    char out_name[XIS_OUTPUT_STR_LEN];
    char out_id[XIS_OUTPUT_STR_LEN];
} DelegateState;

struct App {
    /* config */
    int icon_size;
    int spacing, spacing_x, spacing_y, margin; /* -1 = unset */
    char icon_theme[128];     /* xisdesk.conf's, "" = unset */
    char eff_icon_theme[128]; /* icon_theme, else kiconfd.conf's */
    char font[FONT_DESC_LEN]; /* xisdesk.conf's global font=, "" = unset */
    char desktop_dir[PATH_MAX]; /* global folder, resolved */
    enum { OUTPUTS_PRIMARY, OUTPUTS_ALL, OUTPUTS_LIST } outputs_mode;
    char outputs_list[MAX_OUTPUT_CFGS][XIS_OUTPUT_STR_LEN];
    int n_outputs_list;
    OutputCfg cfgs[MAX_OUTPUT_CFGS];
    int n_cfgs;
    /* --desktop-dir/--icon-size: kept apart from the config values
     * so a live config reload re-applies them on top instead of
     * losing to the file. cli_icon_size 0 = not given. */
    char cli_desktop_dir[PATH_MAX];
    int cli_icon_size;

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
    ThemeWatch watch_config;  /* xisdesk.conf itself */
    ThemeWatch watch_thumbs;  /* ki-thumbnails.conf (shared with kifiles) */
    ThemeWatch watch_thumb_cache; /* ~/.cache/thumbnails/normal itself,
                                     watched via its parent so its
                                     creation/deletion registers */
    int thumb_cache_wd;       /* direct watch inside the cache dir */
    XisThumbsConf thumbs_conf;
    unsigned thumbs_conf_gen;  /* bumped on ki-thumbnails.conf reload */
    unsigned thumbs_cache_gen; /* bumped when the cache dir changes */
    int thumbs_conf_dirty;     /* pending conf reload at thumbs_due_ms */
    uint64_t thumbs_due_ms;    /* pending thumbnail refresh, 0 = none */
    /* Delegated thumbnail generation: one `kifiles --thumbnail`
     * batch child at a time, misses collected across outputs.
     * thumb_probe: 0 = kifiles version unknown yet, 1 = probing
     * (`kifiles --version` child + pipe), 2 = new enough to have
     * --thumbnail, -1 = old/absent, never delegate (an old kifiles
     * would ignore the option and open a window). */
    pid_t thumb_child_pid;
    pid_t thumb_probe_pid;
    int thumb_probe_fd;
    char thumb_probe_buf[64];
    size_t thumb_probe_len;
    int thumb_probe;
    int thumb_gen_broken;  /* last batch never started; latch until
                              a folder/config change, no retry storm */
    int thumb_gen_more;    /* batch was capped: more misses remain */
    uint64_t thumb_gen_due_ms; /* pending miss scan, 0 = none */
    uint64_t theme_due_ms;    /* pending theme reload, 0 = none */
    uint64_t config_due_ms;   /* pending config reload, 0 = none */

    MenuState menu;
    ConfirmState confirm;
    DelegateState delegate;
};

static void menu_close(App *app);
static void menu_redraw(App *app);
static void rebuild_outputs(App *app, int forced);
static void thumb_gen_schedule(App *app);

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

static int clamp_grid_value(long n, int max)
{
    return n < 0 ? 0 : n > max ? max : (int)n;
}

/* spacing=/margin= value: clamped to 0..max, or -1 (leave unset)
 * when the value has no number at all, so a typo does not silently
 * become 0 the way atoi would make it. */
static int parse_grid_value(const char *val, int max)
{
    char *end;
    long n = strtol(val, &end, 10);
    if (end == val)
        return -1;
    return clamp_grid_value(n, max);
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
    c->spacing = c->spacing_x = c->spacing_y = c->margin = -1;
    snprintf(c->id, sizeof(c->id), "%.*s", (int)sizeof(c->id) - 1, id);
    return c;
}

static void load_config(App *app)
{
    app->icon_size = 48;
    app->spacing = app->spacing_x = app->spacing_y = app->margin = -1;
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
                else if (strcmp(key, "spacing") == 0)
                    section->spacing = parse_grid_value(val, MAX_GRID_SPACING);
                else if (strcmp(key, "spacing_x") == 0)
                    section->spacing_x = parse_grid_value(val, MAX_GRID_SPACING);
                else if (strcmp(key, "spacing_y") == 0)
                    section->spacing_y = parse_grid_value(val, MAX_GRID_SPACING);
                else if (strcmp(key, "margin") == 0)
                    section->margin = parse_grid_value(val, MAX_GRID_MARGIN);
                else if (strcmp(key, "font") == 0)
                    snprintf(section->font, sizeof(section->font), "%s", val);
            } else if (strcmp(key, "icon_size") == 0)
                app->icon_size = atoi(val);
            else if (strcmp(key, "spacing") == 0)
                app->spacing = parse_grid_value(val, MAX_GRID_SPACING);
            else if (strcmp(key, "spacing_x") == 0)
                app->spacing_x = parse_grid_value(val, MAX_GRID_SPACING);
            else if (strcmp(key, "spacing_y") == 0)
                app->spacing_y = parse_grid_value(val, MAX_GRID_SPACING);
            else if (strcmp(key, "margin") == 0)
                app->margin = parse_grid_value(val, MAX_GRID_MARGIN);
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


/* Command-line overrides win over the config file, at startup and
 * after every live reload of it. Per-output sections still win over
 * these for their output, as they did before. */
static void apply_cli_overrides(App *app)
{
    if (app->cli_desktop_dir[0])
        snprintf(app->desktop_dir, sizeof(app->desktop_dir), "%s",
                 app->cli_desktop_dir);
    if (app->cli_icon_size)
        app->icon_size = app->cli_icon_size;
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
        "/usr/share/kidesktop/themes", "/usr/local/share/kidesktop/themes", home_base, "../themes", "./themes", "themes",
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
 * nearest existing ancestor for it appearing; the reload that
 * event triggers re-arms the watch one level closer. */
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
    while (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
        /* Parent missing: watch the nearest existing ancestor for
         * the first missing component appearing (e.g. ~/.config for
         * ~/.config/kitheme/kitheme.conf, ~ for a not-yet-created
         * ~/.cache/thumbnails/normal). The reload that event
         * triggers re-arms one level closer, until the real parent
         * is watched. */
        char *up = strrchr(dir, '/');
        if (!up || up == dir)
            return;
        snprintf(w->name, sizeof(w->name), "%s", up + 1);
        *up = '\0';
        if (!dir[0])
            snprintf(dir, sizeof(dir), "/");
    }
    snprintf(w->dir, sizeof(w->dir), "%s", dir);
    w->wd = inotify_add_watch(app->inotify_fd, dir,
                              IN_MODIFY | IN_CLOSE_WRITE | IN_MOVED_TO |
                                  IN_CREATE | IN_DELETE | IN_ATTRIB |
                                  IN_MOVE_SELF | IN_DELETE_SELF);
}

/* ~/.cache/thumbnails/<sub>, the freedesktop cache kifiles fills
 * (XDG_CACHE_HOME honored the way GLib's g_get_user_cache_dir does:
 * absolute only). 0 when there is no home to anchor it to. */
static int thumb_cache_subdir(const char *sub, char *out, size_t outsz)
{
    const char *xdg = getenv("XDG_CACHE_HOME");
    const char *home = getenv("HOME");
    int n;
    if (xdg && xdg[0] == '/')
        n = snprintf(out, outsz, "%s/thumbnails/%s", xdg, sub);
    else if (home && *home)
        n = snprintf(out, outsz, "%s/.cache/thumbnails/%s", home, sub);
    else
        return 0;
    return n > 0 && (size_t)n < outsz;
}

static int thumb_cache_dir(char *out, size_t outsz)
{
    return thumb_cache_subdir("normal", out, outsz);
}

/* Watch the thumbnail cache dir so a thumbnail generated after the
 * fact (kifiles opening the folder) appears without a folder
 * reload. Two watches: the dir itself through its parent (the
 * ThemeWatch mold, so creation/deletion of normal/ registers even
 * when it does not exist yet -- arm_theme_watch climbs to the
 * grandparent) and, when it exists, a direct watch inside it for
 * the PNGs landing. Re-armed on every theme/config reload and on
 * the parent-watch firing, which is what moves the watch one level
 * closer as directories appear. */
static void arm_thumb_cache_watch(App *app)
{
    char dir[PATH_MAX];
    if (!thumb_cache_dir(dir, sizeof(dir)))
        return;
    arm_theme_watch(app, &app->watch_thumb_cache, dir);
    if (app->inotify_fd >= 0 && app->thumb_cache_wd >= 0)
        inotify_rm_watch(app->inotify_fd, app->thumb_cache_wd);
    app->thumb_cache_wd = -1;
    if (app->inotify_fd < 0)
        return;
    struct stat st;
    if (stat(dir, &st) == 0 && S_ISDIR(st.st_mode))
        app->thumb_cache_wd = inotify_add_watch(
            app->inotify_fd, dir,
            IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE | IN_DELETE |
                IN_ATTRIB | IN_MOVE_SELF | IN_DELETE_SELF);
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
    /* Our own config too: kiconf's desktop-icons frame (and hand
     * edits) apply live, no --replace needed. Same parent-dir watch,
     * so atomic saves, creation and deletion all register. */
    config_path(path, sizeof(path));
    arm_theme_watch(app, &app->watch_config, path);
    /* The shared thumbnail config: toggling a type in kiconf's
     * Miniaturas tab shows/hides thumbnails live, cache untouched. */
    char *thumbs_path = xis_thumbs_conf_path();
    arm_theme_watch(app, &app->watch_thumbs, thumbs_path);
    free(thumbs_path);
    arm_thumb_cache_watch(app);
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
        if (out->items[i].thumb)
            cairo_surface_destroy(out->items[i].thumb);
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

/* Extension heuristic, icon and MIME in one table: the icon is what
 * shows when there is no thumbnail, the MIME is what the shared
 * ki-thumbnails.conf categories and allow/deny lists are matched
 * against (NULL = never a thumbnail: audio, archives, scripts...).
 * Without GIO there is no sniffing, so an unknown or misleading
 * extension simply gets no thumbnail -- the icon, as before. */
static const struct {
    const char *ext;
    const char *icon;
    const char *mime;
} kExtIcons[] = {
    { "png", "image-x-generic", "image/png" },
    { "jpg", "image-x-generic", "image/jpeg" },
    { "jpeg", "image-x-generic", "image/jpeg" },
    { "gif", "image-x-generic", "image/gif" },
    { "webp", "image-x-generic", "image/webp" },
    { "bmp", "image-x-generic", "image/bmp" },
    { "svg", "image-x-svg", "image/svg+xml" },
    { "tif", "image-x-generic", "image/tiff" },
    { "tiff", "image-x-generic", "image/tiff" },
    { "avif", "image-x-generic", "image/avif" },
    { "heic", "image-x-generic", "image/heic" },
    { "mp3", "audio-x-generic", NULL },
    { "ogg", "audio-x-generic", NULL },
    { "flac", "audio-x-generic", NULL },
    { "wav", "audio-x-generic", NULL },
    { "mp4", "video-x-generic", "video/mp4" },
    { "m4v", "video-x-generic", "video/mp4" },
    { "mkv", "video-x-generic", "video/x-matroska" },
    { "webm", "video-x-generic", "video/webm" },
    { "avi", "video-x-generic", "video/x-msvideo" },
    { "mov", "video-x-generic", "video/quicktime" },
    { "mpg", "video-x-generic", "video/mpeg" },
    { "mpeg", "video-x-generic", "video/mpeg" },
    { "ogv", "video-x-generic", "video/ogg" },
    { "pdf", "application-pdf", "application/pdf" },
    { "epub", "application-epub+zip", "application/epub+zip" },
    { "txt", "text-x-generic", NULL },
    { "md", "text-x-generic", NULL },
    { "log", "text-x-generic", NULL },
    { "zip", "package-x-generic", NULL },
    { "tar", "package-x-generic", NULL },
    { "gz", "package-x-generic", NULL },
    { "xz", "package-x-generic", NULL },
    { "bz2", "package-x-generic", NULL },
    { "7z", "package-x-generic", NULL },
    { "rar", "package-x-generic", NULL },
    { "deb", "package-x-generic", NULL },
    { "odt", "x-office-document", "application/vnd.oasis.opendocument.text" },
    { "doc", "x-office-document", "application/msword" },
    { "docx", "x-office-document",
      "application/vnd.openxmlformats-officedocument.wordprocessingml.document" },
    { "ods", "x-office-spreadsheet", "application/vnd.oasis.opendocument.spreadsheet" },
    { "xls", "x-office-spreadsheet", "application/vnd.ms-excel" },
    { "xlsx", "x-office-spreadsheet",
      "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet" },
    { "odp", "x-office-presentation", "application/vnd.oasis.opendocument.presentation" },
    { "ppt", "x-office-presentation", "application/vnd.ms-powerpoint" },
    { "pptx", "x-office-presentation",
      "application/vnd.openxmlformats-officedocument.presentationml.presentation" },
    { "html", "text-html", NULL },
    { "htm", "text-html", NULL },
    { "sh", "application-x-shellscript", NULL },
    { "iso", "application-x-cd-image", "application/x-cd-image" },
    { "img", "application-x-cd-image", "application/x-cd-image" },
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

static const char *mime_for_extension(const char *filename)
{
    const char *dot = strrchr(filename, '.');
    if (!dot || dot == filename || !dot[1])
        return NULL;
    const char *ext = dot + 1;
    for (size_t i = 0; i < sizeof(kExtIcons) / sizeof(kExtIcons[0]); i++)
        if (strcasecmp(ext, kExtIcons[i].ext) == 0)
            return kExtIcons[i].mime;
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
    /* Selection set, anchor and cursor survive by filename. */
    char **keep_sel = NULL;
    int n_keep = 0;
    for (int i = 0; i < out->n_items; i++)
        if (out->items[i].sel) {
            keep_sel = xrealloc(keep_sel, (size_t)(n_keep + 1) * sizeof(char *));
            keep_sel[n_keep++] = xstrdup(out->items[i].filename);
        }
    char *keep_cursor = NULL, *keep_anchor = NULL;
    if (out->selected >= 0 && out->selected < out->n_items)
        keep_cursor = xstrdup(out->items[out->selected].filename);
    if (out->anchor >= 0 && out->anchor < out->n_items)
        keep_anchor = xstrdup(out->items[out->anchor].filename);
    free_items(out);
    out->selected = -1;
    out->anchor = -1;

    DIR *dir = opendir(out->desktop_dir);
    if (!dir) {
        warn_folder_state(out, 1);
        for (int i = 0; i < n_keep; i++)
            free(keep_sel[i]);
        free(keep_sel);
        free(keep_cursor);
        free(keep_anchor);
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
        it->mtime = have_stat ? st.st_mtime : lst.st_mtime;
        it->mime = is_dir ? NULL : mime_for_extension(de->d_name);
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
    for (int i = 0; i < out->n_items; i++) {
        for (int k = 0; k < n_keep; k++)
            if (strcmp(out->items[i].filename, keep_sel[k]) == 0)
                out->items[i].sel = 1;
        if (keep_cursor && strcmp(out->items[i].filename, keep_cursor) == 0)
            out->selected = i;
        if (keep_anchor && strcmp(out->items[i].filename, keep_anchor) == 0)
            out->anchor = i;
    }
    for (int i = 0; i < n_keep; i++)
        free(keep_sel[i]);
    free(keep_sel);
    free(keep_cursor);
    free(keep_anchor);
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

    int avail_w = out->grid_w - out->margin * 2;
    int avail_h = out->grid_h - out->margin * 2;
    out->rows = (avail_h + out->spacing_y) / (out->cell_h + out->spacing_y);
    out->cols = (avail_w + out->spacing_x) / (out->cell_w + out->spacing_x);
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
    *x = out->grid_x + out->margin + col * (out->cell_w + out->spacing_x);
    *y = out->grid_y + out->margin + row * (out->cell_h + out->spacing_y);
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

/* ------------------------------------------------------------------ */
/* thumbnails: read the freedesktop cache, never generate             */
/* ------------------------------------------------------------------ */

/* Defined with the trash code below; the thumbnail URI needs the
 * same percent-encoding. */
static void percent_encode_path(const char *in, char *out, size_t outsz);

/* MD5 (RFC 1321), the thumbnail cache key. Small and local on
 * purpose: kifiles gets it from GLib, and pulling a crypto library
 * in for one hash of a URI would be the heaviest thing in xisdesk. */
typedef struct {
    uint32_t a, b, c, d;
    uint64_t len;
    unsigned char buf[64];
    size_t buflen;
} Md5;

static const uint32_t kMd5K[64] = {
    0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a,
    0xa8304613, 0xfd469501, 0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be,
    0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821, 0xf61e2562, 0xc040b340,
    0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
    0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8,
    0x676f02d9, 0x8d2a4c8a, 0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c,
    0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70, 0x289b7ec6, 0xeaa127fa,
    0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
    0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92,
    0xffeff47d, 0x85845dd1, 0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1,
    0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391,
};
static const int kMd5S[64] = {
    7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
    5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
    4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
    6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21,
};

static void md5_block(Md5 *m, const unsigned char *p)
{
    uint32_t w[16];
    for (int i = 0; i < 16; i++)
        w[i] = (uint32_t)p[i * 4] | ((uint32_t)p[i * 4 + 1] << 8) |
               ((uint32_t)p[i * 4 + 2] << 16) | ((uint32_t)p[i * 4 + 3] << 24);
    uint32_t a = m->a, b = m->b, c = m->c, d = m->d;
    for (int i = 0; i < 64; i++) {
        uint32_t f;
        int g;
        if (i < 16)      { f = (b & c) | (~b & d);          g = i; }
        else if (i < 32) { f = (d & b) | (~d & c);          g = (5 * i + 1) % 16; }
        else if (i < 48) { f = b ^ c ^ d;                   g = (3 * i + 5) % 16; }
        else             { f = c ^ (b | ~d);                g = (7 * i) % 16; }
        uint32_t tmp = d;
        d = c;
        c = b;
        uint32_t x = a + f + kMd5K[i] + w[g];
        b += (x << kMd5S[i]) | (x >> (32 - kMd5S[i]));
        a = tmp;
    }
    m->a += a; m->b += b; m->c += c; m->d += d;
}

static void md5_hex(const char *data, char out[33])
{
    Md5 m = { 0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0, {0}, 0 };
    const unsigned char *p = (const unsigned char *)data;
    size_t len = strlen(data);
    m.len = len;
    while (len >= 64) {
        md5_block(&m, p);
        p += 64;
        len -= 64;
    }
    memcpy(m.buf, p, len);
    m.buflen = len;
    m.buf[m.buflen++] = 0x80;
    if (m.buflen > 56) {
        memset(m.buf + m.buflen, 0, 64 - m.buflen);
        md5_block(&m, m.buf);
        m.buflen = 0;
    }
    memset(m.buf + m.buflen, 0, 56 - m.buflen);
    uint64_t bits = m.len * 8;
    for (int i = 0; i < 8; i++)
        m.buf[56 + i] = (unsigned char)(bits >> (8 * i));
    md5_block(&m, m.buf);
    static const char hex[] = "0123456789abcdef";
    uint32_t words[4] = { m.a, m.b, m.c, m.d };
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) {
            unsigned char byte = (unsigned char)(words[i] >> (8 * j));
            out[(i * 4 + j) * 2] = hex[byte >> 4];
            out[(i * 4 + j) * 2 + 1] = hex[byte & 15];
        }
    out[32] = '\0';
}

/* Validate a cached thumbnail PNG against the file it claims to
 * depict: the freedesktop spec's tEXt Thumb::URI must be the URI we
 * hashed and Thumb::MTime the source's current mtime, the same
 * check kifiles makes. Chunks are walked only until IDAT (the tEXt
 * chunks sit before it); anything malformed, missing or stale is
 * simply not a thumbnail -- the icon shows instead, never a wrong
 * or outdated image. */
static int thumb_png_valid(const char *png_path, const char *uri, time_t mtime)
{
    FILE *f = fopen(png_path, "rb");
    if (!f)
        return 0;
    unsigned char hdr[8];
    static const unsigned char png_sig[8] = { 137, 80, 78, 71, 13, 10, 26, 10 };
    int ok = 0, have_uri = 0, have_mtime = 0;
    if (fread(hdr, 1, 8, f) != 8 || memcmp(hdr, png_sig, 8) != 0)
        goto done;
    for (;;) {
        unsigned char ch[8];
        if (fread(ch, 1, 8, f) != 8)
            break;
        uint32_t clen = ((uint32_t)ch[0] << 24) | ((uint32_t)ch[1] << 16) |
                        ((uint32_t)ch[2] << 8) | ch[3];
        if (clen > 1u << 20)
            break; /* no sane tEXt is a megabyte */
        if (memcmp(ch + 4, "IDAT", 4) == 0 || memcmp(ch + 4, "IEND", 4) == 0)
            break;
        if (memcmp(ch + 4, "tEXt", 4) == 0) {
            char *data = malloc((size_t)clen + 1);
            if (!data)
                break;
            if (fread(data, 1, clen, f) != clen) {
                free(data);
                break;
            }
            data[clen] = '\0';
            const char *val = strchr(data, '\0');
            val = (val && val < data + clen) ? val + 1 : "";
            if (strcmp(data, "Thumb::URI") == 0)
                have_uri = strcmp(val, uri) == 0;
            else if (strcmp(data, "Thumb::MTime") == 0)
                have_mtime = strtoll(val, NULL, 10) == (long long)mtime;
            free(data);
            if (fseek(f, 4, SEEK_CUR) != 0) /* CRC */
                break;
        } else if (fseek(f, (long)clen + 4, SEEK_CUR) != 0) {
            break;
        }
    }
    ok = have_uri && have_mtime;
done:
    fclose(f);
    return ok;
}

/* The item's freedesktop thumbnail URI and cache key. */
static void thumb_uri_hash(const Item *it, char *uri, size_t urisz,
                           char hash[33])
{
    char encoded[PATH_MAX * 3];
    percent_encode_path(it->path, encoded, sizeof(encoded));
    snprintf(uri, urisz, "file://%s", encoded);
    md5_hex(uri, hash);
}

/* Is there a valid cached thumbnail (or a valid failure record)
 * for this item under thumbnails/<sub>? Same tEXt validation as
 * the draw path: stale counts as absent. */
static int thumb_cache_valid(const Item *it, const char *sub,
                             const char *uri, const char *hash)
{
    char dir[PATH_MAX], png[PATH_MAX];
    if (!thumb_cache_subdir(sub, dir, sizeof(dir)))
        return 0;
    if (snprintf(png, sizeof(png), "%s/%s.png", dir, hash) >=
        (int)sizeof(png))
        return 0;
    return thumb_png_valid(png, uri, it->mtime);
}

/* The item's thumbnail surface, or NULL for the theme icon.
 * Resolution is lazy (first draw at a given size/config/cache
 * generation) and read-only: xisdesk itself never generates a
 * thumbnail, it only decodes the 128px PNG kifiles (or any
 * freedesktop thumbnailer) cached -- the same cost as an icon.
 * Misses are delegated to `kifiles --thumbnail` in one batch
 * (thumb_gen_scan below). The
 * shared config is consulted before the cache, so a type turned
 * off in kiconf shows its icon even with a thumbnail cached, and
 * the cache is left untouched. The surface is shrunk to icon_size
 * exactly (a thumbnail is final raster, the icon path's 2x fetch
 * headroom would just quadruple the RAM: 9KB/item at 48px). */
static cairo_surface_t *item_thumb(App *app, OutputState *out, Item *it)
{
    if (!it->mime || it->is_dir)
        return NULL;
    if (it->thumb_size == out->icon_size &&
        it->thumb_conf_gen == app->thumbs_conf_gen &&
        it->thumb_cache_gen == app->thumbs_cache_gen)
        return it->thumb;

    if (it->thumb) {
        cairo_surface_destroy(it->thumb);
        it->thumb = NULL;
    }
    it->thumb_size = out->icon_size;
    it->thumb_conf_gen = app->thumbs_conf_gen;
    it->thumb_cache_gen = app->thumbs_cache_gen;

    if (!xis_thumbs_conf_allows(&app->thumbs_conf, it->mime))
        return NULL;
    char dir[PATH_MAX];
    if (!thumb_cache_dir(dir, sizeof(dir)))
        return NULL;
    char uri[PATH_MAX * 3 + 8];
    char hash[33];
    thumb_uri_hash(it, uri, sizeof(uri), hash);
    char png[PATH_MAX];
    if (snprintf(png, sizeof(png), "%s/%s.png", dir, hash) >= (int)sizeof(png))
        return NULL;
    if (!thumb_png_valid(png, uri, it->mtime))
        return NULL;
    /* The cache is PNG by spec, so cairo decodes it directly -- no
     * Imlib2 loader involved. A corrupt file that passed the chunk
     * walk still just falls back to the icon. */
    cairo_surface_t *surf = cairo_image_surface_create_from_png(png);
    if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(surf);
        return NULL;
    }
    it->thumb = xis_icon_shrink(surf, out->icon_size);
    return it->thumb;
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

        if (it->sel) {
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

        cairo_surface_t *surf = item_thumb(app, out, it);
        if (!surf)
            surf = icon_surface(app, out, it->icon);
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

        draw_label(app, out, cr, it->label, cx, cy, it->sel);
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
    menu_redraw(app); /* no-op when closed */
}

/* xisdesk.conf changed (kiconf saved it, a hand edit, deletion --
 * deletion just means defaults): re-read it, re-apply the CLI
 * overrides on top, and rebuild the outputs. rebuild_outputs
 * carries windows/items/selection over for outputs that survive
 * unchanged and restores selection by filename for the rest; it
 * also closes the context menu, whose output may have moved. A
 * pending trash confirmation is untouched -- it holds its own copy
 * of the path, and trashing a since-vanished item just fails with
 * the usual error dialog. The theme state is re-read too because
 * icon_theme/font in the config feed into it. */
static void apply_config_reload(App *app)
{
    char old_icon_theme[128];
    snprintf(old_icon_theme, sizeof(old_icon_theme), "%s", app->eff_icon_theme);
    load_config(app);
    apply_cli_overrides(app);
    load_theme_state(app);
    arm_theme_watches(app);
    if (strcmp(old_icon_theme, app->eff_icon_theme) != 0)
        clear_icon_cache(app);
    rebuild_outputs(app, 0);
    /* Outputs whose window was kept were not repainted above, but
     * the icon theme or font may have changed under them. */
    for (int i = 0; i < app->n_outs; i++)
        redraw(app, &app->outs[i]);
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

/* Resolve one output's grid spacing/margin. Per axis, most specific
 * wins: [output:] spacing_x > [output:] spacing > global spacing_x >
 * global spacing > the kifiles default. margin: [output:] > global >
 * default. -1 means the key was never set (0 is a real value). */
static void resolve_grid_metrics(App *app, const OutputCfg *cfg, OutputState *out)
{
    out->spacing_x = cfg && cfg->spacing_x >= 0 ? cfg->spacing_x
                     : cfg && cfg->spacing >= 0 ? cfg->spacing
                     : app->spacing_x >= 0      ? app->spacing_x
                     : app->spacing >= 0        ? app->spacing
                                                : DEFAULT_GRID_SPACING_X;
    out->spacing_y = cfg && cfg->spacing_y >= 0 ? cfg->spacing_y
                     : cfg && cfg->spacing >= 0 ? cfg->spacing
                     : app->spacing_y >= 0      ? app->spacing_y
                     : app->spacing >= 0        ? app->spacing
                                                : DEFAULT_GRID_SPACING_Y;
    out->margin = cfg && cfg->margin >= 0 ? cfg->margin
                  : app->margin >= 0      ? app->margin
                                          : DEFAULT_GRID_MARGIN;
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
    if (win != None && win == app->menu.win)
        return 1;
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
                 ButtonPressMask | KeyPressMask | ExposureMask |
                     StructureNotifyMask | FocusChangeMask);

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
    menu_close(app); /* outputs are about to move under it */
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
        out.anchor = -1;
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
        resolve_grid_metrics(app, cfg, &out);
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
            out.anchor = prev->anchor;
            out.last_click_item = prev->last_click_item;
            out.last_click_ms = prev->last_click_ms;
            out.warned_state = prev->warned_state;
            snprintf(out.warned_dir, sizeof(out.warned_dir), "%s", prev->warned_dir);
            prev->items = NULL;
            prev->n_items = 0;
            prev->selected = -1;
            prev->anchor = -1;
            if (!mode_changed && prev->win != None &&
                prev->win_x == out.x && prev->win_y == out.y &&
                prev->win_w == out.w && prev->win_h == out.h &&
                strcmp(prev->desktop_dir, out.desktop_dir) == 0 &&
                prev->icon_size == out.icon_size &&
                prev->spacing_x == out.spacing_x &&
                prev->spacing_y == out.spacing_y &&
                prev->margin == out.margin &&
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
    /* New/changed outputs may show files whose thumbnails are not
     * cached yet; delegate the misses (debounced, one batch). */
    thumb_gen_schedule(app);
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
/* selection set                                                       */
/* ------------------------------------------------------------------ */

static int sel_count(const OutputState *out)
{
    int n = 0;
    for (int i = 0; i < out->n_items; i++)
        if (out->items[i].sel)
            n++;
    return n;
}

static void sel_clear(OutputState *out)
{
    for (int i = 0; i < out->n_items; i++)
        out->items[i].sel = 0;
}

static void sel_only(OutputState *out, int idx)
{
    sel_clear(out);
    if (idx >= 0 && idx < out->n_items)
        out->items[idx].sel = 1;
    out->selected = idx;
    out->anchor = idx;
}

/* Range in grid order; additive keeps the rest of the set
 * (Ctrl+Shift+click), otherwise the range replaces it. */
static void sel_range(OutputState *out, int from, int to, int additive)
{
    if (!additive)
        sel_clear(out);
    int lo = from < to ? from : to;
    int hi = from < to ? to : from;
    for (int i = lo; i <= hi && i < out->n_items; i++)
        if (i >= 0)
            out->items[i].sel = 1;
}

static void free_targets(SelTarget *targets, int n)
{
    for (int i = 0; i < n; i++) {
        free(targets[i].path);
        free(targets[i].filename);
        free(targets[i].label);
    }
    free(targets);
}

/* Copy the selection out (grid order) for menu/confirmation use. */
static SelTarget *collect_targets(const OutputState *out, int *n_out)
{
    SelTarget *targets = NULL;
    int n = 0;
    for (int i = 0; i < out->n_items; i++) {
        if (!out->items[i].sel)
            continue;
        targets = xrealloc(targets, (size_t)(n + 1) * sizeof(SelTarget));
        targets[n].path = xstrdup(out->items[i].path);
        targets[n].filename = xstrdup(out->items[i].filename);
        targets[n].label = xstrdup(out->items[i].label);
        n++;
    }
    *n_out = n;
    return targets;
}

static void launch_selection(App *app, OutputState *out)
{
    for (int i = 0; i < out->n_items; i++)
        if (out->items[i].sel)
            launch_item(app, out, i);
}

/* ------------------------------------------------------------------ */
/* context menu, trash, confirmation                                   */
/* ------------------------------------------------------------------ */

enum { MENU_OPEN = 0, MENU_TRASH = 1, MENU_N_ACTIONS = 2 };

/* Menu row labels, counted when the selection is more than one. */
static void menu_labels(int n, char open_buf[64], char trash_buf[96],
                        const char *labels[MENU_N_ACTIONS])
{
    if (n > 1) {
        snprintf(open_buf, 64, _("Open (%d items)"), n);
        snprintf(trash_buf, 96,
                 _("Move %d items to trash"),
                 n);
        labels[MENU_OPEN] = open_buf;
        labels[MENU_TRASH] = trash_buf;
    } else {
        labels[MENU_OPEN] = _("Open");
        labels[MENU_TRASH] = _("Move to trash");
    }
}

static void menu_close(App *app)
{
    MenuState *m = &app->menu;
    if (m->win == None)
        return;
    XUngrabPointer(app->dpy, CurrentTime);
    XUngrabKeyboard(app->dpy, CurrentTime);
    if (m->surf)
        cairo_surface_destroy(m->surf);
    XDestroyWindow(app->dpy, m->win);
    if (m->colormap)
        XFreeColormap(app->dpy, m->colormap);
    free_targets(m->targets, m->n_targets);
    free(m->icon);
    memset(m, 0, sizeof(*m));
    m->hover = -1;
    XFlush(app->dpy);
}

static int menu_row_y(const MenuState *m, int action)
{
    /* open row, separator, trash row */
    return m->pad + action * m->item_h + (action > 0 ? m->sep_h : 0);
}

static int menu_action_at(const MenuState *m, int x, int y)
{
    if (x < 0 || x >= m->w || y < 0 || y >= m->h)
        return -1;
    for (int a = 0; a < MENU_N_ACTIONS; a++) {
        int ry = menu_row_y(m, a);
        if (y >= ry && y < ry + m->item_h)
            return a;
    }
    return -1;
}

static void menu_redraw(App *app)
{
    MenuState *m = &app->menu;
    if (m->win == None || !m->surf)
        return;
    const KtTheme *t = &app->theme;
    cairo_t *cr = cairo_create(m->surf);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_rgba(cr, 0, 0, 0, 0);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
    kt_draw_menu(t, cr, 0, 0, m->w, m->h);

    char open_buf[64], trash_buf[96];
    const char *labels[MENU_N_ACTIONS];
    menu_labels(m->n_targets, open_buf, trash_buf, labels);
    /* A throwaway OutputState just to reuse the icon cache keying and
     * label font resolution of the output the menu came from. */
    OutputState tmp;
    memset(&tmp, 0, sizeof(tmp));
    tmp.icon_size = 16;
    snprintf(tmp.font, sizeof(tmp.font), "%s", m->font);
    tmp.font_px = m->font_px;
    tmp.selected = -1;
    tmp.anchor = -1;
    tmp.inotify_wd = -1;

    for (int a = 0; a < MENU_N_ACTIONS; a++) {
        int ry = menu_row_y(m, a);
        int hot = a == m->hover;
        if (hot)
            kt_draw_menuitem(t, cr, m->pad - 2, ry, m->w - 2 * (m->pad - 2),
                             m->item_h, 0);
        const char *icon = a == MENU_OPEN ? m->icon : "user-trash";
        cairo_surface_t *surf = icon_surface_fallback(app, &tmp, icon, 1);
        if (surf)
            xis_icon_draw_scaled(cr, surf, m->pad + 2,
                                 ry + (m->item_h - 16) / 2.0, 16);
        PangoLayout *layout = pango_cairo_create_layout(cr);
        PangoFontDescription *desc = label_font_desc(&tmp);
        pango_layout_set_font_description(layout, desc);
        pango_layout_set_text(layout, labels[a], -1);
        int tw = 0, th = 0;
        pango_layout_get_pixel_size(layout, &tw, &th);
        KtColor fg = hot ? t->selection_fg : t->menu_fg;
        cairo_set_source_rgba(cr, fg.r, fg.g, fg.b, 1);
        cairo_move_to(cr, m->pad + 24, ry + (m->item_h - th) / 2.0);
        pango_cairo_show_layout(cr, layout);
        pango_font_description_free(desc);
        g_object_unref(layout);
    }

    /* Separator between the actions. */
    int sy = m->pad + m->item_h + m->sep_h / 2;
    cairo_set_source_rgba(cr, t->menu_fg.r, t->menu_fg.g, t->menu_fg.b, 0.25);
    cairo_set_line_width(cr, 1);
    cairo_move_to(cr, m->pad + 2, sy + 0.5);
    cairo_line_to(cr, m->w - m->pad - 2, sy + 0.5);
    cairo_stroke(cr);

    cairo_destroy(cr);
    cairo_surface_flush(m->surf);
    XFlush(app->dpy);
}

/* Open the context menu at root coordinates (rx, ry), clamped
 * inside its output, acting on the current selection. idx is the
 * clicked/cursor item (its icon heads the Open row). Identities
 * are copied: outputs may be rebuilt (hotplug) while the menu is
 * up -- rebuild closes it first, but a folder reload can still
 * swap the item list under us. */
static void menu_open(App *app, OutputState *out, int idx, int rx, int ry)
{
    if (idx < 0 || idx >= out->n_items || sel_count(out) == 0)
        return;
    menu_close(app);
    MenuState *m = &app->menu;
    Item *it = &out->items[idx];
    m->targets = collect_targets(out, &m->n_targets);
    m->icon = xstrdup(it->icon);
    snprintf(m->out_name, sizeof(m->out_name), "%s", out->name);
    snprintf(m->out_id, sizeof(m->out_id), "%s", out->id);
    snprintf(m->desktop_dir, sizeof(m->desktop_dir), "%s", out->desktop_dir);
    snprintf(m->font, sizeof(m->font), "%s", out->font);
    m->font_px = out->font_px;
    m->hover = -1;
    m->pad = 6;
    m->sep_h = 7;

    /* Measure with the output's label font. */
    cairo_surface_t *tmp_surf =
        cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
    cairo_t *cr = cairo_create(tmp_surf);
    char open_buf[64], trash_buf[96];
    const char *labels[MENU_N_ACTIONS];
    menu_labels(m->n_targets, open_buf, trash_buf, labels);
    int text_w = 0, line_h = 0;
    for (int a = 0; a < MENU_N_ACTIONS; a++) {
        PangoLayout *layout = pango_cairo_create_layout(cr);
        PangoFontDescription *desc = label_font_desc(out);
        pango_layout_set_font_description(layout, desc);
        pango_layout_set_text(layout, labels[a], -1);
        int tw = 0, th = 0;
        pango_layout_get_pixel_size(layout, &tw, &th);
        if (tw > text_w)
            text_w = tw;
        if (th > line_h)
            line_h = th;
        pango_font_description_free(desc);
        g_object_unref(layout);
    }
    cairo_destroy(cr);
    cairo_surface_destroy(tmp_surf);

    m->item_h = line_h + 10;
    if (m->item_h < 24)
        m->item_h = 24;
    m->w = m->pad * 2 + 24 + text_w + 12;
    m->h = m->pad * 2 + MENU_N_ACTIONS * m->item_h + m->sep_h;
    m->x = rx;
    m->y = ry;
    if (m->x + m->w > out->x + out->w)
        m->x = out->x + out->w - m->w;
    if (m->y + m->h > out->y + out->h)
        m->y = out->y + out->h - m->h;
    if (m->x < out->x)
        m->x = out->x;
    if (m->y < out->y)
        m->y = out->y;
    m->open_x = rx;
    m->open_y = ry;
    m->open_ms = now_ms();

    XSetWindowAttributes attrs;
    memset(&attrs, 0, sizeof(attrs));
    attrs.background_pixel = 0;
    attrs.border_pixel = 0;
    attrs.override_redirect = True;
    unsigned long mask = CWBackPixel | CWBorderPixel | CWOverrideRedirect;
    if (app->argb_mode) {
        m->colormap = XCreateColormap(app->dpy, app->root, app->visual,
                                      AllocNone);
        attrs.colormap = m->colormap;
        mask |= CWColormap;
    }
    m->win = XCreateWindow(app->dpy, app->root, m->x, m->y,
                           (unsigned)m->w, (unsigned)m->h, 0, app->depth,
                           InputOutput, app->visual, mask, &attrs);
    Atom wm_type_menu = XInternAtom(app->dpy, "_NET_WM_WINDOW_TYPE_MENU", False);
    XChangeProperty(app->dpy, m->win, app->atom_wm_type, XA_ATOM, 32,
                    PropModeReplace, (unsigned char *)&wm_type_menu, 1);
    XClassHint ch = {(char *)"xisdesk-menu", (char *)"xisdesk"};
    XSetClassHint(app->dpy, m->win, &ch);
    XStoreName(app->dpy, m->win, "xisdesk-menu");
    XSelectInput(app->dpy, m->win,
                 ButtonPressMask | ButtonReleaseMask | PointerMotionMask |
                     KeyPressMask | ExposureMask | StructureNotifyMask);

    /* Clip the corners to kitheme's menu radius, like its toolkit
     * adapters do (the menu background is opaque; without the clip
     * the square corners would show outside the curve). */
    double radius = kt_menu_radius(&app->theme);
    if (radius > 0) {
        Pixmap mask_pm = XCreatePixmap(app->dpy, m->win, (unsigned)m->w,
                                       (unsigned)m->h, 1);
        cairo_surface_t *ms = cairo_xlib_surface_create_for_bitmap(
            app->dpy, mask_pm, DefaultScreenOfDisplay(app->dpy), m->w, m->h);
        cairo_t *mcr = cairo_create(ms);
        cairo_set_source_rgba(mcr, 0, 0, 0, 0);
        cairo_set_operator(mcr, CAIRO_OPERATOR_SOURCE);
        cairo_paint(mcr);
        cairo_set_operator(mcr, CAIRO_OPERATOR_OVER);
        cairo_set_source_rgba(mcr, 1, 1, 1, 1);
        rounded_rect(mcr, 0, 0, m->w, m->h, radius);
        cairo_fill(mcr);
        cairo_destroy(mcr);
        cairo_surface_flush(ms);
        cairo_surface_destroy(ms);
        XShapeCombineMask(app->dpy, m->win, ShapeBounding, 0, 0, mask_pm,
                          ShapeSet);
        XFreePixmap(app->dpy, mask_pm);
    }

    m->surf = cairo_xlib_surface_create(app->dpy, m->win, app->visual,
                                        m->w, m->h);
    XMapRaised(app->dpy, m->win);
    menu_redraw(app);
    /* Grab so a click anywhere else lands here and just closes, and
     * the keyboard drives the menu while it is up. If a grab fails
     * (someone else holds it), the menu still works by direct clicks
     * on it; Esc/outside-click just may not reach us. */
    XGrabPointer(app->dpy, m->win, False,
                 ButtonPressMask | ButtonReleaseMask | PointerMotionMask,
                 GrabModeAsync, GrabModeAsync, None, None, CurrentTime);
    XGrabKeyboard(app->dpy, m->win, False, GrabModeAsync, GrabModeAsync,
                  CurrentTime);
    XFlush(app->dpy);
}

static OutputState *output_by_identity(App *app, const char *name,
                                       const char *id)
{
    for (int i = 0; i < app->n_outs; i++) {
        OutputState *out = &app->outs[i];
        if (id[0] && out->id[0] && strcmp(out->id, id) == 0)
            return out;
        if (strcmp(out->name, name) == 0)
            return out;
    }
    return NULL;
}

static void request_trash(App *app, SelTarget *targets, int n_targets,
                          const char *desktop_dir, const char *out_name,
                          const char *out_id);

static void menu_activate(App *app, int action)
{
    MenuState *m = &app->menu;
    if (m->win == None || action < 0 || action >= MENU_N_ACTIONS)
        return;
    SelTarget *targets = m->targets;
    int n_targets = m->n_targets;
    m->targets = NULL;
    m->n_targets = 0;
    char desktop_dir[PATH_MAX], out_name[XIS_OUTPUT_STR_LEN],
        out_id[XIS_OUTPUT_STR_LEN];
    snprintf(desktop_dir, sizeof(desktop_dir), "%s", m->desktop_dir);
    snprintf(out_name, sizeof(out_name), "%s", m->out_name);
    snprintf(out_id, sizeof(out_id), "%s", m->out_id);
    menu_close(app);

    if (action == MENU_OPEN) {
        OutputState *out = output_by_identity(app, out_name, out_id);
        if (out) {
            /* Launch by filename: the folder may have reloaded
             * under the menu. Selection stays as it is. */
            for (int t = 0; t < n_targets; t++)
                for (int i = 0; i < out->n_items; i++)
                    if (strcmp(out->items[i].filename,
                               targets[t].filename) == 0) {
                        launch_item(app, out, i);
                        break;
                    }
        }
        free_targets(targets, n_targets);
    } else {
        request_trash(app, targets, n_targets, desktop_dir, out_name,
                      out_id);
    }
}

/* Returns 1 when the event was the menu's. */
static int menu_handle_event(App *app, XEvent *ev)
{
    MenuState *m = &app->menu;
    if (m->win == None)
        return 0;
    switch (ev->type) {
    case Expose:
        if (ev->xexpose.window == m->win && ev->xexpose.count == 0) {
            menu_redraw(app);
            return 1;
        }
        return 0;
    case MotionNotify: {
        int hover = menu_action_at(m, ev->xmotion.x, ev->xmotion.y);
        if (hover != m->hover) {
            m->hover = hover;
            menu_redraw(app);
        }
        return 1;
    }
    case ButtonPress: {
        int action = menu_action_at(m, ev->xbutton.x, ev->xbutton.y);
        if (action < 0) {
            menu_close(app); /* click outside (or on the separator) */
            return 1;
        }
        if (ev->xbutton.button == Button1)
            menu_activate(app, action);
        /* Button3 press inside: wait for the release (drag-style). */
        return 1;
    }
    case ButtonRelease: {
        if (ev->xbutton.button != Button3)
            return 1;
        int action = menu_action_at(m, ev->xbutton.x, ev->xbutton.y);
        /* The release of the very click that opened the menu (no
         * drag, no pause) must not activate or close it. A drag to
         * an item, or a deliberate second right-click, does. */
        int dragged = abs(ev->xbutton.x_root - m->open_x) > 4 ||
                      abs(ev->xbutton.y_root - m->open_y) > 4;
        if (!dragged && now_ms() - m->open_ms < 300)
            return 1;
        if (action >= 0)
            menu_activate(app, action);
        else
            menu_close(app);
        return 1;
    }
    case KeyPress: {
        KeySym ks = XLookupKeysym(&ev->xkey, 0);
        switch (ks) {
        case XK_Escape:
            menu_close(app);
            break;
        case XK_Up:
            m->hover = m->hover <= 0 ? MENU_N_ACTIONS - 1 : m->hover - 1;
            menu_redraw(app);
            break;
        case XK_Down:
            m->hover = m->hover >= MENU_N_ACTIONS - 1 ? 0 : m->hover + 1;
            menu_redraw(app);
            break;
        case XK_Return:
        case XK_KP_Enter:
            if (m->hover >= 0)
                menu_activate(app, m->hover);
            break;
        default:
            break;
        }
        return 1;
    }
    default:
        return 0;
    }
}

/* ---- trash (freedesktop spec, manual: no GIO) ---- */

static int mkdir_p(const char *path)
{
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0700) != 0 && errno != EEXIST)
                return -1;
            *p = '/';
        }
    }
    if (mkdir(tmp, 0700) != 0 && errno != EEXIST)
        return -1;
    return 0;
}

static void percent_encode_path(const char *in, char *out, size_t outsz)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p; p++) {
        unsigned char c = *p;
        int keep = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                   (c >= '0' && c <= '9') || c == '/' || c == '-' ||
                   c == '_' || c == '.' || c == '~';
        if (keep) {
            if (o + 1 < outsz)
                out[o++] = (char)c;
        } else if (o + 3 < outsz) {
            out[o++] = '%';
            out[o++] = hex[c >> 4];
            out[o++] = hex[c & 15];
        }
    }
    out[o] = '\0';
}

/* Recursive copy for the EXDEV case; symlinks are recreated as links,
 * never followed. Removes the source as it goes (move semantics);
 * on failure the partial destination is left for the caller to
 * report -- deleting it could destroy the only copy of a file whose
 * source half was already removed. */
static int copy_move_recursive(const char *src, const char *dst)
{
    struct stat lst;
    if (lstat(src, &lst) != 0)
        return -1;
    if (S_ISLNK(lst.st_mode)) {
        char target[PATH_MAX];
        ssize_t n = readlink(src, target, sizeof(target) - 1);
        if (n < 0)
            return -1;
        target[n] = '\0';
        if (symlink(target, dst) != 0)
            return -1;
        return unlink(src);
    }
    if (S_ISDIR(lst.st_mode)) {
        if (mkdir(dst, lst.st_mode & 0777) != 0)
            return -1;
        DIR *dir = opendir(src);
        if (!dir)
            return -1;
        int rc = 0;
        struct dirent *de;
        while ((de = readdir(dir)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
                continue;
            char sp[PATH_MAX], dp[PATH_MAX];
            if (snprintf(sp, sizeof(sp), "%s/%s", src, de->d_name) >=
                    (int)sizeof(sp) ||
                snprintf(dp, sizeof(dp), "%s/%s", dst, de->d_name) >=
                    (int)sizeof(dp) ||
                copy_move_recursive(sp, dp) != 0)
                rc = -1;
        }
        closedir(dir);
        if (rc == 0 && rmdir(src) != 0)
            rc = -1;
        return rc;
    }
    if (!S_ISREG(lst.st_mode)) {
        errno = EINVAL;
        return -1;
    }
    int in = open(src, O_RDONLY);
    if (in < 0)
        return -1;
    int out = open(dst, O_WRONLY | O_CREAT | O_EXCL, lst.st_mode & 0777);
    if (out < 0) {
        close(in);
        return -1;
    }
    char buf[65536];
    ssize_t n;
    int rc = 0;
    while ((n = read(in, buf, sizeof(buf))) > 0) {
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = write(out, buf + off, (size_t)(n - off));
            if (w < 0) {
                if (errno == EINTR)
                    continue;
                rc = -1;
                break;
            }
            off += w;
        }
        if (rc != 0)
            break;
    }
    if (n < 0)
        rc = -1;
    if (close(out) != 0)
        rc = -1;
    close(in);
    if (rc == 0 && unlink(src) != 0)
        rc = -1;
    return rc;
}

/* Move `path` (a direct child of desktop_dir) to the trash.
 * Returns 0, or -1 with a message in err. */
static int trash_path(const char *path, const char *desktop_dir, char *err,
                      size_t errsz)
{
    size_t dlen = strlen(desktop_dir);
    const char *base = NULL;
    if (strncmp(path, desktop_dir, dlen) == 0 && path[dlen] == '/' &&
        path[dlen + 1] && !strchr(path + dlen + 1, '/'))
        base = path + dlen + 1;
    if (!base || strcmp(base, ".") == 0 || strcmp(base, "..") == 0) {
        snprintf(err, errsz, "%s",
                 _("path is outside the desktop folder"));
        return -1;
    }
    struct stat lst;
    if (lstat(path, &lst) != 0) {
        snprintf(err, errsz, "%s", strerror(errno));
        return -1;
    }

    char trash[PATH_MAX - 16];
    const char *xdg_data = getenv("XDG_DATA_HOME");
    const char *home = getenv("HOME");
    if (xdg_data && xdg_data[0] == '/')
        snprintf(trash, sizeof(trash), "%s/Trash", xdg_data);
    else
        snprintf(trash, sizeof(trash), "%s/.local/share/Trash",
                 home && *home ? home : "/tmp");
    char files_dir[PATH_MAX], info_dir[PATH_MAX];
    snprintf(files_dir, sizeof(files_dir), "%s/files", trash);
    snprintf(info_dir, sizeof(info_dir), "%s/info", trash);
    if (mkdir_p(files_dir) != 0 || mkdir_p(info_dir) != 0) {
        snprintf(err, errsz, "%s", strerror(errno));
        return -1;
    }

    /* Claim a unique name by creating the .trashinfo with O_EXCL
     * first (collision: name, name.2, name.3, ...); only then move
     * the file onto the claimed name. */
    char dest[PATH_MAX], info[PATH_MAX];
    int info_fd = -1;
    for (int i = 1; i < 10000; i++) {
        char name[PATH_MAX];
        if (i == 1)
            snprintf(name, sizeof(name), "%s", base);
        else
            snprintf(name, sizeof(name), "%s.%d", base, i);
        if (snprintf(dest, sizeof(dest), "%s/%s", files_dir, name) >=
                (int)sizeof(dest) ||
            snprintf(info, sizeof(info), "%s/%s.trashinfo", info_dir, name) >=
                (int)sizeof(info)) {
            snprintf(err, errsz, "%s", strerror(ENAMETOOLONG));
            return -1;
        }
        struct stat st;
        if (lstat(dest, &st) == 0)
            continue;
        info_fd = open(info, O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (info_fd >= 0)
            break;
        if (errno != EEXIST) {
            snprintf(err, errsz, "%s", strerror(errno));
            return -1;
        }
    }
    if (info_fd < 0) {
        snprintf(err, errsz, "%s", strerror(EEXIST));
        return -1;
    }

    char encoded[PATH_MAX * 3];
    percent_encode_path(path, encoded, sizeof(encoded));
    char date[32];
    time_t now = time(NULL);
    struct tm tmv;
    localtime_r(&now, &tmv);
    strftime(date, sizeof(date), "%Y-%m-%dT%H:%M:%S", &tmv);
    dprintf(info_fd, "[Trash Info]\nPath=%s\nDeletionDate=%s\n", encoded, date);
    close(info_fd);

    if (rename(path, dest) == 0)
        return 0;
    if (errno == EXDEV && copy_move_recursive(path, dest) == 0)
        return 0;
    int saved = errno;
    /* The move failed; do not leave a .trashinfo pointing at a file
     * that never arrived (unless the EXDEV copy half-moved it, in
     * which case dest exists and the info is the only record). */
    struct stat st;
    if (lstat(dest, &st) != 0)
        unlink(info);
    snprintf(err, errsz, "%s", strerror(saved));
    return -1;
}

/* ---- confirmation through xisserve --question ---- */

/* Fire-and-forget error dialog; the generic reaper collects it. */
static void show_error_dialog(const char *text)
{
    pid_t pid = fork();
    if (pid == 0) {
        char btn[64];
        snprintf(btn, sizeof(btn), "--button=%s:0", _("OK"));
        char text_arg[1408];
        snprintf(text_arg, sizeof(text_arg), "--text=%s", text);
        execlp("xisserve", "xisserve", "--question", "--title=xisdesk",
               text_arg, btn, (char *)NULL);
        _exit(127);
    }
}

static void confirm_finish(App *app)
{
    ConfirmState *c = &app->confirm;
    if (c->pipe_fd >= 0)
        close(c->pipe_fd);
    c->pipe_fd = -1;

    /* Only an explicit stdout "11" confirms. Cancel (10), dismissal
     * (exit 1, no stdout), a missing xisserve (127, no stdout) and
     * anything else all mean: delete nothing, keep the selection. */
    int confirmed = strncmp(c->buf, "11", 2) == 0 &&
                    (c->buf[2] == '\n' || c->buf[2] == '\0');
    if (!confirmed) {
        if (c->buf[0] == '\0')
            fprintf(stderr,
                    "xisdesk: trash not confirmed (xisserve dismissed "
                    "or unavailable); nothing deleted\n");
        goto done;
    }
    {
        OutputState *out = output_by_identity(app, c->out_name, c->out_id);
        /* Where the selection started, for the slide-into-place
         * below when everything trashed cleanly. */
        int first_idx = -1;
        if (out)
            for (int i = 0; i < out->n_items && first_idx < 0; i++)
                for (int t = 0; t < c->n_targets; t++)
                    if (strcmp(out->items[i].filename,
                               c->targets[t].filename) == 0) {
                        first_idx = i;
                        break;
                    }

        int n_failed = 0;
        char fail_text[1024];
        fail_text[0] = '\0';
        for (int t = 0; t < c->n_targets; t++) {
            char err[512];
            if (trash_path(c->targets[t].path, c->desktop_dir, err,
                           sizeof(err)) == 0)
                continue;
            n_failed++;
            fprintf(stderr, "xisdesk: could not trash %s: %s\n",
                    c->targets[t].path, err);
            if (c->n_targets == 1)
                snprintf(fail_text, sizeof(fail_text),
                         _("Could not move \"%s\" to the trash: %s"),
                         c->targets[t].label, err);
            else if (fail_text[0] == '\0')
                snprintf(fail_text, sizeof(fail_text),
                         _("Could not move \"%s\" to the trash: %s"),
                         c->targets[t].label, err);
        }
        if (n_failed > 0) {
            char text[1200];
            if (c->n_targets > 1 && n_failed > 1)
                snprintf(text, sizeof(text),
                         _("%s (and %d more items failed)"),
                         fail_text, n_failed - 1);
            else if (c->n_targets > 1)
                snprintf(text, sizeof(text),
                         _("%s (the rest were moved)"),
                         fail_text);
            else
                snprintf(text, sizeof(text), "%s", fail_text);
            show_error_dialog(text);
        }

        /* Reload that output now (inotify would too, a beat later).
         * Items that failed to trash are still there and stay
         * selected (load_items keeps the set by filename); when
         * everything went, the item sliding into the selection's
         * first place becomes the selection, as single trash did. */
        if (out) {
            load_items(out);
            compute_layout(out);
            if (sel_count(out) == 0 && out->n_items > 0 && first_idx >= 0) {
                int idx = first_idx < out->n_items ? first_idx
                                                   : out->n_items - 1;
                sel_only(out, idx);
            }
            redraw(app, out);
        }
    }
done:
    free_targets(c->targets, c->n_targets);
    memset(c, 0, sizeof(*c));
    c->pipe_fd = -1;
    c->pid = -1;
}

/* Drain the confirmation pipe; called when it is readable and once
 * per loop pass while pending. EOF decides. */
static void confirm_poll(App *app)
{
    ConfirmState *c = &app->confirm;
    if (c->pid < 0 || c->pipe_fd < 0)
        return;
    for (;;) {
        char buf[64];
        ssize_t n = read(c->pipe_fd, buf, sizeof(buf));
        if (n > 0) {
            size_t room = sizeof(c->buf) - 1 - c->len;
            size_t take = (size_t)n < room ? (size_t)n : room;
            memcpy(c->buf + c->len, buf, take);
            c->len += take;
            c->buf[c->len] = '\0';
            continue;
        }
        if (n == 0) {
            confirm_finish(app);
            return;
        }
        if (errno == EINTR)
            continue;
        return; /* EAGAIN: still waiting for the user */
    }
}

/* Takes ownership of targets either way. */
static void request_trash(App *app, SelTarget *targets, int n_targets,
                          const char *desktop_dir, const char *out_name,
                          const char *out_id)
{
    ConfirmState *c = &app->confirm;
    if (c->pid >= 0 || n_targets <= 0) {
        free_targets(targets, n_targets);
        return; /* one confirmation at a time; later requests ignored */
    }

    int pipefd[2];
    if (pipe(pipefd) != 0) {
        fprintf(stderr, "xisdesk: pipe: %s; nothing deleted\n",
                strerror(errno));
        free_targets(targets, n_targets);
        return;
    }
    char text[1024];
    if (n_targets == 1)
        snprintf(text, sizeof(text),
                 _("Move \"%s\" to the trash?"),
                 targets[0].label);
    else
        snprintf(text, sizeof(text),
                 _("Move %d items to the trash?"),
                 n_targets);
    char text_arg[1088], btn_cancel[128], btn_trash[128];
    snprintf(text_arg, sizeof(text_arg), "--text=%s", text);
    /* Values 10/11, not 0/1: dismissing the dialog exits 1 with no
     * stdout, which must never read as a confirmation. */
    snprintf(btn_cancel, sizeof(btn_cancel), "--button=%s:10",
             _("Cancel"));
    snprintf(btn_trash, sizeof(btn_trash), "--button=%s:11",
             _("Move to trash"));

    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "xisdesk: fork: %s; nothing deleted\n",
                strerror(errno));
        close(pipefd[0]);
        close(pipefd[1]);
        free_targets(targets, n_targets);
        return;
    }
    if (pid == 0) {
        dup2(pipefd[1], STDOUT_FILENO);
        close(pipefd[0]);
        close(pipefd[1]);
        execlp("xisserve", "xisserve", "--question", "--title=xisdesk",
               text_arg, btn_cancel, btn_trash, (char *)NULL);
        _exit(127);
    }
    close(pipefd[1]);
    int flags = fcntl(pipefd[0], F_GETFL, 0);
    fcntl(pipefd[0], F_SETFL, flags | O_NONBLOCK);
    c->pid = pid;
    c->pipe_fd = pipefd[0];
    c->targets = targets;
    c->n_targets = n_targets;
    snprintf(c->desktop_dir, sizeof(c->desktop_dir), "%s", desktop_dir);
    snprintf(c->out_name, sizeof(c->out_name), "%s", out_name);
    snprintf(c->out_id, sizeof(c->out_id), "%s", out_id);
    c->len = 0;
    c->buf[0] = '\0';
}

/* ------------------------------------------------------------------ */
/* delegating the menu and the trash to kifiles                        */
/* ------------------------------------------------------------------ */

/* xisdesk only shows icons: the file menu and file operations are
 * kifiles'. Right-click runs `kifiles --context-menu X Y
 * --desktop-dir DIR -- PATH...`, Delete runs `kifiles --trash --
 * PATH...` (no confirmation, kifiles' own behavior). If the child
 * never opens -- exec fails (127) or kifiles exits 2 -- the
 * built-in two-item menu and the confirmed trash below take over,
 * so the desktop stays usable without kifiles. The built-in paths
 * stay until the delegated ones are proven on a real session. */

static pid_t spawn_kifiles(char *const argv[])
{
    pid_t pid = fork();
    if (pid == 0) {
        execvp("kifiles", argv);
        _exit(127);
    }
    return pid;
}

static void delegate_menu(App *app, OutputState *out, int idx, int rx, int ry)
{
    DelegateState *d = &app->delegate;
    if (d->pid >= 0)
        return; /* one delegated menu/trash at a time */
    int n = 0;
    SelTarget *targets = collect_targets(out, &n);
    if (n == 0) {
        free_targets(targets, n);
        return;
    }
    char xs[16], ys[16];
    snprintf(xs, sizeof(xs), "%d", rx);
    snprintf(ys, sizeof(ys), "%d", ry);
    char **argv = xrealloc(NULL, (size_t)(n + 8) * sizeof(char *));
    int a = 0;
    argv[a++] = "kifiles";
    argv[a++] = "--context-menu";
    argv[a++] = xs;
    argv[a++] = ys;
    argv[a++] = "--desktop-dir";
    argv[a++] = out->desktop_dir;
    argv[a++] = "--";
    for (int i = 0; i < n; i++)
        argv[a++] = targets[i].path;
    argv[a] = NULL;
    pid_t pid = spawn_kifiles(argv);
    free(argv);
    if (pid < 0) {
        free_targets(targets, n);
        menu_open(app, out, idx, rx, ry);
        return;
    }
    d->pid = pid;
    d->trash = 0;
    d->targets = targets;
    d->n_targets = n;
    d->idx = idx;
    d->rx = rx;
    d->ry = ry;
    snprintf(d->desktop_dir, sizeof(d->desktop_dir), "%s", out->desktop_dir);
    snprintf(d->out_name, sizeof(d->out_name), "%s", out->name);
    snprintf(d->out_id, sizeof(d->out_id), "%s", out->id);
}

static void delegate_trash_selection(App *app, OutputState *out)
{
    DelegateState *d = &app->delegate;
    if (d->pid >= 0)
        return;
    int n = 0;
    SelTarget *targets = collect_targets(out, &n);
    if (n == 0) {
        free_targets(targets, n);
        return;
    }
    char **argv = xrealloc(NULL, (size_t)(n + 4) * sizeof(char *));
    int a = 0;
    argv[a++] = "kifiles";
    argv[a++] = "--trash";
    argv[a++] = "--";
    for (int i = 0; i < n; i++)
        argv[a++] = targets[i].path;
    argv[a] = NULL;
    pid_t pid = spawn_kifiles(argv);
    free(argv);
    if (pid < 0) {
        request_trash(app, targets, n, out->desktop_dir, out->name, out->id);
        return;
    }
    d->pid = pid;
    d->trash = 1;
    d->targets = targets;
    d->n_targets = n;
    d->idx = -1;
    snprintf(d->desktop_dir, sizeof(d->desktop_dir), "%s", out->desktop_dir);
    snprintf(d->out_name, sizeof(d->out_name), "%s", out->name);
    snprintf(d->out_id, sizeof(d->out_id), "%s", out->id);
}

/* The delegated child ended. Exit 2/127 means it never opened:
 * fall back. Anything else means kifiles handled it (or is still
 * the clipboard owner no longer -- either way, done). Called from
 * the loop's reaper with the child's status. */
static void delegate_reaped(App *app, int status)
{
    DelegateState *d = &app->delegate;
    SelTarget *targets = d->targets;
    int n = d->n_targets;
    int trash = d->trash, idx = d->idx, rx = d->rx, ry = d->ry;
    char desktop_dir[PATH_MAX], out_name[XIS_OUTPUT_STR_LEN],
        out_id[XIS_OUTPUT_STR_LEN];
    snprintf(desktop_dir, sizeof(desktop_dir), "%s", d->desktop_dir);
    snprintf(out_name, sizeof(out_name), "%s", d->out_name);
    snprintf(out_id, sizeof(out_id), "%s", d->out_id);
    d->pid = -1;
    d->targets = NULL;
    d->n_targets = 0;

    int never_opened = WIFEXITED(status) &&
                       (WEXITSTATUS(status) == 2 || WEXITSTATUS(status) == 127);
    if (!never_opened) {
        free_targets(targets, n);
        return;
    }
    if (trash) {
        request_trash(app, targets, n, desktop_dir, out_name, out_id);
        return;
    }
    free_targets(targets, n);
    OutputState *out = output_by_identity(app, out_name, out_id);
    if (out)
        menu_open(app, out, idx, rx, ry);
}

/* ------------------------------------------------------------------ */
/* delegating thumbnail generation to kifiles                          */
/* ------------------------------------------------------------------ */

/* Showing a thumbnail costs what an icon costs; generating one
 * decodes the full-size picture. So misses go to kifiles, in one
 * batch, the same delegation as the menu and the trash: after a
 * folder reload, a ki-thumbnails.conf toggle or startup, collect
 * the items the config allows that have neither a valid cached
 * thumbnail nor a valid failure record, and fork one
 * `kifiles --thumbnail -- PATH...`. The cache-dir watch then
 * repaints as the PNGs land. One child at a time, non-blocking;
 * a batch that never starts (exec failure, exit 2/127) latches
 * off until the next folder/config change instead of retrying.
 *
 * An old kifiles does not know --thumbnail: it would ignore the
 * option and open a window. So before the first delegation, probe
 * `kifiles --version` once (async, pipe like the trash
 * confirmation) and only delegate to 0.1.50+, the version that
 * gained the mode. Older or absent: cache-only, as before. */

#define THUMB_GEN_BATCH 256
#define THUMB_KIFILES_MIN_MAJOR 0
#define THUMB_KIFILES_MIN_MINOR 1
#define THUMB_KIFILES_MIN_PATCH 50

static void thumb_gen_schedule(App *app)
{
    app->thumb_gen_due_ms = now_ms() + 300;
}

static int thumb_version_ok(const char *buf)
{
    /* "kifiles 0.1.50" -- first number triple in the output. */
    const char *p = buf;
    while (*p && !isdigit((unsigned char)*p))
        p++;
    int major, minor, patch;
    if (sscanf(p, "%d.%d.%d", &major, &minor, &patch) != 3)
        return 0;
    if (major != THUMB_KIFILES_MIN_MAJOR)
        return major > THUMB_KIFILES_MIN_MAJOR;
    if (minor != THUMB_KIFILES_MIN_MINOR)
        return minor > THUMB_KIFILES_MIN_MINOR;
    return patch >= THUMB_KIFILES_MIN_PATCH;
}

static void thumb_probe_start(App *app)
{
    int pipefd[2];
    if (pipe(pipefd) != 0) {
        app->thumb_probe = -1;
        return;
    }
    pid_t pid = fork();
    if (pid == 0) {
        dup2(pipefd[1], STDOUT_FILENO);
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0)
            dup2(devnull, STDERR_FILENO);
        close(pipefd[0]);
        close(pipefd[1]);
        execlp("kifiles", "kifiles", "--version", (char *)NULL);
        _exit(127);
    }
    close(pipefd[1]);
    if (pid < 0) {
        close(pipefd[0]);
        app->thumb_probe = -1;
        return;
    }
    int flags = fcntl(pipefd[0], F_GETFL, 0);
    fcntl(pipefd[0], F_SETFL, flags | O_NONBLOCK);
    app->thumb_probe_pid = pid;
    app->thumb_probe_fd = pipefd[0];
    app->thumb_probe_len = 0;
    app->thumb_probe_buf[0] = '\0';
    app->thumb_probe = 1;
}

/* Drain the probe pipe; EOF decides. */
static void thumb_probe_poll(App *app)
{
    if (app->thumb_probe != 1 || app->thumb_probe_fd < 0)
        return;
    for (;;) {
        char buf[64];
        ssize_t n = read(app->thumb_probe_fd, buf, sizeof(buf));
        if (n > 0) {
            size_t room = sizeof(app->thumb_probe_buf) - 1 -
                          app->thumb_probe_len;
            size_t take = (size_t)n < room ? (size_t)n : room;
            memcpy(app->thumb_probe_buf + app->thumb_probe_len, buf, take);
            app->thumb_probe_len += take;
            app->thumb_probe_buf[app->thumb_probe_len] = '\0';
            continue;
        }
        if (n == 0) {
            close(app->thumb_probe_fd);
            app->thumb_probe_fd = -1;
            app->thumb_probe = thumb_version_ok(app->thumb_probe_buf)
                                   ? 2 : -1;
            if (app->thumb_probe == 2)
                thumb_gen_schedule(app);
            return;
        }
        if (errno == EINTR)
            continue;
        return; /* EAGAIN: still starting up */
    }
}

static void thumb_gen_scan(App *app)
{
    if (app->thumb_probe == -1 || app->thumb_gen_broken)
        return;
    if (app->thumb_child_pid >= 0 || app->thumb_probe == 1) {
        /* One at a time; look again shortly. The child's exit
         * also reschedules when a capped batch left misses. */
        app->thumb_gen_due_ms = now_ms() + 500;
        return;
    }
    char **paths = xrealloc(NULL, THUMB_GEN_BATCH * sizeof(char *));
    int n = 0;
    app->thumb_gen_more = 0;
    for (int o = 0; o < app->n_outs && !app->thumb_gen_more; o++) {
        OutputState *out = &app->outs[o];
        for (int i = 0; i < out->n_items; i++) {
            Item *it = &out->items[i];
            if (!it->mime || it->is_dir)
                continue;
            if (!xis_thumbs_conf_allows(&app->thumbs_conf, it->mime))
                continue;
            char uri[PATH_MAX * 3 + 8];
            char hash[33];
            thumb_uri_hash(it, uri, sizeof(uri), hash);
            if (thumb_cache_valid(it, "normal", uri, hash))
                continue;
            /* A failure record for this exact version of the file:
             * kifiles already tried; do not respawn for it. A
             * stale record (source touched since) retries. */
            if (thumb_cache_valid(it, "fail/kifiles", uri, hash))
                continue;
            int dup = 0;
            for (int j = 0; j < n; j++)
                if (strcmp(paths[j], it->path) == 0) {
                    dup = 1;
                    break;
                }
            if (dup)
                continue;
            if (n == THUMB_GEN_BATCH) {
                app->thumb_gen_more = 1;
                break;
            }
            paths[n++] = it->path;
        }
    }
    if (n == 0) {
        free(paths);
        return;
    }
    if (app->thumb_probe == 0) {
        /* Misses exist but the kifiles version is unknown: probe
         * first (its completion reschedules the scan), so a
         * desktop with nothing to generate never spawns kifiles
         * at all. */
        free(paths);
        thumb_probe_start(app);
        return;
    }
    char **argv = xrealloc(NULL, (size_t)(n + 4) * sizeof(char *));
    int a = 0;
    argv[a++] = "kifiles";
    argv[a++] = "--thumbnail";
    argv[a++] = "--";
    for (int i = 0; i < n; i++)
        argv[a++] = paths[i];
    argv[a] = NULL;
    pid_t pid = spawn_kifiles(argv);
    free(argv);
    free(paths);
    if (pid < 0) {
        app->thumb_gen_broken = 1;
        return;
    }
    app->thumb_child_pid = pid;
}

/* The generation child ended, from the loop's reaper. The PNGs it
 * wrote already reached us through the cache-dir watch; schedule
 * one refresh anyway in case the watch was still climbing to a
 * cache dir that did not exist when it was armed. */
static void thumb_gen_reaped(App *app, int status)
{
    app->thumb_child_pid = -1;
    if (!WIFEXITED(status) || WEXITSTATUS(status) == 2 ||
        WEXITSTATUS(status) == 127) {
        /* Never started: icons stay, no retry storm. A folder or
         * config change clears the latch. */
        app->thumb_gen_broken = 1;
        return;
    }
    if (!app->thumbs_due_ms)
        app->thumbs_due_ms = now_ms() + 100;
    if (app->thumb_gen_more)
        thumb_gen_schedule(app);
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

/* One selection across every output: selecting here (or losing
 * focus, below) clears the others. */
static void clear_selection_except(App *app, OutputState *keep)
{
    for (int i = 0; i < app->n_outs; i++) {
        OutputState *o = &app->outs[i];
        if (o != keep && (sel_count(o) > 0 || o->selected >= 0)) {
            sel_clear(o);
            o->selected = -1;
            o->anchor = -1;
            redraw(app, o);
        }
    }
}

static void handle_button(App *app, OutputState *out, XButtonEvent *ev)
{
    if (ev->button != Button1 && ev->button != Button3)
        return;
    int idx = item_at(out, ev->x, ev->y);
    if (idx < 0)
        return;
    /* Keyboard focus follows the click, like xisback's layer: arrow
     * keys and Enter only mean something once an icon is selected. */
    XSetInputFocus(app->dpy, out->win, RevertToParent, CurrentTime);
    clear_selection_except(app, out);
    if (ev->button == Button3) {
        /* On a selected icon the whole set stays (the menu acts on
         * it); on an unselected one it becomes the selection. */
        if (!out->items[idx].sel)
            sel_only(out, idx);
        else
            out->selected = idx;
        out->last_click_item = -1;
        redraw(app, out);
        delegate_menu(app, out, idx, ev->x_root, ev->y_root);
        return;
    }
    int ctrl = (ev->state & ControlMask) != 0;
    int shift = (ev->state & ShiftMask) != 0;
    if (ctrl && shift) {
        int from = out->anchor >= 0 ? out->anchor : idx;
        sel_range(out, from, idx, 1);
        out->selected = idx;
        out->last_click_item = -1;
        redraw(app, out);
        return;
    }
    if (shift) {
        int from = out->anchor >= 0 ? out->anchor : idx;
        sel_range(out, from, idx, 0);
        out->selected = idx;
        out->last_click_item = -1;
        redraw(app, out);
        return;
    }
    if (ctrl) {
        out->items[idx].sel = !out->items[idx].sel;
        out->selected = idx;
        out->anchor = idx;
        /* A modified click never arms a double-click: Ctrl+click
         * twice toggles twice, it does not open. */
        out->last_click_item = -1;
        redraw(app, out);
        return;
    }
    uint64_t now = now_ms();
    int dbl = idx == out->last_click_item &&
              now - out->last_click_ms <= (uint64_t)xis_double_click_ms();
    out->last_click_item = idx;
    out->last_click_ms = now;
    sel_only(out, idx);
    redraw(app, out);
    if (dbl)
        launch_item(app, out, idx);
}

static void handle_key(App *app, OutputState *out, XKeyEvent *ev)
{
    KeySym ks = XLookupKeysym(ev, 0);
    int ctrl = (ev->state & ControlMask) != 0;
    int shift = (ev->state & ShiftMask) != 0;
    int cur = out->selected;
    int moved = -1;
    switch (ks) {
    case XK_Up:
        moved = cur > 0 ? cur - 1 : 0;
        break;
    case XK_Down:
        moved = cur < out->visible - 1 ? cur + 1 : cur;
        if (moved < 0 && out->visible > 0)
            moved = 0;
        break;
    case XK_Left:
        moved = cur - out->rows >= 0 ? cur - out->rows : cur;
        break;
    case XK_Right:
        moved = cur + out->rows < out->visible ? cur + out->rows : cur;
        if (moved < 0 && out->visible > 0)
            moved = 0;
        break;
    case XK_Return:
    case XK_KP_Enter:
        launch_selection(app, out);
        return;
    case XK_Delete:
    case XK_KP_Delete:
        delegate_trash_selection(app, out);
        return;
    case XK_Menu:
    case XK_F10: {
        if (ks == XK_F10 && !shift)
            return;
        /* Menu acts on the set; position at the cursor, or at the
         * first selected item when the cursor was toggled away. */
        int idx = cur;
        if (idx < 0 || idx >= out->visible || sel_count(out) == 0) {
            idx = -1;
            for (int i = 0; i < out->visible; i++)
                if (out->items[i].sel) {
                    idx = i;
                    break;
                }
        }
        if (idx >= 0) {
            int cx, cy;
            cell_rect(out, idx, &cx, &cy);
            delegate_menu(app, out, idx, out->win_x + cx + out->cell_w / 2,
                      out->win_y + cy + out->icon_size);
        }
        return;
    }
    case XK_Escape:
        sel_clear(out);
        out->selected = -1;
        out->anchor = -1;
        redraw(app, out);
        return;
    case XK_a:
    case XK_A:
        if (!ctrl)
            return;
        for (int i = 0; i < out->visible; i++)
            out->items[i].sel = 1;
        if (out->selected < 0 && out->visible > 0) {
            out->selected = 0;
            out->anchor = 0;
        }
        redraw(app, out);
        return;
    case XK_space:
        if (!ctrl || cur < 0 || cur >= out->n_items)
            return;
        out->items[cur].sel = !out->items[cur].sel;
        out->anchor = cur;
        redraw(app, out);
        return;
    default:
        return;
    }
    if (moved < 0 || moved >= out->visible)
        return;
    if (ctrl && !shift) {
        /* Cursor only; the set is untouched (Ctrl+Space toggles). */
        out->selected = moved;
    } else if (shift) {
        if (out->anchor < 0)
            out->anchor = cur >= 0 ? cur : moved;
        sel_range(out, out->anchor, moved, 0);
        out->selected = moved;
    } else {
        sel_only(out, moved);
    }
    redraw(app, out);
}

/* Losing keyboard focus clears the selection on every output --
 * a highlighted icon the keyboard no longer drives is just stale.
 * Three exceptions, all focus moves that are still "us":
 *  - grab transitions (NotifyGrab/Ungrab): the context menu's
 *    keyboard grab must keep the icon it acts on selected, and
 *    releasing it is not a focus loss either;
 *  - the menu being open at all (belt and braces over the grab
 *    modes, e.g. a grab that failed);
 *  - a trash confirmation pending: focus sits in the xisserve
 *    dialog, and the selection has to survive a cancel (after a
 *    confirm, the usual slide-into-place logic applies).
 * Focus moving between our own output windows also keeps it:
 * clicking an icon on another output selects there, and the
 * FocusOut from the previous window is only delivered after that
 * click -- clearing then would erase the new selection. The
 * event alone does not name the destination, so ask the server
 * where focus actually is now. */
static void handle_focus_out(App *app, XFocusChangeEvent *ev)
{
    if (!output_for_window(app, ev->window))
        return;
    if (ev->mode == NotifyGrab || ev->mode == NotifyUngrab)
        return;
    if (ev->detail == NotifyInferior)
        return;
    if (app->menu.win != None || app->confirm.pid >= 0 ||
        app->delegate.pid >= 0)
        return;
    Window focus = None;
    int revert = RevertToNone;
    XGetInputFocus(app->dpy, &focus, &revert);
    if (is_own_window(app, focus))
        return;
    clear_selection_except(app, NULL);
}

static void handle_event(App *app, XEvent *ev)
{
    if (menu_handle_event(app, ev))
        return;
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
    case FocusOut:
        handle_focus_out(app, &ev->xfocus);
        break;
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
    fprintf(out, "%s",
            _("usage: xisdesk [--desktop-dir PATH] [--icon-size N] [--replace]\n"
            "               [--dump-items] [--help] [--version]\n"
            "\n"
            "Desktop-icon layer over xisback, one window per enabled\n"
            "output. Config: ~/.config/xisdesk.conf (icon_size,\n"
            "spacing, spacing_x, spacing_y, margin, icon_theme,\n"
            "desktop_dir, font, outputs, [output:<id>] sections).\n"
            "Selection colors follow kitheme, the label\n"
            "font the session theme, both reloaded live.\n"
            "--desktop-dir/--icon-size override the global values;\n"
            "per-output sections still win for their output.\n"
            "--replace stops the running instance (SIGTERM) and\n"
            "takes its place in the foreground, like restarting\n"
            "the daemon; with none running it just starts.\n"
            "--dump-items prints output<TAB>label<TAB>icon<TAB>path\n"
            "per item of every enabled output, then exits.\n"
            "Ctrl+click toggles selection, Shift+click ranges,\n"
            "Ctrl+A selects all. Right-click opens kifiles' file\n"
            "menu for the selection; Delete moves it to the trash\n"
            "through kifiles.\n"
            "See README.md.\n"));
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
        out.anchor = -1;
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
        out.anchor = -1;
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

/* ------------------------------------------------------------------ */
/* single instance + --replace                                         */
/* ------------------------------------------------------------------ */

/* The lock file carries the holder's pid, written only after the
 * flock is held, so a refused second instance never clobbers it and
 * --replace (and kisession's adoption check) can find who to talk
 * to. A stale pid in an unlocked file means nothing: the flock is
 * the truth, the pid is just a name tag. */
static void lock_write_pid(int fd)
{
    char buf[32];
    int n = snprintf(buf, sizeof(buf), "%ld\n", (long)getpid());
    if (ftruncate(fd, 0) == 0 && pwrite(fd, buf, (size_t)n, 0) == n)
        fsync(fd);
}

static pid_t lock_read_pid(int fd)
{
    char buf[64];
    ssize_t n = pread(fd, buf, sizeof(buf) - 1, 0);
    if (n <= 0)
        return -1;
    buf[n] = '\0';
    char *end = NULL;
    long pid = strtol(buf, &end, 10);
    if (end == buf || pid <= 1 || pid == (long)getpid())
        return -1;
    return (pid_t)pid;
}

/* Before --replace signals anything, the pid from the lock file has
 * to actually be a xisdesk: a recycled pid or a lock held by some
 * other program must never get a SIGTERM from us. argv[0]'s basename
 * is the check; an unreadable or empty cmdline (zombie, other user)
 * fails it. */
static int pid_is_xisdesk(pid_t pid)
{
    char path[64];
    snprintf(path, sizeof(path), "/proc/%ld/cmdline", (long)pid);
    FILE *f = fopen(path, "r");
    if (!f)
        return 0;
    char buf[PATH_MAX];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    if (n == 0)
        return 0;
    buf[n] = '\0'; /* argv[0] ends at the first NUL */
    const char *base = strrchr(buf, '/');
    base = base ? base + 1 : buf;
    return strcmp(base, "xisdesk") == 0;
}

/* Take the instance lock, or return -1. With replace, a held lock
 * means: verify the holder, SIGTERM it, and wait for the flock.
 * No SIGKILL escalation -- a wedged instance is the user's call.
 * If the pid in the file changes while waiting, someone else (a
 * second --replace, or kisession respawning the service) took over
 * first; that instance is left alone and we exit instead of
 * fighting it for the lock. */
static int acquire_instance_lock(int replace)
{
    const char *rundir = getenv("XDG_RUNTIME_DIR");
    if (!rundir || !*rundir)
        rundir = "/tmp";
    char lockpath[PATH_MAX];
    snprintf(lockpath, sizeof(lockpath), "%s/xisdesk.lock", rundir);
    int fd = open(lockpath, O_CREAT | O_RDWR, 0600);
    if (fd < 0) {
        perror("xisdesk: open lock");
        return -1;
    }
    if (flock(fd, LOCK_EX | LOCK_NB) == 0) {
        lock_write_pid(fd);
        return fd;
    }
    if (!replace) {
        fprintf(stderr, "xisdesk: already running\n");
        close(fd);
        return -1;
    }

    pid_t old = lock_read_pid(fd);
    if (old < 0 || !pid_is_xisdesk(old)) {
        fprintf(stderr, "xisdesk: --replace: lock is held but its pid "
                        "cannot be verified as xisdesk; not signalling anything\n");
        close(fd);
        return -1;
    }
    if (kill(old, SIGTERM) != 0 && errno != ESRCH) {
        fprintf(stderr, "xisdesk: --replace: cannot signal pid %ld: %s\n",
                (long)old, strerror(errno));
        close(fd);
        return -1;
    }
    fprintf(stderr, "xisdesk: --replace: stopping pid %ld\n", (long)old);

    for (int waited = 0; waited < 5000; waited += 50) {
        struct timespec ts = {0, 50L * 1000L * 1000L};
        nanosleep(&ts, NULL);
        if (flock(fd, LOCK_EX | LOCK_NB) == 0) {
            lock_write_pid(fd);
            return fd;
        }
        pid_t now = lock_read_pid(fd);
        if (now > 0 && now != old) {
            fprintf(stderr, "xisdesk: --replace: pid %ld took over first; "
                            "leaving it running\n", (long)now);
            close(fd);
            return -1;
        }
    }
    fprintf(stderr, "xisdesk: --replace: pid %ld did not exit within 5s; "
                    "not escalating to SIGKILL\n", (long)old);
    close(fd);
    return -1;
}

int main(int argc, char **argv)
{
    xis_i18n_init("xisdesk");
    App app;
    memset(&app, 0, sizeof(app));
    app.inotify_fd = -1;
    app.x_trapped = -1;
    app.watch_kitheme.wd = -1;
    app.watch_kiconfd.wd = -1;
    app.watch_central.wd = -1;
    app.watch_config.wd = -1;
    app.watch_thumbs.wd = -1;
    app.watch_thumb_cache.wd = -1;
    app.thumb_cache_wd = -1;
    app.menu.hover = -1;
    app.confirm.pid = -1;
    app.delegate.pid = -1;
    app.confirm.pipe_fd = -1;
    app.thumb_child_pid = -1;
    app.thumb_probe_pid = -1;
    app.thumb_probe_fd = -1;
    load_config(&app);
    load_theme_state(&app);
    xis_thumbs_conf_load(&app.thumbs_conf, NULL);

    int do_dump = 0;
    int do_replace = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage(stdout);
            return 0;
        } else if (strcmp(argv[i], "--version") == 0) {
            printf("xisdesk %s\n", XISDESK_VERSION);
            return 0;
        } else if (strcmp(argv[i], "--replace") == 0) {
            do_replace = 1;
        } else if (strcmp(argv[i], "--dump-items") == 0) {
            do_dump = 1;
        } else if (strcmp(argv[i], "--desktop-dir") == 0 && i + 1 < argc) {
            expand_home(argv[++i], app.cli_desktop_dir,
                        sizeof(app.cli_desktop_dir));
        } else if (strcmp(argv[i], "--icon-size") == 0 && i + 1 < argc) {
            app.cli_icon_size = clamp_icon_size(atoi(argv[++i]));
        } else {
            fprintf(stderr, "xisdesk: unknown option %s\n", argv[i]);
            usage(stderr);
            return 1;
        }
    }

    apply_cli_overrides(&app);
    if (do_dump)
        return dump_items(&app);

    /* One instance per session, flock'd like xisback's lock. A second
     * invocation just reports and exits, unless --replace asks it to
     * stop the first and take its place. */
    int lockfd = acquire_instance_lock(do_replace);
    if (lockfd < 0)
        return 1;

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
    /* No SIG_IGN for SIGCHLD: the trash confirmation child is
     * waitpid()ed by the loop's reaper. Detached launches
     * (xis_spawn_detached) double-fork and tolerate either
     * disposition. */

    app.inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    arm_theme_watches(&app);
    rebuild_outputs(&app, 1);

    int xfd = ConnectionNumber(app.dpy);
    while (!g_stop) {
        /* Reap children (confirmation dialog, error dialogs); the
         * confirmation decision itself comes from its stdout pipe. */
        for (;;) {
            int status;
            pid_t pid = waitpid(-1, &status, WNOHANG);
            if (pid <= 0)
                break;
            if (pid == app.delegate.pid)
                delegate_reaped(&app, status);
            if (pid == app.thumb_child_pid)
                thumb_gen_reaped(&app, status);
        }
        confirm_poll(&app);
        thumb_probe_poll(&app);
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
        if (app.config_due_ms && now >= app.config_due_ms) {
            app.config_due_ms = 0;
            app.theme_due_ms = 0; /* config reload re-reads the theme */
            apply_config_reload(&app);
            continue;
        }
        if (app.theme_due_ms && now >= app.theme_due_ms) {
            app.theme_due_ms = 0;
            apply_theme_reload(&app);
            continue;
        }
        if (app.thumbs_due_ms && now >= app.thumbs_due_ms) {
            app.thumbs_due_ms = 0;
            if (app.thumbs_conf_dirty) {
                app.thumbs_conf_dirty = 0;
                xis_thumbs_conf_free(&app.thumbs_conf);
                xis_thumbs_conf_load(&app.thumbs_conf, NULL);
                app.thumbs_conf_gen++;
                /* A type just switched on may have misses to
                 * delegate; a config change also clears the
                 * never-started latch. */
                app.thumb_gen_broken = 0;
                thumb_gen_schedule(&app);
            }
            /* Re-resolve thumbnails against the cache/config as
             * they are now. Items and selection are untouched --
             * this is a repaint, not a folder reload. */
            app.thumbs_cache_gen++;
            arm_thumb_cache_watch(&app);
            for (int i = 0; i < app.n_outs; i++)
                redraw(&app, &app.outs[i]);
            continue;
        }
        if (app.thumb_gen_due_ms && now >= app.thumb_gen_due_ms) {
            app.thumb_gen_due_ms = 0;
            thumb_gen_scan(&app);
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
                app.thumb_gen_broken = 0;
                thumb_gen_schedule(&app);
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
        if (app.config_due_ms && (!due || app.config_due_ms < due))
            due = app.config_due_ms;
        if (app.thumbs_due_ms && (!due || app.thumbs_due_ms < due))
            due = app.thumbs_due_ms;
        if (app.thumb_gen_due_ms && (!due || app.thumb_gen_due_ms < due))
            due = app.thumb_gen_due_ms;
        for (int i = 0; i < app.n_outs; i++)
            if (app.outs[i].reload_due_ms &&
                (!due || app.outs[i].reload_due_ms < due))
                due = app.outs[i].reload_due_ms;
        if (due) {
            int t = due > now ? (int)(due - now) : 0;
            if (timeout_ms < 0 || t < timeout_ms)
                timeout_ms = t;
        }

        if ((app.confirm.pid >= 0 || app.delegate.pid >= 0 ||
             app.thumb_child_pid >= 0 || app.thumb_probe == 1) &&
            (timeout_ms < 0 || timeout_ms > 100))
            timeout_ms = 100;
        struct pollfd fds[4];
        fds[0].fd = xfd;
        fds[0].events = POLLIN;
        fds[0].revents = 0;
        int nfds = 1;
        int inotify_slot = -1, confirm_slot = -1, probe_slot = -1;
        if (app.inotify_fd >= 0) {
            inotify_slot = nfds;
            fds[nfds].fd = app.inotify_fd;
            fds[nfds].events = POLLIN;
            fds[nfds].revents = 0;
            nfds++;
        }
        if (app.confirm.pipe_fd >= 0) {
            confirm_slot = nfds;
            fds[nfds].fd = app.confirm.pipe_fd;
            fds[nfds].events = POLLIN;
            fds[nfds].revents = 0;
            nfds++;
        }
        if (app.thumb_probe_fd >= 0) {
            probe_slot = nfds;
            fds[nfds].fd = app.thumb_probe_fd;
            fds[nfds].events = POLLIN;
            fds[nfds].revents = 0;
            nfds++;
        }
        XFlush(app.dpy);
        int r = poll(fds, nfds, timeout_ms);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (confirm_slot >= 0 && (fds[confirm_slot].revents & (POLLIN | POLLHUP)))
            confirm_poll(&app);
        if (probe_slot >= 0 && (fds[probe_slot].revents & (POLLIN | POLLHUP)))
            thumb_probe_poll(&app);
        if (inotify_slot >= 0 && (fds[inotify_slot].revents & POLLIN)) {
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
                    if (theme_watch_hit(&app.watch_config, iev))
                        app.config_due_ms = now_ms() + THEME_RELOAD_DEBOUNCE_MS;
                    if (theme_watch_hit(&app.watch_thumbs, iev)) {
                        app.thumbs_conf_dirty = 1;
                        app.thumbs_due_ms = now_ms() + THEME_RELOAD_DEBOUNCE_MS;
                    }
                    if (iev->wd == app.thumb_cache_wd ||
                        theme_watch_hit(&app.watch_thumb_cache, iev))
                        /* Debounce bursts: kifiles generating a
                         * folder of thumbnails is one refresh. */
                        app.thumbs_due_ms = now_ms() + 300;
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

    menu_close(&app);
    if (app.confirm.pipe_fd >= 0)
        close(app.confirm.pipe_fd);
    if (app.thumb_probe_fd >= 0)
        close(app.thumb_probe_fd);
    free_targets(app.confirm.targets, app.confirm.n_targets);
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
