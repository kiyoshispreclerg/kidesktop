/* kf_dnd.c - drag and drop for the file views.
 *
 * Sources: the selected files are offered as text/uri-list (and plain text),
 * which is what other file managers, the desktop and most apps accept.
 * Destinations: dropping on a folder item puts the files in that folder,
 * dropping on empty space puts them in the pane's folder. The same drops work
 * from other applications. Our own drags remember where they came from so the
 * default action can be "move on the same file system, copy across". */
#include "kf.h"
#include "../shared/xis_i18n.h"
#include <string.h>
#include <cairo.h>

enum { T_URIS, T_TEXT };

static const GtkTargetEntry kSrcTargets[] = {
    { (gchar *)"text/uri-list", 0, T_URIS },
    { (gchar *)"UTF8_STRING", 0, T_TEXT },
};
static const GtkTargetEntry kDstTargets[] = {
    { (gchar *)"text/uri-list", 0, T_URIS },
};
#define ACTIONS (GDK_ACTION_COPY | GDK_ACTION_MOVE | GDK_ACTION_LINK)

/* One drag at a time: where our own drag started. */
static GList *drag_files;
static GList *press_selection;          /* GtkTreePath* */
static KfPane *press_pane;
static gboolean drag_active;
static GtkTreePath *press_path;         /* item the press landed on */
                   /* GFile*, NULL when the drag is foreign */

/* ---- helpers ------------------------------------------------------------- */

static gboolean same_filesystem(GFile *a, GFile *b)
{
    GFileInfo *ia = g_file_query_info(a, "id::filesystem", G_FILE_QUERY_INFO_NONE, NULL, NULL);
    GFileInfo *ib = g_file_query_info(b, "id::filesystem", G_FILE_QUERY_INFO_NONE, NULL, NULL);
    gboolean same = FALSE;
    if (ia && ib) {
        const char *x = g_file_info_get_attribute_string(ia, "id::filesystem");
        const char *y = g_file_info_get_attribute_string(ib, "id::filesystem");
        same = x && y && !strcmp(x, y);
    }
    if (ia) g_object_unref(ia);
    if (ib) g_object_unref(ib);
    return same;
}

GdkDragAction kf_dnd_default_action(KfApp *app, GFile *dest, GdkDragContext *ctx)
{
    (void)app;
    GdkDragAction sug = gdk_drag_context_get_suggested_action(ctx);
    GdkDragAction avail = gdk_drag_context_get_actions(ctx);
    /* Modifiers made an explicit choice: keep it. */
    GdkModifierType mods = 0;
    gdk_window_get_pointer(NULL, NULL, NULL, &mods);
    if (mods & (GDK_CONTROL_MASK | GDK_SHIFT_MASK | GDK_MOD1_MASK))
        return sug;
    if (drag_files && (avail & GDK_ACTION_MOVE) && (avail & GDK_ACTION_COPY)) {
        /* Cross-device drags copy; anything else moves. */
        return same_filesystem(drag_files->data, dest) ? GDK_ACTION_MOVE : GDK_ACTION_COPY;
    }
    return sug;
}

/* ---- what to do with a drop ------------------------------------------------- */

typedef struct {
    KfApp *app;
    GList *files;       /* GFile* */
    GFile *dest;
} DropJob;

static void drop_job_free(DropJob *j)
{
    kf_files_free(j->files);
    g_object_unref(j->dest);
    g_free(j);
}

