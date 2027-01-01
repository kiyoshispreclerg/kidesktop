/*
 * globalmenu.c - second search plugin (see ../xisserve.h). Finds the
 * active window's exported application menu the same way xispanel's own
 * `globalmenu` widget does (../../xispanel/widgets/globalmenu.c) --
 * Qt/KF5 apps set _KDE_NET_WM_APPMENU_SERVICE_NAME/_OBJECT_PATH directly
 * on their own top-level window, no registrar service needed just to
 * read it -- then fetches the *entire* menu tree in one GetLayout call
 * (depth=-1) and matches every leaf item's label against the query,
 * across every submenu depth at once. That "search the whole tree by
 * label, activate the match directly" shape is deliberate: it's what
 * makes this a HUD in the old Ubuntu Unity sense (type "export", get
 * straight to Gimp's File > Export As... without knowing which submenu
 * it lives under) rather than just a menu browser bolted onto search.
 *
 * Activating a result sends that item's own DBusMenu Event -- the exact
 * same effect as clicking it for real in the app's own menu bar -- via
 * ResultEntry::activate_fn, not a shell command.
 */
#include "../xisserve.h"
#include "dbusmenu.h"

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <gdk/gdkx.h>

#include <stdint.h>
#include <stdio.h>
#include <string.h>

static Atom g_atom_service = None;
static Atom g_atom_path = None;
static Atom g_atom_active_window = None;

static void ensure_atoms(Display *dpy)
{
    if (g_atom_service == None) {
        g_atom_service = XInternAtom(dpy, "_KDE_NET_WM_APPMENU_SERVICE_NAME", False);
        g_atom_path = XInternAtom(dpy, "_KDE_NET_WM_APPMENU_OBJECT_PATH", False);
        g_atom_active_window = XInternAtom(dpy, "_NET_ACTIVE_WINDOW", False);
    }
}

/* Both properties are plain STRING (not UTF8_STRING) -- same as the
 * xispanel globalmenu widget's own read_string_prop(), confirmed there
 * against the krunner_appmenu.py reference script and real Qt/KF5 apps. */
static void read_string_prop(Display *dpy, Window w, Atom atom, char *buf, size_t bufsz)
{
    buf[0] = 0;
    Atom actual_type;
    int actual_format;
    unsigned long n_items, bytes_after;
    unsigned char *prop = NULL;
    if (XGetWindowProperty(dpy, w, atom, 0, 1024, False, XA_STRING, &actual_type, &actual_format, &n_items,
                            &bytes_after, &prop) == Success &&
        prop) {
        if (actual_type == XA_STRING && n_items > 0) {
            size_t len = n_items < bufsz - 1 ? n_items : bufsz - 1;
            memcpy(buf, prop, len);
            buf[len] = 0;
        }
        XFree(prop);
    }
}

static Window get_active_window(Display *dpy, Window root)
{
    Window result = None;
    Atom actual_type;
    int actual_format;
    unsigned long n_items, bytes_after;
    unsigned char *prop = NULL;
    if (XGetWindowProperty(dpy, root, g_atom_active_window, 0, 1, False, XA_WINDOW, &actual_type, &actual_format,
                            &n_items, &bytes_after, &prop) == Success &&
        prop) {
        if (actual_type == XA_WINDOW && n_items > 0) {
            result = *(Window *)prop;
        }
        XFree(prop);
    }
    return result;
}

/* Fallback icon for a matched item that has no icon-name/icon-data of
 * its own -- three bars, same "hamburger" glyph the xispanel globalmenu
 * widget draws for its own closed-mode button, just rasterized once into
 * a GdkPixbuf instead of drawn live into a panel's cairo_t. Cached after
 * the first call (theme/size never change mid-run); drawn in the
 * launcher's current --fg color via xisserve_get_fg_rgba() so it stays
 * legible whatever the active theme is. */
/* GTK2's GdkPixbuf has no gdk_pixbuf_get_from_surface() (that's a GTK3
 * addition) -- only gdk_pixbuf_get_from_drawable(), which needs a real
 * GdkDrawable (X pixmap/window), not a plain in-memory cairo image
 * surface. Reading the surface's own premultiplied-ARGB32 pixels
 * straight into a freshly built pixbuf (un-premultiplying as it goes,
 * since GdkPixbuf's RGBA is never premultiplied) sidesteps needing one. */
