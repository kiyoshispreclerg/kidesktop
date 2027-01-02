/*
 * xisserve - GTK2 application launcher (kickoff/krunner-style), companion
 * to xispanel's `xisserve` widget (see ../xispanel/widgets/xisserve.c --
 * already implemented and shipping; `launcher` stays the simple
 * pin-a-shortcut widget, no search/no .desktop parsing).
 *
 * v1 scope: parse the argv contract PROTOCOL.md documents, enforce a
 * flock'd singleton (same pattern xisback/xisguard already use) that
 * relays a second invocation's argv to the running instance over a
 * control socket as a reposition+retheme+toggle-visibility, scan
 * .desktop files across $XDG_DATA_DIRS + ~/.local/share/applications
 * into a filterable list, and launch whichever entry is clicked (or
 * Enter-activated) via the same "shell out through sh -c, don't wait"
 * pattern xispanel's own run_detached() uses. No icon rendering yet, no
 * in-app action search (HUD) -- see README.md's "Planned scope".
 *
 * Positioning: the window is a real WM-managed toplevel (undecorated via
 * gtk_window_set_decorated(FALSE), skip-taskbar/skip-pager so it plays no
 * part in a panel's tasklist) rather than an override-redirect popup --
 * see reposition_window()'s comment for how its on-screen position still
 * ends up exactly where PROTOCOL.md's anchor/edge/output flags say despite
 * that. Being a managed window is also what lets kiwm (or any EWMH WM)
 * resize/move it like any other client: edge grips and mod_key+drag, with
 * no code of xisserve's own involved in that part.
 */
#include <gtk/gtk.h>
#include <gdk/gdkkeysyms.h>
#include <gdk/gdkx.h>
#include <X11/Xatom.h>
#include <X11/extensions/Xrandr.h>

#include "xisserve.h"
#include "../shared/xis_launchfx_gtk.h"
#include "pages/pulse.h"

#include "../shared/xis_spawn.h"
#include "../shared/xis_namespace.h" /* xis_ns_strerror() */
#include "../shared/xis_desktop_actions.h"

#include <sys/file.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>

#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <malloc.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#include "../shared/xis_direction.h"
#include "../shared/xis_safefile.h"

#define XISSERVE_VERSION "0.2.43"

#define WIN_WIDTH 520
#define WIN_HEIGHT 460
#define CAT_PANE_WIDTH 140

/* Results list (right pane): VCOL_ICON+VCOL_MARKUP render one row
 * (icon, then name+subtitle -- small category/plugin label under the
 * name), VCOL_ENTRY is the backing ResultEntry* -- used to launch on
 * click/Enter and to resolve "Adicionar/Remover Favorito" on
 * right-click. ResultEntry itself is defined in xisserve.h -- plugins
 * build it directly. */
enum { VCOL_ICON = 0, VCOL_MARKUP, VCOL_ENTRY, VCOL_GRIDMARKUP, N_VCOLS }; /* GRIDMARKUP: name only, no subtitle */

/* Category list (left pane): "favorites" and "all" are synthetic,
 * xisserve-only categories (see build_category_store()); everything
 * else is a bucketed freedesktop Categories= key from kCategoryDefs. */
enum { CCOL_KEY = 0, CCOL_LABEL, N_CCOLS };

/* LaunchArgs::page when no mode flag was passed -- the default search/
 * list view, which isn't a page in g_pages (it's the launcher's own
 * widgets, not a swappable root). */
#define PAGE_LAUNCHER (-1)

/* Every page PROTOCOL.md's mode flags can select. Adding one is one row
 * here plus its own pages/<name>.c -- see xisserve.h's "pages" section.
 * The calendar now has a left text panel alongside the GtkCalendar
 * itself (date/time, other zones, the selected day's events -- see
 * pages/calendar.c), so unlike the other three it needs a forced
 * minimum width to keep that panel from being squeezed to nothing; the
 * audio mixer's own min size is for the same reason (its rows only
 * make sense at a usable slider width). */
static const XisservePage kBuiltinPages[] = {
    {"calendar", N_("Calend\xc3\xa1rio"), 460, 360, page_calendar_build, page_calendar_on_show, page_calendar_on_hide},
    {"audio", N_("\xc3\x81udio"), 380, 480, page_audio_build, page_audio_on_show, page_audio_on_hide},
    {"energy", N_("Energia"), 380, 480, page_energy_build, page_energy_on_show, page_energy_on_hide},
    {"notifications", N_("Notifica\xc3\xa7\xc3\xb5""es"), 380, 480, page_notifications_build,
     page_notifications_on_show, page_notifications_on_hide},
    {"network", N_("Rede"), 380, 480, page_network_build, page_network_on_show, page_network_on_hide},
    {"storage", N_("Armazenamento"), 380, 480, page_storage_build, page_storage_on_show, page_storage_on_hide},
    {"clipboard", N_("\xc3\x81rea de transfer\xc3\xaancia"), 420, 480, page_clipboard_build, page_clipboard_on_show,
     page_clipboard_on_hide},
    {"xisguard", N_("XisGuard"), 420, 480, page_xisguard_build, page_xisguard_on_show, page_xisguard_on_hide},
};
#define N_BUILTIN_PAGES ((int)(sizeof(kBuiltinPages) / sizeof(kBuiltinPages[0])))

/* Upper bound on built-in pages plus installed page modules together. */
#define MAX_PAGES 64

/* Every page a mode flag can select: kBuiltinPages first, then the page
 * modules scan_page_modules() found. A module's row holds only its flag
 * (and the flag as a stand-in title) until load_page_module() fills in
 * the rest on its first open -- see xisserve_page.h. */
static XisservePage g_pages[MAX_PAGES];
static char *g_page_module[MAX_PAGES];      /* the module's .so path; NULL for a built-in */
static const char *g_page_domain[MAX_PAGES]; /* a module's gettext domain for its title */
static int g_n_pages;

/* NULL until a page is actually requested for the first time -- see
 * ensure_page_built() and build_ui()'s comment on why pages are no
 * longer built eagerly. */
static GtkWidget *g_page_roots[MAX_PAGES];
static GtkWidget *g_main_vbox; /* what ensure_page_built() packs a freshly-built root into */

/* Which page's on_hide() still owes a call -- a page is "left" both by
 * hiding the window and by a later invocation switching to a different
 * page, and only the page itself knows what that should stop (the audio
 * mixer's poll timer, say). Tracked separately from g_args.page because
 * g_args is overwritten by the new invocation's argv before the outgoing
 * page has been told anything. */
static int g_shown_page = PAGE_LAUNCHER;

/* The size apply_view_mode() actually asked the WM for -- what
 * reposition_window() must anchor against, since re-querying
 * gtk_widget_size_request() there (the widget's natural/floor
 * requisition) undercounts whenever a saved size (get_saved_size()) grew
 * the window past it: an edge anchored off that smaller number leaves the
 * *real*, larger window hanging off whichever side it grew towards once
 * the WM actually applies the resize (asynchronous now that the window is
 * WM-managed, unlike the old override-redirect popup where the resize
 * used to be visible immediately). */
static int g_applied_w = WIN_WIDTH, g_applied_h = WIN_HEIGHT;

/* When show_launcher() last positioned the window -- see
 * on_window_configure(). */
static gint64 g_shown_at_us;

typedef struct {
    int anchor_x, anchor_y, anchor_w, anchor_h;
    char edge[8];
    int output_x, output_y, output_w, output_h;
    char bg[10];
    char fg[10];
    char font[128];
    int font_size;
    /* Theme text look, same keys/grammar as kiwm's titlebar and
     * xispanel's text (font_weight=/title_shadow=/title_outline= in
     * the theme's colors file), passed by xispanel so the popup's
     * header matches the panel's. font_weight is a PangoWeight
     * (400 = normal); shadow/outline are "#RRGGBBAA" or "none"/""
     * for no effect -- the defaults when an older caller (or a manual
     * invocation) doesn't pass them. */
    int font_weight;
    /* --power-buttons=icons|text: how the launcher footer's
     * power/session buttons look. "" = not specified by this
     * invocation (a page widget, an older caller, a manual run):
     * the daemon keeps its current mode, icons on a fresh one. */
    char power_buttons[8];
    char title_shadow[10];
    double title_shadow_dx, title_shadow_dy;
    char title_outline[10];
    double title_outline_width;
    int page; /* index into g_pages, or PAGE_LAUNCHER for the default view -- see PROTOCOL.md's mode flags */

    /* --menu: not a page and not the launcher at all, but a one-shot
     * application-menu popup for one window (see appmenu.c). Handled in
     * main() before the singleton lock, since it neither is nor should
     * disturb the running launcher instance. `menu_window` of 0 means
     * the active window. */
    int menu_mode;
    unsigned long menu_window;
    int menu_x, menu_y;

    /* --applications: not a page either, a one-shot cascading menu of
     * every installed app (see applications.c). Meant as an xisback
     * click-action command; x/y default to XISBACK_CLICK_X/
     * XISBACK_CLICK_Y (the click position xisback's run_action() sets on
     * its child) when not given explicitly, so the same command works
     * bound to any click with no per-binding argument wiring. */
    int apps_mode;
    int apps_x, apps_y;

    /* --keyboard: not a page either, an on-screen QWERTY keyboard docked
     * to the bottom of output_x/y/w/h (see keyboard.c). No coordinates
     * of its own -- it just reads the output_* fields every invocation
     * already carries. */
    int keyboard_mode;

    /* --session: not a page either, a one-shot "what do you want to do
     * with this session" picker (see session.c). Takes no arguments of
     * its own -- it centers itself on the current monitor the same way
     * --keyboard docks on it. */
    int session_mode;

    /* --clipboard's paste target: --for-window=<id>, or the window that
     * was active when xisserve was invoked (filled in by main() before the
     * popup can take focus). `target_filter` (--for-active/--for-window)
     * makes the page open filtered to that window's app instead of
     * showing the whole history. */
    unsigned long target_window;
    int target_filter;
    /* --filter=: the page's starting filter ("all", "app", "window",
     * "doc", or "auto": the most specific one that has items); "" = app
     * when target_filter is set, all otherwise. */
    char target_scope[8];
    /* Any --output-* flag given. Without one (a WM button passing only
     * where it was clicked), --clipboard derives the output from the
     * anchor point instead of trusting the 1920x1080 default. */
    int output_given;
} LaunchArgs;

static LaunchArgs g_args;
static GtkWidget *g_window;
static GtkWidget *g_entry;
static GtkWidget *g_cat_treeview;
static GtkWidget *g_cat_scroll;
static GtkWidget *g_treeview;
static GtkWidget *g_result_list_scroll; /* wraps g_treeview */
static GtkWidget *g_iconview;
static GtkWidget *g_result_grid_scroll; /* wraps g_iconview */
static GtkWidget *g_grid_toggle_btn;
static GtkWidget *g_edit_btn; /* opens kiconf on the "Menu de programas" tab */
/* "LAUNCHER\tgrid_columns" in xisserve.conf -- reloaded (along with
 * everything else load_config() owns) on every show_launcher(), so an
 * edit takes effect on next open without restarting the daemon. The
 * toggle button's last choice is remembered in xisserve-state.conf (see
 * on_grid_toggle()); "LAUNCHER\tgrid" is only the default before the
 * first click ever. */
static gboolean g_grid_mode;
static int g_grid_columns = 4;
static GtkWidget *g_content_box;  /* cat_scroll + results scroll; launcher view only */
static GtkWidget *g_footer_sep;
static GtkWidget *g_footer;       /* power-action buttons; launcher view only */
static GList *g_footer_icons;     /* Cairo icons inside them (icons mode) */
static gboolean g_power_buttons_text; /* footer mode: FALSE = icons (default), TRUE = text labels */
static void apply_power_buttons(void); /* defined with the footer builder, below */
/* Header strip, packed above everything and never hidden by
 * apply_view_mode() -- it's the one row shared by every view, so the pin
 * toggle in it needs no per-page duplicate. */
static GtkWidget *g_header;
static GtkWidget *g_header_title; /* left of g_pin_btn -- see update_header_title() */
static GtkWidget *g_header_action; /* page's own header widget, left of the buttons */
static GtkWidget *g_pin_btn;
static GtkWidget *g_pin_icon; /* Cairo pushpin inside g_pin_btn; no text label */
/* "Pinned": stay open until explicitly closed instead of vanishing on
 * the first click elsewhere -- see on_pin_toggled()/set_pin_window_mode(). */
static gboolean g_pinned;
static GtkListStore *g_cat_store;
static GtkListStore *g_view_store;
static GPtrArray *g_apps;           /* ResultEntry*, persistent scanned apps, owned */
static GArray *g_last_scan_dirs;    /* ScanDirState snapshot the current g_apps was built from, owned */
static GPtrArray *g_plugin_results; /* ResultEntry*, rebuilt every search, owned */
/* Icons still missing from the rows currently in g_view_store (owned).
 * It borrows both the rows and the ResultEntry* behind them, so it is
 * cancelled before either can go away: rebuild_results() (clears the
 * store, frees the plugin results), rescan_apps() (frees g_apps) and
 * hide_launcher() (nobody's looking any more). */
static XisserveIconJob *g_row_icon_job;
static GHashTable *g_favorites;     /* set of .desktop basenames (key owned, value unused) */
/* The same basenames in the user's chosen order (borrowed from
 * g_favorites' keys) -- xisserve-favorites.conf's line order, which is
 * also the order "Favoritos" lists them in. See move_favorite(). */
static GPtrArray *g_favorites_order;
static char g_selected_category[32] = "favorites";
static GtkTreePath *g_hovered_cat_path;
static GtkTreePath *g_hovered_result_path;
static pid_t g_watch_pid;

/* ---- argv / JSON plumbing -------------------------------------------- */

enum {
    OPT_ANCHOR_X = 1000, OPT_ANCHOR_Y, OPT_ANCHOR_W, OPT_ANCHOR_H,
    OPT_EDGE, OPT_OUTPUT_X, OPT_OUTPUT_Y, OPT_OUTPUT_W, OPT_OUTPUT_H,
    OPT_BG, OPT_FG, OPT_FONT, OPT_FONT_SIZE, OPT_FONT_WEIGHT,
    OPT_TITLE_SHADOW, OPT_TITLE_SHADOW_OFFSET, OPT_TITLE_OUTLINE, OPT_TITLE_OUTLINE_WIDTH,
    OPT_POWER_BUTTONS,
    OPT_MENU, OPT_MENU_WINDOW, OPT_MENU_X, OPT_MENU_Y,
    OPT_APPS, OPT_APPS_X, OPT_APPS_Y,
    OPT_KEYBOARD,
    OPT_SESSION,
    OPT_FOR_ACTIVE,
    OPT_FOR_WINDOW,
    OPT_FILTER,
    /* Page mode flags occupy OPT_PAGE_BASE + <index into g_pages>, so
     * g_pages stays the single place a page's flag name is written. */
    OPT_PAGE_BASE = 2000,
};

static const struct option kFixedOpts[] = {
    {"anchor-x", required_argument, 0, OPT_ANCHOR_X},
    {"anchor-y", required_argument, 0, OPT_ANCHOR_Y},
    {"anchor-w", required_argument, 0, OPT_ANCHOR_W},
    {"anchor-h", required_argument, 0, OPT_ANCHOR_H},
    {"edge", required_argument, 0, OPT_EDGE},
    {"output-x", required_argument, 0, OPT_OUTPUT_X},
    {"output-y", required_argument, 0, OPT_OUTPUT_Y},
    {"output-w", required_argument, 0, OPT_OUTPUT_W},
    {"output-h", required_argument, 0, OPT_OUTPUT_H},
    {"bg", required_argument, 0, OPT_BG},
    {"fg", required_argument, 0, OPT_FG},
    {"font", required_argument, 0, OPT_FONT},
    {"font-size", required_argument, 0, OPT_FONT_SIZE},
    {"font-weight", required_argument, 0, OPT_FONT_WEIGHT},
    {"title-shadow", required_argument, 0, OPT_TITLE_SHADOW},
    {"title-shadow-offset", required_argument, 0, OPT_TITLE_SHADOW_OFFSET},
    {"title-outline", required_argument, 0, OPT_TITLE_OUTLINE},
    {"title-outline-width", required_argument, 0, OPT_TITLE_OUTLINE_WIDTH},
    {"power-buttons", required_argument, 0, OPT_POWER_BUTTONS},
    /* --menu takes its window/x/y either as these flags or as three
     * positional arguments after it, so a caller can write the short
     * form a WM's own config is comfortable with -- kiwm's documented
     * example is `xisserve --menu %w %x %y`. */
    {"menu", no_argument, 0, OPT_MENU},
    {"window", required_argument, 0, OPT_MENU_WINDOW},
    {"menu-x", required_argument, 0, OPT_MENU_X},
    {"menu-y", required_argument, 0, OPT_MENU_Y},
    /* --applications takes its x/y the same way --menu takes its
     * window/x/y: either these flags or positional arguments after it. */
    {"applications", no_argument, 0, OPT_APPS},
    {"apps-x", required_argument, 0, OPT_APPS_X},
    {"apps-y", required_argument, 0, OPT_APPS_Y},
    /* --keyboard takes no arguments of its own -- it's docked using the
     * same --output-x/-y/-w/-h flags every invocation already accepts,
     * see keyboard.c. */
    {"keyboard", no_argument, 0, OPT_KEYBOARD},
    /* --session takes no arguments of its own either -- see session.c. */
    {"session", no_argument, 0, OPT_SESSION},
    /* --clipboard's target window, see LaunchArgs::target_window. */
    {"for-active", no_argument, 0, OPT_FOR_ACTIVE},
    {"for-window", required_argument, 0, OPT_FOR_WINDOW},
    {"filter", required_argument, 0, OPT_FILTER},
};
#define N_FIXED_OPTS ((int)(sizeof(kFixedOpts) / sizeof(kFixedOpts[0])))

/* ---- page modules ------------------------------------------------------ */

#ifndef XISSERVE_PAGEDIR
#define XISSERVE_PAGEDIR "/usr/local/lib/xisserve/pages"
#endif

/* A module's flag is its file name, so it has to be a usable long option
 * that fits LaunchArgs' JSON "page" field and isn't already a flag. */
static gboolean page_flag_usable(const char *flag)
{
    static const char *const kRawFlags[] = {"question", "ring", "watch-pid", "version", "help"};
    size_t n = strlen(flag);
    if (n == 0 || n > 31 || flag[0] == '-') return FALSE;
    for (size_t i = 0; i < n; i++)
        if (!((flag[i] >= 'a' && flag[i] <= 'z') || (flag[i] >= '0' && flag[i] <= '9') || flag[i] == '-'))
            return FALSE;
    for (int i = 0; i < N_FIXED_OPTS; i++)
        if (strcmp(kFixedOpts[i].name, flag) == 0) return FALSE;
    for (size_t i = 0; i < G_N_ELEMENTS(kRawFlags); i++)
        if (strcmp(kRawFlags[i], flag) == 0) return FALSE;
    for (int i = 0; i < g_n_pages; i++)
        if (strcmp(g_pages[i].flag, flag) == 0) return FALSE;
    return TRUE;
}

/* Lists `<flag>.so` in each module directory -- without opening any of
 * them -- and appends the ones not seen yet. Directories in priority
 * order: $XISSERVE_PAGE_PATH (colon-separated, for testing a module out
 * of its build tree), ~/.local/lib/xisserve/pages, XISSERVE_PAGEDIR; the
 * first one to provide a flag wins, and a built-in page always beats a
 * module of the same name. Run again when a running daemon is asked for
 * a flag it doesn't know, so installing a module needs no restart. */
static void scan_page_modules(void)
{
    GPtrArray *dirs = g_ptr_array_new_with_free_func(g_free);
    const char *env = g_getenv("XISSERVE_PAGE_PATH");
    if (env && *env) {
        char **parts = g_strsplit(env, ":", -1);
        for (char **d = parts; *d; d++)
            if (**d) g_ptr_array_add(dirs, g_strdup(*d));
        g_strfreev(parts);
    }
    g_ptr_array_add(dirs, g_build_filename(g_get_home_dir(), ".local", "lib", "xisserve", "pages", NULL));
    g_ptr_array_add(dirs, g_strdup(XISSERVE_PAGEDIR));

    for (guint d = 0; d < dirs->len; d++) {
        const char *dir = g_ptr_array_index(dirs, d);
        GDir *gd = g_dir_open(dir, 0, NULL);
        if (!gd) continue;
        const char *name;
        while ((name = g_dir_read_name(gd)) && g_n_pages < MAX_PAGES) {
            if (!g_str_has_suffix(name, ".so")) continue;
            char *flag = g_strndup(name, strlen(name) - 3);
            if (!page_flag_usable(flag)) {
                g_free(flag);
                continue;
            }
            int i = g_n_pages++;
            g_pages[i].flag = flag;
            g_pages[i].title = flag;
            g_page_module[i] = g_build_filename(dir, name, NULL);
        }
        g_dir_close(gd);
    }
    g_ptr_array_free(dirs, TRUE);
}

static void init_pages(void)
{
    memcpy(g_pages, kBuiltinPages, sizeof(kBuiltinPages));
    g_n_pages = N_BUILTIN_PAGES;
    scan_page_modules();
}

/* The flag's index in g_pages, rescanning the module directories once
 * when it isn't there; PAGE_LAUNCHER if it still isn't. */
static int find_page(const char *flag, gboolean rescan)
{
    for (int i = 0; i < g_n_pages; i++)
        if (strcmp(g_pages[i].flag, flag) == 0)
            return i;
    if (!rescan || !*flag) return PAGE_LAUNCHER;
    scan_page_modules();
    return find_page(flag, FALSE);
}

/* dlopen()s page `idx`'s module, fills in the rest of its g_pages row and
 * builds its root. The module is never unloaded: its widgets and
 * callbacks live as long as the daemon. On any failure the page becomes
 * a label saying why, so the popup still opens. */
static GtkWidget *load_page_module(int idx)
{
    const char *path = g_page_module[idx];
    char *err = NULL;
    void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    const XisservePageModule *mod = NULL;
    if (!h) {
        err = g_strdup(dlerror());
    } else {
        XisservePageEntryFn entry = (XisservePageEntryFn)dlsym(h, XISSERVE_PAGE_ENTRY);
        mod = entry ? entry() : NULL;
        if (!mod || mod->abi != XISSERVE_PAGE_ABI || !mod->build) {
            err = g_strdup_printf(_("interface incompat\xc3\xadvel (esperado ABI %d)"), XISSERVE_PAGE_ABI);
            dlclose(h);
            mod = NULL;
        }
    }
    if (!mod) {
        fprintf(stderr, "xisserve: page module %s not loaded: %s\n", path, err);
        char *text = g_strdup_printf(_("N\xc3\xa3o foi poss\xc3\xadvel carregar esta p\xc3\xa1gina.\n\n%s"), err);
        GtkWidget *label = gtk_label_new(text);
        gtk_label_set_line_wrap(GTK_LABEL(label), TRUE);
        gtk_misc_set_padding(GTK_MISC(label), 16, 16);
        gtk_widget_set_size_request(label, 360, -1);
        double r, g, b, a;
        xisserve_get_fg_rgba(&r, &g, &b, &a);
        GdkColor fg = {0, (guint16)(r * 65535), (guint16)(g * 65535), (guint16)(b * 65535)};
        gtk_widget_modify_fg(label, GTK_STATE_NORMAL, &fg);
        g_free(text);
        g_free(err);
        return label;
    }
    XisservePage *p = &g_pages[idx];
    if (mod->title) p->title = mod->title;
    g_page_domain[idx] = mod->gettext_domain;
    p->min_width = mod->min_width;
    p->min_height = mod->min_height;
    p->on_show = mod->on_show;
    p->on_hide = mod->on_hide;
    p->build = mod->build;
    return p->build();
}

/* The header/accessible title of page `idx`, in the catalog it belongs to. */
static const char *page_title(int idx)
{
    if (!g_page_module[idx]) return _(g_pages[idx].title);
    return g_page_domain[idx] ? dgettext(g_page_domain[idx], g_pages[idx].title) : g_pages[idx].title;
}

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s --anchor-x=<px> --anchor-y=<px> --anchor-w=<px> --anchor-h=<px> "
            "--edge=top|bottom|left|right --output-x=<px> --output-y=<px> --output-w=<px> "
            "--output-h=<px> --bg=#RRGGBBAA --fg=#RRGGBBAA --font=<family> --font-size=<px> "
            "[--font-weight=<100-1000>] [--title-shadow=#RRGGBBAA|none] "
            "[--title-shadow-offset=<dx,dy>] [--title-outline=#RRGGBBAA|none] "
            "[--title-outline-width=<px>] [--power-buttons=icons|text] "
            "[--watch-pid=<pid>]",
            argv0);
    for (int i = 0; i < g_n_pages; i++) {
        fprintf(stderr, " [--%s]", g_pages[i].flag);
    }
    fprintf(stderr, "\n       %s --menu [<window> <x> <y>] "
                    "[--window=<id>] [--menu-x=<px>] [--menu-y=<px>]\n", argv0);
    fprintf(stderr, "       %s --applications [<x> <y>] "
                    "[--apps-x=<px>] [--apps-y=<px>]\n", argv0);
    fprintf(stderr, "       %s --keyboard [--output-x=<px> --output-y=<px> "
                    "--output-w=<px> --output-h=<px>]\n", argv0);
    fprintf(stderr, "       %s --clipboard [--for-active | --for-window=<id>] "
                    "[--filter=auto|all|app|window|doc]\n", argv0);
    fprintf(stderr, "       %s --session\n", argv0);
    fprintf(stderr, "       %s --question --text=<pergunta> --button=<rotulo>:<valor> "
                    "[--button=<rotulo>:<valor> ...]\n", argv0);
    fprintf(stderr, "       %s --version\n", argv0);
}

