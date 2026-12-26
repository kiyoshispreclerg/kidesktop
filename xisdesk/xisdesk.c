/*
 * xisdesk - desktop-icon layer for KiDesktop.
 *
 * A separate program from xisback (the wallpaper daemon): xisdesk puts
 * one transparent, sticky _NET_WM_WINDOW_TYPE_DESKTOP window over the
 * primary output and draws the contents of the user's Desktop folder
 * on it, in a column-flow grid with kifiles' icon-view metrics. Keeping
 * it separate means the wallpaper daemon stays a wallpaper daemon, and
 * the icon layer can be restarted (or not run at all) without touching
 * the wallpaper.
 *
 * Stacking is deliberately not xisdesk's problem: xisback lowers every
 * layer window right after mapping it, so a restarted xisback lands
 * under the icons on its own, and a restarted xisdesk is stacked by
 * the WM above the desktop layer that is already there. There is no
 * watcher and no restack logic here on purpose -- see README.md.
 *
 * Clicks only land on the icons: the window's input shape is exactly
 * the union of the icon cells, so a click on empty desktop passes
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

#define XISDESK_VERSION "0.0.1"
#define MAX_ITEMS 512
#define DOUBLE_CLICK_MS 400
#define GRID_MARGIN 6 /* kifiles icon view: margin 6, spacing 2, row 4, column 2 */
#define GRID_COL_SPACING 2
#define GRID_ROW_SPACING 4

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
    char *key; /* icon name/path as resolved */
    cairo_surface_t *surf; /* NULL is a cached miss */
} IconCacheEntry;

typedef struct {
    /* config */
    int icon_size;
    char icon_theme[128];
    char desktop_dir[PATH_MAX];

    Item *items;
    int n_items;
    int selected; /* index into items, -1 = none */

    IconCacheEntry *cache;
    int n_cache, cap_cache;

    Display *dpy;
    int screen;
    Window root;
    Window win;
    Visual *visual;
    int depth;
    Colormap colormap;
    int argb_mode; /* compositor + 32-bit visual: real transparency */
    cairo_surface_t *win_surf;
    cairo_surface_t *scene; /* offscreen render, also the shape-mask source */
    int win_x, win_y, win_w, win_h;
    char output_name[XIS_OUTPUT_STR_LEN];

    /* grid geometry, window-relative */
    int grid_x, grid_y, grid_w, grid_h;
    int cell_w, cell_h, rows, cols, visible;

    int rr_event_base;
    int xfixes_event_base;
    Atom atom_cm;        /* _NET_WM_CM_S<screen> */
    Atom atom_workarea;  /* _NET_WORKAREA */

    int inotify_fd;
    int inotify_wd;
    uint64_t reload_due_ms; /* 0 = no pending reload */

    uint64_t shape_hash; /* last applied shapes; 0 = none applied yet */
    int last_click_item;
    uint64_t last_click_ms;
} App;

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