/* "name", then "Link to name", "Link to name (2)", ... until it is free. */
static void make_links(DropJob *j)
{
    for (GList *l = j->files; l; l = l->next) {
        char *base = g_file_get_basename(l->data);
        char *target = g_file_get_path(l->data);
        if (!target) {          /* a link needs a local path to point at */
            g_free(base);
            continue;
        }
        for (int n = 1; n < 1000; n++) {
            char *name = n == 1 ? g_strdup_printf(_("Link to %s"), base)
                                : g_strdup_printf(_("Link to %s (%d)"), base, n);
            GFile *link = g_file_get_child(j->dest, name);
            g_free(name);
            GError *err = NULL;
            gboolean ok = g_file_make_symbolic_link(link, target, NULL, &err);
            g_object_unref(link);
            if (ok)
                break;
            gboolean exists = err && err->code == G_IO_ERROR_EXISTS;
            if (err)
                g_error_free(err);
            if (!exists)
                break;
        }
        g_free(target);
        g_free(base);
    }
}

static void on_drop_move(GtkMenuItem *mi, gpointer d) { (void)mi; DropJob *j = d; kf_ops_transfer(j->app, j->files, j->dest, TRUE); }
static void on_drop_copy(GtkMenuItem *mi, gpointer d) { (void)mi; DropJob *j = d; kf_ops_transfer(j->app, j->files, j->dest, FALSE); }
static void on_drop_link(GtkMenuItem *mi, gpointer d) { (void)mi; make_links(d); }

static gboolean destroy_idle(gpointer menu)
{
    gtk_widget_destroy(menu);
    return G_SOURCE_REMOVE;
}

/* The menu owns the job; activation runs right after "selection-done", so
 * the menu is only destroyed (and the job freed) from an idle. */
static void on_drop_menu_done(GtkMenuShell *menu, gpointer d)
{
    (void)d;
    g_idle_add(destroy_idle, menu);
}

static void drop_menu_popup(DropJob *j, gboolean can_move, gboolean can_link)
{
    GtkWidget *menu = gtk_menu_new();
    g_object_set_data_full(G_OBJECT(menu), "kf-drop-job", j, (GDestroyNotify)drop_job_free);
    struct { const char *label; GCallback cb; gboolean on; } items[] = {
        { _("_Move Here"), G_CALLBACK(on_drop_move), can_move },
        { _("_Copy Here"), G_CALLBACK(on_drop_copy), TRUE },
        { _("Create _Link Here"), G_CALLBACK(on_drop_link), can_link },
    };
    for (guint i = 0; i < G_N_ELEMENTS(items); i++) {
        GtkWidget *mi = gtk_menu_item_new_with_mnemonic(items[i].label);
        gtk_widget_set_sensitive(mi, items[i].on);
        g_signal_connect(mi, "activate", items[i].cb, j);
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), mi);
    }
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_menu_item_new_with_mnemonic(_("C_ancel")));
    g_signal_connect(menu, "selection-done", G_CALLBACK(on_drop_menu_done), NULL);
    gtk_widget_show_all(menu);
    gtk_menu_popup(GTK_MENU(menu), NULL, NULL, NULL, NULL, 0, gtk_get_current_event_time());
}

gboolean kf_dnd_drop_uris(KfApp *app, GtkSelectionData *sel, GdkDragContext *ctx, GFile *dest)
{
    char **uris = gtk_selection_data_get_uris(sel);
    if (!uris)
        return FALSE;
    GList *files = NULL;
    for (char **u = uris; *u; u++)
        files = g_list_append(files, g_file_new_for_uri(*u));
    g_strfreev(uris);

    GdkDragAction action = gdk_drag_context_get_selected_action(ctx);
    GdkDragAction avail = gdk_drag_context_get_actions(ctx);
    GdkModifierType mods = 0;
    gdk_window_get_pointer(NULL, NULL, NULL, &mods);
    gboolean explicit_choice = mods & (GDK_CONTROL_MASK | GDK_SHIFT_MASK | GDK_MOD1_MASK);
    /* The trash only ever takes a move: nothing to ask. */
    if (app->cfg.drop_menu && !explicit_choice && !g_file_has_uri_scheme(dest, "trash")) {
        DropJob *j = g_new0(DropJob, 1);
        j->app = app;
        j->files = files;
        j->dest = g_object_ref(dest);
        gboolean local = g_file_is_native(dest);
        drop_menu_popup(j, !!(avail & GDK_ACTION_MOVE), local && (avail & GDK_ACTION_LINK));
        return TRUE;
    }
    DropJob j = { app, files, dest };
    if (action == GDK_ACTION_LINK)
        make_links(&j);
    else
        kf_ops_transfer(app, files, dest, action == GDK_ACTION_MOVE);
    kf_files_free(files);
    return TRUE;
}