static int parse_argv(int argc, char **argv, LaunchArgs *a)
{
    memset(a, 0, sizeof(*a));
    snprintf(a->edge, sizeof(a->edge), "top");
    snprintf(a->bg, sizeof(a->bg), "#282828ff");
    snprintf(a->fg, sizeof(a->fg), "#ffffffff");
    snprintf(a->font, sizeof(a->font), "sans-serif");
    a->font_size = 12;
    a->font_weight = 400;
    a->title_shadow_dx = a->title_shadow_dy = 1.0;
    a->title_outline_width = 1.0;
    a->output_w = 1920;
    a->output_h = 1080;
    a->page = PAGE_LAUNCHER;

    /* kFixedOpts plus one no_argument entry per page, plus getopt's
     * terminator -- assembled here rather than written out statically so
     * a new g_pages row needs no second edit. */
    struct option opts[N_FIXED_OPTS + MAX_PAGES + 1];
    memcpy(opts, kFixedOpts, sizeof(kFixedOpts));
    for (int i = 0; i < g_n_pages; i++) {
        struct option *o = &opts[N_FIXED_OPTS + i];
        o->name = g_pages[i].flag;
        o->has_arg = no_argument;
        o->flag = NULL;
        o->val = OPT_PAGE_BASE + i;
    }
    memset(&opts[N_FIXED_OPTS + g_n_pages], 0, sizeof(struct option));

    int c;
    optind = 1;
    /* PROTOCOL.md: "An xisserve that doesn't know a flag must ignore it
     * and open normally rather than fail to start -- the widget side
     * ships before the page does, every time." So an unrecognized
     * option is skipped rather than fatal, and opterr=0 keeps getopt
     * from printing its own complaint about it. This is live today:
     * xispanel's notif widget already passes --notifications, which has
     * no page here yet. */
    opterr = 0;
    while ((c = getopt_long(argc, argv, "", opts, NULL)) != -1) {
        if (c >= OPT_PAGE_BASE && c < OPT_PAGE_BASE + g_n_pages) {
            a->page = c - OPT_PAGE_BASE;
            continue;
        }
        switch (c) {
        case OPT_ANCHOR_X: a->anchor_x = atoi(optarg); break;
        case OPT_ANCHOR_Y: a->anchor_y = atoi(optarg); break;
        case OPT_ANCHOR_W: a->anchor_w = atoi(optarg); break;
        case OPT_ANCHOR_H: a->anchor_h = atoi(optarg); break;
        case OPT_EDGE: snprintf(a->edge, sizeof(a->edge), "%s", optarg); break;
        case OPT_OUTPUT_X: a->output_x = atoi(optarg); a->output_given = 1; break;
        case OPT_OUTPUT_Y: a->output_y = atoi(optarg); a->output_given = 1; break;
        case OPT_OUTPUT_W: a->output_w = atoi(optarg); a->output_given = 1; break;
        case OPT_OUTPUT_H: a->output_h = atoi(optarg); a->output_given = 1; break;
        case OPT_BG: snprintf(a->bg, sizeof(a->bg), "%s", optarg); break;
        case OPT_FG: snprintf(a->fg, sizeof(a->fg), "%s", optarg); break;
        case OPT_FONT: snprintf(a->font, sizeof(a->font), "%s", optarg); break;
        case OPT_FONT_SIZE: a->font_size = atoi(optarg); break;
        case OPT_FONT_WEIGHT: a->font_weight = atoi(optarg); break;
        case OPT_TITLE_SHADOW: snprintf(a->title_shadow, sizeof(a->title_shadow), "%s", optarg); break;
        case OPT_TITLE_SHADOW_OFFSET:
            /* "dx,dy" on the wire (the theme file's "dx dy" would need
             * shell quoting); a lone number applies to both axes. */
            a->title_shadow_dx = a->title_shadow_dy = strtod(optarg, NULL);
            { const char *comma = strchr(optarg, ',');
              if (comma) a->title_shadow_dy = strtod(comma + 1, NULL); }
            break;
        case OPT_TITLE_OUTLINE: snprintf(a->title_outline, sizeof(a->title_outline), "%s", optarg); break;
        case OPT_TITLE_OUTLINE_WIDTH: a->title_outline_width = strtod(optarg, NULL); break;
        case OPT_POWER_BUTTONS: snprintf(a->power_buttons, sizeof(a->power_buttons), "%s", optarg); break;
        case OPT_MENU: a->menu_mode = 1; break;
        /* strtoul base 0: a window id is as likely to be written the way
         * xprop prints it (0x3800004) as the decimal kiwm substitutes. */
        case OPT_MENU_WINDOW: a->menu_window = strtoul(optarg, NULL, 0); break;
        case OPT_MENU_X: a->menu_x = atoi(optarg); break;
        case OPT_MENU_Y: a->menu_y = atoi(optarg); break;
        case OPT_APPS: a->apps_mode = 1; break;
        case OPT_APPS_X: a->apps_x = atoi(optarg); break;
        case OPT_APPS_Y: a->apps_y = atoi(optarg); break;
        case OPT_KEYBOARD: a->keyboard_mode = 1; break;
        case OPT_SESSION: a->session_mode = 1; break;
        case OPT_FOR_ACTIVE: a->target_filter = 1; break;
        case OPT_FOR_WINDOW: a->target_window = strtoul(optarg, NULL, 0); a->target_filter = 1; break;
        case OPT_FILTER: snprintf(a->target_scope, sizeof(a->target_scope), "%s", optarg); break;
        default: break; /* unknown flag -- ignored on purpose, see above */
        }
    }

    /* Positional form: `--menu <window> <x> <y>`. Only read in menu mode,
     * and only for the values no flag already gave, so the two spellings
     * can be mixed without either overriding the other by accident. */
    if (a->menu_mode) {
        int pos = 0;
        for (int i = optind; i < argc && pos < 3; i++) {
            const char *v = argv[i];
            if (pos == 0 && !a->menu_window) a->menu_window = strtoul(v, NULL, 0);
            else if (pos == 1 && !a->menu_x)  a->menu_x = atoi(v);
            else if (pos == 2 && !a->menu_y)  a->menu_y = atoi(v);
            pos++;
        }
    }

    /* Positional form: `--applications <x> <y>`, same spelling
     * convention as --menu above. Falls back to XISBACK_CLICK_X/
     * XISBACK_CLICK_Y (see xisback.c's run_action()) when neither a flag
     * nor a positional argument gave a value, so `xisback --on-right-
     * click 'xisserve --applications'` needs no argument wiring at all. */
    if (a->apps_mode) {
        int pos = 0;
        for (int i = optind; i < argc && pos < 2; i++) {
            const char *v = argv[i];
            if (pos == 0 && !a->apps_x) a->apps_x = atoi(v);
            else if (pos == 1 && !a->apps_y) a->apps_y = atoi(v);
            pos++;
        }
        if (!a->apps_x) {
            const char *env_x = getenv("XISBACK_CLICK_X");
            if (env_x && *env_x) a->apps_x = atoi(env_x);
        }
        if (!a->apps_y) {
            const char *env_y = getenv("XISBACK_CLICK_Y");
            if (env_y && *env_y) a->apps_y = atoi(env_y);
        }
    }
    return 0;
}

/* Same hand-rolled flat-JSON helpers xisguard.c's control socket uses
 * (json_escape_str/json_get_str/json_get_int) -- duplicated here rather
 * than shared since xisserve is its own binary with no common library. */
static void json_escape_str(char *dst, size_t dst_sz, const char *src)
{
    size_t j = 0;
    for (size_t i = 0; src[i] && j + 1 < dst_sz; i++) {
        if (src[i] == '"' || src[i] == '\\') {
            if (j + 2 >= dst_sz) break;
            dst[j++] = '\\';
            dst[j++] = src[i];
        } else if ((unsigned char)src[i] >= 0x20) {
            dst[j++] = src[i];
        }
    }
    dst[j] = '\0';
}

static int json_get_str(const char *msg, const char *key, char *dst, size_t dst_sz)
{
    dst[0] = '\0';
    char needle[64];
    snprintf(needle, sizeof(needle), "\"%s\":", key);
    const char *p = strstr(msg, needle);
    if (!p) return 0;
    p += strlen(needle);
    while (*p == ' ') p++;
    if (*p != '"') return 0;
    p++;
    const char *end = strchr(p, '"');
    if (!end) return 0;
    size_t len = (size_t)(end - p);
    if (len >= dst_sz) len = dst_sz - 1;
    strncpy(dst, p, len);
    dst[len] = '\0';
    return 1;
}

static int json_get_int(const char *msg, const char *key, int *out)
{
    char needle[64];
    snprintf(needle, sizeof(needle), "\"%s\":", key);
    const char *p = strstr(msg, needle);
    if (!p) return 0;
    p += strlen(needle);
    while (*p == ' ') p++;
    return sscanf(p, "%d", out) == 1;
}

static int json_get_double(const char *msg, const char *key, double *out)
{
    char needle[64];
    snprintf(needle, sizeof(needle), "\"%s\":", key);
    const char *p = strstr(msg, needle);
    if (!p) return 0;
    p += strlen(needle);
    while (*p == ' ') p++;
    return sscanf(p, "%lf", out) == 1;
}

static int parse_json_args(const char *msg, LaunchArgs *a)
{
    memset(a, 0, sizeof(*a));
    int ok = 1;
    ok &= json_get_int(msg, "anchor_x", &a->anchor_x);
    ok &= json_get_int(msg, "anchor_y", &a->anchor_y);
    ok &= json_get_int(msg, "anchor_w", &a->anchor_w);
    ok &= json_get_int(msg, "anchor_h", &a->anchor_h);
    ok &= json_get_str(msg, "edge", a->edge, sizeof(a->edge));
    ok &= json_get_int(msg, "output_x", &a->output_x);
    ok &= json_get_int(msg, "output_y", &a->output_y);
    ok &= json_get_int(msg, "output_w", &a->output_w);
    ok &= json_get_int(msg, "output_h", &a->output_h);
    ok &= json_get_str(msg, "bg", a->bg, sizeof(a->bg));
    ok &= json_get_str(msg, "fg", a->fg, sizeof(a->fg));
    json_get_str(msg, "font", a->font, sizeof(a->font));
    json_get_int(msg, "font_size", &a->font_size);
    /* Optional theme text look: absent (older caller) keeps the plain
     * defaults parse_argv() would have set. */
    a->font_weight = 400;
    a->title_shadow_dx = a->title_shadow_dy = 1.0;
    a->title_outline_width = 1.0;
    json_get_int(msg, "font_weight", &a->font_weight);
    json_get_str(msg, "title_shadow", a->title_shadow, sizeof(a->title_shadow));
    json_get_double(msg, "title_shadow_dx", &a->title_shadow_dx);
    json_get_double(msg, "title_shadow_dy", &a->title_shadow_dy);
    json_get_str(msg, "title_outline", a->title_outline, sizeof(a->title_outline));
    json_get_double(msg, "title_outline_width", &a->title_outline_width);
    /* Optional: absent/"" (page widget, older caller) keeps the
     * daemon's current footer mode. */
    json_get_str(msg, "power_buttons", a->power_buttons, sizeof(a->power_buttons));
    /* Carried by flag name rather than g_pages index: the wire format
     * stays readable in a socket dump, and an unknown name degrades to
     * the launcher view the same way an unknown argv flag does. */
    char page[32] = "";
    json_get_str(msg, "page", page, sizeof(page));
    /* A flag this daemon doesn't know may be a page module installed
     * after it started. */
    a->page = find_page(page, TRUE);
    /* Optional: only --clipboard invocations carry these (as a string,
     * since a window id doesn't fit json_get_int's int). */
    char target[32] = "";
    if (json_get_str(msg, "target_window", target, sizeof(target)))
        a->target_window = strtoul(target, NULL, 10);
    json_get_int(msg, "target_filter", &a->target_filter);
    json_get_str(msg, "target_scope", a->target_scope, sizeof(a->target_scope));
    return ok;
}

/* ---- singleton / control socket --------------------------------------- */

static int send_to_running(const char *sockpath, const LaunchArgs *a)
{
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        perror("xisserve: socket");
        return -1;
    }
    struct sockaddr_un addr;
    if (!xis_sun_path(&addr, sockpath)) {
        close(fd);
        return -1;
    }
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        perror("xisserve: connect");
        close(fd);
        return -1;
    }

    char font_esc[256];
    json_escape_str(font_esc, sizeof(font_esc), a->font);
    char msg[1024];
    int n = snprintf(msg, sizeof(msg),
                      "{\"anchor_x\":%d,\"anchor_y\":%d,\"anchor_w\":%d,\"anchor_h\":%d,\"edge\":\"%s\","
                      "\"output_x\":%d,\"output_y\":%d,\"output_w\":%d,\"output_h\":%d,"
                      "\"bg\":\"%s\",\"fg\":\"%s\",\"font\":\"%s\",\"font_size\":%d,"
                      "\"font_weight\":%d,\"title_shadow\":\"%s\",\"title_shadow_dx\":%.2f,"
                      "\"title_shadow_dy\":%.2f,\"title_outline\":\"%s\",\"title_outline_width\":%.2f,"
                      "\"power_buttons\":\"%s\",\"page\":\"%s\","
                      "\"target_window\":\"%lu\",\"target_filter\":%d,\"target_scope\":\"%s\"}\n",
                      a->anchor_x, a->anchor_y, a->anchor_w, a->anchor_h, a->edge, a->output_x, a->output_y,
                      a->output_w, a->output_h, a->bg, a->fg, font_esc, a->font_size,
                      a->font_weight, a->title_shadow, a->title_shadow_dx, a->title_shadow_dy,
                      a->title_outline, a->title_outline_width, a->power_buttons,
                      a->page >= 0 ? g_pages[a->page].flag : "", a->target_window, a->target_filter,
                      a->target_scope);
    if (n > 0) {
        ssize_t written = write(fd, msg, (size_t)n);
        (void)written;
    }
    close(fd);
    return 0;
}

static int open_listen_socket(const char *sockpath)
{
    unlink(sockpath);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        perror("xisserve: socket");
        return -1;
    }
    struct sockaddr_un addr;
    if (!xis_sun_path(&addr, sockpath)) {
        fprintf(stderr, "xisserve: socket path too long: %s\n", sockpath);
        close(fd);
        return -1;
    }
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        perror("xisserve: bind");
        close(fd);
        return -1;
    }
    if (listen(fd, 8) != 0) {
        perror("xisserve: listen");
        close(fd);
        return -1;
    }
    return fd;
}

/* ---- app launching ----------------------------------------------------- */

/* Launches `cmd` as an independent user application -- the double fork,
 * the `exec` that leaves no shell in the tree, and the transient systemd
 * scope that keeps the app out of xisserve's (i.e. xispanel's) own
 * cgroup all live in shared/xis_spawn.c, shared with xispanel's
 * identically-named wrapper. Exported (see xisserve.h) so plugins can
 * launch things too. */
void run_detached(const char *cmd)
{
    xis_spawn_detached(cmd);
}

/* Same single-quote shell-escaping helper folder.c/xisserve widget.c
 * duplicate locally rather than share, per existing repo convention.
 * Exported (see xisserve.h) for plugins that build their own commands. */
void shell_quote(const char *in, char *out, size_t outsz)
{
    size_t o = 0;
    if (o + 1 < outsz) out[o++] = '\'';
    for (const char *p = in; *p; p++) {
        if (*p == '\'') {
            const char *seq = "'\\''";
            for (const char *s = seq; *s && o + 1 < outsz; s++) out[o++] = *s;
        } else if (o + 1 < outsz) {
            out[o++] = *p;
        }
    }
    if (o + 1 < outsz) out[o++] = '\'';
    out[o < outsz ? o : outsz - 1] = 0;
}

/* Same terminal fallback chain folder.c's run_terminal_at() uses. */
/* `-e` on xterm/most terminal emulators execs its remaining argv
 * directly, with no shell splitting -- passing the whole (possibly
 * multi-word) cmd as a single shell-quoted argv element would try to
 * execvp a program literally named e.g. "ls -la". Routing it through
 * `sh -c <quoted-cmd>` instead makes the shell -- not the terminal --
 * responsible for splitting/interpreting it, which works for both a
 * bare "htop" and a full "ls -la; echo done". Exported (see xisserve.h)
 * for plugins that want to launch something in a terminal too (see
 * plugins/terminal.c). */
void build_terminal_exec(const char *cmd, char *out, size_t outsz)
{
    char q[600];
    shell_quote(cmd, q, sizeof(q));
    if (!xis_fmt_fits(out, outsz,
             "(exec xdg-terminal-exec -- sh -c %s 2>/dev/null) || "
             "([ -n \"$TERMINAL\" ] && exec \"$TERMINAL\" -e sh -c %s) || "
             "(exec x-terminal-emulator -e sh -c %s 2>/dev/null) || "
             "(exec xterm -e sh -c %s)",
             q, q, q, q)) {
        out[0] = '\0'; /* too long to run as written: run nothing */
    }
}

/* Drops %f/%F/%u/%U/%i/%c/%k/etc field codes per the .desktop spec (we
 * pass no files/URIs), keeps a literal %% as a single %. */
static void strip_exec_field_codes(const char *in, char *out, size_t outsz)
{
    size_t o = 0;
    for (const char *p = in; *p && o + 1 < outsz; p++) {
        if (*p == '%' && p[1]) {
            if (p[1] == '%' && o + 1 < outsz) out[o++] = '%';
            p++;
            continue;
        }
        out[o++] = *p;
    }
    out[o] = 0;
}

/* ---- icons -------------------------------------------------------------- */

static void hex_to_rgba(const char *hex, double *r, double *g, double *b, double *a); /* defined below, theming section */

/* xisserve_resolve_icon() and its cache live in icons.c, next to the
 * progressive filler that exists because resolving is by far the most
 * expensive thing either view does. */

void xisserve_get_fg_rgba(double *r, double *g, double *b, double *a)
{
    hex_to_rgba(g_args.fg, r, g, b, a);
}

void xisserve_get_bg_rgba(double *r, double *g, double *b, double *a)
{
    hex_to_rgba(g_args.bg, r, g, b, a);
}

void xisserve_style_check(GtkWidget *check)
{
    double fr, fg, fb, fa, br, bg, bb, ba;
    hex_to_rgba(g_args.fg, &fr, &fg, &fb, &fa);
    hex_to_rgba(g_args.bg, &br, &bg, &bb, &ba);
    GdkColor text = {0, (guint16)(fr * 65535), (guint16)(fg * 65535), (guint16)(fb * 65535)};
    /* GTK2 draws a checked box in ACTIVE (or PRELIGHT under the pointer),
     * so every state is set, not just NORMAL. */
    static const struct { GtkStateType st; double mix; } box[] = {
        {GTK_STATE_NORMAL, 0.12}, {GTK_STATE_ACTIVE, 0.45}, {GTK_STATE_PRELIGHT, 0.25}, {GTK_STATE_SELECTED, 0.45},
    };
    GtkWidget *label = gtk_bin_get_child(GTK_BIN(check));
    for (size_t i = 0; i < sizeof(box) / sizeof(box[0]); i++) {
        double m = box[i].mix;
        GdkColor base = {0, (guint16)((fr * m + br * (1 - m)) * 65535), (guint16)((fg * m + bg * (1 - m)) * 65535),
                         (guint16)((fb * m + bb * (1 - m)) * 65535)};
        gtk_widget_modify_base(check, box[i].st, &base);
        gtk_widget_modify_fg(check, box[i].st, &text);
        gtk_widget_modify_text(check, box[i].st, &text);
        if (label) {
            gtk_widget_modify_fg(label, box[i].st, &text);
        }
    }
}

/* The only correct way to free a ResultEntry -- see xisserve.h. */
void result_entry_free(ResultEntry *e)
{
    if (!e) return;
    if (e->icon) g_object_unref(e->icon);
    if (e->activate_data && e->activate_data_free) e->activate_data_free(e->activate_data);
    g_free(e);
}

/* ---- categories ------------------------------------------------------- */

/* Buckets a .desktop file's (possibly multi-valued) Categories= field
 * into one of freedesktop.org's main categories -- just enough of the
 * menu-spec list to sort real-world apps into a handful of sidebar
 * entries, not the full sub-category tree. First match wins; apps with
 * no recognized category fall into "Other". */
typedef struct {
    const char *token; /* as it appears in Categories= */
    const char *key;   /* bucket key -- also what's stored in ResultEntry::category_key */
    const char *label; /* sidebar label, pt-BR to match the rest of the UI */
} CategoryDef;

static const CategoryDef kCategoryDefs[] = {
    {"AudioVideo", "AudioVideo", N_("Áudio e Vídeo")},
    {"Audio", "AudioVideo", N_("Áudio e Vídeo")},
    {"Video", "AudioVideo", N_("Áudio e Vídeo")},
    {"Development", "Development", N_("Desenvolvimento")},
    {"Education", "Education", N_("Educação")},
    {"Game", "Game", N_("Jogos")},
    {"Graphics", "Graphics", N_("Gráficos")},
    {"Network", "Network", N_("Internet")},
    {"Office", "Office", N_("Escritório")},
    {"Science", "Science", N_("Ciência")},
    {"Settings", "Settings", N_("Configurações")},
    {"System", "System", N_("Sistema")},
    {"Utility", "Utility", N_("Acessórios")},
};
#define N_CATEGORY_DEFS ((int)(sizeof(kCategoryDefs) / sizeof(kCategoryDefs[0])))

const char *xisserve_category_label(const char *key)
{
    if (strcmp(key, "favorites") == 0) return _("Favoritos");
    if (strcmp(key, "all") == 0) return _("Todos os Programas");
    for (int i = 0; i < N_CATEGORY_DEFS; i++) {
        if (strcmp(kCategoryDefs[i].key, key) == 0) return _(kCategoryDefs[i].label);
    }
    return _("Outros");
}

/* Buckets a raw "Cat1;Cat2;;" Categories= value into out_key/out_label
 * (both caller-owned buffers); falls back to the "Other" bucket if none
 * of its tokens match kCategoryDefs (includes an empty/missing field). */
static void bucket_categories(const char *raw, char *out_key, size_t out_key_sz)
{
    snprintf(out_key, out_key_sz, "Other");
    if (!raw || !raw[0]) return;
    char *copy = g_strdup(raw);
    char *saveptr = NULL;
    for (char *tok = strtok_r(copy, ";", &saveptr); tok; tok = strtok_r(NULL, ";", &saveptr)) {
        for (int i = 0; i < N_CATEGORY_DEFS; i++) {
            if (strcmp(kCategoryDefs[i].token, tok) == 0) {
                snprintf(out_key, out_key_sz, "%s", kCategoryDefs[i].key);
                g_free(copy);
                return;
            }
        }
    }
    g_free(copy);
}

/* ---- favorites ---------------------------------------------------------- */

/* Same flat "$XDG_CONFIG_HOME (or ~/.config)/xisserve-favorites.conf"
 * naming xisback.c uses for its own config file -- one .desktop basename
 * per line. */
static void favorites_path(char *out, size_t outsz)
{
    const char *xdg_config = getenv("XDG_CONFIG_HOME");
    if (xdg_config && *xdg_config) {
        mkdir(xdg_config, 0700);
        snprintf(out, outsz, "%s/xisserve-favorites.conf", xdg_config);
        return;
    }
    const char *home = getenv("HOME");
    char configdir[PATH_MAX - 64]; /* room for "/<name>.conf" after it */
    snprintf(configdir, sizeof(configdir), "%s/.config", home ? home : "");
    mkdir(configdir, 0700);
    snprintf(out, outsz, "%s/xisserve-favorites.conf", configdir);
}

static void load_favorites(void)
{
    if (g_favorites_order) g_ptr_array_free(g_favorites_order, TRUE);
    g_favorites_order = g_ptr_array_new();
    if (g_favorites) g_hash_table_destroy(g_favorites);
    g_favorites = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

    char path[PATH_MAX];
    favorites_path(path, sizeof(path));
    FILE *f = xis_fopen_read(path, xis_check_usable);
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        size_t l = strlen(line);
        while (l > 0 && (line[l - 1] == '\n' || line[l - 1] == '\r')) line[--l] = 0;
        if (!line[0] || g_hash_table_contains(g_favorites, line)) continue;
        char *id = g_strdup(line);
        g_hash_table_add(g_favorites, id);
        g_ptr_array_add(g_favorites_order, id);
    }
    fclose(f);
}

static void save_favorites(void)
{
    char path[PATH_MAX];
    favorites_path(path, sizeof(path));
    char sf_tmp[PATH_MAX + 8];
    xis_write_tmpname(path, sf_tmp, sizeof(sf_tmp));
    FILE *f = xis_write_open(sf_tmp, path);
    if (!f) {
        perror("xisserve: save favorites");
        return;
    }
    for (guint i = 0; i < g_favorites_order->len; i++) {
        fprintf(f, "%s\n", (const char *)g_ptr_array_index(g_favorites_order, i));
    }
    xis_write_commit(f, sf_tmp, path, xis_check_lines);
}

static int favorite_index(const char *id)
{
    for (guint i = 0; i < g_favorites_order->len; i++) {
        if (strcmp(g_ptr_array_index(g_favorites_order, i), id) == 0) return (int)i;
    }
    return -1;
}

/* Toggles id's favorite status both in the persisted set and in its
 * live ResultEntry (found by scanning g_apps -- small enough, and only
 * called from a menu click, that a linear scan is fine), then saves. */
static void toggle_favorite(const char *id)
{
    if (!id || !id[0]) return;
    gboolean now_favorite = !g_hash_table_contains(g_favorites, id);
    if (now_favorite) {
        char *key = g_strdup(id);
        g_hash_table_add(g_favorites, key);
        g_ptr_array_add(g_favorites_order, key); /* new favorites go last */
    } else {
        int idx = favorite_index(id);
        if (idx >= 0) g_ptr_array_remove_index(g_favorites_order, (guint)idx);
        g_hash_table_remove(g_favorites, id); /* frees the key -- after it left the order array */
    }
    for (guint i = 0; i < g_apps->len; i++) {
        ResultEntry *e = g_ptr_array_index(g_apps, i);
        if (strcmp(e->id, id) == 0) {
            e->is_favorite = now_favorite;
            break;
        }
    }
    save_favorites();
}

/* Moves favorite id `delta` places along g_favorites_order (clamped to
 * the ends, so a huge delta means "first"/"last"), then saves. Returns
 * the new index, or -1 when id isn't a favorite. */
static int move_favorite(const char *id, int delta)
{
    int from = favorite_index(id);
    if (from < 0) return -1;
    int n = (int)g_favorites_order->len;
    long to = (long)from + delta;
    if (to < 0) to = 0;
    if (to > n - 1) to = n - 1;
    if (to == from) return from;
    gpointer key = g_ptr_array_index(g_favorites_order, from);
    g_ptr_array_remove_index(g_favorites_order, (guint)from);
    g_ptr_array_insert(g_favorites_order, (gint)to, key);
    save_favorites();
    return (int)to;
}

/* ---- plugin config -------------------------------------------------------- */

/* SearchPluginFn itself, ResultEntry, and every helper a plugin needs
 * are declared in xisserve.h -- see plugins/terminal.c and
 * plugins/globalmenu.c. Adding a new plugin is: write plugins/<name>.c
 * defining one function matching SearchPluginFn, declare it in
 * xisserve.h, add one line here (its config name plus its function),
 * and one line to the Makefile's SRCS. */
typedef struct {
    const char *name;
    SearchPluginFn search;
} SearchPlugin;

static const SearchPlugin kSearchPlugins[] = {
    {"terminal", plugin_terminal_search},
    {"globalmenu", plugin_globalmenu_search},
    {"recent", plugin_recent_search},
    {"kistory", plugin_kistory_search},
    {"process", plugin_process_search},
    {"calculator", plugin_calculator_search},
    {"openwith", plugin_openwith_search},
};
#define N_SEARCH_PLUGINS ((int)(sizeof(kSearchPlugins) / sizeof(kSearchPlugins[0])))

static gboolean g_plugin_enabled[N_SEARCH_PLUGINS];
static gboolean g_launch_feedback = TRUE; /* "LAUNCHER\tlaunch_feedback"; only an explicit "no" turns it off */