static void trim(char *s)
{
    char *end;
    while (*s && isspace((unsigned char)*s))
        memmove(s, s + 1, strlen(s));
    end = s + strlen(s);
    while (end > s && isspace((unsigned char)end[-1]))
        *--end = '\0';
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

static void load_config(App *app)
{
    app->icon_size = 48;
    app->icon_theme[0] = '\0';
    app->desktop_dir[0] = '\0';

    char path[PATH_MAX];
    config_path(path, sizeof(path));
    FILE *f = fopen(path, "r");
    if (f) {
        char line[PATH_MAX + 128];
        while (fgets(line, sizeof(line), f)) {
            char *hash = strchr(line, '#');
            if (hash)
                *hash = '\0';
            char *eq = strchr(line, '=');
            if (!eq)
                continue;
            *eq = '\0';
            char *key = line, *val = eq + 1;
            trim(key);
            trim(val);
            if (strcmp(key, "icon_size") == 0)
                app->icon_size = atoi(val);
            else if (strcmp(key, "icon_theme") == 0)
                snprintf(app->icon_theme, sizeof(app->icon_theme), "%s", val);
            else if (strcmp(key, "desktop_dir") == 0)
                snprintf(app->desktop_dir, sizeof(app->desktop_dir), "%s", val);
        }
        fclose(f);
    }

    if (app->icon_size < 16)
        app->icon_size = 16;
    if (app->icon_size > 128)
        app->icon_size = 128;

    if (!app->desktop_dir[0] && !desktop_dir_from_user_dirs(app->desktop_dir, sizeof(app->desktop_dir))) {
        const char *home = getenv("HOME");
        snprintf(app->desktop_dir, sizeof(app->desktop_dir), "%s/Desktop", home && *home ? home : "/tmp");
    }
}

/* ------------------------------------------------------------------ */
/* items                                                               */
/* ------------------------------------------------------------------ */

static void free_items(App *app)
{
    for (int i = 0; i < app->n_items; i++) {
        free(app->items[i].filename);
        free(app->items[i].path);
        free(app->items[i].label);
        free(app->items[i].icon);
        free(app->items[i].exec);
        free(app->items[i].url);
    }
    free(app->items);
    app->items = NULL;
    app->n_items = 0;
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

static void load_items(App *app)
{
    char *keep_selected = NULL;
    if (app->selected >= 0 && app->selected < app->n_items)
        keep_selected = xstrdup(app->items[app->selected].filename);
    free_items(app);
    app->selected = -1;

    DIR *dir = opendir(app->desktop_dir);
    if (!dir) {
        free(keep_selected);
        return;
    }
    int cap = 0;
    struct dirent *de;
    while ((de = readdir(dir)) != NULL && app->n_items < MAX_ITEMS) {
        if (de->d_name[0] == '.')
            continue; /* hidden files and . / .. stay off the desktop */
        char path[PATH_MAX];
        if (snprintf(path, sizeof(path), "%s/%s", app->desktop_dir, de->d_name) >= (int)sizeof(path))
            continue;
        struct stat lst, st;
        if (lstat(path, &lst) != 0)
            continue;
        int is_link = S_ISLNK(lst.st_mode);
        int have_stat = stat(path, &st) == 0; /* follows the link */
        int is_dir = have_stat && S_ISDIR(st.st_mode);

        if (app->n_items == cap) {
            cap = cap ? cap * 2 : 32;
            app->items = realloc(app->items, (size_t)cap * sizeof(Item));
            if (!app->items) {
                fprintf(stderr, "xisdesk: out of memory\n");
                exit(1);
            }
        }
        Item *it = &app->items[app->n_items];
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
        app->n_items++;
    }
    closedir(dir);

    if (app->n_items > 1)
        qsort(app->items, (size_t)app->n_items, sizeof(Item), item_cmp);
    if (keep_selected) {
        for (int i = 0; i < app->n_items; i++)
            if (strcmp(app->items[i].filename, keep_selected) == 0)
                app->selected = i;
        free(keep_selected);
    }
}

/* Resolved surfaces are cached by icon name/path for the process
 * lifetime (icon_size/theme only change across restarts in 0.0.1),
 * misses included, so a folder of 50 text files resolves once. */
static cairo_surface_t *icon_surface_fallback(App *app, const char *icon, int fallback)
{
    char cache_key[PATH_MAX + 2];
    snprintf(cache_key, sizeof(cache_key), "%c%s", fallback ? 'f' : 'n', icon);
    for (int i = 0; i < app->n_cache; i++)
        if (strcmp(app->cache[i].key, cache_key) == 0)
            return app->cache[i].surf;

    /* 2x fetch headroom, like xispanel: the draw-time fit downscales
     * crisply instead of upscaling a just-big-enough bitmap. */
    int fetch = app->icon_size * 2;
    cairo_surface_t *surf;
    if (icon[0] == '/')
        surf = xis_icon_load_file(icon, fetch);
    else
        surf = xis_icon_resolve_theme(icon, fetch, app->icon_theme);
    if (fallback && !surf && strcmp(icon, "text-x-generic") != 0)
        surf = xis_icon_resolve_theme("text-x-generic", fetch, app->icon_theme);
    if (fallback && !surf)
        surf = xis_icon_resolve_theme("unknown", fetch, app->icon_theme);

    if (app->n_cache == app->cap_cache) {
        app->cap_cache = app->cap_cache ? app->cap_cache * 2 : 32;
        app->cache = realloc(app->cache, (size_t)app->cap_cache * sizeof(IconCacheEntry));
        if (!app->cache) {
            fprintf(stderr, "xisdesk: out of memory\n");
            exit(1);
        }
    }
    app->cache[app->n_cache].key = xstrdup(cache_key);
    app->cache[app->n_cache].surf = surf;
    app->n_cache++;
    return surf;
}

static cairo_surface_t *icon_surface(App *app, const char *icon)
{
    return icon_surface_fallback(app, icon, 1);
}

/* ------------------------------------------------------------------ */
/* layout + drawing                                                    */
/* ------------------------------------------------------------------ */

static int label_font_px(const App *app)
{
    int px = app->icon_size * 13 / 48;
    return px < 11 ? 11 : px > 16 ? 16 : px;
}

/* Cell metrics mirror kifiles' icon view: item width = icon + 40,
 * label wrapped to item width - 8, centered. The label gets two lines
 * (Pango ellipsizes past that), so every cell is the same height and
 * the grid stays a grid. */
static void compute_layout(App *app)
{
    app->cell_w = app->icon_size + 40;

    cairo_surface_t *tmp = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
    cairo_t *cr = cairo_create(tmp);
    PangoLayout *layout = pango_cairo_create_layout(cr);
    PangoFontDescription *desc = pango_font_description_from_string("Sans");
    pango_font_description_set_absolute_size(desc, label_font_px(app) * PANGO_SCALE);
    pango_layout_set_font_description(layout, desc);
    pango_layout_set_text(layout, "Ag", -1);
    int line_h = 0;
    pango_layout_get_pixel_size(layout, NULL, &line_h);
    pango_font_description_free(desc);
    g_object_unref(layout);
    cairo_destroy(cr);
    cairo_surface_destroy(tmp);

    app->cell_h = app->icon_size + 4 + line_h * 2;

    int avail_w = app->grid_w - GRID_MARGIN * 2;
    int avail_h = app->grid_h - GRID_MARGIN * 2;
    app->rows = (avail_h + GRID_ROW_SPACING) / (app->cell_h + GRID_ROW_SPACING);
    app->cols = (avail_w + GRID_COL_SPACING) / (app->cell_w + GRID_COL_SPACING);
    if (app->rows < 1)
        app->rows = 1;
    if (app->cols < 1)
        app->cols = 1;
    app->visible = app->rows * app->cols;
    if (app->visible > app->n_items)
        app->visible = app->n_items;
}

/* Column flow, top to bottom then next column -- the classic desktop
 * arrangement, and what makes arrow-key movement predictable. */
static void cell_rect(const App *app, int idx, int *x, int *y)
{
    int col = idx / app->rows;
    int row = idx % app->rows;
    *x = app->grid_x + GRID_MARGIN + col * (app->cell_w + GRID_COL_SPACING);
    *y = app->grid_y + GRID_MARGIN + row * (app->cell_h + GRID_ROW_SPACING);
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

static void draw_label(App *app, cairo_t *cr, const char *text, int cell_x, int cell_y)
{
    PangoLayout *layout = pango_cairo_create_layout(cr);
    PangoFontDescription *desc = pango_font_description_from_string("Sans");
    pango_font_description_set_absolute_size(desc, label_font_px(app) * PANGO_SCALE);
    pango_layout_set_font_description(layout, desc);
    pango_layout_set_width(layout, (app->cell_w - 8) * PANGO_SCALE);
    pango_layout_set_wrap(layout, PANGO_WRAP_WORD_CHAR);
    pango_layout_set_alignment(layout, PANGO_ALIGN_CENTER);
    pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_END);
    pango_layout_set_height(layout, -2); /* at most two lines */
    pango_layout_set_text(layout, text, -1);

    double lx = cell_x + 4;
    double ly = cell_y + app->icon_size + 4;
    /* Shadow first, offset a pixel: white text has to survive a white
     * wallpaper, and the shadow is what does that work. */
    cairo_set_source_rgba(cr, 0, 0, 0, 0.65);
    cairo_move_to(cr, lx + 1, ly + 1);
    pango_cairo_show_layout(cr, layout);
    cairo_set_source_rgba(cr, 1, 1, 1, 1);
    cairo_move_to(cr, lx, ly);
    pango_cairo_show_layout(cr, layout);

    pango_font_description_free(desc);
    g_object_unref(layout);
}

static void render_scene(App *app, cairo_t *cr)
{
    cairo_save(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
    cairo_paint(cr);
    cairo_restore(cr);

    for (int i = 0; i < app->visible; i++) {
        Item *it = &app->items[i];
        int cx, cy;
        cell_rect(app, i, &cx, &cy);

        if (i == app->selected) {
            rounded_rect(cr, cx + 1, cy + 1, app->cell_w - 2, app->cell_h - 2, 6);
            cairo_set_source_rgba(cr, 0.20, 0.45, 0.90, 0.45);
            cairo_fill(cr);
        }

        cairo_surface_t *surf = icon_surface(app, it->icon);
        double ix = cx + (app->cell_w - app->icon_size) / 2.0;
        xis_icon_draw_scaled(cr, surf, ix, cy, app->icon_size);

        if (it->is_link) {
            /* Symlink emblem, bottom-right at ~40% of the icon, the
             * way file managers mark a link without hiding its target. */
            int esz = app->icon_size * 2 / 5;
            cairo_surface_t *emblem = icon_surface_fallback(app, "emblem-symbolic-link", 0);
            if (!emblem)
                emblem = icon_surface_fallback(app, "inode-symlink", 0);
            if (emblem)
                xis_icon_draw_scaled(cr, emblem, ix + app->icon_size - esz,
                                     cy + app->icon_size - esz, esz);
        }

        draw_label(app, cr, it->label, cx, cy);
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

static void apply_shapes(App *app)
{
    if (app->win == None)
        return;

    XRectangle *rects = NULL;
    if (app->visible > 0) {
        rects = malloc((size_t)app->visible * sizeof(XRectangle));
        if (!rects)
            return;
        for (int i = 0; i < app->visible; i++) {
            int cx, cy;
            cell_rect(app, i, &cx, &cy);
            rects[i].x = (short)cx;
            rects[i].y = (short)cy;
            rects[i].width = (unsigned short)app->cell_w;
            rects[i].height = (unsigned short)app->cell_h;
        }
    }

    /* Bounding mask bits, fallback mode only. */
    unsigned char *bits = NULL;
    int stride = 0;
    if (!app->argb_mode && app->scene) {
        int w = app->win_w, h = app->win_h;
        stride = (w + 7) / 8;
        bits = calloc((size_t)stride, (size_t)h);
        if (bits) {
            cairo_surface_flush(app->scene);
            unsigned char *data = cairo_image_surface_get_data(app->scene);
            int sstride = cairo_image_surface_get_stride(app->scene);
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
    hash = fnv1a(hash, &app->visible, sizeof(app->visible));
    if (rects)
        hash = fnv1a(hash, rects, (size_t)app->visible * sizeof(XRectangle));
    if (bits)
        hash = fnv1a(hash, bits, (size_t)stride * (size_t)app->win_h);
    if (hash == app->shape_hash) {
        free(rects);
        free(bits);
        return;
    }
    app->shape_hash = hash;

    XShapeCombineRectangles(app->dpy, app->win, ShapeInput, 0, 0, rects, app->visible,
                            ShapeSet, Unsorted);
    free(rects);

    if (app->argb_mode || !bits) {
        XShapeCombineMask(app->dpy, app->win, ShapeBounding, 0, 0, None, ShapeSet);
        free(bits);
        return;
    }
    Pixmap mask = XCreatePixmap(app->dpy, app->win, (unsigned)app->win_w,
                                (unsigned)app->win_h, 1);
    GC gc = XCreateGC(app->dpy, mask, 0, NULL);
    /* XYBitmap PutImage paints 1-bits with the GC foreground and
     * 0-bits with the background; the defaults invert the mask. */
    XSetForeground(app->dpy, gc, 1);
    XSetBackground(app->dpy, gc, 0);
    XImage *img = XCreateImage(app->dpy, app->visual, 1, XYBitmap, 0, (char *)bits,
                               (unsigned)app->win_w, (unsigned)app->win_h, 8, stride);
    if (img) {
        img->byte_order = LSBFirst;
        img->bitmap_bit_order = LSBFirst;
        XPutImage(app->dpy, mask, gc, img, 0, 0, 0, 0,
                  (unsigned)app->win_w, (unsigned)app->win_h);
        img->data = NULL; /* bits stays ours */
        XDestroyImage(img);
    }
    XShapeCombineMask(app->dpy, app->win, ShapeBounding, 0, 0, mask, ShapeSet);
    XFreeGC(app->dpy, gc);
    XFreePixmap(app->dpy, mask);
    free(bits);
}

static void redraw(App *app)
{
    if (app->win == None || !app->win_surf)
        return;
    if (!app->scene || cairo_image_surface_get_width(app->scene) != app->win_w ||
        cairo_image_surface_get_height(app->scene) != app->win_h) {
        if (app->scene)
            cairo_surface_destroy(app->scene);
        app->scene = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, app->win_w, app->win_h);
    }
    cairo_t *cr = cairo_create(app->scene);
    render_scene(app, cr);
    cairo_destroy(cr);

    /* Shapes before painting: changing the bounding shape exposes
     * newly-visible regions, which the server fills with the window
     * background -- painting first would have that fill land on top
     * of the icons. */
    apply_shapes(app);
    cr = cairo_create(app->win_surf);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_surface(cr, app->scene, 0, 0);
    cairo_paint(cr);
    cairo_destroy(cr);
    cairo_surface_flush(app->win_surf);
    XFlush(app->dpy);
}

/* ------------------------------------------------------------------ */
/* output + window                                                     */
/* ------------------------------------------------------------------ */

/* The primary output's rectangle (first connected with a CRTC when no
 * primary is set, whole screen when RandR has nothing to say). Icons
 * live on one output only: duplicating the same Desktop folder on
 * every monitor is what nobody wants, and a window per output would
 * still have to pick one to actually show them on. */
static void primary_output_rect(App *app, int *x, int *y, int *w, int *h)
{
    *x = 0;
    *y = 0;
    *w = DisplayWidth(app->dpy, app->screen);
    *h = DisplayHeight(app->dpy, app->screen);
    snprintf(app->output_name, sizeof(app->output_name), "*");

    XRRScreenResources *res = XRRGetScreenResourcesCurrent(app->dpy, app->root);
    if (!res)
        return;
    RROutput primary = XRRGetOutputPrimary(app->dpy, app->root);
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < res->noutput; i++) {
            if (pass == 0 && primary && res->outputs[i] != primary)
                continue;
            XRROutputInfo *oi = XRRGetOutputInfo(app->dpy, res, res->outputs[i]);
            if (!oi)
                continue;
            int done = 0;
            if (oi->connection == RR_Connected && oi->crtc) {
                XRRCrtcInfo *ci = XRRGetCrtcInfo(app->dpy, res, oi->crtc);
                if (ci) {
                    *x = ci->x;
                    *y = ci->y;
                    *w = (int)ci->width;
                    *h = (int)ci->height;
                    snprintf(app->output_name, sizeof(app->output_name), "%s", oi->name);
                    XRRFreeCrtcInfo(ci);
                    done = 1;
                }
            }
            XRRFreeOutputInfo(oi);
            if (done) {
                XRRFreeScreenResources(res);
                return;
            }
        }
    }
    XRRFreeScreenResources(res);
}

/* Grid area = output intersected with _NET_WORKAREA when the WM
 * publishes one, so a panel's strut keeps icons out from under it.
 * _NET_WORKAREA is per-desktop; the first entry is the best single
 * answer a sticky window can use. */
static void update_grid_area(App *app)
{
    app->grid_x = 0;
    app->grid_y = 0;
    app->grid_w = app->win_w;
    app->grid_h = app->win_h;

    Atom type;
    int format;
    unsigned long n, after;
    unsigned char *prop = NULL;
    if (XGetWindowProperty(app->dpy, app->root, app->atom_workarea, 0, 4, False, XA_CARDINAL,
                           &type, &format, &n, &after, &prop) == Success &&
        prop && format == 32 && n >= 4) {
        long *v = (long *)(void *)prop;
        int wx = (int)v[0] - app->win_x, wy = (int)v[1] - app->win_y;
        int ww = (int)v[2], wh = (int)v[3];
        int x0 = wx > 0 ? wx : 0, y0 = wy > 0 ? wy : 0;
        int x1 = wx + ww < app->win_w ? wx + ww : app->win_w;
        int y1 = wy + wh < app->win_h ? wy + wh : app->win_h;
        if (x1 > x0 && y1 > y0) {
            app->grid_x = x0;
            app->grid_y = y0;
            app->grid_w = x1 - x0;
            app->grid_h = y1 - y0;
        }
    }
    if (prop)
        XFree(prop);
}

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

static void destroy_window(App *app)
{
    if (app->win_surf) {
        cairo_surface_destroy(app->win_surf);
        app->win_surf = NULL;
    }
    if (app->scene) {
        cairo_surface_destroy(app->scene);
        app->scene = NULL;
    }
    if (app->win != None) {
        XDestroyWindow(app->dpy, app->win);
        app->win = None;
    }
    if (app->colormap) {
        XFreeColormap(app->dpy, app->colormap);
        app->colormap = 0;
    }
}

/* (Re)create the window on the current primary output, in ARGB mode
 * when a compositor owns _NET_WM_CM_S<screen> and a 32-bit visual
 * exists, shape-fallback mode otherwise. Called at startup and
 * whenever RandR or the compositor selection changes under us. */
static void rebuild_window(App *app)
{
    int x, y, w, h;
    primary_output_rect(app, &x, &y, &w, &h);

    Visual *argb = find_argb_visual(app);
    app->argb_mode = argb && compositor_present(app);
    app->visual = app->argb_mode ? argb : DefaultVisual(app->dpy, app->screen);
    app->depth = app->argb_mode ? 32 : DefaultDepth(app->dpy, app->screen);

    destroy_window(app);
    app->shape_hash = 0; /* new window, no shapes applied yet */
    app->win_x = x;
    app->win_y = y;
    app->win_w = w;
    app->win_h = h;

    XSetWindowAttributes attrs;
    memset(&attrs, 0, sizeof(attrs));
    attrs.background_pixel = 0;
    attrs.border_pixel = 0;
    attrs.override_redirect = False;
    unsigned long mask = CWBackPixel | CWBorderPixel | CWOverrideRedirect;
    if (app->argb_mode) {
        app->colormap = XCreateColormap(app->dpy, app->root, app->visual, AllocNone);
        attrs.colormap = app->colormap;
        mask |= CWColormap;
    }
    app->win = XCreateWindow(app->dpy, app->root, x, y, (unsigned)w, (unsigned)h, 0,
                             app->depth, InputOutput, app->visual, mask, &attrs);

    char title[128];
    snprintf(title, sizeof(title), "xisdesk:%s", app->output_name);
    XStoreName(app->dpy, app->win, title);
    XClassHint ch = { (char *)"xisdesk", (char *)"xisdesk" };
    XSetClassHint(app->dpy, app->win, &ch);

    Atom wm_type = XInternAtom(app->dpy, "_NET_WM_WINDOW_TYPE", False);
    Atom wm_type_desktop = XInternAtom(app->dpy, "_NET_WM_WINDOW_TYPE_DESKTOP", False);
    XChangeProperty(app->dpy, app->win, wm_type, XA_ATOM, 32, PropModeReplace,
                    (unsigned char *)&wm_type_desktop, 1);
    Atom wm_desktop = XInternAtom(app->dpy, "_NET_WM_DESKTOP", False);
    long sticky = 0xFFFFFFFFL;
    XChangeProperty(app->dpy, app->win, wm_desktop, XA_CARDINAL, 32, PropModeReplace,
                    (unsigned char *)&sticky, 1);
    /* Prefer not to bypass the compositor, same as xisback: an
     * output-sized window is exactly what unredirect heuristics eat,
     * and this one's transparency only works composited. */
    Atom bypass = XInternAtom(app->dpy, "_NET_WM_BYPASS_COMPOSITOR", False);
    long bypass_val = 2;
    XChangeProperty(app->dpy, app->win, bypass, XA_CARDINAL, 32, PropModeReplace,
                    (unsigned char *)&bypass_val, 1);

    XWMHints hints;
    memset(&hints, 0, sizeof(hints));
    hints.flags = InputHint;
    hints.input = True;
    XSetWMHints(app->dpy, app->win, &hints);

    XSelectInput(app->dpy, app->win,
                 ButtonPressMask | KeyPressMask | ExposureMask | StructureNotifyMask);

    app->win_surf = cairo_xlib_surface_create(app->dpy, app->win, app->visual, w, h);
    update_grid_area(app);
    compute_layout(app);
    XMapWindow(app->dpy, app->win);
    redraw(app);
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

static void launch_item(App *app, int idx)
{
    if (idx < 0 || idx >= app->n_items)
        return;
    Item *it = &app->items[idx];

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
    if (idx < app->visible) {
        int cx, cy;
        cell_rect(app, idx, &cx, &cy);
        cairo_surface_t *surf = icon_surface(app, it->icon);
        if (surf)
            xis_launchfx_trigger(app->dpy, app->screen, surf,
                                 app->win_x + cx + app->cell_w / 2,
                                 app->win_y + cy + app->icon_size / 2, app->icon_size);
    }
    xis_spawn_detached(cmd);
}

/* ------------------------------------------------------------------ */
/* events                                                              */
/* ------------------------------------------------------------------ */

static int item_at(App *app, int x, int y)
{
    for (int i = 0; i < app->visible; i++) {
        int cx, cy;
        cell_rect(app, i, &cx, &cy);
        if (x >= cx && x < cx + app->cell_w && y >= cy && y < cy + app->cell_h)
            return i;
    }
    return -1;
}

static void handle_button(App *app, XButtonEvent *ev)
{
    if (ev->button != Button1)
        return;
    int idx = item_at(app, ev->x, ev->y);
    if (idx < 0)
        return;
    /* Keyboard focus follows the click, like xisback's layer: arrow
     * keys and Enter only mean something once an icon is selected. */
    XSetInputFocus(app->dpy, app->win, RevertToParent, CurrentTime);
    uint64_t now = now_ms();
    int dbl = idx == app->last_click_item && now - app->last_click_ms <= DOUBLE_CLICK_MS;
    app->last_click_item = idx;
    app->last_click_ms = now;
    app->selected = idx;
    redraw(app);
    if (dbl)
        launch_item(app, idx);
}

static void handle_key(App *app, XKeyEvent *ev)
{
    KeySym ks = XLookupKeysym(ev, 0);
    int sel = app->selected;
    switch (ks) {
    case XK_Up:
        sel = sel > 0 ? sel - 1 : 0;
        break;
    case XK_Down:
        sel = sel < app->visible - 1 ? sel + 1 : sel;
        if (sel < 0 && app->visible > 0)
            sel = 0;
        break;
    case XK_Left:
        sel = sel - app->rows >= 0 ? sel - app->rows : sel;
        break;
    case XK_Right:
        sel = sel + app->rows < app->visible ? sel + app->rows : sel;
        if (sel < 0 && app->visible > 0)
            sel = 0;
        break;
    case XK_Return:
    case XK_KP_Enter:
        launch_item(app, app->selected);
        return;
    case XK_Escape:
        app->selected = -1;
        redraw(app);
        return;
    default:
        return;
    }
    if (sel >= 0 && sel < app->visible && sel != app->selected) {
        app->selected = sel;
        redraw(app);
    }
}

static void handle_event(App *app, XEvent *ev)
{
    if (xis_launchfx_handle_event(ev))
        return;

    if (app->rr_event_base && ev->type == app->rr_event_base + RRScreenChangeNotify) {
        XRRUpdateConfiguration(ev);
        rebuild_window(app);
        return;
    }
    if (app->xfixes_event_base && ev->type == app->xfixes_event_base + XFixesSelectionNotify) {
        XFixesSelectionNotifyEvent *sev = (XFixesSelectionNotifyEvent *)ev;
        if (sev->selection == app->atom_cm) {
            /* Compositor came or went: the window's visual/depth may
             * have to change with it, which means a new window. */
            int want_argb = find_argb_visual(app) && compositor_present(app);
            if (want_argb != app->argb_mode)
                rebuild_window(app);
        }
        return;
    }

    switch (ev->type) {
    case Expose:
        if (ev->xexpose.window == app->win && ev->xexpose.count == 0)
            redraw(app);
        break;
    case ButtonPress:
        if (ev->xbutton.window == app->win)
            handle_button(app, &ev->xbutton);
        break;
    case KeyPress:
        if (ev->xkey.window == app->win)
            handle_key(app, &ev->xkey);
        break;
    case ConfigureNotify:
        if (ev->xconfigure.window == app->win &&
            (ev->xconfigure.width != app->win_w || ev->xconfigure.height != app->win_h)) {
            app->win_w = ev->xconfigure.width;
            app->win_h = ev->xconfigure.height;
            if (app->win_surf)
                cairo_xlib_surface_set_size(app->win_surf, app->win_w, app->win_h);
            update_grid_area(app);
            compute_layout(app);
            redraw(app);
        }
        break;
    case PropertyNotify:
        if (ev->xproperty.window == app->root && ev->xproperty.atom == app->atom_workarea) {
            update_grid_area(app);
            compute_layout(app);
            redraw(app);
        }
        break;
    default:
        break;
    }
}

static void watch_desktop_dir(App *app)
{
    app->inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    app->inotify_wd = -1;
    if (app->inotify_fd < 0)
        return;
    app->inotify_wd = inotify_add_watch(app->inotify_fd, app->desktop_dir,
                                        IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO |
                                            IN_MODIFY | IN_ATTRIB | IN_DELETE_SELF | IN_MOVE_SELF);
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
            "Desktop-icon layer over xisback. Config: ~/.config/xisdesk.conf\n"
            "(icon_size, icon_theme, desktop_dir). See README.md.\n");
}

int main(int argc, char **argv)
{
    App app;
    memset(&app, 0, sizeof(app));
    app.selected = -1;
    app.last_click_item = -1;
    app.inotify_fd = -1;
    app.inotify_wd = -1;
    load_config(&app);

    int dump_items = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage(stdout);
            return 0;
        } else if (strcmp(argv[i], "--version") == 0) {
            printf("xisdesk %s\n", XISDESK_VERSION);
            return 0;
        } else if (strcmp(argv[i], "--dump-items") == 0) {
            dump_items = 1;
        } else if (strcmp(argv[i], "--desktop-dir") == 0 && i + 1 < argc) {
            snprintf(app.desktop_dir, sizeof(app.desktop_dir), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--icon-size") == 0 && i + 1 < argc) {
            app.icon_size = atoi(argv[++i]);
            if (app.icon_size < 16)
                app.icon_size = 16;
            if (app.icon_size > 128)
                app.icon_size = 128;
        } else {
            fprintf(stderr, "xisdesk: unknown option %s\n", argv[i]);
            usage(stderr);
            return 1;
        }
    }

    load_items(&app);
    if (dump_items) {
        for (int i = 0; i < app.n_items; i++)
            printf("%s\t%s\t%s\n", app.items[i].label, app.items[i].icon, app.items[i].path);
        return 0;
    }

    /* One instance per session, flock'd like xisback's lock. A second
     * invocation has nothing useful to say to the first (no protocol
     * in 0.0.1), so it just reports and exits. */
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
    char cm_name[64];
    snprintf(cm_name, sizeof(cm_name), "_NET_WM_CM_S%d", app.screen);
    app.atom_cm = XInternAtom(app.dpy, cm_name, False);
    app.atom_workarea = XInternAtom(app.dpy, "_NET_WORKAREA", False);

    int rr_error_base = 0;
    if (XRRQueryExtension(app.dpy, &app.rr_event_base, &rr_error_base))
        XRRSelectInput(app.dpy, app.root, RRScreenChangeNotifyMask);
    int xfixes_error_base = 0;
    if (XFixesQueryExtension(app.dpy, &app.xfixes_event_base, &xfixes_error_base))
        XFixesSelectSelectionInput(app.dpy, app.root, app.atom_cm,
                                   XFixesSetSelectionOwnerNotifyMask |
                                       XFixesSelectionWindowDestroyNotifyMask |
                                       XFixesSelectionClientCloseNotifyMask);
    XSelectInput(app.dpy, app.root, PropertyChangeMask);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGCHLD, SIG_IGN);

    watch_desktop_dir(&app);
    rebuild_window(&app);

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
        if (app.reload_due_ms && now >= app.reload_due_ms) {
            app.reload_due_ms = 0;
            load_items(&app);
            compute_layout(&app);
            redraw(&app);
            continue;
        }
        xis_launchfx_tick(now);

        int timeout_ms = -1;
        uint64_t wake = xis_launchfx_next_wake_ms();
        if (wake) {
            timeout_ms = wake > now ? (int)(wake - now) : 0;
            if (timeout_ms > 33)
                timeout_ms = 33;
        }
        if (app.reload_due_ms) {
            int t = app.reload_due_ms > now ? (int)(app.reload_due_ms - now) : 0;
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
            while (read(app.inotify_fd, buf, sizeof(buf)) > 0) {
            }
            /* Debounce: copying ten files in is one reload, not ten. */
            app.reload_due_ms = now_ms() + 100;
        }
    }

    destroy_window(&app);
    if (app.inotify_fd >= 0)
        close(app.inotify_fd);
    XCloseDisplay(app.dpy);
    close(lockfd);
    return 0;
}