static gboolean path_selected(KfPane *p, GtkTreePath *path)
{
    if (p->view == KF_VIEW_ICONS)
        return gtk_icon_view_path_is_selected(GTK_ICON_VIEW(p->iconview), path);
    return gtk_tree_selection_path_is_selected(gtk_tree_view_get_selection(GTK_TREE_VIEW(p->treeview)), path);
}

/* The folder a drop at widget coordinates (wx, wy) would land in. *hover is
 * the item to highlight, or NULL when it is the pane's own folder. */
static GFile *drop_target(KfPane *p, gint wx, gint wy, GtkTreePath **hover)
{
    GtkTreePath *path = NULL;
    gint bx, by;
    if (p->view == KF_VIEW_ICONS) {
        GtkIconView *iv = GTK_ICON_VIEW(p->iconview);
        gtk_icon_view_convert_widget_to_bin_window_coords(iv, wx, wy, &bx, &by);
        path = gtk_icon_view_get_path_at_pos(iv, bx, by);
    } else {
        GtkTreeView *tv = GTK_TREE_VIEW(p->treeview);
        gtk_tree_view_convert_widget_to_bin_window_coords(tv, wx, wy, &bx, &by);
        gtk_tree_view_get_path_at_pos(tv, bx, by, &path, NULL, NULL, NULL);
    }
    *hover = NULL;
    if (path) {
        GtkTreeIter it;
        gboolean isdir = FALSE;
        GFile *f = NULL;
        if (gtk_tree_model_get_iter(p->sort, &it, path)) {
            gtk_tree_model_get(p->sort, &it, KF_COL_ISDIR, &isdir, KF_COL_FILE, &f, -1);
            /* Not onto an item that is itself being dragged. */
            if (isdir && f && !path_selected(p, path)) {
                *hover = path;
                return f;
            }
        }
        if (f)
            g_object_unref(f);
        gtk_tree_path_free(path);
    }
    return p->dir ? g_object_ref(p->dir) : NULL;
}

static void set_highlight(KfPane *p, GtkTreePath *path)
{
    if (p->view == KF_VIEW_ICONS)
        gtk_icon_view_set_drag_dest_item(GTK_ICON_VIEW(p->iconview), path, GTK_ICON_VIEW_DROP_INTO);
    else
        gtk_tree_view_set_drag_dest_row(GTK_TREE_VIEW(p->treeview), path, GTK_TREE_VIEW_DROP_INTO_OR_BEFORE);
}

/* ---- autoscroll ------------------------------------------------------------ */

static KfPane *scroll_pane;
static int scroll_dir;                  /* -1 up, 0 none, +1 down */
static guint scroll_timer;

static gboolean scroll_tick(gpointer data)
{
    (void)data;
    if (!scroll_pane || !scroll_dir) {
        scroll_timer = 0;
        return FALSE;
    }
    GtkWidget *sw = scroll_pane->view == KF_VIEW_ICONS ? scroll_pane->sw_icons : scroll_pane->sw_list;
    GtkAdjustment *adj = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(sw));
    double v = gtk_adjustment_get_value(adj) + scroll_dir * 24;
    double max = gtk_adjustment_get_upper(adj) - gtk_adjustment_get_page_size(adj);
    gtk_adjustment_set_value(adj, CLAMP(v, gtk_adjustment_get_lower(adj), max));
    return TRUE;
}