/* Same flat "$XDG_CONFIG_HOME (or ~/.config)/xisserve.conf" naming
 * xisserve-favorites.conf/xisback.conf use. */
static void config_path(char *out, size_t outsz)
{
    const char *xdg_config = getenv("XDG_CONFIG_HOME");
    if (xdg_config && *xdg_config) {
        mkdir(xdg_config, 0700);
        snprintf(out, outsz, "%s/xisserve.conf", xdg_config);
        return;
    }
    const char *home = getenv("HOME");
    char configdir[PATH_MAX - 64]; /* room for "/<name>.conf" after it */
    snprintf(configdir, sizeof(configdir), "%s/.config", home ? home : "");
    mkdir(configdir, 0700);
    snprintf(out, outsz, "%s/xisserve.conf", configdir);
}

/* ---- UI state ------------------------------------------------------------
 *
 * Small choices made from the UI itself (list vs. grid) that should
 * survive a restart: "xisserve-state.conf" next to xisserve.conf, one
 * "key\tvalue" line each. Written by xisserve, like
 * xisserve-favorites.conf -- never mixed into the hand-edited
 * xisserve.conf, whose comments a rewrite would lose. */
static GHashTable *g_state; /* key -> value, both owned */

static void state_path(char *out, size_t outsz)
{
    const char *xdg_config = getenv("XDG_CONFIG_HOME");
    if (xdg_config && *xdg_config) {
        mkdir(xdg_config, 0700);
        snprintf(out, outsz, "%s/xisserve-state.conf", xdg_config);
        return;
    }
    const char *home = getenv("HOME");
    char configdir[PATH_MAX - 64]; /* room for "/<name>.conf" after it */
    snprintf(configdir, sizeof(configdir), "%s/.config", home ? home : "");
    mkdir(configdir, 0700);
    snprintf(out, outsz, "%s/xisserve-state.conf", configdir);
}

static void ensure_state_loaded(void)
{
    if (g_state) return;
    g_state = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    char path[PATH_MAX];
    state_path(path, sizeof(path));
    FILE *f = xis_fopen_read(path, xis_check_usable);
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        size_t l = strlen(line);
        while (l > 0 && (line[l - 1] == '\n' || line[l - 1] == '\r')) line[--l] = 0;
        char *tab = strchr(line, '\t');
        if (!tab) continue;
        *tab = 0;
        g_hash_table_insert(g_state, g_strdup(line), g_strdup(tab + 1));
    }
    fclose(f);
}

int state_get_int(const char *key, int fallback)
{
    ensure_state_loaded();
    const char *val = g_hash_table_lookup(g_state, key);
    char *end = NULL;
    long n = val ? strtol(val, &end, 10) : 0;
    return val && end != val ? (int)n : fallback;
}

void state_set_int(const char *key, int value)
{
    ensure_state_loaded();
    g_hash_table_insert(g_state, g_strdup(key), g_strdup_printf("%d", value));
    char path[PATH_MAX];
    state_path(path, sizeof(path));
    char sf_tmp[PATH_MAX + 8];
    xis_write_tmpname(path, sf_tmp, sizeof(sf_tmp));
    FILE *f = xis_write_open(sf_tmp, path);
    if (!f) {
        perror("xisserve: save state");
        return;
    }
    GHashTableIter it;
    gpointer k, v;
    g_hash_table_iter_init(&it, g_state);
    while (g_hash_table_iter_next(&it, &k, &v)) fprintf(f, "%s\t%s\n", (const char *)k, (const char *)v);
    xis_write_commit(f, sf_tmp, path, xis_check_lines);
}

/* "Mover tudo ao conectar um dispositivo" (xisserve --audio): applied the
 * first time any xisserve daemon starts in this session, not on every
 * daemon start -- a stamp in XDG_RUNTIME_DIR (wiped at logout) marks it. */
static void audio_apply_connect_policy_once(void)
{
    const char *rundir = getenv("XDG_RUNTIME_DIR");
    char stamp[PATH_MAX];
    snprintf(stamp, sizeof(stamp), "%s/xisserve-audio-policy.stamp", rundir && *rundir ? rundir : "/tmp");
    int fd = open(stamp, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    if (fd < 0) {
        return;
    }
    close(fd);
    pulse_apply_connect_policy(state_get_int("audio_move_on_connect", 0) != 0);
}

/* Every line of xisserve.conf is "<SECTION>\t<key>\t<value>" -- the same
 * tab-delimited "KEYWORD\tfield..." shape xisback.conf's LAYER lines
 * use. They're all read into one store keyed "SECTION\tkey", which both
 * the plugin toggles ("PLUGIN\t<name>\tno") and any page's own settings
 * ("AUDIO\tscroll_step\t5") read back out of, rather than each adding
 * its own pass over the file. Reloaded on every rescan_apps(), same as
 * favorites, so an edit takes effect on the next open without
 * restarting the daemon. */
static GHashTable *g_config; /* "SECTION\tkey" -> value, both owned */

/* Same flat "$XDG_CONFIG_HOME (or ~/.config)/xisserve.conf" naming
 * xisserve-favorites.conf/xisback.conf use. */
static void load_config(void)
{
    if (g_config) g_hash_table_destroy(g_config);
    g_config = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);

    char path[PATH_MAX];
    config_path(path, sizeof(path));
    FILE *f = fopen(path, "r");
    if (f) {
        char line[256];
        while (fgets(line, sizeof(line), f)) {
            size_t l = strlen(line);
            while (l > 0 && (line[l - 1] == '\n' || line[l - 1] == '\r')) line[--l] = 0;
            if (line[0] == '#' || !line[0]) continue;
            char *fields[3];
            int nf = 0;
            char *p = line;
            fields[nf++] = p;
            while (nf < 3 && (p = strchr(p, '\t'))) {
                *p = 0;
                p++;
                fields[nf++] = p;
            }
            if (nf != 3) continue;
            g_hash_table_insert(g_config, g_strdup_printf("%s\t%s", fields[0], fields[1]), g_strdup(fields[2]));
        }
        fclose(f);
    }

    /* Every plugin defaults to enabled -- a fresh install needs no
     * config file at all to get all of them; only an explicit "no"
     * turns one off. */
    for (int i = 0; i < N_SEARCH_PLUGINS; i++) {
        char key[128];
        snprintf(key, sizeof(key), "PLUGIN\t%s", kSearchPlugins[i].name);
        const char *val = g_hash_table_lookup(g_config, key);
        g_plugin_enabled[i] = !val || strcasecmp(val, "no") != 0;
    }

    const char *lf = g_hash_table_lookup(g_config, "LAUNCHER\tlaunch_feedback");
    g_launch_feedback = !lf || strcasecmp(lf, "no") != 0;

    /* Results view: "LAUNCHER\tgrid_columns" always applies (live-
     * reloadable, like everything else here); "LAUNCHER\tgrid" only sets
     * the *starting* mode, once -- after that the header's toggle button
     * owns g_grid_mode for the rest of the session, and reloading config
     * on every show_launcher() must not stomp on a click the user just
     * made. */
    int cols = xisserve_config_get_int("LAUNCHER", "grid_columns", g_grid_columns);
    g_grid_columns = cols >= 1 ? cols : 1;
    static gboolean initial_mode_applied;
    if (!initial_mode_applied) {
        int saved = state_get_int("launcher_grid", -1);
        g_grid_mode = saved >= 0 ? saved != 0 : xisserve_config_get_int("LAUNCHER", "grid", 0) != 0;
        initial_mode_applied = TRUE;
    }
}

void xisserve_config_load(void)
{
    load_config();
}

int xisserve_config_get_int(const char *section, const char *key, int fallback)
{
    if (!g_config) return fallback;
    char full[128];
    snprintf(full, sizeof(full), "%s\t%s", section, key);
    const char *val = g_hash_table_lookup(g_config, full);
    if (!val || !val[0]) return fallback;
    char *end = NULL;
    long n = strtol(val, &end, 10);
    if (end == val) return fallback; /* not a number at all -- keep the default */
    return (int)n;
}

/* ---- .desktop scanning ---------------------------------------------------- */

static void parse_desktop_file(const char *path, const char *basename, GPtrArray *apps)
{
    FILE *f = fopen(path, "r");
    if (!f) return;

    char name[256] = "";
    char exec_raw[1024] = "";
    char try_exec[512] = "";
    char categories_raw[512] = "";
    char icon_raw[256] = "";
    char keywords[512] = "";
    int is_application = 1;
    int no_display = 0;
    int hidden = 0;
    int terminal = 0;
    int in_entry = 0;
    int seen_entry = 0;

    char line[2048];
    while (fgets(line, sizeof(line), f)) {
        size_t l = strlen(line);
        while (l > 0 && (line[l - 1] == '\n' || line[l - 1] == '\r')) line[--l] = 0;
        if (line[0] == '[') {
            if (strncmp(line, "[Desktop Entry]", 15) == 0) {
                in_entry = 1;
                seen_entry = 1;
            } else if (seen_entry) {
                break;
            } else {
                in_entry = 0;
            }
            continue;
        }
        if (!in_entry) continue;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        const char *key = line;
        const char *val = eq + 1;
        if (strcmp(key, "Name") == 0) snprintf(name, sizeof(name), "%s", val);
        else if (strcmp(key, "Exec") == 0) snprintf(exec_raw, sizeof(exec_raw), "%s", val);
        else if (strcmp(key, "Type") == 0) is_application = (strcmp(val, "Application") == 0);
        else if (strcmp(key, "NoDisplay") == 0) no_display = (strcasecmp(val, "true") == 0);
        else if (strcmp(key, "Hidden") == 0) hidden = (strcasecmp(val, "true") == 0);
        else if (strcmp(key, "Terminal") == 0) terminal = (strcasecmp(val, "true") == 0);
        else if (strcmp(key, "TryExec") == 0) snprintf(try_exec, sizeof(try_exec), "%s", val);
        else if (strcmp(key, "Categories") == 0) snprintf(categories_raw, sizeof(categories_raw), "%s", val);
        else if (strcmp(key, "Icon") == 0) snprintf(icon_raw, sizeof(icon_raw), "%s", val);
        else if (!strncmp(key, "Comment", 7) || !strncmp(key, "GenericName", 11) || !strncmp(key, "Keywords", 8)) {
            size_t kl = strlen(keywords);
            for (const char *c = val; *c && kl + 2 < sizeof(keywords); c++) keywords[kl++] = *c == ';' ? ' ' : *c;
            if (kl + 2 < sizeof(keywords)) keywords[kl++] = ' ';
            keywords[kl] = 0;
        }
    }
    fclose(f);

    if (!name[0] || !exec_raw[0] || !is_application || no_display || hidden) return;
    if (try_exec[0]) {
        char *found = g_find_program_in_path(try_exec);
        if (!found) return;
        g_free(found);
    }

    char exec_clean[1024];
    strip_exec_field_codes(exec_raw, exec_clean, sizeof(exec_clean));

    ResultEntry *e = g_new0(ResultEntry, 1);
    snprintf(e->id, sizeof(e->id), "%s", basename);
    snprintf(e->name, sizeof(e->name), "%s", name);
    if (terminal) {
        build_terminal_exec(exec_clean, e->exec, sizeof(e->exec));
    } else {
        snprintf(e->exec, sizeof(e->exec), "%s", exec_clean);
    }
    snprintf(e->keywords, sizeof(e->keywords), "%s", keywords);
    bucket_categories(categories_raw, e->category_key, sizeof(e->category_key));
    snprintf(e->subtitle, sizeof(e->subtitle), "%s", xisserve_category_label(e->category_key));
    e->is_favorite = g_favorites && g_hash_table_contains(g_favorites, e->id);
    e->from_desktop = TRUE;
    /* Only the spec -- the pixbuf itself is resolved later, by whichever
     * view actually draws this entry (icons.c). */
    snprintf(e->icon_spec, sizeof(e->icon_spec), "%s", icon_raw);

    g_ptr_array_add(apps, e);
}

static void scan_dir_desktop_files(const char *dir, GPtrArray *apps, GHashTable *seen)
{
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d))) {
        size_t nlen = strlen(de->d_name);
        if (nlen < 9 || strcmp(de->d_name + nlen - 8, ".desktop") != 0) continue;
        if (g_hash_table_contains(seen, de->d_name)) continue;
        char path[PATH_MAX];
        snprintf(path, sizeof(path), "%s/%s", dir, de->d_name);
        parse_desktop_file(path, de->d_name, apps);
        g_hash_table_add(seen, g_strdup(de->d_name));
    }
    closedir(d);
}

/* Locates basename's own .desktop file on disk, walking the same home-
 * then-XDG_DATA_DIRS precedence scan_apps_into() uses -- so a right-click
 * context menu can re-read the file for its [Desktop Action] groups
 * without keeping that in the persisted ResultEntry/on-disk apps cache. */
gboolean xisserve_find_desktop_file_path(const char *basename, char *out, size_t outsz)
{
    char home_apps[PATH_MAX];
    const char *xdg_data_home = getenv("XDG_DATA_HOME");
    if (xdg_data_home && *xdg_data_home) {
        snprintf(home_apps, sizeof(home_apps), "%s/applications", xdg_data_home);
    } else {
        const char *home = getenv("HOME");
        snprintf(home_apps, sizeof(home_apps), "%s/.local/share/applications", home ? home : "");
    }
    if (xis_fmt_fits(out, outsz, "%s/%s", home_apps, basename) && access(out, F_OK) == 0) return TRUE;

    const char *xdg_data_dirs = getenv("XDG_DATA_DIRS");
    if (!xdg_data_dirs || !*xdg_data_dirs) xdg_data_dirs = "/usr/local/share:/usr/share";
    char *dirs_copy = g_strdup(xdg_data_dirs);
    char *saveptr = NULL;
    gboolean found = FALSE;
    for (char *tok = strtok_r(dirs_copy, ":", &saveptr); tok; tok = strtok_r(NULL, ":", &saveptr)) {
        snprintf(out, outsz, "%s/applications/%s", tok, basename);
        if (access(out, F_OK) == 0) { found = TRUE; break; }
    }
    g_free(dirs_copy);
    return found;
}

/* One freedesktop.org "Desktop Action" -- the jumplist mechanism behind
 * e.g. Firefox's "Nova aba anonima" context-menu entry: a token in the
 * [Desktop Entry] group's Actions= list names a [Desktop Action <token>]
 * group elsewhere in the same file, which carries its own Name=/Exec=. */
typedef struct {
    char name[256];
    char exec[1300];
} DesktopAction;

/* GArray-of-DesktopAction wrapper around shared/xis_desktop_actions.h's
 * xis_desktop_load_actions() -- xispanel's tasklist.c grew the exact
 * same jumplist parsing independently before it was pulled out; this is
 * just the adapter to this file's own GArray-based menu-building below
 * (see show_result_context_menu()). Never NULL, possibly zero-length. */
static GArray *load_desktop_actions(const char *path)
{
    GArray *actions = g_array_new(FALSE, TRUE, sizeof(DesktopAction));

    char names[6][128];
    char execs[6][512];
    int n = xis_desktop_load_actions(path, names, execs, 6);
    for (int i = 0; i < n; i++) {
        DesktopAction act;
        g_strlcpy(act.name, names[i], sizeof(act.name));
        if (!xis_fmt_fits(act.exec, sizeof(act.exec), "%s", execs[i])) {
            continue; /* a cut-off command line would run something else */
        }
        g_array_append_val(actions, act);
    }
    return actions;
}

/* Thin gboolean/GLib-friendly wrapper around
 * xis_desktop_build_exec_with_file() -- see shared/xis_desktop_actions.h. */
static gboolean build_exec_with_file(const char *desktop_path, const char *file_path, char *out, size_t outsz)
{
    return xis_desktop_build_exec_with_file(desktop_path, file_path, out, outsz) ? TRUE : FALSE;
}

/* ---- recently-used.xbel (XDG "recent files" list) ------------------------
 *
 * Shared between two features: an app's own right-click context menu
 * ("recent files opened with GIMP") and plugins/recent.c's search
 * plugin (recent files/folders matching the query anywhere, no app
 * filter). This is the freedesktop.org "Recent File Storage
 * Specification" -- the same recently-used.xbel GTK/Qt apps already
 * both read and write -- parsed with GLib's own GMarkupParser so no new
 * dependency (libxml2) is pulled in for it. RecentXbelItem itself is
 * declared in xisserve.h, alongside xisserve_load_recent_xbel(). */

static void recent_xbel_item_free(gpointer p)
{
    RecentXbelItem *it = p;
    if (!it) return;
    if (it->apps) g_ptr_array_free(it->apps, TRUE);
    g_free(it);
}

typedef struct {
    GPtrArray *items;    /* RecentXbelItem*, owned by the caller once appended */
    RecentXbelItem *cur; /* the <bookmark> currently being parsed, or NULL between them */
} RecentXbelParseState;

static void recent_xbel_start(GMarkupParseContext *ctx, const char *element, const char **attr_names,
                               const char **attr_values, gpointer user_data, GError **error)
{
    (void)ctx;
    (void)error;
    RecentXbelParseState *st = user_data;
    if (strcmp(element, "bookmark") == 0) {
        RecentXbelItem *it = g_new0(RecentXbelItem, 1);
        it->apps = g_ptr_array_new_with_free_func(g_free);
        for (int i = 0; attr_names[i]; i++) {
            if (strcmp(attr_names[i], "href") == 0) {
                char *decoded = g_filename_from_uri(attr_values[i], NULL, NULL);
                if (decoded) {
                    snprintf(it->path, sizeof(it->path), "%s", decoded);
                    g_free(decoded);
                }
            } else if (strcmp(attr_names[i], "modified") == 0) {
                snprintf(it->modified, sizeof(it->modified), "%s", attr_values[i]);
            }
        }
        st->cur = it;
    } else if (strcmp(element, "bookmark:application") == 0 && st->cur) {
        for (int i = 0; attr_names[i]; i++) {
            if (strcmp(attr_names[i], "name") == 0) {
                g_ptr_array_add(st->cur->apps, g_strdup(attr_values[i]));
                break;
            }
        }
    }
}

static void recent_xbel_end(GMarkupParseContext *ctx, const char *element, gpointer user_data, GError **error)
{
    (void)ctx;
    (void)error;
    RecentXbelParseState *st = user_data;
    if (strcmp(element, "bookmark") == 0 && st->cur) {
        if (st->cur->path[0] && g_file_test(st->cur->path, G_FILE_TEST_EXISTS)) {
            g_ptr_array_add(st->items, st->cur);
        } else {
            recent_xbel_item_free(st->cur);
        }
        st->cur = NULL;
    }
}

static gint compare_recent_items_newest_first(gconstpointer a, gconstpointer b)
{
    const RecentXbelItem *ia = *(const RecentXbelItem **)a;
    const RecentXbelItem *ib = *(const RecentXbelItem **)b;
    return strcmp(ib->modified, ia->modified);
}

/* Parses $XDG_DATA_HOME (or ~/.local/share)/recently-used.xbel into a
 * GPtrArray of RecentXbelItem*, newest-modified first, skipping any
 * entry whose file no longer exists at parse time. Cached on the
 * file's path+mtime+size and shared by every caller (the search
 * plugins call this per keystroke; the XML parse plus a stat per
 * bookmark was ~15ms a call, twice a keystroke). Borrowed -- see
 * xisserve.h. Never NULL, empty if the file is missing or
 * unparseable. */
GPtrArray *xisserve_load_recent_xbel(void)
{
    static GPtrArray *cache;
    static char cache_path[PATH_MAX];
    static time_t cache_mtime;
    static long cache_mtime_ns;
    static off_t cache_size;
    static gboolean cache_valid;   /* FALSE = no cache, or file was missing */

    char path[PATH_MAX];
    const char *xdg_data_home = getenv("XDG_DATA_HOME");
    if (xdg_data_home && *xdg_data_home) {
        snprintf(path, sizeof(path), "%s/recently-used.xbel", xdg_data_home);
    } else {
        const char *home = getenv("HOME");
        snprintf(path, sizeof(path), "%s/.local/share/recently-used.xbel", home ? home : "");
    }

    struct stat st;
    gboolean have_stat = stat(path, &st) == 0;
    if (cache && !strcmp(path, cache_path) &&
        have_stat == cache_valid &&
        (!have_stat || (st.st_mtime == cache_mtime &&
                        st.st_mtim.tv_nsec == cache_mtime_ns &&
                        st.st_size == cache_size)))
        return cache;

    GPtrArray *items = g_ptr_array_new_with_free_func(recent_xbel_item_free);
    char *contents = NULL;
    gsize len = 0;
    if (have_stat && g_file_get_contents(path, &contents, &len, NULL)) {
        RecentXbelParseState pst;
        pst.items = items;
        pst.cur = NULL;
        GMarkupParser parser = { recent_xbel_start, recent_xbel_end, NULL, NULL, NULL };
        GMarkupParseContext *ctx = g_markup_parse_context_new(&parser, 0, &pst, NULL);
        g_markup_parse_context_parse(ctx, contents, (gssize)len, NULL);
        g_markup_parse_context_end_parse(ctx, NULL);
        g_markup_parse_context_free(ctx);
        g_free(contents);
        if (pst.cur) recent_xbel_item_free(pst.cur); /* unterminated last <bookmark>, if any */
        g_ptr_array_sort(items, compare_recent_items_newest_first);
    }

    if (cache) g_ptr_array_free(cache, TRUE);
    cache = items;
    snprintf(cache_path, sizeof(cache_path), "%s", path);
    cache_valid = have_stat;
    if (have_stat) {
        cache_mtime = st.st_mtime;
        cache_mtime_ns = st.st_mtim.tv_nsec;
        cache_size = st.st_size;
    }
    return cache;
}

/* TRUE if any of item's bookmark:application name= values plausibly
 * refers to app_id (a .desktop basename, with or without the ".desktop"
 * suffix) -- apps write their own binary/generic name there, not the
 * desktop id, so this is a case-insensitive substring match rather than
 * an exact one (e.g. "firefox" written by Firefox itself matches
 * "firefox.desktop"). */
static gboolean recent_item_matches_app(const RecentXbelItem *item, const char *app_id)
{
    char stem[160];
    snprintf(stem, sizeof(stem), "%s", app_id);
    size_t l = strlen(stem);
    if (l > 8 && strcasecmp(stem + l - 8, ".desktop") == 0) stem[l - 8] = 0;
    if (!stem[0]) return FALSE;

    gchar *stem_cf = g_utf8_casefold(stem, -1);
    gboolean match = FALSE;
    for (guint i = 0; i < item->apps->len && !match; i++) {
        const char *app_name = g_ptr_array_index(item->apps, i);
        gchar *app_cf = g_utf8_casefold(app_name, -1);
        if (strstr(app_cf, stem_cf) || strstr(stem_cf, app_cf)) match = TRUE;
        g_free(app_cf);
    }
    g_free(stem_cf);
    return match;
}

static gint compare_apps_by_name(gconstpointer a, gconstpointer b)
{
    const ResultEntry *ea = *(const ResultEntry **)a;
    const ResultEntry *eb = *(const ResultEntry **)b;
    return g_utf8_collate(ea->name, eb->name);
}

static gint compare_category_keys_by_label(gconstpointer a, gconstpointer b)
{
    const char *ka = *(const char **)a;
    const char *kb = *(const char **)b;
    return g_utf8_collate(xisserve_category_label(ka), xisserve_category_label(kb));
}

/* Rebuilds g_cat_store: "Favoritos" and "Todos os Programas" first
 * (always present, even with zero favorites yet), then every real
 * category actually in use among the scanned apps, alphabetized by
 * label. */
static void build_category_store(void)
{
    gtk_list_store_clear(g_cat_store);
    GtkTreeIter it;
    gtk_list_store_append(g_cat_store, &it);
    gtk_list_store_set(g_cat_store, &it, CCOL_KEY, "favorites", CCOL_LABEL, "Favoritos", -1);
    gtk_list_store_append(g_cat_store, &it);
    gtk_list_store_set(g_cat_store, &it, CCOL_KEY, "all", CCOL_LABEL, "Todos os Programas", -1);

    GHashTable *seen_keys = g_hash_table_new(g_str_hash, g_str_equal);
    GPtrArray *keys = g_ptr_array_new();
    for (guint i = 0; i < g_apps->len; i++) {
        ResultEntry *e = g_ptr_array_index(g_apps, i);
        if (!g_hash_table_contains(seen_keys, e->category_key)) {
            g_hash_table_add(seen_keys, e->category_key);
            g_ptr_array_add(keys, e->category_key);
        }
    }
    g_ptr_array_sort(keys, compare_category_keys_by_label);
    for (guint i = 0; i < keys->len; i++) {
        const char *key = g_ptr_array_index(keys, i);
        gtk_list_store_append(g_cat_store, &it);
        gtk_list_store_set(g_cat_store, &it, CCOL_KEY, key, CCOL_LABEL, xisserve_category_label(key), -1);
    }
    g_hash_table_destroy(seen_keys);
    g_ptr_array_free(keys, TRUE);
}

/* Home dir first (XDG_DATA_HOME takes priority), then each entry of
 * XDG_DATA_DIRS in order -- basenames already seen are skipped so an
 * earlier, higher-priority directory's copy of a .desktop file wins.
 * Shared by rescan_apps() (the launcher's persistent list) and
 * xisserve_scan_apps() (a fresh one-shot scan for applications.c). */
static void scan_apps_into(GPtrArray *apps)
{
    GHashTable *seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

    char home_apps[PATH_MAX];
    const char *xdg_data_home = getenv("XDG_DATA_HOME");
    if (xdg_data_home && *xdg_data_home) {
        snprintf(home_apps, sizeof(home_apps), "%s/applications", xdg_data_home);
    } else {
        const char *home = getenv("HOME");
        snprintf(home_apps, sizeof(home_apps), "%s/.local/share/applications", home ? home : "");
    }
    scan_dir_desktop_files(home_apps, apps, seen);

    const char *xdg_data_dirs = getenv("XDG_DATA_DIRS");
    if (!xdg_data_dirs || !*xdg_data_dirs) xdg_data_dirs = "/usr/local/share:/usr/share";
    char *dirs_copy = g_strdup(xdg_data_dirs);
    char *saveptr = NULL;
    for (char *tok = strtok_r(dirs_copy, ":", &saveptr); tok; tok = strtok_r(NULL, ":", &saveptr)) {
        char dirpath[PATH_MAX];
        snprintf(dirpath, sizeof(dirpath), "%s/applications", tok);
        scan_dir_desktop_files(dirpath, apps, seen);
    }
    g_free(dirs_copy);
    g_hash_table_destroy(seen);

    g_ptr_array_sort(apps, compare_apps_by_name);
}

/* One directory rescan_apps() reads .desktop files from, plus the mtime
 * it had the last time we actually scanned it. A directory's mtime
 * changes whenever an entry is added or removed inside it, so comparing
 * this snapshot against a fresh stat() is enough to detect "something
 * installed/uninstalled since last time" without inotify or re-reading
 * any .desktop file. A missing directory is recorded as mtime 0 so it's
 * picked up the moment it's created. */