static GdkPixbuf *pixbuf_from_argb32_surface(cairo_surface_t *surf)
{
    int w = cairo_image_surface_get_width(surf);
    int h = cairo_image_surface_get_height(surf);
    int src_stride = cairo_image_surface_get_stride(surf);
    unsigned char *src = cairo_image_surface_get_data(surf);

    GdkPixbuf *pixbuf = gdk_pixbuf_new(GDK_COLORSPACE_RGB, TRUE, 8, w, h);
    if (!pixbuf) return NULL;
    int dst_stride = gdk_pixbuf_get_rowstride(pixbuf);
    unsigned char *dst = gdk_pixbuf_get_pixels(pixbuf);

    for (int y = 0; y < h; y++) {
        const uint32_t *srow = (const uint32_t *)(src + y * src_stride);
        unsigned char *drow = dst + y * dst_stride;
        for (int x = 0; x < w; x++) {
            uint32_t px = srow[x];
            unsigned a = (px >> 24) & 0xff;
            unsigned r = (px >> 16) & 0xff;
            unsigned g = (px >> 8) & 0xff;
            unsigned b = px & 0xff;
            if (a > 0 && a < 255) {
                r = r * 255 / a;
                g = g * 255 / a;
                b = b * 255 / a;
            }
            drow[x * 4 + 0] = (unsigned char)(r > 255 ? 255 : r);
            drow[x * 4 + 1] = (unsigned char)(g > 255 ? 255 : g);
            drow[x * 4 + 2] = (unsigned char)(b > 255 ? 255 : b);
            drow[x * 4 + 3] = (unsigned char)a;
        }
    }
    return pixbuf;
}

static GdkPixbuf *hamburger_icon(void)
{
    static GdkPixbuf *cached = NULL;
    if (cached) return g_object_ref(cached);

    int s = XISSERVE_ICON_PX;
    cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, s, s);
    cairo_t *cr = cairo_create(surf);
    double r, g, b, a;
    xisserve_get_fg_rgba(&r, &g, &b, &a);
    cairo_set_source_rgba(cr, r, g, b, a);
    cairo_set_line_width(cr, 1.6);
    for (int i = -1; i <= 1; i++) {
        double y = s / 2.0 + i * (s / 3.0);
        cairo_move_to(cr, s * 0.15, y);
        cairo_line_to(cr, s * 0.85, y);
        cairo_stroke(cr);
    }
    cairo_destroy(cr);
    cached = pixbuf_from_argb32_surface(surf);
    cairo_surface_destroy(surf);
    return cached ? g_object_ref(cached) : NULL;
}

typedef struct {
    char busname[128];
    char objpath[128];
    int32_t id;
} MenuActivateCtx;

static void menu_item_activate(ResultEntry *self)
{
    MenuActivateCtx *ctx = (MenuActivateCtx *)self->activate_data;
    if (ctx) dbusmenu_send_event(ctx->busname, ctx->objpath, ctx->id);
}

/* The DBusMenu busname+path a window exports, or FALSE when it exports
 * none. `window` of 0 means "whatever _NET_ACTIVE_WINDOW currently
 * points at", which is what the search plugin below wants; appmenu.c
 * passes the window kiwm's titlebar button was clicked on instead, since
 * clicking a decoration doesn't necessarily make that window active
 * first. Lives here because this file already owns the atoms and the
 * property reader. */
gboolean xisserve_window_appmenu(unsigned long window, char *busname, size_t bn_sz,
                                 char *objpath, size_t op_sz)
{
    busname[0] = objpath[0] = 0;

    GdkDisplay *gdk_dpy = gdk_display_get_default();
    if (!gdk_dpy) return FALSE;
    Display *dpy = GDK_DISPLAY_XDISPLAY(gdk_dpy);
    ensure_atoms(dpy);

    Window w = window ? (Window)window : get_active_window(dpy, GDK_ROOT_WINDOW());
    if (w == None) return FALSE;

    read_string_prop(dpy, w, g_atom_service, busname, bn_sz);
    read_string_prop(dpy, w, g_atom_path, objpath, op_sz);
    return busname[0] && objpath[0];
}

/* The fetched tree, cached, and fetched asynchronously: the round
 * trips behind it (AboutToShow + GetLayout, plus one more pair per
 * lazy submenu, each allowed 200ms) used to be paid blocking on the
 * first keystroke whenever the cache was cold, expired, or for
 * another app -- caching and warming on show shrank that to "usually
 * already there", but a slow app, a fast typist, or a 30s-old cache
 * still froze typing. Now the fetch runs from the main loop
 * (dbusmenu_fetch_async()) into staging buffers and lands in the
 * cache when it settles; search filters whatever the cache already
 * holds for this same menu meanwhile (stale beats absent, and a
 * refresh rebuilds the results when the new tree arrives). Another
 * app's cached tree is never served -- its items would activate the
 * wrong program. A failed fetch is cached too (n <= 0), so a dead app
 * costs one timeout pair per TTL, not one per keystroke. The TTL also
 * bounds how stale enabled/labels can get across opens. */