static void autoscroll(KfPane *p, gint wy)
{
    GtkWidget *w = p->view == KF_VIEW_ICONS ? p->iconview : p->treeview;
    GtkAllocation a;
    gtk_widget_get_allocation(w, &a);
    /* The widget is as tall as its content; what matters is the viewport. */
    GtkWidget *sw = p->view == KF_VIEW_ICONS ? p->sw_icons : p->sw_list;
    GtkAdjustment *adj = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(sw));
    int rel = wy - (int)gtk_adjustment_get_value(adj);
    int page = (int)gtk_adjustment_get_page_size(adj);
    scroll_pane = p;
    scroll_dir = rel < 28 ? -1 : rel > page - 28 ? 1 : 0;
    if (scroll_dir && !scroll_timer)
        scroll_timer = g_timeout_add(50, scroll_tick, NULL);
}

static void stop_autoscroll(void)
{
    scroll_dir = 0;
    if (scroll_timer) {
        g_source_remove(scroll_timer);
        scroll_timer = 0;
    }
}

/* ---- source ---------------------------------------------------------------- */


/* ---- drag icon: the grabbed item, plus one outline per extra item -------- */

/* The path under the pointer right now (where the drag started), or the
 * first selected path when the pointer has already left the item. */
static GtkTreePath *drag_start_path(KfPane *p, GtkWidget *w)
{
    if (press_path && press_pane == p)
        return gtk_tree_path_copy(press_path);
    gint x, y, bx, by;
    gdk_window_get_pointer(gtk_widget_get_window(w), &x, &y, NULL);
    GtkTreePath *path = NULL;
    if (p->view == KF_VIEW_ICONS) {
        GtkIconView *iv = GTK_ICON_VIEW(p->iconview);
        gtk_icon_view_convert_widget_to_bin_window_coords(iv, x, y, &bx, &by);
        path = gtk_icon_view_get_path_at_pos(iv, bx, by);
        if (!path || !path_selected(p, path)) {
            gtk_tree_path_free(path);
            GList *sel = gtk_icon_view_get_selected_items(iv);
            path = sel ? gtk_tree_path_copy(sel->data) : NULL;
            g_list_free_full(sel, (GDestroyNotify)gtk_tree_path_free);
        }
    } else {
        GtkTreeView *tv = GTK_TREE_VIEW(p->treeview);
        gtk_tree_view_convert_widget_to_bin_window_coords(tv, x, y, &bx, &by);
        gtk_tree_view_get_path_at_pos(tv, bx, by, &path, NULL, NULL, NULL);
        if (!path || !path_selected(p, path)) {
            gtk_tree_path_free(path);
            GList *sel = gtk_tree_selection_get_selected_rows(
                gtk_tree_view_get_selection(tv), NULL);
            path = sel ? gtk_tree_path_copy(sel->data) : NULL;
            g_list_free_full(sel, (GDestroyNotify)gtk_tree_path_free);
        }
    }
    return path;
}

static void rounded_rect(cairo_t *cr, double x, double y, double w, double h, double r)
{
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -G_PI / 2, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, G_PI / 2);
    cairo_arc(cr, x + r, y + h - r, r, G_PI / 2, G_PI);
    cairo_arc(cr, x + r, y + r, r, G_PI, 3 * G_PI / 2);
    cairo_close_path(cr);
}

/* Several items selected: the drag image is the grabbed item with one
 * extra outline stacked to its right per additional item (at most 10),
 * each outline separated by padding in the selection colour so the
 * lines stay visible -- like a stack of cards. One item: leave GTK's
 * own drag icon alone. */

/* GTK2 has no gdk_pixbuf_get_from_surface(): convert an ARGB32 surface
 * (premultiplied, native endian) by hand. */