typedef struct {
    char path[PATH_MAX];
    time_t mtime;
} ScanDirState;

/* Same directory list/order scan_apps_into() walks (home dir, then each
 * XDG_DATA_DIRS entry) -- kept separate so collecting the snapshot never
 * has to touch a single .desktop file. */
static GArray *collect_scan_dir_state(void)
{
    GArray *state = g_array_new(FALSE, FALSE, sizeof(ScanDirState));
    struct stat sb;
    ScanDirState st;

    char home_apps[PATH_MAX];
    const char *xdg_data_home = getenv("XDG_DATA_HOME");
    if (xdg_data_home && *xdg_data_home) {
        snprintf(home_apps, sizeof(home_apps), "%s/applications", xdg_data_home);
    } else {
        const char *home = getenv("HOME");
        snprintf(home_apps, sizeof(home_apps), "%s/.local/share/applications", home ? home : "");
    }
    snprintf(st.path, sizeof(st.path), "%s", home_apps);
    st.mtime = (stat(st.path, &sb) == 0) ? sb.st_mtime : 0;
    g_array_append_val(state, st);

    const char *xdg_data_dirs = getenv("XDG_DATA_DIRS");
    if (!xdg_data_dirs || !*xdg_data_dirs) xdg_data_dirs = "/usr/local/share:/usr/share";
    char *dirs_copy = g_strdup(xdg_data_dirs);
    char *saveptr = NULL;
    for (char *tok = strtok_r(dirs_copy, ":", &saveptr); tok; tok = strtok_r(NULL, ":", &saveptr)) {
        snprintf(st.path, sizeof(st.path), "%s/applications", tok);
        st.mtime = (stat(st.path, &sb) == 0) ? sb.st_mtime : 0;
        g_array_append_val(state, st);
    }
    g_free(dirs_copy);
    return state;
}

static gboolean scan_dir_state_equal(const GArray *a, const GArray *b)
{
    if (a->len != b->len) return FALSE;
    for (guint i = 0; i < a->len; i++) {
        const ScanDirState *sa = &g_array_index(a, ScanDirState, i);
        const ScanDirState *sb = &g_array_index(b, ScanDirState, i);
        if (sa->mtime != sb->mtime || strcmp(sa->path, sb->path) != 0) return FALSE;
    }
    return TRUE;
}

/* ---- on-disk apps cache -------------------------------------------------
 *
 * rescan_apps()'s in-memory skip (scan_dir_state_equal() above) only
 * helps the long-lived launcher daemon -- it does nothing for
 * `xisserve --applications` (applications.c), which is always a brand
 * new one-shot process with no memory of any previous scan (see that
 * file's own comment for why it deliberately stays out of the daemon).
 * This plain-text file is what lets *that* process skip re-reading and
 * re-parsing every .desktop file too: a snapshot of the last scan's
 * results, guarded by the exact same directory-mtime check, so it goes
 * stale the moment something is actually installed or removed and never
 * serves a wrong answer.
 *
 * Only the tiny text fields needed to rebuild a ResultEntry are stored
 * (a few hundred apps is tens of KB, nowhere near a megabyte) -- icons
 * are deliberately left out, and loading the cache doesn't resolve them
 * either: an Icon= spec is all a view needs to fill its icons in
 * progressively once it's on screen (see icons.c), and resolving all of
 * them here was costing more than everything else xisserve does at
 * startup put together.
 *
 * Format is plain text so a stray corrupt line degrades to "skip that
 * one app" rather than a hard failure: one 0x1F-separated record per
 * line (id/name/exec/category_key/icon_spec -- none of those can
 * legally contain a newline or 0x1F, they're single-line .desktop
 * values), preceded by the directory-mtime snapshot it was built from.
 */
static void apps_cache_path(char *out, size_t outsz)
{
    const char *xdg_cache = getenv("XDG_CACHE_HOME");
    if (xdg_cache && *xdg_cache) {
        mkdir(xdg_cache, 0700);
        snprintf(out, outsz, "%s/xisserve-apps.cache", xdg_cache);
        return;
    }
    const char *home = getenv("HOME");
    char cachedir[PATH_MAX - 64]; /* room for the file name after it */
    snprintf(cachedir, sizeof(cachedir), "%s/.cache", home ? home : "");
    mkdir(cachedir, 0700);
    snprintf(out, outsz, "%s/xisserve-apps.cache", cachedir);
}

#define APPS_CACHE_MAGIC "XISSERVE-APPS-CACHE 2"

/* Written after every real scan (both the daemon's and a one-shot
 * process's) so whichever runs next -- daemon or one-shot, either one --
 * finds it warm. Best-effort: a failure to write just means the next
 * process pays for a real scan too, same as if the cache never
 * existed. */
static void write_apps_cache(const GArray *dirs, const GPtrArray *apps)
{
    char path[PATH_MAX], tmp[PATH_MAX + 8];
    apps_cache_path(path, sizeof(path));
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);

    FILE *f = fopen(tmp, "w");
    if (!f) return;

    fprintf(f, "%s\n%u\n", APPS_CACHE_MAGIC, dirs->len);
    for (guint i = 0; i < dirs->len; i++) {
        const ScanDirState *st = &g_array_index(dirs, ScanDirState, i);
        fprintf(f, "%ld\t%s\n", (long)st->mtime, st->path);
    }
    fprintf(f, "%u\n", apps->len);
    for (guint i = 0; i < apps->len; i++) {
        const ResultEntry *e = g_ptr_array_index(apps, i);
        fprintf(f, "%s\x1f%s\x1f%s\x1f%s\x1f%s\x1f%s\n", e->id, e->name, e->exec, e->category_key, e->icon_spec,
                e->keywords);
    }
    fclose(f);
    rename(tmp, path); /* atomic: a reader never sees a half-written cache */
}

/* Reads the cache back into out_apps (assumed empty) iff its directory
 * snapshot matches current_dirs exactly -- otherwise leaves out_apps
 * untouched and returns FALSE, telling the caller to do a real scan
 * (and re-write the cache from its result). */
static gboolean load_apps_cache_if_fresh(const GArray *current_dirs, GPtrArray *out_apps)
{
    char path[PATH_MAX];
    apps_cache_path(path, sizeof(path));
    FILE *f = fopen(path, "r");
    if (!f) return FALSE;

    gboolean ok = FALSE;
    char line[4096];
    GArray *cached_dirs = NULL;

    if (!fgets(line, sizeof(line), f) || strncmp(line, APPS_CACHE_MAGIC, strlen(APPS_CACHE_MAGIC)) != 0)
        goto out;

    unsigned ndirs = 0;
    if (!fgets(line, sizeof(line), f) || sscanf(line, "%u", &ndirs) != 1) goto out;

    cached_dirs = g_array_new(FALSE, FALSE, sizeof(ScanDirState));
    for (unsigned i = 0; i < ndirs; i++) {
        if (!fgets(line, sizeof(line), f)) goto out;
        size_t l = strlen(line);
        while (l > 0 && (line[l - 1] == '\n' || line[l - 1] == '\r')) line[--l] = 0;
        char *tab = strchr(line, '\t');
        if (!tab) goto out;
        *tab = 0;
        ScanDirState st;
        st.mtime = (time_t)atol(line);
        snprintf(st.path, sizeof(st.path), "%s", tab + 1);
        g_array_append_val(cached_dirs, st);
    }

    if (!scan_dir_state_equal(cached_dirs, current_dirs)) goto out; /* stale -- caller rescans */

    unsigned napps = 0;
    if (!fgets(line, sizeof(line), f) || sscanf(line, "%u", &napps) != 1) goto out;

    for (unsigned i = 0; i < napps; i++) {
        if (!fgets(line, sizeof(line), f)) break;
        size_t l = strlen(line);
        while (l > 0 && (line[l - 1] == '\n' || line[l - 1] == '\r')) line[--l] = 0;

        char *fields[6];
        int nf = 0;
        char *p = line;
        fields[nf++] = p;
        while (nf < 6 && (p = strchr(p, '\x1f')) != NULL) {
            *p++ = 0;
            fields[nf++] = p;
        }
        if (nf != 6) continue; /* corrupt line -- skip this one app, not the whole cache */

        ResultEntry *e = g_new0(ResultEntry, 1);
        snprintf(e->id, sizeof(e->id), "%s", fields[0]);
        snprintf(e->name, sizeof(e->name), "%s", fields[1]);
        snprintf(e->exec, sizeof(e->exec), "%s", fields[2]);
        snprintf(e->category_key, sizeof(e->category_key), "%s", fields[3]);
        snprintf(e->icon_spec, sizeof(e->icon_spec), "%s", fields[4]);
        snprintf(e->keywords, sizeof(e->keywords), "%s", fields[5]);
        snprintf(e->subtitle, sizeof(e->subtitle), "%s", xisserve_category_label(e->category_key));
        e->from_desktop = TRUE;
        e->is_favorite = g_favorites && g_hash_table_contains(g_favorites, e->id);
        /* e->icon stays NULL here on purpose -- see parse_desktop_file(). */
        g_ptr_array_add(out_apps, e);
    }
    ok = TRUE;

out:
    if (cached_dirs) g_array_free(cached_dirs, TRUE);
    fclose(f);
    return ok;
}

/* Refreshes is_favorite on every already-scanned entry from the current
 * g_favorites -- the cheap part of what a full rescan would otherwise
 * redo, kept separate so the "nothing changed on disk" path below can
 * still pick up a favorites file someone hand-edited between opens. */
static void resync_favorite_flags(void)
{
    for (guint i = 0; i < g_apps->len; i++) {
        ResultEntry *e = g_ptr_array_index(g_apps, i);
        e->is_favorite = g_favorites && g_hash_table_contains(g_favorites, e->id);
    }
}

/* Re-reading and re-parsing every .desktop file on every launcher open
 * is the bulk of xisserve's startup cost, and almost always pointless --
 * nothing gets installed or removed between two opens of the same
 * session. So: skip straight back to the cached g_apps from last time
 * unless a directory's mtime says its contents actually changed. */
static void rescan_apps(void)
{
    xisserve_icon_job_cancel(&g_row_icon_job); /* it borrows g_apps' entries, which may be freed below */
    load_favorites();
    /* load_config() is *not* called here -- show_launcher() does it for
     * every view, not just this one. rescan_apps() only runs for the
     * launcher, so config-reading pages (the audio mixer's scroll step)
     * would otherwise never see a config file at all. */

    GArray *current_dirs = collect_scan_dir_state();
    if (g_apps && g_last_scan_dirs && scan_dir_state_equal(g_last_scan_dirs, current_dirs)) {
        g_array_free(current_dirs, TRUE);
        resync_favorite_flags();
        return;
    }

    GPtrArray *fresh_apps = g_ptr_array_new();
    if (!load_apps_cache_if_fresh(current_dirs, fresh_apps)) {
        scan_apps_into(fresh_apps);
        write_apps_cache(current_dirs, fresh_apps);
    }

    if (g_apps) {
        for (guint i = 0; i < g_apps->len; i++) result_entry_free(g_ptr_array_index(g_apps, i));
        g_ptr_array_free(g_apps, TRUE);
    }
    g_apps = fresh_apps;
    build_category_store();

    if (g_last_scan_dirs) g_array_free(g_last_scan_dirs, TRUE);
    g_last_scan_dirs = current_dirs;
}

/* Used by applications.c's one-shot `--applications` process, which has
 * no g_apps/g_last_scan_dirs of its own to fall back on (a fresh
 * process every time) -- so it always checks the on-disk cache instead. */
GPtrArray *xisserve_scan_apps(void)
{
    GPtrArray *apps = g_ptr_array_new();
    GArray *current_dirs = collect_scan_dir_state();
    if (!load_apps_cache_if_fresh(current_dirs, apps)) {
        scan_apps_into(apps);
        write_apps_cache(current_dirs, apps);
    }
    g_array_free(current_dirs, TRUE);
    return apps;
}

static void hide_launcher(void); /* defined below, alongside the pointer/keyboard grab it releases */

/* Zoom+fade over the icon of the entry being launched (compositor only).
 * The list view knows the row's cell; GTK2's icon view doesn't expose an
 * item's rectangle, so the grid zooms from where the pointer is -- no
 * feedback if it isn't over the grid (keyboard use). */
static void launch_feedback(GtkTreeModel *model, GtkTreeIter *iter)
{
    GdkPixbuf *icon = NULL;
    gtk_tree_model_get(model, iter, VCOL_ICON, &icon, -1);
    if (!icon)
        return;
    int iw = gdk_pixbuf_get_width(icon), ih = gdk_pixbuf_get_height(icon);
    if (g_grid_mode) {
        int px, py;
        GtkWidget *iv = g_iconview;
        gtk_widget_get_pointer(iv, &px, &py);
        if (px >= 0 && py >= 0 && px < iv->allocation.width && py < iv->allocation.height)
            xis_launchfx_gtk_play(iv->window, px - iw / 2, py - ih / 2, iw, ih, icon);
    } else {
        GtkTreeView *tv = GTK_TREE_VIEW(g_treeview);
        GtkTreePath *path = gtk_tree_model_get_path(model, iter);
        GdkRectangle cell, vis;
        gtk_tree_view_get_cell_area(tv, path, gtk_tree_view_get_column(tv, 0), &cell);
        gtk_tree_view_get_visible_rect(tv, &vis);
        if (cell.y >= 0 && cell.y + cell.height <= vis.height)   /* row scrolled into view */
            xis_launchfx_gtk_play(gtk_tree_view_get_bin_window(tv), cell.x, cell.y, iw, cell.height, icon);
        gtk_tree_path_free(path);
    }
    g_object_unref(icon);
}

static void launch_iter(GtkTreeModel *model, GtkTreeIter *iter)
{
    ResultEntry *e = NULL;
    gtk_tree_model_get(model, iter, VCOL_ENTRY, &e, -1);
    if (e) {
        if (g_launch_feedback && !e->activate_fn && e->exec[0])
            launch_feedback(model, iter);
        if (e->activate_fn) e->activate_fn(e);
        else if (e->exec[0]) run_detached(e->exec);
    }
    hide_launcher();
}

/* ---- theming / positioning --------------------------------------------- */

static void hex_to_rgba(const char *hex, double *r, double *g, double *b, double *a)
{
    unsigned ri = 0, gi = 0, bi = 0, ai = 255;
    if (hex && hex[0] == '#' && strlen(hex) >= 7) {
        /* cppcheck 2.7 misreads sscanf's input as uninitialized here. */
        // cppcheck-suppress uninitvar
        sscanf(hex + 1, "%2x%2x%2x", &ri, &gi, &bi);
        if (strlen(hex) >= 9) sscanf(hex + 7, "%2x", &ai);
    }
    *r = ri / 255.0;
    *g = gi / 255.0;
    *b = bi / 255.0;
    *a = ai / 255.0;
}

static gboolean on_window_expose(GtkWidget *w, GdkEventExpose *ev, gpointer data)
{
    (void)data;
    cairo_t *cr = gdk_cairo_create(w->window);
    gdk_cairo_region(cr, ev->region);
    cairo_clip(cr);
    double r, g, b, a;
    hex_to_rgba(g_args.bg, &r, &g, &b, &a);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_rgba(cr, r, g, b, a);
    cairo_paint(cr);
    cairo_destroy(cr);
    return FALSE;
}

/* Only the root is touched: GTK propagates a modified font/bg down to
 * children that haven't overridden it, and a page that wants finer
 * control (the audio mixer colors its own labels, since its rows are
 * rebuilt long after this runs) does that itself via
 * xisserve_get_fg_rgba(). Split out from apply_theme() so
 * ensure_page_built() can theme a single root the instant it's built,
 * without waiting for the next full apply_theme() pass. */
static void apply_theme_to_root(GtkWidget *root)
{
    double r, g, b, a;
    hex_to_rgba(g_args.bg, &r, &g, &b, &a);
    GdkColor bg_color = {0, (guint16)(r * 65535), (guint16)(g * 65535), (guint16)(b * 65535)};
    hex_to_rgba(g_args.fg, &r, &g, &b, &a);
    GdkColor fg_color = {0, (guint16)(r * 65535), (guint16)(g * 65535), (guint16)(b * 65535)};

    PangoFontDescription *desc = pango_font_description_new();
    pango_font_description_set_family(desc, g_args.font[0] ? g_args.font : "sans-serif");
    if (g_args.font_size > 0) pango_font_description_set_absolute_size(desc, g_args.font_size * PANGO_SCALE);
    if (g_args.font_weight > 0) pango_font_description_set_weight(desc, (PangoWeight)g_args.font_weight);

    gtk_widget_modify_bg(root, GTK_STATE_NORMAL, &bg_color);
    gtk_widget_modify_text(root, GTK_STATE_NORMAL, &fg_color);
    gtk_widget_modify_font(root, desc);

    pango_font_description_free(desc);
}

static void apply_theme(void)
{
    double r, g, b, a;
    hex_to_rgba(g_args.fg, &r, &g, &b, &a);
    GdkColor fg_color = {0, (guint16)(r * 65535), (guint16)(g * 65535), (guint16)(b * 65535)};
    hex_to_rgba(g_args.bg, &r, &g, &b, &a);
    GdkColor bg_color = {0, (guint16)(r * 65535), (guint16)(g * 65535), (guint16)(b * 65535)};

    gtk_widget_modify_text(g_entry, GTK_STATE_NORMAL, &fg_color);
    gtk_widget_modify_base(g_entry, GTK_STATE_NORMAL, &bg_color);
    gtk_widget_modify_text(g_treeview, GTK_STATE_NORMAL, &fg_color);
    gtk_widget_modify_base(g_treeview, GTK_STATE_NORMAL, &bg_color);
    gtk_widget_modify_text(g_cat_treeview, GTK_STATE_NORMAL, &fg_color);
    gtk_widget_modify_base(g_cat_treeview, GTK_STATE_NORMAL, &bg_color);
    PangoFontDescription *desc = pango_font_description_new();
    pango_font_description_set_family(desc, g_args.font[0] ? g_args.font : "sans-serif");
    if (g_args.font_size > 0) pango_font_description_set_absolute_size(desc, g_args.font_size * PANGO_SCALE);
    if (g_args.font_weight > 0) pango_font_description_set_weight(desc, (PangoWeight)g_args.font_weight);
    gtk_widget_modify_font(g_entry, desc);
    gtk_widget_modify_font(g_treeview, desc);
    gtk_widget_modify_font(g_cat_treeview, desc);
    pango_font_description_free(desc);
    /* The header title draws itself (shadow/outline), so a retheme is
     * a resize (weight/size change its natural height) + redraw. */
    if (g_header_title) {
        gtk_widget_queue_resize(g_header_title);
        gtk_widget_queue_draw(g_header_title);
    }
    /* The pin and footer icons are drawn in the theme fg. */
    if (g_pin_icon) {
        gtk_widget_queue_draw(g_pin_icon);
    }
    for (GList *l = g_footer_icons; l; l = l->next) {
        gtk_widget_queue_draw(GTK_WIDGET(l->data));
    }
    /* A retheme invocation may also carry a new --power-buttons
     * mode; unspecified keeps the current one. */
    apply_power_buttons();

    /* Only pages built so far -- see apply_theme_to_root()'s comment;
     * one not yet requested gets themed the moment ensure_page_built()
     * constructs it instead. */
    for (int i = 0; i < g_n_pages; i++) {
        if (!g_page_roots[i]) continue;
        apply_theme_to_root(g_page_roots[i]);
    }

    gtk_widget_queue_draw(g_window);
}

/* Constructs g_pages[idx]'s root widget on first use and packs it into
 * g_main_vbox -- see build_ui()'s comment on why this now happens here
 * instead of eagerly for every page at startup. A no-op past the first
 * call for a given page (its root, once built, is kept for the rest of
 * the daemon's life: page-to-page switching stays an instant show/hide,
 * same as before -- only the *first* visit to each page pays a build
 * cost now). */
static void ensure_page_built(int idx)
{
    if (g_page_roots[idx]) return;
    g_page_roots[idx] = g_page_module[idx] && !g_pages[idx].build ? load_page_module(idx) : g_pages[idx].build();
    gtk_box_pack_start(GTK_BOX(g_main_vbox), g_page_roots[idx], TRUE, TRUE, 0);
    apply_theme_to_root(g_page_roots[idx]);
}

/* kiwm's window_gap (root _KIWM_WINDOW_GAP, one value per output in
 * _KIWM_OUTPUTS order) for the output with this rect, 0 when kiwm isn't
 * running. The output is told apart by its RandR monitor name; an
 * unmatched rect reads the first output's value. */
static int kiwm_window_gap(int ox, int oy, int ow, int oh)
{
    GdkDisplay *gd = gdk_display_get_default();
    if (!gd)
        return 0;
    Display *dpy = GDK_DISPLAY_XDISPLAY(gd);
    Window root = DefaultRootWindow(dpy);
    Atom a_gap = XInternAtom(dpy, "_KIWM_WINDOW_GAP", True);
    Atom a_outs = XInternAtom(dpy, "_KIWM_OUTPUTS", True);
    if (a_gap == None)
        return 0;

    Atom type;
    int fmt;
    unsigned long n = 0, left;
    unsigned char *gaps = NULL;
    if (XGetWindowProperty(dpy, root, a_gap, 0, 64, False, XA_CARDINAL, &type, &fmt, &n, &left, &gaps) != Success ||
        !gaps || n == 0) {
        if (gaps)
            XFree(gaps);
        return 0;
    }

    unsigned long idx = 0;
    unsigned char *outs = NULL;
    unsigned long outs_n = 0;
    if (n > 1 && a_outs != None &&
        XGetWindowProperty(dpy, root, a_outs, 0, 256, False, AnyPropertyType, &type, &fmt, &outs_n, &left, &outs) ==
            Success &&
        outs) {
        int nm = 0;
        XRRMonitorInfo *mons = XRRGetMonitors(dpy, root, True, &nm);
        for (int i = 0; mons && i < nm; i++) {
            if (mons[i].x != ox || mons[i].y != oy || mons[i].width != ow || mons[i].height != oh)
                continue;
            char *name = XGetAtomName(dpy, mons[i].name);
            unsigned long k = 0;
            for (unsigned long off = 0; name && off < outs_n; k++) {
                if (!strcmp((char *)outs + off, name)) {
                    idx = k;
                    break;
                }
                off += strlen((char *)outs + off) + 1;
            }
            if (name)
                XFree(name);
            break;
        }
        if (mons)
            XRRFreeMonitors(mons);
    }
    if (outs)
        XFree(outs);
    int gap = idx < n ? (int)((long *)(void *)gaps)[idx] : 0;
    XFree(gaps);
    return gap < 0 ? 0 : gap;
}

/* Glues the popup to the panel's outer edge aligned with the anchor
 * rect, then clamps it inside the *output* rect (the RandR CRTC
 * xispanel's own panel lives on, per PROTOCOL.md's --output-* flags --
 * never the X screen as a whole, which on a multi-monitor setup spans
 * every output combined and would let the window drift onto a different
 * monitor than the one it was anchored on). Must run after
 * apply_view_mode() has settled which widget group is visible:
 * gtk_widget_size_request() below asks "what size do you actually need
 * right now", which for --calendar mode (no forced minimum, see
 * apply_view_mode()) depends entirely on GtkCalendar's own natural size
 * for the current font/locale -- a hardcoded guess here previously sent
 * part of the calendar off-screen whenever the real requisition came out
 * larger than the guess. */
static void reposition_window(void)
{
    int ww = g_applied_w, wh = g_applied_h;
    int x, y;
    /* RTL: on a top/bottom bar the popup lines up with the anchor's
     * right edge instead, the same way xispanel's own menus do. */
    int along_x = xis_direction_is_rtl() ? g_args.anchor_x + g_args.anchor_w - ww : g_args.anchor_x;
    if (strcmp(g_args.edge, "top") == 0) {
        x = along_x;
        y = g_args.anchor_y + g_args.anchor_h;
    } else if (strcmp(g_args.edge, "bottom") == 0) {
        x = along_x;
        y = g_args.anchor_y - wh;
    } else if (strcmp(g_args.edge, "left") == 0) {
        x = g_args.anchor_x + g_args.anchor_w;
        y = g_args.anchor_y;
    } else {
        x = g_args.anchor_x - ww;
        y = g_args.anchor_y;
    }

    /* Floats like a kiwm window: window_gap away from the bar and from
     * the output's edges. */
    int gap = kiwm_window_gap(g_args.output_x, g_args.output_y, g_args.output_w, g_args.output_h);
    if (strcmp(g_args.edge, "top") == 0)
        y += gap;
    else if (strcmp(g_args.edge, "bottom") == 0)
        y -= gap;
    else if (strcmp(g_args.edge, "left") == 0)
        x += gap;
    else
        x -= gap;

    int min_x = g_args.output_x + gap, max_x = g_args.output_x + g_args.output_w - gap - ww;
    if (max_x < min_x) max_x = min_x;
    if (x < min_x) x = min_x;
    if (x > max_x) x = max_x;

    int min_y = g_args.output_y + gap, max_y = g_args.output_y + g_args.output_h - gap - wh;
    if (max_y < min_y) max_y = min_y;
    if (y < min_y) y = min_y;
    if (y > max_y) y = max_y;

    gtk_window_move(GTK_WINDOW(g_window), x, y);
}

/* The pin button is icon-only: a Cairo pushpin in the theme fg, so it
 * needs no icon theme/stock item (which may not carry a pin at all).
 * Unpinned is an outline pin tilted as if not yet stuck in; pinned is
 * filled and upright. The toggle's own pressed background reinforces
 * the state, and the tooltip/accessible name (update_pin_button())
 * carry the words the old "Fixar"/"Fechar" label used to show. */
static void pin_icon_rounded_rect(cairo_t *cr, double x, double y, double w, double h, double r)
{
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -G_PI / 2, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, G_PI / 2);
    cairo_arc(cr, x + r, y + h - r, r, G_PI / 2, G_PI);
    cairo_arc(cr, x + r, y + r, r, G_PI, 3 * G_PI / 2);
    cairo_close_path(cr);
}