#define MENU_CACHE_TTL_US (30 * G_USEC_PER_SEC)
static DbusMenuItem g_cache_items[DBUSMENU_MAX_ITEMS];
static int g_cache_ids[DBUSMENU_MAX_ITEMS];
static int g_cache_depths[DBUSMENU_MAX_ITEMS];
static int g_cache_n;
static char g_cache_busname[128];
static char g_cache_objpath[128];
static gint64 g_cache_at_us;

static gboolean menu_cache_fresh(const char *busname, const char *objpath)
{
    return g_cache_at_us && !strcmp(g_cache_busname, busname) && !strcmp(g_cache_objpath, objpath) &&
           g_get_monotonic_time() - g_cache_at_us < MENU_CACHE_TTL_US;
}

static gboolean menu_cache_is(const char *busname, const char *objpath)
{
    return g_cache_at_us && !strcmp(g_cache_busname, busname) && !strcmp(g_cache_objpath, objpath);
}

/* The one fetch in flight, into staging the search never reads: it
 * installs into the cache whole, so a keystroke mid-fetch filters a
 * complete old tree, never a half-written one. A target asked for
 * while another fetch runs is remembered (g_want_*) and fetched next
 * -- app switched mid-fetch, or searched again after switching back. */
static gboolean g_fetching;
static char g_fetch_busname[128];
static char g_fetch_objpath[128];
static DbusMenuItem *g_fetch_items;
static int *g_fetch_ids;
static int *g_fetch_depths;
static char g_want_busname[128];
static char g_want_objpath[128];

static void menu_fetch_start(const char *busname, const char *objpath);

static void menu_cache_install(int n, const char *busname, const char *objpath)
{
    if (g_cache_n > 0)
        dbusmenu_free_item_icons(g_cache_items, g_cache_n);
    g_cache_n = n;
    g_strlcpy(g_cache_busname, busname, sizeof(g_cache_busname));
    g_strlcpy(g_cache_objpath, objpath, sizeof(g_cache_objpath));
    g_cache_at_us = g_get_monotonic_time();
}

static void menu_fetch_done(int n, void *user_data)
{
    (void)user_data;
    g_fetching = FALSE;
    /* Install frees the old cache's icons, so it runs before the
     * staging arrays (whose icons move with the items) overwrite it. */
    menu_cache_install(n, g_fetch_busname, g_fetch_objpath);
    if (n > 0) {
        memcpy(g_cache_items, g_fetch_items, (size_t)n * sizeof(*g_fetch_items));
        memcpy(g_cache_ids, g_fetch_ids, (size_t)n * sizeof(*g_fetch_ids));
        memcpy(g_cache_depths, g_fetch_depths, (size_t)n * sizeof(*g_fetch_depths));
    }
    g_free(g_fetch_items);
    g_free(g_fetch_ids);
    g_free(g_fetch_depths);
    g_fetch_items = NULL;
    g_fetch_ids = NULL;
    g_fetch_depths = NULL;

    if (g_want_busname[0] && !menu_cache_fresh(g_want_busname, g_want_objpath)) {
        char busname[128], objpath[128];
        g_strlcpy(busname, g_want_busname, sizeof(busname));
        g_strlcpy(objpath, g_want_objpath, sizeof(objpath));
        g_want_busname[0] = g_want_objpath[0] = 0;
        menu_fetch_start(busname, objpath);
    } else {
        g_want_busname[0] = g_want_objpath[0] = 0;
    }
    /* The query already on screen may match the tree that just
     * landed; without this it would only appear on the next
     * keystroke. No-op when the launcher is hidden or not searching. */
    xisserve_refresh_search_results();
}