static GdkPixbuf *surface_to_pixbuf(cairo_surface_t *surface, int width, int height)
{
    cairo_surface_flush(surface);
    GdkPixbuf *icon = gdk_pixbuf_new(GDK_COLORSPACE_RGB, TRUE, 8, width, height);
    if (!icon)
        return NULL;
    const guchar *src = cairo_image_surface_get_data(surface);
    int sstride = cairo_image_surface_get_stride(surface);
    guchar *dst = gdk_pixbuf_get_pixels(icon);
    int dstride = gdk_pixbuf_get_rowstride(icon);
    for (int y = 0; y < height; y++) {
        const guint32 *srow = (const guint32 *)(src + y * sstride);
        guchar *drow = dst + y * dstride;
        for (int x = 0; x < width; x++) {
            guint32 px = srow[x];
            guint a = px >> 24;
            drow[x * 4 + 3] = a;
            if (a == 0 || a == 255) {
                drow[x * 4 + 0] = (px >> 16) & 0xff;
                drow[x * 4 + 1] = (px >> 8) & 0xff;
                drow[x * 4 + 2] = px & 0xff;
            } else {
                drow[x * 4 + 0] = MIN(255, (((px >> 16) & 0xff) * 255) / a);
                drow[x * 4 + 1] = MIN(255, (((px >> 8) & 0xff) * 255) / a);
                drow[x * 4 + 2] = MIN(255, ((px & 0xff) * 255) / a);
            }
        }
    }
    return icon;
}

static void set_drag_icon(KfPane *p, GtkWidget *w, GdkDragContext *ctx, guint count)
{
    if (count < 2)
        return;
    GtkTreePath *path = drag_start_path(p, w);
    if (!path)
        return;
    GdkPixbuf *item = NULL;
    gint iw = 0, ih = 0;
    if (p->view == KF_VIEW_ICONS) {
        GdkPixmap *pixmap = gtk_icon_view_create_drag_icon(GTK_ICON_VIEW(p->iconview), path);
        if (pixmap) {
            gdk_drawable_get_size(pixmap, &iw, &ih);
            item = gdk_pixbuf_get_from_drawable(
                NULL, pixmap, gtk_widget_get_colormap(w), 0, 0, 0, 0, iw, ih);
            g_object_unref(pixmap);
        }
    } else {
        /* The row drag icon is the full row width, which would push the
         * stacked outlines off-screen: render just icon + name, in the
         * selection colours, as the card. */
        GtkTreeIter it;
        GdkPixbuf *icon = NULL;
        char *name = NULL;
        if (gtk_tree_model_get_iter(p->sort, &it, path))
            gtk_tree_model_get(p->sort, &it, KF_COL_ICON, &icon, KF_COL_NAME, &name, -1);
        PangoLayout *layout = gtk_widget_create_pango_layout(w, name ? name : "");
        int tw, th;
        pango_layout_get_pixel_size(layout, &tw, &th);
        int icon_w = icon ? gdk_pixbuf_get_width(icon) : 0;
        int icon_h = icon ? gdk_pixbuf_get_height(icon) : 0;
        iw = icon_w + tw + 18;
        ih = MAX(icon_h, th) + 8;
        cairo_surface_t *card = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, iw, ih);
        cairo_t *cc = cairo_create(card);
        GtkStyle *st = gtk_widget_get_style(w);
        GdkColor *bg = &st->bg[GTK_STATE_SELECTED];
        GdkColor *fg = &st->fg[GTK_STATE_SELECTED];
        cairo_set_source_rgb(cc, bg->red / 65535.0, bg->green / 65535.0, bg->blue / 65535.0);
        cairo_paint(cc);
        if (icon) {
            gdk_cairo_set_source_pixbuf(cc, icon, 6, (ih - icon_h) / 2);
            cairo_paint(cc);
        }
        cairo_set_source_rgb(cc, fg->red / 65535.0, fg->green / 65535.0, fg->blue / 65535.0);
        cairo_move_to(cc, icon_w + 12, (ih - th) / 2);
        pango_cairo_show_layout(cc, layout);
        cairo_destroy(cc);
        item = surface_to_pixbuf(card, iw, ih);
        cairo_surface_destroy(card);
        g_free(name);
        if (icon)
            g_object_unref(icon);
        g_object_unref(layout);
    }
    gtk_tree_path_free(path);
    if (!item)
        return;

    int lines = MIN((int)count - 1, 10);
    const int step = 4;                 /* 3px selection padding + 1px line */
    int width = iw + lines * step;
    cairo_surface_t *surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width, ih);
    cairo_t *cr = cairo_create(surface);
    GtkStyle *style = gtk_widget_get_style(w);
    GdkColor *sel = &style->bg[GTK_STATE_SELECTED];
    GdkColor *line = &style->fg[GTK_STATE_NORMAL];

    /* Back card first, so each outline's right edge stays on top of the
     * padding of the one behind it. */
    for (int i = lines; i >= 1; i--) {
        rounded_rect(cr, i * step + 0.5, 0.5, iw - 1, ih - 1, 3);
        cairo_set_source_rgb(cr, sel->red / 65535.0, sel->green / 65535.0, sel->blue / 65535.0);
        cairo_fill_preserve(cr);
        cairo_set_source_rgb(cr, line->red / 65535.0, line->green / 65535.0, line->blue / 65535.0);
        cairo_set_line_width(cr, 1);
        cairo_stroke(cr);
    }
    gdk_cairo_set_source_pixbuf(cr, item, 0, 0);
    cairo_paint(cr);
    rounded_rect(cr, 0.5, 0.5, iw - 1, ih - 1, 3);
    cairo_set_source_rgb(cr, line->red / 65535.0, line->green / 65535.0, line->blue / 65535.0);
    cairo_set_line_width(cr, 1);
    cairo_stroke(cr);
    cairo_destroy(cr);
    g_object_unref(item);

    GdkPixbuf *icon = surface_to_pixbuf(surface, width, ih);
    cairo_surface_destroy(surface);
    if (icon) {
        /* Hotspot centred on the grabbed item, not on the whole stack. */
        gtk_drag_set_icon_pixbuf(ctx, icon, iw / 2, ih / 2);
        g_object_unref(icon);
    }
}