static gboolean on_pin_icon_expose(GtkWidget *w, GdkEventExpose *ev, gpointer data)
{
    (void)data;
    gboolean pinned = g_pin_btn && gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_pin_btn));
    cairo_t *cr = gdk_cairo_create(w->window);
    gdk_cairo_region(cr, ev->region);
    cairo_clip(cr);
    /* No window of its own (see build_ui()): draw in the button's
     * window at this widget's allocation, leaving the button's own
     * background -- including its pressed state -- showing through. */
    cairo_translate(cr, w->allocation.x, w->allocation.y);
    cairo_rectangle(cr, 0, 0, w->allocation.width, w->allocation.height);
    cairo_clip(cr);
    double size = MIN(w->allocation.width, w->allocation.height);
    cairo_translate(cr, (w->allocation.width - size) / 2.0, (w->allocation.height - size) / 2.0);
    cairo_scale(cr, size / 18.0, size / 18.0);
    if (!pinned) {
        cairo_translate(cr, 9, 9);
        cairo_rotate(cr, -0.58);
        cairo_translate(cr, -9, -9);
    }
    /* The buttons are plain GTK2 buttons, so the icon takes the
     * GTK theme's own foreground for the button's state, not the
     * desktop theme's fg -- it has to match the button face it
     * sits on, whatever GTK theme is active. */
    GtkWidget *btn = gtk_widget_get_parent(w);
    GtkStateType state = btn ? GTK_WIDGET_STATE(btn) : GTK_STATE_NORMAL;
    GdkColor *fgc = &w->style->fg[state];
    double a = GTK_WIDGET_SENSITIVE(w) ? 1.0 : 0.45;
    cairo_set_source_rgba(cr, fgc->red / 65535.0, fgc->green / 65535.0,
                          fgc->blue / 65535.0, a);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);

    /* Needle first, so the collar covers its top end. */
    cairo_set_line_width(cr, pinned ? 1.8 : 1.45);
    cairo_move_to(cr, 9, 12.2);
    cairo_line_to(cr, 9, 16.5);
    cairo_stroke(cr);

    /* Head cap. */
    pin_icon_rounded_rect(cr, 5.5, 1.8, 7.0, 3.1, 1.0);
    if (pinned) cairo_fill_preserve(cr);
    cairo_set_line_width(cr, 1.35);
    cairo_stroke(cr);

    /* Tapered body. */
    cairo_move_to(cr, 6.4, 4.9);
    cairo_line_to(cr, 11.6, 4.9);
    cairo_line_to(cr, 10.4, 11.0);
    cairo_line_to(cr, 7.6, 11.0);
    cairo_close_path(cr);
    if (pinned) cairo_fill_preserve(cr);
    cairo_stroke(cr);

    /* Collar the needle comes out of. */
    pin_icon_rounded_rect(cr, 4.9, 11.0, 8.2, 1.8, 0.8);
    if (pinned) cairo_fill_preserve(cr);
    cairo_stroke(cr);

    cairo_destroy(cr);
    return FALSE;
}

/* Tooltip + accessible name for the icon-only pin button, following
 * its toggle state: unpinned offers to pin, pinned offers to close
 * (the second click's meaning -- see on_pin_toggled()). */
static void update_pin_button(void)
{
    if (!g_pin_btn) {
        return;
    }
    if (gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_pin_btn))) {
        gtk_widget_set_tooltip_text(g_pin_btn, _("Fechar o xisserve"));
        xisserve_a11y(g_pin_btn, _("Fechar"), _("Fechar o xisserve"));
    } else {
        gtk_widget_set_tooltip_text(g_pin_btn, _("Manter aberto ao clicar fora"));
        xisserve_a11y(g_pin_btn, _("Fixar"), _("Manter aberto ao clicar fora"));
    }
    if (g_pin_icon) {
        gtk_widget_queue_draw(g_pin_icon);
    }
}

/* Puts the pin back to its default (off, outline pin). Clears
 * g_pinned *before* touching the button, because un-setting an active
 * toggle emits "toggled", and on_pin_toggled() keys its close-the-window
 * branch off g_pinned still being set -- clearing it first is what stops
 * a close from recursing back into another close. */
static void set_pin_window_mode(gboolean pinned); /* defined below, with the EWMH reasoning */

static void reset_pin(void)
{
    g_pinned = FALSE;
    if (!g_pin_btn) {
        return;
    }
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g_pin_btn), FALSE);
    update_pin_button();
}

/* The pin control, shared by every view (see g_header).
 *
 * Unpressed (outline pin, the default) is the popup behavior everything else
 * here is built around: the window auto-dismisses (see
 * on_window_focus_out()) the moment it stops being the focused window --
 * a click on anything else, anywhere on screen. Pressing it suppresses
 * that auto-dismiss and raises the window into the WM's "always above"
 * layer (set_pin_window_mode(), below), so it stays put and other
 * applications can be clicked and typed into normally -- a small
 * always-on-top panel rather than a popup.
 *
 * While pressed the pin is filled/upright and un-pressing it closes the window
 * outright rather than returning to popup mode. That's the useful
 * meaning of the second click: a pinned window is one the user is done
 * with only when they want it gone, and "revert to dismiss-on-next-
 * focus-loss" would otherwise leave it hanging around waiting for a
 * stray click to notice. The pin resets to off on every close (see
 * reset_pin(), called from hide_launcher()), so each open starts in the
 * default popup mode. */
static void on_pin_toggled(GtkToggleButton *btn, gpointer data)
{
    (void)data;
    if (gtk_toggle_button_get_active(btn)) {
        g_pinned = TRUE;
        update_pin_button();
        if (GTK_WIDGET_VISIBLE(g_window)) {
            set_pin_window_mode(TRUE);
        }
        return;
    }
    /* Un-pressed. Either the user clicked the pinned pin (g_pinned still set
     * -- close), or reset_pin() is putting the button back after the
     * window closed some other way (g_pinned already cleared -- nothing
     * left to do). */
    if (g_pinned) {
        hide_launcher();
    }
}

/* Belt-and-suspenders fallback for a pinned window that a WM doesn't
 * actually honor _NET_WM_STATE_ABOVE for: re-raise on the next moment it
 * becomes obscured. A no-op the rest of the time -- the raise itself
 * leaves the window unobscured, so this isn't a fight with the WM's own
 * stacking, just a correction for WMs that ignore the state entirely. */
static gboolean on_window_visibility(GtkWidget *w, GdkEventVisibility *ev, gpointer data)
{
    (void)w;
    (void)data;
    if (g_pinned && ev->state != GDK_VISIBILITY_UNOBSCURED) {
        gdk_window_raise(g_window->window);
    }
    return FALSE;
}

/* g_window is a real WM-managed toplevel at all times now (see the file
 * header) -- this only ever toggles the *pinned* state, which is a matter
 * of standard EWMH hints, not of remapping anything:
 *
 *   - _NET_WM_STATE_ABOVE (gtk_window_set_keep_above()): the explicit
 *     "keep above" request, honored live by any compliant WM without a
 *     remap -- the same mechanism that keeps plasmashell's panel and
 *     kickoff above ordinary windows under kwin. on_window_visibility()
 *     above is the fallback for a WM that doesn't.
 *   - _NET_WM_STATE_STICKY (gtk_window_stick()): visible on every desktop.
 *   - skip-taskbar/skip-pager: set unconditionally at window creation now
 *     (build_ui()), not just while pinned -- an undecorated launcher
 *     popup has no business in a tasklist or pager either way. */
static void set_pin_window_mode(gboolean pinned)
{
    gtk_window_set_keep_above(GTK_WINDOW(g_window), pinned);
    /* Sticky (_NET_WM_STATE_STICKY / all desktops) too: a pinned window
     * that stayed behind on one desktop when the user switched wouldn't
     * be "fixed" in any useful sense. */
    if (pinned) {
        gtk_window_stick(GTK_WINDOW(g_window));
    } else {
        gtk_window_unstick(GTK_WINDOW(g_window));
    }
}

static void leave_current_page(void); /* defined below, next to the page-visibility bookkeeping it owns */
static void save_current_page_size(void); /* defined below, next to the size-persistence it owns */

void xisserve_hide(void)
{
    hide_launcher();
}

unsigned long xisserve_target_window(void)
{
    return g_args.target_window;
}

gboolean xisserve_target_filter(void)
{
    return g_args.target_filter != 0;
}

const char *xisserve_target_scope(void)
{
    return g_args.target_scope;
}

/* What building and showing the popup freed stays resident in glibc's
 * heap (~4 MB after browsing "Todos os Programas"); hand it back once
 * the popup has been closed a moment -- not during the close itself,
 * and not at all if it is reopened first. */
static guint g_trim_id;

static gboolean trim_heap(gpointer data)
{
    (void)data;
    g_trim_id = 0;
    malloc_trim(0);
    return G_SOURCE_REMOVE;
}

static void hide_launcher(void)
{
    /* Before leave_current_page() moves g_shown_page off whatever this
     * is -- see save_current_page_size()'s own comment. */
    save_current_page_size();
    /* A hidden popup is "left" as far as its page is concerned -- the
     * audio mixer's `pactl` poll in particular has no business running
     * against a window nobody can see. */
    leave_current_page();
    /* Same reasoning for the icon fill: there's no point resolving
     * icons for a list nobody can see, and the next open rebuilds it
     * from scratch anyway. */
    xisserve_icon_job_cancel(&g_row_icon_job);
    gtk_widget_hide(g_window);
    if (!g_trim_id)
        g_trim_id = g_timeout_add_seconds(2, trim_heap, NULL);
    /* Every close returns the pin to its default, whichever way the
     * close happened -- the pinned pin, Escape, a focus loss, or the
     * panel button. So the next open is always a plain, non-keep-above
     * popup with the outline pin again. */
    set_pin_window_mode(FALSE);
    reset_pin();
}

/* kiconf matches --tab on the untranslated tab label. */
static void on_edit_clicked(GtkButton *btn, gpointer data)
{
    (void)btn;
    (void)data;
    xis_spawn_detached("kiconf --tab 'Menu de programas'");
    hide_launcher();
}

/* ---- search plugins ------------------------------------------------------- */

/* kSearchPlugins/g_plugin_enabled/load_config() live earlier,
 * right after favorites -- see that section's comment. */

/* Builds a "Name\n<small>subtitle</small>" markup string for one
 * result row. */
static gchar *result_markup(const ResultEntry *e)
{
    gchar *name_esc = g_markup_escape_text(e->name, -1);
    gchar *sub_esc = g_markup_escape_text(e->subtitle, -1);
    gchar *markup = g_strdup_printf("%s\n<small>%s</small>", name_esc, sub_esc);
    g_free(name_esc);
    g_free(sub_esc);
    return markup;
}

/* An IconJob target is the row's index: rows are only ever appended by
 * rebuild_results(), which cancels the job before it clears the store,
 * so an index handed out here still means the same row when it lands. */
static void apply_row_icon(gpointer target, GdkPixbuf *icon, gpointer user_data)
{
    (void)user_data;
    GtkTreeIter it;
    GtkTreePath *path = gtk_tree_path_new_from_indices(GPOINTER_TO_INT(target), -1);
    if (gtk_tree_model_get_iter(GTK_TREE_MODEL(g_view_store), &it, path)) {
        gtk_list_store_set(g_view_store, &it, VCOL_ICON, icon, -1);
    }
    gtk_tree_path_free(path);
}

static void append_result_row(GtkListStore *store, ResultEntry *e)
{
    gchar *markup = result_markup(e);
    gchar *grid_markup = g_markup_escape_text(e->name, -1);
    GtkTreeIter it;
    gtk_list_store_append(store, &it);

    /* Already resolved (a plugin's own icon, or anything drawn earlier
     * this session) goes straight in; the rest is queued so the list
     * appears now and its icons catch up over the next few frames. */
    if (!e->icon && !xisserve_icon_resolved(e->icon_spec, &e->icon) && g_row_icon_job) {
        gint row = gtk_tree_model_iter_n_children(GTK_TREE_MODEL(store), NULL) - 1;
        xisserve_icon_job_add(g_row_icon_job, e, GINT_TO_POINTER(row));
    }
    gtk_list_store_set(store, &it, VCOL_ICON, e->icon, VCOL_MARKUP, markup, VCOL_ENTRY, e, VCOL_GRIDMARKUP, grid_markup, -1);
    g_free(markup);
    g_free(grid_markup);
}

/* The single source of truth for what the right pane shows: search mode
 * (query non-empty) filters every scanned app by name and runs every
 * plugin against the query, full width, category pane hidden; category
 * mode (query empty) lists only g_selected_category's apps, split with
 * the category pane. Called on every keystroke, every category
 * selection/hover change, and after a favorite toggle. */
static void select_result_path(GtkTreePath *path); /* defined below, by on_tree_button_press() */

static gboolean g_rebuilding;

static void rebuild_results(void)
{
    g_rebuilding = TRUE;
    const char *query = gtk_entry_get_text(GTK_ENTRY(g_entry));
    gboolean searching = query && *query;

    /* Before the store is cleared and the plugin results freed: the
     * pending job borrows both. */
    xisserve_icon_job_cancel(&g_row_icon_job);
    gtk_list_store_clear(g_view_store);
    if (g_hovered_result_path) {
        gtk_tree_path_free(g_hovered_result_path);
        g_hovered_result_path = NULL;
    }

    for (guint i = 0; i < g_plugin_results->len; i++) result_entry_free(g_ptr_array_index(g_plugin_results, i));
    g_ptr_array_set_size(g_plugin_results, 0);

    g_row_icon_job = xisserve_icon_job_new(apply_row_icon, NULL);

    if (searching) {
        gtk_widget_hide(g_cat_scroll);
        gchar *ql = g_utf8_casefold(query, -1);
        /* Name matches first, then apps matching only by description/keywords
         * (typing "piano" finds VMPK, as in kickoff). */
        for (int pass = 0; pass < 2; pass++) {
            for (guint i = 0; i < g_apps->len; i++) {
                ResultEntry *e = g_ptr_array_index(g_apps, i);
                gchar *nl = g_utf8_casefold(e->name, -1);
                gboolean by_name = strstr(nl, ql) != NULL;
                g_free(nl);
                if (pass == 0) {
                    if (by_name) append_result_row(g_view_store, e);
                } else if (!by_name && e->keywords[0]) {
                    gchar *kl = g_utf8_casefold(e->keywords, -1);
                    if (strstr(kl, ql)) append_result_row(g_view_store, e);
                    g_free(kl);
                }
            }
        }
        g_free(ql);
        for (int i = 0; i < N_SEARCH_PLUGINS; i++) {
            if (g_plugin_enabled[i]) kSearchPlugins[i].search(query, g_plugin_results);
        }
        for (guint i = 0; i < g_plugin_results->len; i++) {
            append_result_row(g_view_store, g_ptr_array_index(g_plugin_results, i));
        }
    } else if (strcmp(g_selected_category, "favorites") == 0) {
        /* The user's own order (see move_favorite()), not scan order. */
        gtk_widget_show(g_cat_scroll);
        for (guint f = 0; f < g_favorites_order->len; f++) {
            const char *id = g_ptr_array_index(g_favorites_order, f);
            for (guint i = 0; i < g_apps->len; i++) {
                ResultEntry *e = g_ptr_array_index(g_apps, i);
                if (strcmp(e->id, id) == 0) {
                    append_result_row(g_view_store, e);
                    break;
                }
            }
        }
    } else {
        gtk_widget_show(g_cat_scroll);
        for (guint i = 0; i < g_apps->len; i++) {
            ResultEntry *e = g_ptr_array_index(g_apps, i);
            gboolean include;
            if (strcmp(g_selected_category, "all") == 0) include = TRUE;
            else include = strcmp(e->category_key, g_selected_category) == 0;
            if (include) append_result_row(g_view_store, e);
        }
    }

    xisserve_icon_job_start(&g_row_icon_job);

    GtkTreeIter first;
    if (gtk_tree_model_get_iter_first(GTK_TREE_MODEL(g_view_store), &first)) {
        GtkTreePath *p = gtk_tree_model_get_path(GTK_TREE_MODEL(g_view_store), &first);
        select_result_path(p);
        gtk_tree_path_free(p);
    }
    g_rebuilding = FALSE;
}

/* See xisserve.h. The publish that calls this runs from idle, never
 * from inside rebuild_results(), but the guard keeps that an
 * invariant rather than an assumption. */
void xisserve_refresh_search_results(void)
{
    if (g_rebuilding || !g_window || !GTK_WIDGET_VISIBLE(g_window) ||
        g_shown_page != PAGE_LAUNCHER || !g_entry)
        return;
    const char *query = gtk_entry_get_text(GTK_ENTRY(g_entry));
    if (query && *query)
        rebuild_results();
}

static void on_grid_toggle(GtkToggleButton *btn, gpointer data); /* defined below */

/* Shows exactly one of g_result_list_scroll/g_result_grid_scroll and
 * keeps the header toggle button's label/state and the icon view's
 * column count in sync with g_grid_mode/g_grid_columns -- called after
 * every g_grid_mode change (the toggle button) and after every
 * load_config() (grid_columns can change from under a running daemon).
 * A no-op before build_ui() has run (config is loaded once before the
 * first show_launcher(), which is before any widget exists). */
static void apply_grid_mode(void)
{
    if (!g_result_list_scroll) return;
    gtk_icon_view_set_columns(GTK_ICON_VIEW(g_iconview), g_grid_columns);
    if (g_grid_mode) {
        gtk_widget_hide(g_result_list_scroll);
        gtk_widget_show(g_result_grid_scroll);
    } else {
        gtk_widget_hide(g_result_grid_scroll);
        gtk_widget_show(g_result_list_scroll);
    }
    g_signal_handlers_block_by_func(g_grid_toggle_btn, on_grid_toggle, NULL);
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g_grid_toggle_btn), g_grid_mode);
    gtk_button_set_label(GTK_BUTTON(g_grid_toggle_btn), g_grid_mode ? "Lista" : "Grade");
    g_signal_handlers_unblock_by_func(g_grid_toggle_btn, on_grid_toggle, NULL);
}

static void on_grid_toggle(GtkToggleButton *btn, gpointer data)
{
    (void)data;
    g_grid_mode = gtk_toggle_button_get_active(btn);
    state_set_int("launcher_grid", g_grid_mode ? 1 : 0);
    apply_grid_mode();
    /* Clicking a GtkButton grabs keyboard focus onto it like any other
     * focusable widget -- without this, Up/Down/Left/Right (and typing)
     * silently stop reaching g_entry until the user clicks back into it,
     * which looks exactly like "the grid doesn't respond to the arrow
     * keys" right after switching view modes. */
    gtk_widget_grab_focus(g_entry);
}

/* Shows exactly one of the mutually-exclusive widget groups build_ui()
 * packed into the same vbox: the launcher's entry+content+footer, or a
 * single page's root (see g_pages / PROTOCOL.md's mode flags). The
 * launcher keeps its own fixed WIN_WIDTH/WIN_HEIGHT floor (the
 * split-pane layout is designed around it); a page gets whatever floor
 * its g_pages row asks for, or none at all (0/0 -- the calendar), in
 * which case the window ends up exactly that widget's natural size for
 * the active font/locale. This function is also what sets g_applied_w/h
 * to the real size just asked for (natural/floor, or a saved size grown
 * past it); reposition_window() (called right after this, in
 * show_launcher()) anchors against those rather than guessing, which is
 * what actually keeps the window fully inside its output.
 *
 * Must run *after* gtk_widget_show_all(g_window) in show_launcher():
 * show_all() sets every child visible unconditionally, so these hide()
 * calls have to come later to stick. */
/* The launcher's own header title: the user's real name (GECOS's "Full
 * Name" field, up to its first comma -- the rest is office/phone/etc,
 * rarely filled in and not a name), falling back to the login name when
 * GECOS has nothing usable. Resolved once and cached -- neither changes
 * while xisserve is running. */
static const char *launcher_display_name(void)
{
    static char name[128];
    static gboolean resolved;
    if (resolved) {
        return name;
    }
    resolved = TRUE;
    name[0] = 0;
    struct passwd *pw = getpwuid(getuid());
    if (pw && pw->pw_gecos && pw->pw_gecos[0]) {
        size_t len = strcspn(pw->pw_gecos, ",");
        if (len > 0) {
            if (len >= sizeof(name)) {
                len = sizeof(name) - 1;
            }
            memcpy(name, pw->pw_gecos, len);
            name[len] = 0;
        }
    }
    if (!name[0] && pw && pw->pw_name) {
        snprintf(name, sizeof(name), "%s", pw->pw_name);
    }
    if (!name[0]) {
        snprintf(name, sizeof(name), "In\xc3\xad" "cio");
    }
    return name;
}

/* Left of g_pin_btn in the shared header -- the empty space there
 * otherwise says nothing about which screen is open. The user's own name
 * on the default launcher view (there's no other natural title for it),
 * or the active page's own title (g_pages[].title) on any page. */
/* The header title is drawn by hand, not a GtkLabel: the theme's
 * title_shadow=/title_outline= (passed by xispanel, see LaunchArgs)
 * have no label equivalent. Same technique and draw order as
 * xispanel's pango_show_text_boxed() and kiwm's title text: shadow,
 * outline stroke, fill on top. */
static char g_header_title_text[256];

static PangoLayout *header_title_layout(GtkWidget *w, int max_w)
{
    PangoLayout *layout = gtk_widget_create_pango_layout(w, g_header_title_text);
    PangoFontDescription *desc = pango_font_description_new();
    pango_font_description_set_family(desc, g_args.font[0] ? g_args.font : "sans-serif");
    if (g_args.font_size > 0) pango_font_description_set_absolute_size(desc, g_args.font_size * PANGO_SCALE);
    if (g_args.font_weight > 0) pango_font_description_set_weight(desc, (PangoWeight)g_args.font_weight);
    pango_layout_set_font_description(layout, desc);
    pango_font_description_free(desc);
    if (max_w > 0) {
        pango_layout_set_width(layout, max_w * PANGO_SCALE);
        pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_END);
    }
    return layout;
}

static void header_title_size_request(GtkWidget *w, GtkRequisition *req, gpointer data)
{
    (void)data;
    PangoLayout *layout = header_title_layout(w, 0);
    int lw, lh;
    pango_layout_get_pixel_size(layout, &lw, &lh);
    g_object_unref(layout);
    /* Room for the shadow/outline outside the glyph box. */
    int extra = 0;
    if (g_args.title_shadow[0] && strcmp(g_args.title_shadow, "none") != 0) {
        extra += (int)(g_args.title_shadow_dx < 0 ? -g_args.title_shadow_dx : g_args.title_shadow_dx + 0.999);
    }
    if (g_args.title_outline[0] && strcmp(g_args.title_outline, "none") != 0 && g_args.title_outline_width > 0) {
        extra += (int)(g_args.title_outline_width * 2 + 0.999);
    }
    req->width = lw + extra;
    req->height = lh + extra;
}

static gboolean header_title_expose(GtkWidget *w, GdkEventExpose *ev, gpointer data)
{
    (void)ev;
    (void)data;
    cairo_t *cr = gdk_cairo_create(w->window);
    /* A drawing area has its own window, unlike the label this
     * replaced: paint the panel bg first or GTK's theme bg shows
     * through behind the title. */
    double br, bgc, bb, ba;
    hex_to_rgba(g_args.bg, &br, &bgc, &bb, &ba);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_rgba(cr, br, bgc, bb, ba);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
    PangoLayout *layout = header_title_layout(w, w->allocation.width);
    int lw, lh;
    pango_layout_get_pixel_size(layout, &lw, &lh);
    double x = 0, y = (w->allocation.height - lh) / 2.0;
    double r, g, b, a;
    if (g_args.title_shadow[0] && strcmp(g_args.title_shadow, "none") != 0) {
        hex_to_rgba(g_args.title_shadow, &r, &g, &b, &a);
        cairo_set_source_rgba(cr, r, g, b, a);
        cairo_move_to(cr, x + g_args.title_shadow_dx, y + g_args.title_shadow_dy);
        pango_cairo_show_layout(cr, layout);
    }
    if (g_args.title_outline[0] && strcmp(g_args.title_outline, "none") != 0 && g_args.title_outline_width > 0) {
        hex_to_rgba(g_args.title_outline, &r, &g, &b, &a);
        cairo_set_source_rgba(cr, r, g, b, a);
        cairo_set_line_width(cr, g_args.title_outline_width);
        cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
        cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
        cairo_move_to(cr, x, y);
        pango_cairo_layout_path(cr, layout);
        cairo_stroke(cr);
    }
    hex_to_rgba(g_args.fg, &r, &g, &b, &a);
    cairo_set_source_rgba(cr, r, g, b, a);
    cairo_move_to(cr, x, y);
    pango_cairo_show_layout(cr, layout);
    g_object_unref(layout);
    cairo_destroy(cr);
    return FALSE;
}

static void update_header_title(void)
{
    const char *text = g_args.page == PAGE_LAUNCHER ? launcher_display_name() : page_title(g_args.page);
    snprintf(g_header_title_text, sizeof(g_header_title_text), "%s", text);
    if (g_header_title) {
        gtk_widget_queue_resize(g_header_title);
        gtk_widget_queue_draw(g_header_title);
    }
    /* The window has no title of its own (it's a popup), so without this
     * a screen reader announces an unnamed frame. */
    xisserve_a11y(g_window, g_args.page == PAGE_LAUNCHER ? _("Menu de programas") : page_title(g_args.page), NULL);
}

void xisserve_header_set_action(GtkWidget *w)
{
    if (!g_header_action) {
        return;
    }
    GList *children = gtk_container_get_children(GTK_CONTAINER(g_header_action));
    for (GList *l = children; l; l = l->next) {
        if (l->data != w) {
            gtk_container_remove(GTK_CONTAINER(g_header_action), GTK_WIDGET(l->data));
        }
    }
    g_list_free(children);
    if (w && gtk_widget_get_parent(w) != g_header_action) {
        gtk_box_pack_start(GTK_BOX(g_header_action), w, FALSE, FALSE, 0);
    }
    if (w) {
        gtk_widget_show(w);
        gtk_widget_show(g_header_action);
    } else {
        gtk_widget_hide(g_header_action);
    }
}

/* ---- per-page window size persistence -------------------------------------
 *
 * Now that the window is genuinely resizable (see the file header), a
 * size the user drags into place should survive the next open -- each
 * page/launcher view remembers its own, since a wide network page and a
 * tall calendar have nothing in common size-wise.
 *
 * A separate file, "xisserve-sizes.conf" next to xisserve.conf, one
 * "flag\twidth\theight" line per view (same tab-delimited shape, but
 * written by xisserve itself rather than hand-edited -- like
 * xisserve-favorites.conf). Loaded lazily on first use rather than from
 * main(): nothing before the first apply_view_mode() needs it. */
static GHashTable *g_sizes; /* flag -> "width\theight" string, both owned */

static void sizes_path(char *out, size_t outsz)
{
    const char *xdg_config = getenv("XDG_CONFIG_HOME");
    if (xdg_config && *xdg_config) {
        mkdir(xdg_config, 0700);
        snprintf(out, outsz, "%s/xisserve-sizes.conf", xdg_config);
        return;
    }
    const char *home = getenv("HOME");
    char configdir[PATH_MAX - 64]; /* room for "/<name>.conf" after it */
    snprintf(configdir, sizeof(configdir), "%s/.config", home ? home : "");
    mkdir(configdir, 0700);
    snprintf(out, outsz, "%s/xisserve-sizes.conf", configdir);
}

static void ensure_sizes_loaded(void)
{
    if (g_sizes) return;
    g_sizes = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);

    char path[PATH_MAX];
    sizes_path(path, sizeof(path));
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        size_t l = strlen(line);
        while (l > 0 && (line[l - 1] == '\n' || line[l - 1] == '\r')) line[--l] = 0;
        char *tab1 = strchr(line, '\t');
        if (!tab1) continue;
        *tab1 = 0;
        int w = 0, h = 0;
        if (sscanf(tab1 + 1, "%d\t%d", &w, &h) == 2 && w > 0 && h > 0) {
            g_hash_table_insert(g_sizes, g_strdup(line), g_strdup_printf("%d\t%d", w, h));
        }
    }
    fclose(f);
}