static void menu_fetch_start(const char *busname, const char *objpath)
{
    if (g_fetching) {
        if (strcmp(g_fetch_busname, busname) || strcmp(g_fetch_objpath, objpath)) {
            g_strlcpy(g_want_busname, busname, sizeof(g_want_busname));
            g_strlcpy(g_want_objpath, objpath, sizeof(g_want_objpath));
        }
        return;
    }
    if (menu_cache_fresh(busname, objpath))
        return;
    g_fetch_items = g_new(DbusMenuItem, DBUSMENU_MAX_ITEMS);
    g_fetch_ids = g_new(int, DBUSMENU_MAX_ITEMS);
    g_fetch_depths = g_new(int, DBUSMENU_MAX_ITEMS);
    g_strlcpy(g_fetch_busname, busname, sizeof(g_fetch_busname));
    g_strlcpy(g_fetch_objpath, objpath, sizeof(g_fetch_objpath));
    g_fetching = TRUE;
    if (!dbusmenu_fetch_async(busname, objpath, 0, -1, g_fetch_items, g_fetch_ids, g_fetch_depths,
                              DBUSMENU_MAX_ITEMS, menu_fetch_done, NULL)) {
        /* No D-Bus at all (stub build, no libdbus): cache the failure
         * for a TTL, exactly as a -1 from the synchronous fetch was. */
        g_fetching = FALSE;
        g_free(g_fetch_items);
        g_free(g_fetch_ids);
        g_free(g_fetch_depths);
        g_fetch_items = NULL;
        g_fetch_ids = NULL;
        g_fetch_depths = NULL;
        menu_cache_install(-1, busname, objpath);
    }
    /* Otherwise menu_fetch_done() runs exactly once -- possibly
     * already, if every send failed outright. */
}

/* Warm on launcher show, from idle: starting the fetch is cheap now,
 * but the first one still dlopens libdbus and connects to the session
 * bus, and that belongs after the window is up, not inside showing
 * it. Typing before this idle runs starts the same fetch from the
 * search below, without blocking either way; this then no-ops. */
static gboolean menu_warm_idle(gpointer data)
{
    (void)data;
    char busname[128] = "", objpath[128] = "";
    if (xisserve_window_appmenu(xisserve_target_window(), busname, sizeof(busname), objpath, sizeof(objpath)))
        menu_fetch_start(busname, objpath);
    return FALSE;
}

void plugin_globalmenu_warm(void)
{
    char busname[128] = "", objpath[128] = "";
    if (!xisserve_window_appmenu(xisserve_target_window(), busname, sizeof(busname), objpath, sizeof(objpath)))
        return;
    if (!menu_cache_fresh(busname, objpath))
        g_idle_add(menu_warm_idle, NULL);
}

void plugin_globalmenu_search(const char *query, GPtrArray *results)
{
    if (!query || !*query) return;

    char busname[128] = "", objpath[128] = "";
    if (!xisserve_window_appmenu(xisserve_target_window(), busname, sizeof(busname), objpath, sizeof(objpath))) return;

    /* Never waits: kicks the fetch off if the cache is cold/expired/
     * another app's, then filters what is already here for this menu
     * (fresh, stale-while-refetching, or just installed by a fetch
     * that settled synchronously). Cold with nothing to serve yet
     * returns no menu results this keystroke; menu_fetch_done()
     * refreshes them in when the tree lands. */
    menu_fetch_start(busname, objpath);
    if (!menu_cache_is(busname, objpath)) return;

    DbusMenuItem *items = g_cache_items;
    int *ids = g_cache_ids;
    int *depths = g_cache_depths;
    int n = g_cache_n;
    if (n <= 0) return;

    gchar *ql = g_utf8_casefold(query, -1);
    char top_label[128] = "";
    for (int i = 0; i < n; i++) {
        if (depths[i] == 0) g_strlcpy(top_label, items[i].label, sizeof(top_label));
        if (items[i].is_separator || !items[i].enabled || !items[i].label[0]) continue;

        gchar *nl = g_utf8_casefold(items[i].label, -1);
        int match = strstr(nl, ql) != NULL;
        g_free(nl);
        if (!match) continue;

        ResultEntry *e = g_new0(ResultEntry, 1);
        g_strlcpy(e->name, items[i].label, sizeof(e->name));
        if (top_label[0] && strcmp(top_label, items[i].label) != 0) {
            snprintf(e->subtitle, sizeof(e->subtitle), _("Menu - %s"), top_label);
        } else {
            snprintf(e->subtitle, sizeof(e->subtitle), _("Menu"));
        }
        e->from_desktop = FALSE;
        e->icon = items[i].icon ? g_object_ref(items[i].icon) : hamburger_icon();

        MenuActivateCtx *ctx = g_new0(MenuActivateCtx, 1);
        g_strlcpy(ctx->busname, busname, sizeof(ctx->busname));
        g_strlcpy(ctx->objpath, objpath, sizeof(ctx->objpath));
        ctx->id = ids[i];
        e->activate_fn = menu_item_activate;
        e->activate_data = ctx;
        e->activate_data_free = g_free;

        g_ptr_array_add(results, e);
    }
    g_free(ql);
    /* items/icons belong to the cache now -- freed on refetch. */
}