/* GtkIconView collapses a multiple selection to the pressed item on
 * button-press, before any drag starts, so dragging a selected item
 * would carry just that one. Remember the selection at press time and
 * restore it when a drag actually begins; a plain click (release with
 * no drag) keeps the collapsed selection, as usual. */

static gboolean on_view_press(GtkWidget *w, GdkEventButton *ev, gpointer data)
{
    KfPane *p = data;
    g_list_free_full(press_selection, (GDestroyNotify)gtk_tree_path_free);
    press_selection = NULL;
    press_pane = NULL;
    gtk_tree_path_free(press_path);
    press_path = NULL;
    if (ev->button != 1 || (ev->state & (GDK_CONTROL_MASK | GDK_SHIFT_MASK)))
        return FALSE;
    gint bx, by;
    GtkTreePath *path = NULL;
    if (p->view == KF_VIEW_ICONS) {
        GtkIconView *iv = GTK_ICON_VIEW(p->iconview);
        gtk_icon_view_convert_widget_to_bin_window_coords(iv, ev->x, ev->y, &bx, &by);
        path = gtk_icon_view_get_path_at_pos(iv, bx, by);
    } else {
        GtkTreeView *tv = GTK_TREE_VIEW(p->treeview);
        gtk_tree_view_convert_widget_to_bin_window_coords(tv, ev->x, ev->y, &bx, &by);
        gtk_tree_view_get_path_at_pos(tv, bx, by, &path, NULL, NULL, NULL);
    }
    if (path && path_selected(p, path)) {
        press_selection = p->view == KF_VIEW_ICONS
            ? gtk_icon_view_get_selected_items(GTK_ICON_VIEW(p->iconview))
            : gtk_tree_selection_get_selected_rows(
                  gtk_tree_view_get_selection(GTK_TREE_VIEW(p->treeview)), NULL);
        if (g_list_length(press_selection) < 2) {
            g_list_free_full(press_selection, (GDestroyNotify)gtk_tree_path_free);
            press_selection = NULL;
        } else {
            press_pane = p;
        }
    }
    press_path = path;                  /* the item the drag image shows */
    (void)w;
    return FALSE;                       /* the view still handles the press */
}