static void save_sizes(void)
{
    char path[PATH_MAX];
    sizes_path(path, sizeof(path));
    FILE *f = fopen(path, "w");
    if (!f) {
        perror("xisserve: save sizes");
        return;
    }
    GHashTableIter it;
    gpointer key, value;
    g_hash_table_iter_init(&it, g_sizes);
    while (g_hash_table_iter_next(&it, &key, &value)) {
        fprintf(f, "%s\t%s\n", (const char *)key, (const char *)value);
    }
    fclose(f);
}

static const char *page_size_key(int page)
{
    return page == PAGE_LAUNCHER ? "launcher" : g_pages[page].flag;
}

static gboolean get_saved_size(const char *key, int *w, int *h)
{
    ensure_sizes_loaded();
    const char *val = g_hash_table_lookup(g_sizes, key);
    return val && sscanf(val, "%d\t%d", w, h) == 2;
}

static void set_saved_size(const char *key, int w, int h)
{
    ensure_sizes_loaded();
    g_hash_table_insert(g_sizes, g_strdup(key), g_strdup_printf("%d\t%d", w, h));
    save_sizes();
}

/* Remembers whichever page/view is on screen right now, before it stops
 * being current -- called from both show_launcher() (about to switch to
 * a different page) and hide_launcher() (about to close), right before
 * leave_current_page() moves g_shown_page off it. A no-op while nothing
 * is actually mapped (startup, or a redundant second call). */
static void save_current_page_size(void)
{
    if (!GTK_WIDGET_VISIBLE(g_window)) return;
    int w, h;
    gtk_window_get_size(GTK_WINDOW(g_window), &w, &h);
    set_saved_size(page_size_key(g_shown_page), w, h);
}

/* Where a page swapped in place still has to be grown to -- see
 * on_window_configure(). */
static int g_want_w, g_want_h, g_resize_retries;

static void apply_view_mode(void)
{
    update_header_title();

    gboolean launcher = g_args.page == PAGE_LAUNCHER;

    for (int i = 0; i < g_n_pages; i++) {
        if (!g_page_roots[i]) continue;
        gboolean active = !launcher && i == g_args.page;
        if (active) {
            gtk_widget_show(g_page_roots[i]);
        } else {
            gtk_widget_hide(g_page_roots[i]);
        }
    }

    if (launcher) {
        gtk_widget_set_size_request(g_window, WIN_WIDTH, WIN_HEIGHT);
    } else {
        const XisservePage *p = &g_pages[g_args.page];
        gtk_widget_set_size_request(g_window, p->min_width ? p->min_width : -1, p->min_height ? p->min_height : -1);
    }
    if (launcher) {
        gtk_widget_show(g_entry);
        gtk_widget_show(g_content_box);
        gtk_widget_show(g_footer_sep);
        gtk_widget_show(g_footer);
        gtk_widget_show(g_grid_toggle_btn);
        gtk_widget_show(g_edit_btn);
    } else {
        gtk_widget_hide(g_entry);
        gtk_widget_hide(g_content_box);
        gtk_widget_hide(g_footer_sep);
        gtk_widget_hide(g_footer);
        gtk_widget_hide(g_grid_toggle_btn);
        gtk_widget_hide(g_edit_btn);
    }

    /* set_size_request() alone only changes what GTK's layout engine
     * will *ask for* on the next negotiation -- it doesn't shrink an
     * already-mapped, already-allocated toplevel back down by itself
     * (nothing re-triggers that negotiation just because a minimum was
     * lowered). gtk_window_resize() asks the WM for the size we now know
     * is right; kiwm (like any WM) honors a client's own resize request
     * immediately when nothing else is fighting over that window's
     * geometry, which is the case here.
     *
     * A saved size (see save_current_page_size()) only ever grows this
     * past the natural/floor requisition just computed, never shrinks it
     * below -- a page's own minimum is still a minimum regardless of what
     * got saved for it under, say, a since-shrunk font or output. */
    GtkRequisition req;
    gtk_widget_size_request(g_window, &req);
    int want_w = req.width, want_h = req.height;
    int saved_w, saved_h;
    if (get_saved_size(page_size_key(g_args.page), &saved_w, &saved_h)) {
        if (saved_w > want_w) want_w = saved_w;
        if (saved_h > want_h) want_h = saved_h;
    }
    g_applied_w = want_w;
    g_applied_h = want_h;
    gtk_window_resize(GTK_WINDOW(g_window), want_w, want_h);
    g_want_w = want_w;
    g_want_h = want_h;
    g_resize_retries = GTK_WIDGET_MAPPED(g_window) ? 3 : 0;
}

static void leave_current_page(void)
{
    if (g_shown_page >= 0 && g_pages[g_shown_page].on_hide) {
        g_pages[g_shown_page].on_hide();
    }
    g_shown_page = PAGE_LAUNCHER;
}

/* GTK2's set_size_request() on the window replaces its requisition, so
 * apply_view_mode()'s measurement can come out as the page's minimum
 * while the real allocation grows to the content's natural width (a wide
 * header or list): reposition_window() then clamped with the smaller
 * number and the popup hung off the output's edge. Right after a show,
 * the size the window actually got is the one to clamp with. Only then:
 * later configures are the user resizing, which must not snap it back. */
static gboolean on_window_configure(GtkWidget *w, GdkEventConfigure *ev, gpointer data)
{
    (void)w;
    (void)data;
    /* A page swapped in place on an already-mapped window: GTK folds the
     * new minimum into the pending configure and can drop the *grow* to
     * the page's saved size, leaving whatever the previous page had
     * (racy). Ask again whenever a configure lands short of the wanted
     * size, a few times at most so a later user resize isn't fought. */
    if (g_resize_retries > 0 && (ev->width < g_want_w || ev->height < g_want_h)) {
        g_resize_retries--;
        gtk_window_resize(GTK_WINDOW(g_window), g_want_w, g_want_h);
        return FALSE;
    }
    if (g_get_monotonic_time() - g_shown_at_us > 1000000)
        return FALSE;
    if (ev->width == g_applied_w && ev->height == g_applied_h)
        return FALSE;
    g_applied_w = ev->width;
    g_applied_h = ev->height;
    reposition_window();
    return FALSE;
}

static gboolean warm_recent_xbel_idle(gpointer data)
{
    (void)data;
    xisserve_load_recent_xbel();
    return FALSE;
}

/* Resolve the favorites' icons before the window is presented, so the
 * first open of the daemon's life does not show names first and icons
 * trickling in over the next frames. Favorites are the first thing on
 * screen and there are only a handful, so paying their resolve cost
 * up front (a few ms each, disk-cached after the first session) is
 * cheaper than the blank-icon flash; everything else still fills in
 * progressively via the IconJob. Later opens hit the in-memory cache
 * and this is a walk over the favorites list. */
static void prewarm_favorite_icons(void)
{
    if (!g_apps || !g_favorites_order)
        return;
    for (guint f = 0; f < g_favorites_order->len; f++) {
        const char *id = g_ptr_array_index(g_favorites_order, f);
        for (guint i = 0; i < g_apps->len; i++) {
            ResultEntry *e = g_ptr_array_index(g_apps, i);
            if (strcmp(e->id, id) == 0) {
                if (!e->icon && e->icon_spec[0])
                    e->icon = xisserve_resolve_icon(e->icon_spec, XISSERVE_ICON_PX);
                break;
            }
        }
    }
}

static void show_launcher(void)
{
    if (g_hovered_cat_path) {
        gtk_tree_path_free(g_hovered_cat_path);
        g_hovered_cat_path = NULL;
    }
    if (g_hovered_result_path) {
        gtk_tree_path_free(g_hovered_result_path);
        g_hovered_result_path = NULL;
    }

    /* Before leave_current_page() moves g_shown_page off whatever this
     * is -- covers an in-place page swap on an already-visible window,
     * not just a real close (hide_launcher() covers that case). */
    save_current_page_size();
    leave_current_page();
    load_config(); /* before either branch -- pages read settings too, see rescan_apps() */

    if (g_args.page == PAGE_LAUNCHER) {
        /* Start the kistory log's sliced parse now, while the user is
         * still looking at the favorites, instead of on the first
         * search keystroke it can answer. */
        for (int i = 0; i < N_SEARCH_PLUGINS; i++) {
            if (!g_plugin_enabled[i]) continue;
            if (!strcmp(kSearchPlugins[i].name, "kistory"))
                plugin_kistory_warm();
            else if (!strcmp(kSearchPlugins[i].name, "globalmenu"))
                plugin_globalmenu_warm();
        }
        /* Same idea for recently-used.xbel: its first parse (stat per
         * bookmark) otherwise lands on the first search keystroke --
         * measured ~20ms at 2000 bookmarks, once per daemon. From
         * idle, after the window is up; the cache makes later shows
         * a stat. */
        g_idle_add(warm_recent_xbel_idle, NULL);
        rescan_apps();
        prewarm_favorite_icons();
        gtk_entry_set_text(GTK_ENTRY(g_entry), "");
        snprintf(g_selected_category, sizeof(g_selected_category), "favorites");

        GtkTreeIter cat_it;
        if (gtk_tree_model_get_iter_first(GTK_TREE_MODEL(g_cat_store), &cat_it)) {
            gtk_tree_selection_select_iter(gtk_tree_view_get_selection(GTK_TREE_VIEW(g_cat_treeview)), &cat_it);
        }
        rebuild_results();
    } else {
        /* First visit to this page in the daemon's life: build it now,
         * rather than at startup -- see build_ui()'s comment. Before
         * on_show(), which fills the (now-existing) widgets with current
         * data. */
        ensure_page_built(g_args.page);
        /* Before apply_view_mode(): a page's on_show() is what fills it
         * with current data, and the window is sized from the result. */
        if (g_pages[g_args.page].on_show) g_pages[g_args.page].on_show();
        g_shown_page = g_args.page;
    }

    /* Not show_all(g_window) while it is unmapped: that maps the window
     * before it has its size or position, and the WM places it centred at
     * the default size -- the flash in the middle of the screen before it
     * jumps to the anchor. Showing only the children lets size_request()
     * measure them; the window itself is mapped by present() below, already
     * sized and moved. */
    if (GTK_WIDGET_MAPPED(g_window))
        gtk_widget_show_all(g_window);
    else
        gtk_widget_show_all(gtk_bin_get_child(GTK_BIN(g_window)));
    apply_view_mode();
    apply_grid_mode(); /* after show_all(), which would otherwise re-show the losing one; grid_columns (and, once, grid) can change out from under a running daemon */
    reposition_window(); /* after apply_view_mode() -- needs its real, now-settled size */
    g_shown_at_us = g_get_monotonic_time();
    if (g_trim_id) {
        g_source_remove(g_trim_id);
        g_trim_id = 0;
    }
    gtk_window_present(GTK_WINDOW(g_window));
    gdk_window_raise(g_window->window);
    gdk_window_focus(g_window->window, GDK_CURRENT_TIME);
    gtk_widget_grab_focus(g_args.page == PAGE_LAUNCHER ? g_entry : g_page_roots[g_args.page]);
}

/* What a later invocation asking for g_args.page should do to a window
 * that may already be up. Toggling is only right when the same view is
 * asked for twice -- that's "the user pressed the same panel button
 * again", and closing is what they meant. A *different* page while one
 * is showing is a different widget being used, and swapping the content
 * in place is both what the user asked for and one click cheaper than
 * making them dismiss the old page first. */
static void toggle_visibility(void)
{
    if (!GTK_WIDGET_VISIBLE(g_window)) {
        show_launcher();
    } else if (g_args.page != g_shown_page) {
        show_launcher(); /* re-runs the whole show path against the new page */
    } else {
        hide_launcher();
    }
}

/* Whose death should close this popup, as told to us by --watch-pid.
 *
 * It has to be told: there is no way left to *infer* it. A xisserve
 * launched by a panel widget is deliberately not a descendant of that
 * panel at all -- shared/xis_spawn.c double-forks it and puts it in its
 * own systemd scope, so getppid() reads as init/systemd --user, and
 * there's no `sh -c` stub to climb past either (this used to guess by
 * doing exactly that, which silently degraded into "watch systemd --user
 * forever" once the launch path stopped leaving those breadcrumbs).
 *
 * Absent or unparseable means no watch at all -- right for a xisserve
 * started by hand, or by a WM's own keybinding, where there is no panel
 * whose lifetime this popup belongs to. Parsed straight off argv rather
 * than through parse_argv()/LaunchArgs: it's a property of *this*
 * process, not of the popup being requested, so it has no business
 * travelling over the socket to an already-running instance. */
static pid_t parse_watch_pid(int argc, char **argv)
{
    const char *flag = "--watch-pid=";
    size_t flag_len = strlen(flag);
    for (int i = 1; i < argc; i++) {
        if (strncmp(argv[i], flag, flag_len) != 0) continue;
        long v = strtol(argv[i] + flag_len, NULL, 10);
        if (v > 1) return (pid_t)v;
    }
    return 0;
}

/* Polled rather than event-driven: there's no portable "notify me when
 * this other process exits" primitive (Linux's PR_SET_PDEATHSIG only
 * covers one's own direct parent, which per parse_watch_pid() above is
 * never the panel here, and still just delivers a signal we'd have to
 * poll for regardless). */
static gboolean check_parent_alive(gpointer data)
{
    (void)data;
    if (kill(g_watch_pid, 0) != 0 && errno == ESRCH) {
        gtk_main_quit();
    }
    return TRUE;
}

/* ---- power actions -------------------------------------------------------- */

/* Footer button glyphs, drawn in Cairo like the pin (no icon theme). */
enum {
    POWER_ICON_SHUTDOWN,
    POWER_ICON_REBOOT,
    POWER_ICON_SUSPEND,
    POWER_ICON_LOGOUT,
    POWER_ICON_SWITCH_USER,
    POWER_ICON_LOCK,
};

typedef struct {
    const char *label;
    int icon; /* POWER_ICON_* */
    const char *probe_bin; /* one of these "|"-separated names must resolve via $PATH for this
                            * button to be shown; NULL = always shown */
    const char *cmd;       /* shell command run (after confirmation) on click; NULL = stub, no action yet */
    const char *confirm_msg;
} PowerAction;

/* systemd-logind's `systemctl` covers shutdown/reboot/suspend on any
 * systemd system without needing a desktop-specific tool, and elogind's
 * `loginctl` (Devuan and other non-systemd systems) takes the same
 * verbs -- the buttons probe for either and the commands fall back the
 * same way kiconfd's lidpower already does; "Bloquear tela"
 * runs kilock (i3lock) directly, so it works without logind too;
 * "Trocar usuario" only has a real answer under LightDM's `dm-tool`. Both
 * are hidden unless their tool is actually installed.
 *
 * "Sair" (logout) has no generic single command for a WM-agnostic session
 * like this one, so it targets kisession directly instead. The signal is
 * kisession's polite logout (see kisession.c): SIGUSR1
 * asks every ordinary window to close, so an app can offer to save, and
 * ends the session once none is left, stopping every service in reverse
 * start order. kisession.pid (written at startup, see
 * write_pidfile()) is how a process with no other relationship to it
 * finds its pid. Silent no-op (both `cat` and `kill` errors redirected)
 * when kisession isn't running -- e.g. xisserve started by hand outside
 * a KiDesktop session -- rather than surfacing a confusing error for a
 * button that's always shown. */
#define KISESSION_RT "${XDG_RUNTIME_DIR:-/tmp}"
/* Poweroff/reboot go through kisession too (the follow-up it runs once
 * every window agreed to close -- see kisession.c); straight to systemctl
 * only when kisession isn't there to ask. */
#define KISESSION_THEN(action)                                                                         \
    "echo " action " > \"" KISESSION_RT "/kisession.after\"; "                                         \
    "kill -USR1 \"$(cat \"" KISESSION_RT "/kisession.pid\" 2>/dev/null)\" 2>/dev/null "               \
    "|| { rm -f \"" KISESSION_RT "/kisession.after\"; systemctl " action " || loginctl " action "; }"
static const PowerAction kPowerActions[] = {
    {N_("Desligar"), POWER_ICON_SHUTDOWN, "systemctl|loginctl", KISESSION_THEN("poweroff"), N_("Desligar o computador agora?")},
    {N_("Reiniciar"), POWER_ICON_REBOOT, "systemctl|loginctl", KISESSION_THEN("reboot"), N_("Reiniciar o computador agora?")},
    {N_("Suspender"), POWER_ICON_SUSPEND, "systemctl|loginctl", "systemctl suspend || loginctl suspend || pm-suspend",
     N_("Suspender o computador agora?")},
    {N_("Sair"), POWER_ICON_LOGOUT, NULL,
     "rm -f \"" KISESSION_RT "/kisession.after\"; "
     "kill -USR1 \"$(cat \"" KISESSION_RT "/kisession.pid\" 2>/dev/null)\" 2>/dev/null",
     N_("Encerrar a sessao atual?")},
    {N_("Trocar usuario"), POWER_ICON_SWITCH_USER, "dm-tool", "dm-tool switch-to-greeter", N_("Trocar de usuario agora?")},
    {N_("Bloquear tela"), POWER_ICON_LOCK, "kilock", "kilock", N_("Bloquear a tela agora?")},
};
#define N_POWER_ACTIONS ((int)(sizeof(kPowerActions) / sizeof(kPowerActions[0])))

/* Shared with session.c's --session picker -- see xisserve.h. `parent`
 * (may be NULL) only sets the confirm dialog's transient-for, so it stays
 * above whichever window asked for it. */
int xisserve_n_power_actions(void)
{
    return N_POWER_ACTIONS;
}

gboolean xisserve_power_action_visible(int i)
{
    const PowerAction *action = &kPowerActions[i];
    if (!action->probe_bin) return TRUE;
    gchar **names = g_strsplit(action->probe_bin, "|", -1);
    gboolean found = FALSE;
    for (int n = 0; names[n] && !found; n++) {
        gchar *path = g_find_program_in_path(names[n]);
        found = path != NULL;
        g_free(path);
    }
    g_strfreev(names);
    return found;
}

const char *xisserve_power_action_label(int i)
{
    return _(kPowerActions[i].label);
}

gboolean xisserve_power_action_run(int i, GtkWidget *parent)
{
    const PowerAction *action = &kPowerActions[i];

    GtkWidget *dialog = gtk_message_dialog_new(parent ? GTK_WINDOW(parent) : NULL, GTK_DIALOG_MODAL,
                                                GTK_MESSAGE_QUESTION, GTK_BUTTONS_YES_NO, "%s", _(action->confirm_msg));
    gtk_window_set_title(GTK_WINDOW(dialog), _(action->label));
    gint resp = gtk_dialog_run(GTK_DIALOG(dialog));
    gtk_widget_destroy(dialog);

    if (resp == GTK_RESPONSE_YES && action->cmd) {
        /* Ending the session (poweroff, reboot, logout); suspend, switch
         * user and lock keep it. */
        if (i <= 1 || !strcmp(action->label, "Sair")) {
            /* The sleep lets the sound play before the audio server goes. */
            char cmd[512];
            snprintf(cmd, sizeof(cmd), "xis-sound logout; sleep 2; %s", action->cmd);
            run_detached(cmd);
        } else {
            run_detached(action->cmd);
        }
        return TRUE;
    }
    return FALSE;
}

static void on_power_button_clicked(GtkWidget *btn, gpointer user_data)
{
    (void)btn;
    int idx = GPOINTER_TO_INT(user_data);
    hide_launcher();
    xisserve_power_action_run(idx, NULL);
}

/* The footer buttons are icon-only, right-aligned: a Cairo glyph in the
 * theme fg per action (same treatment as the pin), with the action's
 * name in the tooltip/accessible name instead of a text label. Drawn on
 * an 18-unit grid scaled to the allocation. */
static gboolean on_power_icon_expose(GtkWidget *w, GdkEventExpose *ev, gpointer user_data)
{
    int icon = GPOINTER_TO_INT(user_data);
    cairo_t *cr = gdk_cairo_create(w->window);
    gdk_cairo_region(cr, ev->region);
    cairo_clip(cr);
    /* No window of its own (see build_ui()): draw in the button's
     * window at this widget's allocation, leaving the button's own
     * background showing through. */
    cairo_translate(cr, w->allocation.x, w->allocation.y);
    cairo_rectangle(cr, 0, 0, w->allocation.width, w->allocation.height);
    cairo_clip(cr);
    double size = MIN(w->allocation.width, w->allocation.height);
    cairo_translate(cr, (w->allocation.width - size) / 2.0, (w->allocation.height - size) / 2.0);
    cairo_scale(cr, size / 18.0, size / 18.0);
    /* Plain GTK2 buttons: the icon takes the GTK theme's own
     * foreground for the button's state, like the pin. */
    GtkWidget *btn = gtk_widget_get_parent(w);
    GtkStateType state = btn ? GTK_WIDGET_STATE(btn) : GTK_STATE_NORMAL;
    GdkColor *fgc = &w->style->fg[state];
    double a = GTK_WIDGET_SENSITIVE(w) ? 1.0 : 0.45;
    cairo_set_source_rgba(cr, fgc->red / 65535.0, fgc->green / 65535.0,
                          fgc->blue / 65535.0, a);
    cairo_set_line_width(cr, 1.6);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);

    switch (icon) {
    case POWER_ICON_SHUTDOWN:
        /* Open ring with the stem through its top gap. */
        cairo_arc(cr, 9, 10, 5.6, -G_PI / 2 + 0.65, 3 * G_PI / 2 - 0.65);
        cairo_stroke(cr);
        cairo_move_to(cr, 9, 2.4);
        cairo_line_to(cr, 9, 9.2);
        cairo_stroke(cr);
        break;
    case POWER_ICON_REBOOT:
        /* Clockwise circular arrow, head at the top pointing right. */
        cairo_arc(cr, 9, 9.5, 5.5, -0.9, 3 * G_PI / 2 - 0.25);
        cairo_stroke(cr);
        cairo_move_to(cr, 6.6, 1.7);
        cairo_line_to(cr, 9.6, 3.9);
        cairo_line_to(cr, 6.8, 6.0);
        cairo_stroke(cr);
        break;
    case POWER_ICON_SUSPEND: {
        /* Crescent moon, opening right: outer arc down the left, inner
         * arc back up. */
        cairo_arc_negative(cr, 8.2, 9, 7.1, -1.0, 1.0);
        cairo_arc(cr, 11.5, 9, 6.02, 1.66, 2 * G_PI - 1.66);
        cairo_close_path(cr);
        cairo_fill(cr);
        break;
    }
    case POWER_ICON_LOGOUT:
        /* Door frame open on the right, arrow leaving through it. */
        cairo_move_to(cr, 10, 2.6);
        cairo_line_to(cr, 3.2, 2.6);
        cairo_line_to(cr, 3.2, 15.4);
        cairo_line_to(cr, 10, 15.4);
        cairo_stroke(cr);
        cairo_move_to(cr, 6.8, 9);
        cairo_line_to(cr, 15.2, 9);
        cairo_move_to(cr, 12.2, 5.9);
        cairo_line_to(cr, 15.4, 9);
        cairo_line_to(cr, 12.2, 12.1);
        cairo_stroke(cr);
        break;
    case POWER_ICON_SWITCH_USER:
        /* Two silhouettes: the other user faded behind, this one in
         * front at full strength. */
        cairo_set_source_rgba(cr, fgc->red / 65535.0, fgc->green / 65535.0,
                              fgc->blue / 65535.0, a * 0.5);
        cairo_arc(cr, 12.4, 5.4, 2.3, 0, 2 * G_PI);
        cairo_fill(cr);
        cairo_move_to(cr, 8.8, 16);
        cairo_curve_to(cr, 9.2, 12.2, 10.6, 10.4, 12.4, 10.4);
        cairo_curve_to(cr, 14.2, 10.4, 15.6, 12.2, 16, 16);
        cairo_close_path(cr);
        cairo_fill(cr);
        cairo_set_source_rgba(cr, fgc->red / 65535.0, fgc->green / 65535.0, fgc->blue / 65535.0, a);
        cairo_arc(cr, 6.6, 6.2, 2.7, 0, 2 * G_PI);
        cairo_fill(cr);
        cairo_move_to(cr, 1.8, 16);
        cairo_curve_to(cr, 2.2, 12.4, 4.0, 11.0, 6.6, 11.0);
        cairo_curve_to(cr, 9.2, 11.0, 11.0, 12.4, 11.4, 16);
        cairo_close_path(cr);
        cairo_fill(cr);
        break;
    case POWER_ICON_LOCK:
        /* Shackle over a rounded body, keyhole filled. */
        cairo_arc(cr, 9, 8.6, 3.6, G_PI, 2 * G_PI);
        cairo_stroke(cr);
        pin_icon_rounded_rect(cr, 4, 8.6, 10, 7.4, 1.2);
        cairo_stroke(cr);
        cairo_arc(cr, 9, 11.7, 1.25, 0, 2 * G_PI);
        cairo_fill(cr);
        cairo_move_to(cr, 9, 12.4);
        cairo_line_to(cr, 9, 14.2);
        cairo_stroke(cr);
        break;
    }
    cairo_destroy(cr);
    return FALSE;
}

/* (Re)builds the launcher footer's power/session buttons in the
 * current mode. Icons (default): icon-only buttons grouped at the
 * right end -- packing from the end in reverse action order keeps
 * their left-to-right order while the empty space collects on the
 * left. Text: the original row, labels expanding evenly across the
 * full width. Children are shown individually so rebuilding while a
 * page (footer hidden) is up doesn't unhide the footer itself. */
static void rebuild_footer(void)
{
    GList *children = gtk_container_get_children(GTK_CONTAINER(g_footer));
    for (GList *l = children; l; l = l->next)
        gtk_widget_destroy(GTK_WIDGET(l->data));
    g_list_free(children);
    g_list_free(g_footer_icons);
    g_footer_icons = NULL;
    gtk_box_set_homogeneous(GTK_BOX(g_footer), g_power_buttons_text);

    for (int n = 0; n < N_POWER_ACTIONS; n++) {
        /* Icons pack from the end, so walk actions in reverse there;
         * text packs from the start, in action order. */
        int i = g_power_buttons_text ? n : N_POWER_ACTIONS - 1 - n;
        if (!xisserve_power_action_visible(i)) continue;
        GtkWidget *btn;
        if (g_power_buttons_text) {
            btn = gtk_button_new_with_label(_(kPowerActions[i].label));
        } else {
            btn = gtk_button_new();
            GtkWidget *icon = gtk_drawing_area_new();
            gtk_widget_set_has_window(icon, FALSE);
            gtk_widget_set_size_request(icon, 20, 20);
            g_signal_connect(icon, "expose-event", G_CALLBACK(on_power_icon_expose),
                             GINT_TO_POINTER(kPowerActions[i].icon));
            gtk_container_add(GTK_CONTAINER(btn), icon);
            g_footer_icons = g_list_prepend(g_footer_icons, icon);
            gtk_widget_show(icon);
        }
        gtk_widget_set_tooltip_text(btn, _(kPowerActions[i].label));
        xisserve_a11y(btn, _(kPowerActions[i].label), NULL);
        g_signal_connect(btn, "clicked", G_CALLBACK(on_power_button_clicked), GINT_TO_POINTER(i));
        if (g_power_buttons_text)
            gtk_box_pack_start(GTK_BOX(g_footer), btn, TRUE, TRUE, 0);
        else
            gtk_box_pack_end(GTK_BOX(g_footer), btn, FALSE, FALSE, 0);
        gtk_widget_show(btn);
    }
    gtk_widget_queue_resize(g_footer);
}