static gboolean on_view_release(GtkWidget *w, GdkEventButton *ev, gpointer data)
{
    (void)w; (void)ev; (void)data;
    if (!drag_active) {                 /* plain click: selection stays collapsed */
        g_list_free_full(press_selection, (GDestroyNotify)gtk_tree_path_free);
        press_selection = NULL;
        press_pane = NULL;
    }
    return FALSE;
}

static void restore_press_selection(KfPane *p)
{
    if (!press_selection || press_pane != p)
        return;
    for (GList *l = press_selection; l; l = l->next) {
        if (p->view == KF_VIEW_ICONS)
            gtk_icon_view_select_path(GTK_ICON_VIEW(p->iconview), l->data);
        else
            gtk_tree_selection_select_path(
                gtk_tree_view_get_selection(GTK_TREE_VIEW(p->treeview)), l->data);
    }
}

static void on_drag_begin(GtkWidget *w, GdkDragContext *ctx, gpointer data)
{
    KfPane *p = data;
    drag_active = TRUE;
    restore_press_selection(p);
    kf_files_free(drag_files);
    drag_files = kf_pane_selected(p);
    set_drag_icon(p, w, ctx, g_list_length(drag_files));
    kf_app_pane_changed(p->app, p, KF_CHANGE_FOCUS);
}

static void on_drag_end(GtkWidget *w, GdkDragContext *ctx, gpointer data)
{
    (void)w; (void)ctx; (void)data;
    kf_files_free(drag_files);
    drag_files = NULL;
    drag_active = FALSE;
    g_list_free_full(press_selection, (GDestroyNotify)gtk_tree_path_free);
    press_selection = NULL;
    press_pane = NULL;
    stop_autoscroll();
    kf_hover_clear(data);
}

static void on_drag_data_get(GtkWidget *w, GdkDragContext *ctx, GtkSelectionData *sel, guint info, guint time, gpointer data)
{
    (void)w; (void)ctx; (void)time;
    KfPane *p = data;
    GList *files = drag_files ? drag_files : kf_pane_selected(p);
    GString *out = g_string_new(NULL);
    for (GList *l = files; l; l = l->next) {
        if (info == T_URIS) {
            char *u = g_file_get_uri(l->data);
            g_string_append_printf(out, "%s\r\n", u);
            g_free(u);
        } else {
            char *path = g_file_is_native(l->data) ? g_file_get_path(l->data) : g_file_get_uri(l->data);
            if (out->len)
                g_string_append_c(out, '\n');
            g_string_append(out, path);
            g_free(path);
        }
    }
    gtk_selection_data_set(sel, gtk_selection_data_get_target(sel), 8, (const guchar *)out->str, out->len);
    g_string_free(out, TRUE);
    if (files != drag_files)
        kf_files_free(files);
}

/* ---- destination ----------------------------------------------------------- */

static gboolean on_drag_motion(GtkWidget *w, GdkDragContext *ctx, gint x, gint y, guint time, gpointer data)
{
    (void)w;
    KfPane *p = data;
    GdkAtom target = gtk_drag_dest_find_target(w, ctx, NULL);
    GtkTreePath *hover = NULL;
    GFile *dest = target != GDK_NONE ? drop_target(p, x, y, &hover) : NULL;
    if (!dest) {
        set_highlight(p, NULL);
        gdk_drag_status(ctx, 0, time);
        return TRUE;
    }
    set_highlight(p, hover);
    if (hover)
        gtk_tree_path_free(hover);
    gdk_drag_status(ctx, kf_dnd_default_action(p->app, dest, ctx), time);
    g_object_unref(dest);
    /* Coordinates here are widget coordinates; the viewport offset is
     * accounted for inside autoscroll(). */
    autoscroll(p, y);
    return TRUE;
}