/* Applies a --power-buttons mode this invocation specified, if any;
 * unspecified ("") keeps the daemon's current mode, so opening a
 * page from another widget never resets the launcher's footer. */
static void apply_power_buttons(void)
{
    if (!g_footer || !g_args.power_buttons[0]) return;
    gboolean text = !strcmp(g_args.power_buttons, "text");
    if (text == g_power_buttons_text) return;
    g_power_buttons_text = text;
    rebuild_footer();
}

/* ---- control socket I/O -------------------------------------------------- */

static gboolean on_ctl_accept(GIOChannel *source, GIOCondition cond, gpointer data)
{
    (void)cond;
    (void)data;
    int listenfd = g_io_channel_unix_get_fd(source);
    int cfd = accept(listenfd, NULL, NULL);
    if (cfd < 0) return TRUE;

    char buf[1024];
    size_t len = 0;
    while (len + 1 < sizeof(buf)) {
        ssize_t n = recv(cfd, buf + len, sizeof(buf) - 1 - len, 0);
        if (n <= 0) break;
        len += (size_t)n;
        if (memchr(buf, '\n', len)) break;
    }
    buf[len] = 0;
    close(cfd);

    LaunchArgs newargs;
    if (parse_json_args(buf, &newargs)) {
        /* A second invocation targeting an already-open window (the same
         * panel widget clicked again, or a different one) always goes
         * through toggle_visibility(): same page as what's showing means
         * the same widget was clicked again, which closes it; a
         * different page shows it in place, no hide/show cycle in
         * between. */
        g_args = newargs;
        apply_theme();
        /* reposition_window() is no longer called standalone here -- it
         * needs the current view mode's real widget sizing settled
         * first (apply_view_mode(), inside show_launcher()) to clamp
         * correctly, and repositioning a window that's about to be
         * hidden anyway (the other toggle_visibility() branch) would be
         * wasted work besides. */
        toggle_visibility();
    }
    return TRUE;
}

/* ---- UI callbacks --------------------------------------------------------- */

static void on_entry_changed(GtkEditable *e, gpointer data)
{
    (void)e;
    (void)data;
    rebuild_results();
}

static void on_entry_activate(GtkEntry *entry, gpointer data)
{
    (void)entry;
    (void)data;
    GtkTreeModel *model = gtk_tree_view_get_model(GTK_TREE_VIEW(g_treeview));
    GtkTreeSelection *sel = gtk_tree_view_get_selection(GTK_TREE_VIEW(g_treeview));
    GtkTreeIter iter;
    if (gtk_tree_selection_get_selected(sel, NULL, &iter)) {
        launch_iter(model, &iter);
        return;
    }
    if (gtk_tree_model_get_iter_first(model, &iter)) launch_iter(model, &iter);
}

static gboolean favorites_reorderable_now(void);          /* defined below, by the context menu */
static void move_favorite_and_show(const char *id, int delta);

static gboolean on_entry_key_press(GtkWidget *w, GdkEventKey *ev, gpointer data)
{
    (void)w;
    (void)data;
    if (ev->keyval == GDK_Escape) {
        hide_launcher();
        return TRUE;
    }
    /* Alt+arrows move the selected favorite (Alt+Left/Right too in grid
     * mode, matching how plain arrows navigate there). */
    if ((ev->state & GDK_MOD1_MASK) && favorites_reorderable_now()) {
        int delta = 0;
        guint next_col_key = xis_direction_is_rtl() ? GDK_Left : GDK_Right;
        if (ev->keyval == GDK_Up) delta = g_grid_mode ? -g_grid_columns : -1;
        else if (ev->keyval == GDK_Down) delta = g_grid_mode ? g_grid_columns : 1;
        else if (g_grid_mode && (ev->keyval == GDK_Left || ev->keyval == GDK_Right))
            delta = ev->keyval == next_col_key ? 1 : -1;
        if (delta) {
            GtkTreeIter iter;
            ResultEntry *e = NULL;
            if (gtk_tree_selection_get_selected(gtk_tree_view_get_selection(GTK_TREE_VIEW(g_treeview)), NULL, &iter)) {
                gtk_tree_model_get(GTK_TREE_MODEL(g_view_store), &iter, VCOL_ENTRY, &e, -1);
            }
            if (e && e->is_favorite) move_favorite_and_show(e->id, delta);
            return TRUE;
        }
    }
    gboolean nav_row = (ev->keyval == GDK_Up || ev->keyval == GDK_Down);
    /* Left/Right only drive grid navigation in grid mode -- in list mode
     * they're left alone so they keep moving the text cursor while
     * typing a query, same as always. Up/Down already gave up that
     * behaviour (in both modes) long before grid mode existed, so
     * extending the same trade to Left/Right for grid mode is
     * consistent rather than a new regression. */
    gboolean nav_col = g_grid_mode && (ev->keyval == GDK_Left || ev->keyval == GDK_Right);
    if (nav_row || nav_col) {
        GtkTreeModel *model = GTK_TREE_MODEL(g_view_store);
        GtkTreeSelection *sel = gtk_tree_view_get_selection(GTK_TREE_VIEW(g_treeview));
        GtkTreeIter iter;
        int idx = -1;
        if (gtk_tree_selection_get_selected(sel, NULL, &iter)) {
            GtkTreePath *cur = gtk_tree_model_get_path(model, &iter);
            idx = gtk_tree_path_get_indices(cur)[0];
            gtk_tree_path_free(cur);
        }
        int n = gtk_tree_model_iter_n_children(model, NULL);
        if (n == 0) return TRUE;
        int step = nav_row ? (g_grid_mode ? g_grid_columns : 1) : 1;
        /* RTL: the icon view lays items out from the right, so Left is "next". */
        guint next_col_key = xis_direction_is_rtl() ? GDK_Left : GDK_Right;
        int forward = nav_row ? (ev->keyval == GDK_Down) : (ev->keyval == next_col_key);
        int next = (idx < 0) ? 0 : idx + (forward ? step : -step);
        if (next < 0) next = 0;
        if (next >= n) next = n - 1;
        GtkTreePath *path = gtk_tree_path_new_from_indices(next, -1);
        select_result_path(path);
        if (g_grid_mode) {
            gtk_icon_view_scroll_to_path(GTK_ICON_VIEW(g_iconview), path, FALSE, 0, 0);
        } else {
            gtk_tree_view_scroll_to_cell(GTK_TREE_VIEW(g_treeview), path, NULL, FALSE, 0, 0);
        }
        gtk_tree_path_free(path);
        return TRUE;
    }
    return FALSE;
}

static void on_favorite_menu_item(GtkWidget *item, gpointer user_data)
{
    (void)item;
    ResultEntry *e = (ResultEntry *)user_data;
    toggle_favorite(e->id);
    rebuild_results();
}

/* Reordering only makes sense where the order is visible: the
 * "Favoritos" category with no search query. */
static gboolean favorites_reorderable_now(void)
{
    const char *query = gtk_entry_get_text(GTK_ENTRY(g_entry));
    return !(query && *query) && strcmp(g_selected_category, "favorites") == 0;
}

/* move_favorite() plus the visible side: relist and keep the moved
 * entry selected where it landed. */
static void move_favorite_and_show(const char *id, int delta)
{
    char saved_id[sizeof(((ResultEntry *)0)->id)];
    snprintf(saved_id, sizeof(saved_id), "%s", id); /* rebuild_results() may free what id points into */
    int to = move_favorite(saved_id, delta);
    if (to < 0) return;
    rebuild_results();
    GtkTreePath *path = gtk_tree_path_new_from_indices(to, -1);
    select_result_path(path);
    if (g_grid_mode) {
        gtk_icon_view_scroll_to_path(GTK_ICON_VIEW(g_iconview), path, FALSE, 0, 0);
    } else {
        gtk_tree_view_scroll_to_cell(GTK_TREE_VIEW(g_treeview), path, NULL, FALSE, 0, 0);
    }
    gtk_tree_path_free(path);
}

/* The context menu's "Mover ..." items carry their delta as the item's
 * own data; the entry comes in as user_data like on_favorite_menu_item(). */
static void on_move_favorite_menu_item(GtkWidget *item, gpointer user_data)
{
    ResultEntry *e = (ResultEntry *)user_data;
    move_favorite_and_show(e->id, GPOINTER_TO_INT(g_object_get_data(G_OBJECT(item), "delta")));
}

/* One jumplist entry's own Exec, handed over as the signal's own owned
 * copy (via g_signal_connect_data's GClosureNotify below) since the
 * GArray of DesktopAction it came from is freed once the menu is built. */
static void on_jumplist_action_activate(GtkWidget *item, gpointer user_data)
{
    (void)item;
    run_detached((const char *)user_data);
    hide_launcher();
}

/* GClosureNotify adapter for g_free -- its signature (gpointer, GClosure*)
 * doesn't match g_free's plain (gpointer) one. */
static void free_closure_data(gpointer data, GClosure *closure)
{
    (void)closure;
    g_free(data);
}

/* Set for the duration of any of *our own* popups (right-click context
 * menu, a page's own GtkComboBox dropdown) -- see on_window_focus_out()'s
 * comment for why that needs to be able to tell one of these apart from
 * g_window genuinely losing focus to another application. Exported as
 * xisserve_transient_popup_begin()/_end() below rather than kept
 * file-private, so the pages/ sources share this one mechanism instead of each
 * inventing its own flag. */
static gboolean g_transient_popup_active = FALSE;

void xisserve_transient_popup_begin(void)
{
    g_transient_popup_active = TRUE;
}

void xisserve_transient_popup_end(void)
{
    g_transient_popup_active = FALSE;
}

/* Frees the menu, which gtk_menu_popup() otherwise leaves to us, and
 * clears the transient-popup guard now that it's gone. */
static void on_context_menu_selection_done(GtkWidget *menu, gpointer data)
{
    (void)data;
    gtk_widget_destroy(menu);
    xisserve_transient_popup_end();
}


/* "Abrir em container" submenu for the result context menu: one entry
 * per target from xis_spawn_ns_targets() (shared with applications.c's
 * menu and, later, xispanel's), probed fresh each time the context
 * menu opens. No protocol, no submenu -- the caller just doesn't add
 * it. The launch data rides on the item itself, freed with it. */
typedef struct {
    char exec[1300];
    XisSpawnNsTarget target;
} ContainerLaunch;

static void on_container_menu_item(GtkWidget *item, gpointer user_data)
{
    (void)user_data;
    ContainerLaunch *launch = g_object_get_data(G_OBJECT(item), "container-launch");
    XisSpawnNs target = { launch->target.kind,
                          launch->target.name[0] ? launch->target.name : NULL,
                          launch->target.capabilities };
    int rc = xis_spawn_detached_ns(launch->exec, NULL, &target);
    if (rc != 0)
        fprintf(stderr, "xisserve: could not launch in container: %s\n",
                rc > 0 ? xis_ns_strerror(rc) : "local failure");
    hide_launcher();
}

static GtkWidget *build_container_submenu(ResultEntry *e)
{
    XisSpawnNsTarget targets[96];
    int n = xis_spawn_ns_targets(targets, 96);
    if (n <= 0) return NULL;

    GtkWidget *submenu = gtk_menu_new();
    gboolean separated_types = FALSE;
    for (int i = 0; i < n; i++) {
        char *label;
        switch (targets[i].kind) {
        case XIS_SPAWN_NS_ANON:
            label = g_strdup(_("An\xc3\xb4nimo (anon)"));
            break;
        case XIS_SPAWN_NS_NEW:
            if (!separated_types) {
                gtk_menu_shell_append(GTK_MENU_SHELL(submenu),
                                      gtk_separator_menu_item_new());
                separated_types = TRUE;
            }
            label = g_strdup_printf(_("Novo container: %s"), targets[i].name);
            break;
        default:
            label = g_strdup(targets[i].name);
            break;
        }
        GtkWidget *item = gtk_menu_item_new_with_label(label);
        g_free(label);
        ContainerLaunch *launch = g_new(ContainerLaunch, 1);
        g_strlcpy(launch->exec, e->exec, sizeof(launch->exec));
        launch->target = targets[i];
        g_object_set_data_full(G_OBJECT(item), "container-launch", launch, g_free);
        g_signal_connect(item, "activate", G_CALLBACK(on_container_menu_item), NULL);
        gtk_menu_shell_append(GTK_MENU_SHELL(submenu), item);
    }
    return submenu;
}

/* Right-click on a real (from_desktop) result offers "Adicionar aos
 * Favoritos"/"Remover dos Favoritos" -- plugin-synthetic results (no
 * stable id to persist) don't get the menu at all. Left-click launches,
 * same as before. */
/* Shared by on_tree_button_press() (list mode) and on_icon_button_press()
 * (grid mode) -- both just need to select the row/item under the click
 * and, on right-click, offer the same jumplist/favorite menu. */
static void show_result_context_menu(GtkTreeModel *model, GtkTreeIter *iter, guint button, guint32 time)
{
    ResultEntry *e = NULL;
    gtk_tree_model_get(model, iter, VCOL_ENTRY, &e, -1);
    if (!e || !e->from_desktop) return;

    GtkWidget *menu = gtk_menu_new();

    /* Jumplist: the app's own [Desktop Action] entries (e.g. Firefox's
     * "Nova aba anonima"), listed above the favorite toggle the way
     * every DE that supports these draws them. */
    char desktop_path[PATH_MAX];
    if (xisserve_find_desktop_file_path(e->id, desktop_path, sizeof(desktop_path))) {
        GArray *actions = load_desktop_actions(desktop_path);
        for (guint i = 0; i < actions->len; i++) {
            DesktopAction *act = &g_array_index(actions, DesktopAction, i);
            GtkWidget *aitem = gtk_menu_item_new_with_label(act->name);
            g_signal_connect_data(aitem, "activate", G_CALLBACK(on_jumplist_action_activate),
                                   g_strdup(act->exec), free_closure_data, 0);
            gtk_menu_shell_append(GTK_MENU_SHELL(menu), aitem);
        }
        if (actions->len > 0) gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());

        /* Recent files this app itself opened, per recently-used.xbel --
         * count is configurable ("RECENT\tcount" in xisserve.conf),
         * defaulting to 5; 0 turns the section off entirely. Clicking
         * one re-runs the app's own Exec= with that file substituted
         * in, same as a real DE's "recent documents" jumplist section. */
        int recent_count = xisserve_config_get_int("RECENT", "count", 5);
        if (recent_count > 0) {
            GPtrArray *recent = xisserve_load_recent_xbel();
            int shown = 0;
            for (guint i = 0; i < recent->len && shown < recent_count; i++) {
                RecentXbelItem *ritem = g_ptr_array_index(recent, i);
                if (!recent_item_matches_app(ritem, e->id)) continue;
                char exec_with_file[1300];
                if (!build_exec_with_file(desktop_path, ritem->path, exec_with_file, sizeof(exec_with_file))) continue;
                char *label = g_path_get_basename(ritem->path);
                GtkWidget *ritem_w = gtk_menu_item_new_with_label(label);
                g_free(label);
                g_signal_connect_data(ritem_w, "activate", G_CALLBACK(on_jumplist_action_activate),
                                       g_strdup(exec_with_file), free_closure_data, 0);
                gtk_menu_shell_append(GTK_MENU_SHELL(menu), ritem_w);
                shown++;
            }
            if (shown > 0) gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());
            /* recent is the borrowed xbel cache -- not freed here */
        }

        g_array_free(actions, TRUE);
    }

    GtkWidget *container_submenu = build_container_submenu(e);
    if (container_submenu) {
        GtkWidget *citem = gtk_menu_item_new_with_label(_("Abrir em container"));
        gtk_menu_item_set_submenu(GTK_MENU_ITEM(citem), container_submenu);
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), citem);
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());
    }

    if (e->is_favorite && favorites_reorderable_now() && g_favorites_order->len > 1) {
        static const struct {
            const char *label;
            int delta;
        } kMoves[] = {
            {N_("Mover para o in\xc3\xad" "cio"), -G_MAXINT / 2},
            {N_("Mover para cima"), -1},
            {N_("Mover para baixo"), 1},
            {N_("Mover para o final"), G_MAXINT / 2},
        };
        int idx = favorite_index(e->id);
        int last = (int)g_favorites_order->len - 1;
        for (size_t i = 0; i < G_N_ELEMENTS(kMoves); i++) {
            GtkWidget *mitem = gtk_menu_item_new_with_label(_(kMoves[i].label));
            g_object_set_data(G_OBJECT(mitem), "delta", GINT_TO_POINTER(kMoves[i].delta));
            gtk_widget_set_sensitive(mitem, kMoves[i].delta < 0 ? idx > 0 : idx < last);
            g_signal_connect(mitem, "activate", G_CALLBACK(on_move_favorite_menu_item), e);
            gtk_menu_shell_append(GTK_MENU_SHELL(menu), mitem);
        }
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());
    }

    GtkWidget *item = gtk_menu_item_new_with_label(e->is_favorite ? _("Remover dos Favoritos") : _("Adicionar aos Favoritos"));
    g_signal_connect(item, "activate", G_CALLBACK(on_favorite_menu_item), e);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), item);
    g_signal_connect(menu, "selection-done", G_CALLBACK(on_context_menu_selection_done), NULL);
    gtk_widget_show_all(menu);
    xisserve_transient_popup_begin();
    gtk_menu_popup(GTK_MENU(menu), NULL, NULL, NULL, NULL, button, time);
}

/* Keeps whichever of the list/grid widgets is hidden in sync with the
 * one currently visible, so switching view modes (or a hover/keyboard
 * move on the visible one) never loses track of "the selected result" --
 * on_entry_activate() and on_entry_key_press() below always read/write
 * it through g_treeview's own GtkTreeSelection regardless of which
 * widget is actually showing. */
static void select_result_path(GtkTreePath *path)
{
    GtkTreeIter it;
    if (!gtk_tree_model_get_iter(GTK_TREE_MODEL(g_view_store), &it, path)) return;
    gtk_tree_selection_select_iter(gtk_tree_view_get_selection(GTK_TREE_VIEW(g_treeview)), &it);
    if (g_iconview) gtk_icon_view_select_path(GTK_ICON_VIEW(g_iconview), path);
}

/* Left button on a result: launching waits for the release so a press
 * on a favorite can instead become a drag that reorders it (see
 * favorites_reorderable_now()). g_press_idx is -1 when no press is
 * pending; g_press_id is only set for a draggable favorite, and
 * g_drag_active once the pointer moved past the threshold. */
static int g_press_idx = -1;
static char g_press_id[sizeof(((ResultEntry *)0)->id)];
static int g_press_x, g_press_y;
static gboolean g_drag_active;

static GtkTreePath *result_path_at(int x, int y)
{
    if (g_grid_mode) return gtk_icon_view_get_path_at_pos(GTK_ICON_VIEW(g_iconview), x, y);
    GtkTreePath *path = NULL;
    if (!gtk_tree_view_get_path_at_pos(GTK_TREE_VIEW(g_treeview), x, y, &path, NULL, NULL, NULL)) return NULL;
    return path;
}

static void press_begin(GtkTreeModel *model, GtkTreeIter *iter, GtkTreePath *path, GdkEventButton *ev)
{
    ResultEntry *e = NULL;
    gtk_tree_model_get(model, iter, VCOL_ENTRY, &e, -1);
    g_press_idx = gtk_tree_path_get_indices(path)[0];
    g_press_id[0] = 0;
    g_drag_active = FALSE;
    g_press_x = (int)ev->x;
    g_press_y = (int)ev->y;
    if (e && e->is_favorite && favorites_reorderable_now()) snprintf(g_press_id, sizeof(g_press_id), "%s", e->id);
}

/* Called from the motion handlers: once a favorite is being dragged,
 * moving over another slot swaps it there live. Returns TRUE while a
 * press is pending (the hover-select must stay out of its way). */
static gboolean drag_motion(GdkEventMotion *ev)
{
    if (g_press_idx < 0 || !(ev->state & GDK_BUTTON1_MASK)) return FALSE;
    if (!g_press_id[0]) return TRUE;
    if (!g_drag_active) {
        if (abs((int)ev->x - g_press_x) < 6 && abs((int)ev->y - g_press_y) < 6) return TRUE;
        g_drag_active = TRUE;
    }
    GtkTreePath *path = result_path_at((int)ev->x, (int)ev->y);
    if (!path) return TRUE;
    int to = gtk_tree_path_get_indices(path)[0];
    gtk_tree_path_free(path);
    int from = favorite_index(g_press_id);
    if (from >= 0 && to != from) move_favorite_and_show(g_press_id, to - from);
    return TRUE;
}

static gboolean on_result_button_release(GtkWidget *w, GdkEventButton *ev, gpointer data)
{
    (void)w;
    (void)data;
    if (ev->button != 1 || g_press_idx < 0) return FALSE;
    int pressed = g_press_idx;
    gboolean dragged = g_drag_active;
    g_press_idx = -1;
    g_press_id[0] = 0;
    g_drag_active = FALSE;
    if (dragged) return FALSE;
    /* Plain click: launch only if released on the row it was pressed on. */
    GtkTreePath *path = result_path_at((int)ev->x, (int)ev->y);
    if (!path) return FALSE;
    GtkTreeIter iter;
    if (gtk_tree_path_get_indices(path)[0] == pressed &&
        gtk_tree_model_get_iter(GTK_TREE_MODEL(g_view_store), &iter, path)) {
        launch_iter(GTK_TREE_MODEL(g_view_store), &iter);
    }
    gtk_tree_path_free(path);
    return FALSE;
}

static gboolean on_tree_button_press(GtkWidget *tv, GdkEventButton *ev, gpointer data)
{
    (void)data;
    if (ev->type != GDK_BUTTON_PRESS || (ev->button != 1 && ev->button != 3)) return FALSE;
    GtkTreePath *path = NULL;
    if (!gtk_tree_view_get_path_at_pos(GTK_TREE_VIEW(tv), (int)ev->x, (int)ev->y, &path, NULL, NULL, NULL)) {
        return FALSE;
    }
    GtkTreeModel *model = gtk_tree_view_get_model(GTK_TREE_VIEW(tv));
    GtkTreeIter iter;
    if (!gtk_tree_model_get_iter(model, &iter, path)) {
        gtk_tree_path_free(path);
        return FALSE;
    }

    if (ev->button == 1) {
        press_begin(model, &iter, path, ev);
        gtk_tree_path_free(path);
        return FALSE;
    }

    /* button == 3 */
    select_result_path(path);
    gtk_tree_path_free(path);
    show_result_context_menu(model, &iter, ev->button, ev->time);
    return TRUE;
}

/* Grid-mode counterpart of on_tree_button_press() above, same left/right
 * click behaviour against a GtkIconView instead of the GtkTreeView. */
static gboolean on_icon_button_press(GtkWidget *iv, GdkEventButton *ev, gpointer data)
{
    (void)data;
    if (ev->type != GDK_BUTTON_PRESS || (ev->button != 1 && ev->button != 3)) return FALSE;
    GtkTreePath *path = gtk_icon_view_get_path_at_pos(GTK_ICON_VIEW(iv), (int)ev->x, (int)ev->y);
    if (!path) return FALSE;
    GtkTreeModel *model = gtk_icon_view_get_model(GTK_ICON_VIEW(iv));
    GtkTreeIter iter;
    if (!gtk_tree_model_get_iter(model, &iter, path)) {
        gtk_tree_path_free(path);
        return FALSE;
    }

    if (ev->button == 1) {
        press_begin(model, &iter, path, ev);
        gtk_tree_path_free(path);
        return FALSE;
    }

    /* button == 3 */
    select_result_path(path);
    gtk_tree_path_free(path);
    show_result_context_menu(model, &iter, ev->button, ev->time);
    return TRUE;
}

/* Now that g_window is a real WM-managed toplevel (see the file header),
 * "click anywhere else to close" is just the standard click-to-focus
 * consequence: clicking any other window makes the WM move X input focus
 * there, which is exactly the signal to dismiss. No grab, no replayed
 * clicks -- a click landing on a xispanel widget (or anywhere else)
 * reaches it directly and normally; if that widget spawns its own
 * xisserve request it arrives on the control socket and on_ctl_accept()
 * -> toggle_visibility() decides the window's fate (close if it names the
 * page already showing, swap content+geometry in place otherwise) same
 * as always.
 *
 * g_transient_popup_active guards against one of our OWN popups (the
 * right-click context menu, a page's own GtkComboBox dropdown) being
 * mistaken for that: see xisserve_transient_popup_begin()/_end(). */
static gboolean on_window_focus_out(GtkWidget *w, GdkEventFocus *ev, gpointer data)
{
    (void)w;
    (void)ev;
    (void)data;
    if (g_pinned || g_transient_popup_active) return FALSE;
    hide_launcher();
    return FALSE;
}

/* Fires on click and on keyboard nav in the category list -- reads
 * whichever row ended up selected into g_selected_category and rebuilds
 * the right pane for it. */
static void on_category_selection_changed(GtkTreeSelection *sel, gpointer data)
{
    (void)data;
    GtkTreeModel *model;
    GtkTreeIter iter;
    if (!gtk_tree_selection_get_selected(sel, &model, &iter)) return;
    gchar *key = NULL;
    gtk_tree_model_get(model, &iter, CCOL_KEY, &key, -1);
    if (key) {
        snprintf(g_selected_category, sizeof(g_selected_category), "%s", key);
        g_free(key);
        rebuild_results();
    }
}

/* Hovering a category live-previews it (matches krunner/kickoff-style
 * category panes) -- selecting the row under the pointer piggybacks on
 * on_category_selection_changed() above rather than rebuilding here
 * directly. Only acts when the hovered row actually changes, so this
 * doesn't rebuild on every pixel of mouse movement within one row. */
static gboolean on_category_motion(GtkWidget *tv, GdkEventMotion *ev, gpointer data)
{
    (void)data;
    GtkTreePath *path = NULL;
    if (!gtk_tree_view_get_path_at_pos(GTK_TREE_VIEW(tv), (int)ev->x, (int)ev->y, &path, NULL, NULL, NULL)) {
        return FALSE;
    }
    if (g_hovered_cat_path && gtk_tree_path_compare(g_hovered_cat_path, path) == 0) {
        gtk_tree_path_free(path);
        return FALSE;
    }
    if (g_hovered_cat_path) gtk_tree_path_free(g_hovered_cat_path);
    g_hovered_cat_path = path; /* ownership taken */

    GtkTreeIter iter;
    GtkTreeModel *model = gtk_tree_view_get_model(GTK_TREE_VIEW(tv));
    if (gtk_tree_model_get_iter(model, &iter, path)) {
        gtk_tree_selection_select_iter(gtk_tree_view_get_selection(GTK_TREE_VIEW(tv)), &iter);
    }
    return FALSE;
}

/* Same hover-highlight treatment as the category pane above (see its
 * comment) -- the results list otherwise had no mouse feedback at all,
 * unlike every other list in this app. Selecting the row under the
 * pointer is safe here too: Enter/click both act on whatever the
 * treeview's selection already is (on_entry_activate(),
 * on_tree_button_press()), so hovering doesn't change what a keyboard
 * arrow-key selection already set beyond what moving the mouse over it
 * would imply anyway. */
static gboolean on_result_motion(GtkWidget *tv, GdkEventMotion *ev, gpointer data)
{
    (void)data;
    if (drag_motion(ev)) return FALSE;
    GtkTreePath *path = NULL;
    if (!gtk_tree_view_get_path_at_pos(GTK_TREE_VIEW(tv), (int)ev->x, (int)ev->y, &path, NULL, NULL, NULL)) {
        return FALSE;
    }
    if (g_hovered_result_path && gtk_tree_path_compare(g_hovered_result_path, path) == 0) {
        gtk_tree_path_free(path);
        return FALSE;
    }
    if (g_hovered_result_path) gtk_tree_path_free(g_hovered_result_path);
    g_hovered_result_path = path; /* ownership taken -- select_result_path() below only reads it */

    select_result_path(path);
    return FALSE;
}

/* Grid-mode counterpart of on_result_motion() above, same debounced
 * hover-selects-under-pointer treatment against the GtkIconView. */
static gboolean on_icon_motion(GtkWidget *iv, GdkEventMotion *ev, gpointer data)
{
    (void)data;
    if (drag_motion(ev)) return FALSE;
    GtkTreePath *path = gtk_icon_view_get_path_at_pos(GTK_ICON_VIEW(iv), (int)ev->x, (int)ev->y);
    if (!path) return FALSE;
    if (g_hovered_result_path && gtk_tree_path_compare(g_hovered_result_path, path) == 0) {
        gtk_tree_path_free(path);
        return FALSE;
    }
    if (g_hovered_result_path) gtk_tree_path_free(g_hovered_result_path);
    g_hovered_result_path = path;

    select_result_path(path);
    return FALSE;
}

static void build_ui(void)
{
    g_window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_widget_set_size_request(g_window, WIN_WIDTH, WIN_HEIGHT);
    /* Undecorated (no titlebar/border of our own -- see the file header)
     * but a completely ordinary, WM-managed, resizable toplevel
     * otherwise: this is what lets kiwm's own edge grips and mod_key+drag
     * move/resize it like any other client. skip-taskbar/skip-pager keep
     * it out of a panel's tasklist despite being managed, which is what
     * being unmanaged used to do for free. */
    gtk_window_set_decorated(GTK_WINDOW(g_window), FALSE);
    gtk_window_set_resizable(GTK_WINDOW(g_window), TRUE);
    gtk_window_set_skip_taskbar_hint(GTK_WINDOW(g_window), TRUE);
    gtk_window_set_skip_pager_hint(GTK_WINDOW(g_window), TRUE);
    gtk_widget_add_events(g_window, GDK_VISIBILITY_NOTIFY_MASK);

    GdkScreen *screen = gtk_widget_get_screen(g_window);
    GdkColormap *cmap = gdk_screen_get_rgba_colormap(screen);
    if (cmap) gtk_widget_set_colormap(g_window, cmap);
    gtk_widget_set_app_paintable(g_window, TRUE);

    g_signal_connect(g_window, "expose-event", G_CALLBACK(on_window_expose), NULL);
    g_signal_connect(g_window, "configure-event", G_CALLBACK(on_window_configure), NULL);
    g_signal_connect(g_window, "focus-out-event", G_CALLBACK(on_window_focus_out), NULL);
    g_signal_connect(g_window, "visibility-notify-event", G_CALLBACK(on_window_visibility), NULL);

    GtkWidget *vbox = gtk_vbox_new(FALSE, 4);
    g_main_vbox = vbox; /* ensure_page_built() packs a page's root in here on its first visit */
    gtk_container_set_border_width(GTK_CONTAINER(vbox), 6);
    gtk_container_add(GTK_CONTAINER(g_window), vbox);

    /* Shared header: packed first and never touched by
     * apply_view_mode(), so it's the one strip common to the launcher
     * and to every page -- which is what lets the pin be a single
     * toggle rather than one copy per view. Right-aligned so it stays
     * out of the way of whatever each view puts below it. */
    g_header = gtk_hbox_new(FALSE, 4);
    gtk_box_pack_start(GTK_BOX(vbox), g_header, FALSE, FALSE, 0);
    /* The empty space left of the pin button -- see update_header_title(),
     * called once apply_view_mode() knows which page (if any) is showing. */
    g_header_title = gtk_drawing_area_new();
    g_signal_connect(g_header_title, "size-request", G_CALLBACK(header_title_size_request), NULL);
    g_signal_connect(g_header_title, "expose-event", G_CALLBACK(header_title_expose), NULL);
    gtk_box_pack_start(GTK_BOX(g_header), g_header_title, TRUE, TRUE, 0);
    g_pin_btn = gtk_toggle_button_new();
    g_pin_icon = gtk_drawing_area_new();
    gtk_widget_set_has_window(g_pin_icon, FALSE);
    gtk_widget_set_size_request(g_pin_icon, 20, 20);
    g_signal_connect(g_pin_icon, "expose-event", G_CALLBACK(on_pin_icon_expose), NULL);
    gtk_container_add(GTK_CONTAINER(g_pin_btn), g_pin_icon);
    update_pin_button();
    g_signal_connect(g_pin_btn, "toggled", G_CALLBACK(on_pin_toggled), NULL);
    gtk_box_pack_end(GTK_BOX(g_header), g_pin_btn, FALSE, FALSE, 0);

    /* List<->grid toggle for the results pane -- only meaningful on the
     * launcher view, so apply_view_mode() shows/hides it alongside
     * g_entry rather than it living in g_content_box (which searching
     * already half-hides). Label always names the mode a click would
     * switch *to*. */
    g_grid_toggle_btn = gtk_toggle_button_new_with_label(_("Grade"));
    gtk_widget_set_tooltip_text(g_grid_toggle_btn, _("Alternar entre lista e grade de icones"));
    g_signal_connect(g_grid_toggle_btn, "toggled", G_CALLBACK(on_grid_toggle), NULL);
    gtk_box_pack_end(GTK_BOX(g_header), g_grid_toggle_btn, FALSE, FALSE, 0);

    /* Launcher view only, like the grid toggle. */
    g_edit_btn = gtk_button_new_with_label(_("Editar"));
    gtk_widget_set_tooltip_text(g_edit_btn, _("Editar o menu de programas no kiconf"));
    g_signal_connect(g_edit_btn, "clicked", G_CALLBACK(on_edit_clicked), NULL);
    gtk_box_pack_end(GTK_BOX(g_header), g_edit_btn, FALSE, FALSE, 0);

    /* A page's own header action (xisserve_header_set_action()), e.g.
     * notifications' "Limpar tudo" -- left of the pin, hidden until a
     * page puts something in it. */
    g_header_action = gtk_hbox_new(FALSE, 4);
    gtk_widget_set_no_show_all(g_header_action, TRUE);
    gtk_box_pack_end(GTK_BOX(g_header), g_header_action, FALSE, FALSE, 0);

    g_entry = gtk_entry_new();
    g_signal_connect(g_entry, "changed", G_CALLBACK(on_entry_changed), NULL);
    g_signal_connect(g_entry, "activate", G_CALLBACK(on_entry_activate), NULL);
    g_signal_connect(g_entry, "key-press-event", G_CALLBACK(on_entry_key_press), NULL);
    xisserve_a11y(g_entry, _("Pesquisar programas"), NULL);
    gtk_box_pack_start(GTK_BOX(vbox), g_entry, FALSE, FALSE, 0);

    g_content_box = gtk_hbox_new(FALSE, 4);
    gtk_box_pack_start(GTK_BOX(vbox), g_content_box, TRUE, TRUE, 0);

    /* Left pane: categories. Hidden while searching (rebuild_results()
     * toggles it) so the results pane can take the full width, matching
     * how a flat search result list looked before this split. */
    g_cat_store = gtk_list_store_new(N_CCOLS, G_TYPE_STRING, G_TYPE_STRING);

    g_cat_treeview = gtk_tree_view_new_with_model(GTK_TREE_MODEL(g_cat_store));
    gtk_tree_view_set_headers_visible(GTK_TREE_VIEW(g_cat_treeview), FALSE);
    GtkCellRenderer *cat_rend = gtk_cell_renderer_text_new();
    GtkTreeViewColumn *cat_col = gtk_tree_view_column_new_with_attributes("Categoria", cat_rend, "text", CCOL_LABEL, NULL);
    gtk_tree_view_append_column(GTK_TREE_VIEW(g_cat_treeview), cat_col);
    xisserve_a11y(g_cat_treeview, _("Categorias"), NULL);
    gtk_widget_add_events(g_cat_treeview, GDK_POINTER_MOTION_MASK);
    g_signal_connect(g_cat_treeview, "motion-notify-event", G_CALLBACK(on_category_motion), NULL);
    g_signal_connect(gtk_tree_view_get_selection(GTK_TREE_VIEW(g_cat_treeview)), "changed",
                      G_CALLBACK(on_category_selection_changed), NULL);

    g_cat_scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(g_cat_scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_size_request(g_cat_scroll, CAT_PANE_WIDTH, -1);
    gtk_container_add(GTK_CONTAINER(g_cat_scroll), g_cat_treeview);
    gtk_box_pack_start(GTK_BOX(g_content_box), g_cat_scroll, FALSE, FALSE, 0);

    /* Right pane: results. One column packs an icon renderer (the app's
     * own icon, or a plugin's -- see xisserve_resolve_icon()/
     * ResultEntry::icon) beside a markup renderer for "Name" plus a
     * smaller subtitle line (category, or the plugin name for a
     * plugin-synthetic row) -- see result_markup(). */
    g_view_store = gtk_list_store_new(N_VCOLS, GDK_TYPE_PIXBUF, G_TYPE_STRING, G_TYPE_POINTER, G_TYPE_STRING);

    g_treeview = gtk_tree_view_new_with_model(GTK_TREE_MODEL(g_view_store));
    gtk_tree_view_set_headers_visible(GTK_TREE_VIEW(g_treeview), FALSE);
    GtkTreeViewColumn *col = gtk_tree_view_column_new();
    GtkCellRenderer *icon_rend = gtk_cell_renderer_pixbuf_new();
    gtk_tree_view_column_pack_start(col, icon_rend, FALSE);
    gtk_tree_view_column_add_attribute(col, icon_rend, "pixbuf", VCOL_ICON);
    GtkCellRenderer *rend = gtk_cell_renderer_text_new();
    gtk_tree_view_column_pack_start(col, rend, TRUE);
    gtk_tree_view_column_add_attribute(col, rend, "markup", VCOL_MARKUP);
    gtk_tree_view_column_set_title(col, "Programa");
    gtk_tree_view_append_column(GTK_TREE_VIEW(g_treeview), col);
    xisserve_a11y(g_treeview, _("Programas"), NULL);
    g_signal_connect(g_treeview, "button-press-event", G_CALLBACK(on_tree_button_press), NULL);
    g_signal_connect(g_treeview, "button-release-event", G_CALLBACK(on_result_button_release), NULL);
    gtk_widget_add_events(g_treeview, GDK_POINTER_MOTION_MASK);
    g_signal_connect(g_treeview, "motion-notify-event", G_CALLBACK(on_result_motion), NULL);

    g_result_list_scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(g_result_list_scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_container_add(GTK_CONTAINER(g_result_list_scroll), g_treeview);
    gtk_box_pack_start(GTK_BOX(g_content_box), g_result_list_scroll, TRUE, TRUE, 0);

    /* Grid view of the very same g_view_store -- an icon and a markup
     * column are all GtkIconView needs, so no separate model/rebuild
     * path is required; apply_grid_mode() just swaps which of these two
     * scrolled windows is visible. */
    g_iconview = gtk_icon_view_new_with_model(GTK_TREE_MODEL(g_view_store));
    gtk_icon_view_set_pixbuf_column(GTK_ICON_VIEW(g_iconview), VCOL_ICON);
    gtk_icon_view_set_markup_column(GTK_ICON_VIEW(g_iconview), VCOL_GRIDMARKUP);
    gtk_icon_view_set_selection_mode(GTK_ICON_VIEW(g_iconview), GTK_SELECTION_SINGLE);
    gtk_icon_view_set_columns(GTK_ICON_VIEW(g_iconview), g_grid_columns);
    gtk_icon_view_set_item_width(GTK_ICON_VIEW(g_iconview), 84);
    xisserve_a11y(g_iconview, _("Programas"), NULL);
    g_signal_connect(g_iconview, "button-press-event", G_CALLBACK(on_icon_button_press), NULL);
    g_signal_connect(g_iconview, "button-release-event", G_CALLBACK(on_result_button_release), NULL);
    gtk_widget_add_events(g_iconview, GDK_POINTER_MOTION_MASK);
    g_signal_connect(g_iconview, "motion-notify-event", G_CALLBACK(on_icon_motion), NULL);

    g_result_grid_scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(g_result_grid_scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_container_add(GTK_CONTAINER(g_result_grid_scroll), g_iconview);
    gtk_box_pack_start(GTK_BOX(g_content_box), g_result_grid_scroll, TRUE, TRUE, 0);
    apply_grid_mode(); /* both scrolls default to shown once packed -- pick one now */

    g_footer_sep = gtk_hseparator_new();
    gtk_box_pack_start(GTK_BOX(vbox), g_footer_sep, FALSE, FALSE, 0);

    /* Power/session footer, icons or text per --power-buttons
     * (rebuild_footer(), above); a fresh daemon defaults to icons. */
    g_power_buttons_text = !strcmp(g_args.power_buttons, "text");
    g_footer = gtk_hbox_new(FALSE, 2);
    rebuild_footer();
    gtk_box_pack_start(GTK_BOX(vbox), g_footer, FALSE, FALSE, 0);

    /* Every page's root eventually goes into this same vbox as the
     * launcher's own widgets, all of them normally hidden --
     * apply_view_mode() shows exactly one group. Not built here, though:
     * each g_pages[i].build() only runs the first time that page is
     * actually requested (ensure_page_built(), called from
     * show_launcher()), so a session that only ever opens one or two
     * pages never pays to construct the others. g_page_roots therefore
     * starts all-NULL -- apply_theme() and apply_view_mode() already
     * skip a NULL entry. */
}

/* ---- --clipboard target / placement ------------------------------------ */

/* Width the clipboard page is placed for when no anchor was given; its
 * g_pages minimum, so the popup lands inside the target window's corner. */
#define CLIPBOARD_PLACE_W 420


static int page_index(const char *flag)
{
    return find_page(flag, FALSE);
}

static Window active_window(Display *dpy, Window root)
{
    Atom type;
    int format;
    unsigned long n, after;
    unsigned char *data = NULL;
    Window w = None;
    Atom prop = XInternAtom(dpy, "_NET_ACTIVE_WINDOW", False);
    if (XGetWindowProperty(dpy, root, prop, 0, 1, False, XA_WINDOW, &type, &format, &n, &after, &data) == Success &&
        data && n == 1 && format == 32)
        w = (Window) * (long *)(void *)data;
    if (data)
        XFree(data);
    return w;
}

/* The launcher's search plugins (globalmenu) act on the window the user
 * was in, but by query time the launcher itself is _NET_ACTIVE_WINDOW.
 * Remember the active window now, before the popup takes focus. */
static void launcher_resolve_target(LaunchArgs *a)
{
    GdkDisplay *gd = gdk_display_get_default();
    if (!gd || a->target_window)
        return;
    Display *dpy = GDK_DISPLAY_XDISPLAY(gd);
    Window w = active_window(dpy, DefaultRootWindow(dpy));
    XClassHint ch;
    gdk_error_trap_push();
    if (w && XGetClassHint(dpy, w, &ch)) {
        if (ch.res_name && !strcasecmp(ch.res_name, "xisserve"))
            w = 0;
        if (ch.res_name) XFree(ch.res_name);
        if (ch.res_class) XFree(ch.res_class);
    }
    gdk_error_trap_pop();
    a->target_window = w;
}

/* Called before the popup exists, so "active" is still the window the
 * user was in. Fills target_window, and when no panel anchor was passed
 * (a hotkey, not a panel widget) places the popup in that window's
 * top-right corner, on its monitor -- or centered on the active monitor
 * when there is no target at all. */
static void launcher_resolve_target(LaunchArgs *a);

static void clipboard_resolve_target(LaunchArgs *a)
{
    GdkDisplay *gd = gdk_display_get_default();
    if (!gd)
        return;
    Display *dpy = GDK_DISPLAY_XDISPLAY(gd);
    Window root = DefaultRootWindow(dpy);
    if (!a->target_window) {
        a->target_window = active_window(dpy, root);
        /* Another xisserve page has focus: that popup is no paste target. */
        XClassHint ch;
        gdk_error_trap_push();
        if (a->target_window && XGetClassHint(dpy, a->target_window, &ch)) {
            if (ch.res_name && !strcasecmp(ch.res_name, "xisserve"))
                a->target_window = 0;
            if (ch.res_name) XFree(ch.res_name);
            if (ch.res_class) XFree(ch.res_class);
        }
        gdk_error_trap_pop();
    }
    if (a->anchor_w || a->anchor_h) {
        /* Anchored (a panel widget, a WM titlebar button). A panel also
         * passes its output; a WM button passes only the click point, so
         * clamp to the monitor under that point instead of the default. */
        if (!a->output_given) {
            int n = 0;
            XRRMonitorInfo *mons = XRRGetMonitors(dpy, root, True, &n);
            for (int i = 0; mons && i < n; i++) {
                if (a->anchor_x >= mons[i].x && a->anchor_x < mons[i].x + mons[i].width &&
                    a->anchor_y >= mons[i].y && a->anchor_y < mons[i].y + mons[i].height) {
                    a->output_x = mons[i].x; a->output_y = mons[i].y;
                    a->output_w = mons[i].width; a->output_h = mons[i].height;
                    break;
                }
            }
            if (mons)
                XRRFreeMonitors(mons);
        }
        return;
    }

    int ox = 0, oy = 0, ow = 0, oh = 0;
    int wx = 0, wy = 0;
    XWindowAttributes wa;
    Window child;
    gdk_error_trap_push();   /* another program's window: it may already be gone */
    gboolean have_win = a->target_window && XGetWindowAttributes(dpy, a->target_window, &wa) &&
                        XTranslateCoordinates(dpy, a->target_window, root, 0, 0, &wx, &wy, &child);
    if (gdk_error_trap_pop())
        have_win = FALSE;
    gboolean have_out = FALSE;
    if (have_win) {
        int n = 0;
        XRRMonitorInfo *mons = XRRGetMonitors(dpy, root, True, &n);
        int cx = wx + wa.width / 2, cy = wy + wa.height / 2;
        for (int i = 0; mons && i < n && !have_out; i++) {
            if (cx >= mons[i].x && cx < mons[i].x + mons[i].width && cy >= mons[i].y &&
                cy < mons[i].y + mons[i].height) {
                ox = mons[i].x; oy = mons[i].y; ow = mons[i].width; oh = mons[i].height;
                have_out = TRUE;
            }
        }
        if (mons)
            XRRFreeMonitors(mons);
    }
    if (!have_out && !xisserve_resolve_active_output(dpy, root, &ox, &oy, &ow, &oh)) {
        ox = oy = 0;
        ow = DisplayWidth(dpy, DefaultScreen(dpy));
        oh = DisplayHeight(dpy, DefaultScreen(dpy));
    }
    a->output_x = ox; a->output_y = oy; a->output_w = ow; a->output_h = oh;
    snprintf(a->edge, sizeof(a->edge), "top");
    a->anchor_w = 1;
    a->anchor_h = 0;
    if (have_win) {
        a->anchor_x = wx + wa.width - CLIPBOARD_PLACE_W - 8;
        if (a->anchor_x < wx)
            a->anchor_x = wx;
        a->anchor_y = wy + 8;
    } else {
        a->anchor_x = ox + (ow - CLIPBOARD_PLACE_W) / 2;
        a->anchor_y = oy + oh / 6;
    }
}

int main(int argc, char **argv)
{
    xis_i18n_init("xisserve");
    /* Before --help, so its usage lists installed page modules too. */
    init_pages();

    /* Checked before gtk_init() -- same reason most CLI tools handle
     * these first: they should work even with no display to connect to,
     * and shouldn't care whether any other flag is well-formed.
     *
     * --help is handled here rather than left to parse_argv()'s
     * ignore-unknown-flags rule (see its comment): that rule exists so a
     * mode flag from a newer xispanel doesn't stop the popup opening,
     * but applying it to --help would mean "xisserve --help" silently
     * opening the launcher instead of printing anything, which is
     * useless at a terminal. No widget ever passes --help, so carving it
     * out costs the contract nothing. */
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--version") == 0) {
            printf("xisserve %s\n", XISSERVE_VERSION);
            return 0;
        }
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage(argv[0]);
            return 0;
        }
    }

    gtk_init(&argc, &argv);
    /* GTK picks its own direction from the gtk20 catalog's translation of
     * "default:LTR"; the shared helper decides instead, so a forced
     * XIS_DIRECTION/ki-direction.conf mirrors xisserve along with kiwm
     * and xispanel. Everything packed in boxes, the icon view and the
     * calendar follow from here on their own. */
    gtk_widget_set_default_direction(xis_direction_is_rtl() ? GTK_TEXT_DIR_RTL : GTK_TEXT_DIR_LTR);

    /* run_detached()'s children (app launches) are never waitpid()'d --
     * ignoring SIGCHLD makes the kernel reap them itself instead of
     * leaving zombies, same pattern xispanel/xisback use. Matters most
     * for the persistent launcher daemon below, which stays alive (and
     * would keep accumulating zombies) for the rest of the session. */
    signal(SIGCHLD, SIG_IGN);

    LaunchArgs args;
    if (parse_argv(argc, argv, &args) != 0) {
        usage(argv[0]);
        return 1;
    }

    /* --menu is a one-shot popup for another process's window (see
     * appmenu.c), so it stops here: no singleton lock, no control
     * socket, no launcher window -- and no disturbing a launcher that
     * happens to be running. */
    if (args.menu_mode)
        return appmenu_run(args.menu_window, args.menu_x, args.menu_y);

    /* --applications: same one-shot-popup deal as --menu, see
     * applications.c. */
    if (args.apps_mode)
        return applications_run(args.apps_x, args.apps_y);

    /* --keyboard: also outside the singleton/control-socket machinery,
     * but a persistent dock rather than a one-shot popup -- see
     * keyboard.c's own "toggle on second invocation" singleton. */
    if (args.keyboard_mode)
        return keyboard_run(args.output_x, args.output_y, args.output_w, args.output_h);

    /* --session: same one-shot-popup deal as --menu/--question, see
     * session.c. */
    if (args.session_mode)
        return session_run();

    /* --question: same deal, but detected by a raw argv scan rather than
     * through LaunchArgs -- its --text/--button flags are question.c's
     * own, unrelated to (and parsed independently of) parse_argv()'s
     * option table above, which already ignored them as unknown. See
     * question.c and PROTOCOL.md. */
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--question") == 0)
            return question_run(argc, argv);
        /* --ring: same raw-scan deal, its alarm|timer <id> are positional. */
        if (strcmp(argv[i], "--ring") == 0)
            return ring_run(argc, argv);
    }

    if (args.page >= 0 && args.page == page_index("clipboard"))
        clipboard_resolve_target(&args);
    else if (args.page == PAGE_LAUNCHER)
        launcher_resolve_target(&args);

    const char *rundir = getenv("XDG_RUNTIME_DIR");
    if (!rundir || !*rundir) rundir = "/tmp";
    /* Two singletons, not one: the launcher (search/app list) and every
     * page (--audio, --network, ...) used to share a single lock/socket/
     * window, so opening the launcher while a page was up replaced the
     * page's content with the launcher's (and vice versa) -- annoying
     * since they're used for different things (a quick app search vs. a
     * panel widget's popup) and a user reasonably wants both up at once.
     * Splitting by lock/socket path is the same trick --keyboard already
     * uses for its own separate singleton (see PROTOCOL.md, keyboard.c) --
     * PAGE_LAUNCHER gets its own "xisserve-launcher.lock"/".sock"; every
     * page keeps sharing the original "xisserve.lock"/".sock" exactly as
     * before (so they still replace each other in one window -- only the
     * launcher was split out), which also means no other caller (xispanel
     * widgets already spawning `xisserve --audio` etc.) needs to change
     * anything. */
    char lockpath[PATH_MAX], sockpath[PATH_MAX];
    const char *kind_suffix = args.page == PAGE_LAUNCHER ? "-launcher" : "";
    snprintf(lockpath, sizeof(lockpath), "%s/xisserve%s.lock", rundir, kind_suffix);
    snprintf(sockpath, sizeof(sockpath), "%s/xisserve%s.sock", rundir, kind_suffix);

    int lockfd = open(lockpath, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (lockfd < 0) {
        perror("xisserve: open lock");
        return 1;
    }

    if (flock(lockfd, LOCK_EX | LOCK_NB) != 0) {
        close(lockfd);
        if (send_to_running(sockpath, &args) != 0) {
            fprintf(stderr, "xisserve: another instance appears to be running but is not reachable at %s\n",
                    sockpath);
            return 1;
        }
        return 0;
    }

    /* We hold the lock: this invocation becomes the singleton daemon. */
    audio_apply_connect_policy_once();
    g_watch_pid = parse_watch_pid(argc, argv);
    if (g_watch_pid > 0) {
        g_timeout_add_seconds(2, check_parent_alive, NULL);
    }

    g_plugin_results = g_ptr_array_new();
    g_args = args;
    build_ui();
    apply_theme();
    /* Positioning happens inside show_launcher() (reposition_window(),
     * after apply_view_mode() settles the real size for whichever mode
     * this invocation asked for) rather than here. */

    int listenfd = open_listen_socket(sockpath);
    if (listenfd < 0) {
        fprintf(stderr,
                "xisserve: failed to open control socket %s, later invocations won't be able to "
                "toggle this instance\n",
                sockpath);
    } else {
        GIOChannel *chan = g_io_channel_unix_new(listenfd);
        g_io_add_watch(chan, G_IO_IN, on_ctl_accept, NULL);
        g_io_channel_unref(chan);
    }

    show_launcher();
    gtk_main();

    unlink(sockpath);
    flock(lockfd, LOCK_UN);
    close(lockfd);
    return 0;
}