static void on_drag_leave(GtkWidget *w, GdkDragContext *ctx, guint time, gpointer data)
{
    (void)w; (void)ctx; (void)time;
    set_highlight(data, NULL);
    stop_autoscroll();
}

static gboolean on_drag_drop(GtkWidget *w, GdkDragContext *ctx, gint x, gint y, guint time, gpointer data)
{
    KfPane *p = data;
    GdkAtom target = gtk_drag_dest_find_target(w, ctx, NULL);
    if (target == GDK_NONE)
        return FALSE;
    /* Remember where it landed: the data arrives in drag-data-received. */
    GtkTreePath *hover = NULL;
    GFile *dest = drop_target(p, x, y, &hover);
    if (hover)
        gtk_tree_path_free(hover);
    g_object_set_data_full(G_OBJECT(w), "kf-drop-dest", dest, dest ? g_object_unref : NULL);
    gtk_drag_get_data(w, ctx, target, time);
    return TRUE;
}

static void on_drag_data_received(GtkWidget *w, GdkDragContext *ctx, gint x, gint y, GtkSelectionData *sel,
                                  guint info, guint time, gpointer data)
{
    (void)x; (void)y; (void)info;
    KfPane *p = data;
    GFile *dest = g_object_get_data(G_OBJECT(w), "kf-drop-dest");
    gboolean ok = FALSE;
    if (dest)
        ok = kf_dnd_drop_uris(p->app, sel, ctx, dest);
    g_object_set_data(G_OBJECT(w), "kf-drop-dest", NULL);
    set_highlight(p, NULL);
    stop_autoscroll();
    /* The transfer is ours to do (a move deletes sources itself), so the
     * source must not delete anything. */
    gtk_drag_finish(ctx, ok, FALSE, time);
}

static void setup_dest(KfPane *p, GtkWidget *w)
{
    gtk_drag_dest_set(w, 0, kDstTargets, G_N_ELEMENTS(kDstTargets), ACTIONS);
    g_signal_connect(w, "drag-motion", G_CALLBACK(on_drag_motion), p);
    g_signal_connect(w, "drag-leave", G_CALLBACK(on_drag_leave), p);
    g_signal_connect(w, "drag-drop", G_CALLBACK(on_drag_drop), p);
    g_signal_connect(w, "drag-data-received", G_CALLBACK(on_drag_data_received), p);
}

void kf_dnd_setup_pane(KfPane *p)
{
    gtk_icon_view_enable_model_drag_source(GTK_ICON_VIEW(p->iconview), GDK_BUTTON1_MASK, kSrcTargets,
                                           G_N_ELEMENTS(kSrcTargets), ACTIONS);
    gtk_tree_view_enable_model_drag_source(GTK_TREE_VIEW(p->treeview), GDK_BUTTON1_MASK, kSrcTargets,
                                           G_N_ELEMENTS(kSrcTargets), ACTIONS);
    GtkWidget *views[2] = { p->iconview, p->treeview };
    for (int i = 0; i < 2; i++) {
        g_signal_connect(views[i], "button-press-event", G_CALLBACK(on_view_press), p);
        g_signal_connect(views[i], "button-release-event", G_CALLBACK(on_view_release), p);
        /* After: the view's own drag-begin installs its single-item icon,
         * and ours (with the stacked outlines) must win over it. */
        g_signal_connect_after(views[i], "drag-begin", G_CALLBACK(on_drag_begin), p);
        g_signal_connect(views[i], "drag-end", G_CALLBACK(on_drag_end), p);
        g_signal_connect(views[i], "drag-data-get", G_CALLBACK(on_drag_data_get), p);
        setup_dest(p, views[i]);
    }
}
