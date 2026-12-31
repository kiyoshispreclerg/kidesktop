/* kf_pane.c - one folder view: model, loading, icon/list views, sorting,
 * history. Two of these make the split view.
 *
 *   GtkListStore (all entries, KF_COL_*)
 *     -> GtkTreeModelFilter (hidden files, quick filter)
 *       -> GtkTreeModelSort (kifiles' sort key; see sort_cb)
 *         -> GtkIconView / GtkTreeView (only one visible at a time)
 */
#include "kf.h"
#include "../shared/xis_launchfx_gtk.h"
#include "../shared/xis_i18n.h"
#include <string.h>

#define SORT_ID 1
#define ATTRS "standard::name,standard::display-name,standard::icon,standard::content-type," \
              "standard::size,standard::type,standard::is-hidden,standard::is-backup,standard::is-symlink," \
              "standard::symlink-target," \
              "time::modified,time::created,time::accessed,owner::user,unix::mode"

typedef struct {
    KfPane *pane;
    GCancellable *cancel;       /* identifies the load this belongs to */
    GFileEnumerator *en;
} LoadCtx;

static void load_start(KfPane *p);

void kf_files_free(GList *files)
{
    g_list_free_full(files, g_object_unref);
}

/* The list view keeps rows compact: small icons that still grow with zoom. */
static int list_icon_px(KfPane *p)
{
    int z = p->vs.zoom;
    if (z <= 32)
        return z;
    int px = z / 2;
    return px < 24 ? 24 : px > 64 ? 64 : px;
}

static int cur_icon_px(KfPane *p)
{
    return p->view == KF_VIEW_LIST ? list_icon_px(p) : p->vs.zoom;
}

/* ---- sorting / filtering ------------------------------------------------ */

static gint sort_cb(GtkTreeModel *m, GtkTreeIter *a, GtkTreeIter *b, gpointer data)
{
    KfPane *p = data;
    const KfViewSettings *c = &p->vs;
    gboolean da = FALSE, db = FALSE;
    gtk_tree_model_get(m, a, KF_COL_ISDIR, &da, -1);
    gtk_tree_model_get(m, b, KF_COL_ISDIR, &db, -1);
    /* Folders-first is applied before the direction flip below so that
     * "descending" never pushes folders under the files. */
    if (c->folders_first && da != db)
        return da ? -1 : 1;

    int r = 0;
    switch (c->sort) {
    case KF_SORT_SIZE:
        if (!(da && db)) {
            guint64 sa = 0, sb = 0;
            gtk_tree_model_get(m, a, KF_COL_SIZE, &sa, -1);
            gtk_tree_model_get(m, b, KF_COL_SIZE, &sb, -1);
            r = sa < sb ? -1 : sa > sb ? 1 : 0;
        }
        break;
    case KF_SORT_MTIME: {
        gint64 ta = 0, tb = 0;
        gtk_tree_model_get(m, a, KF_COL_MTIME, &ta, -1);
        gtk_tree_model_get(m, b, KF_COL_MTIME, &tb, -1);
        r = ta < tb ? -1 : ta > tb ? 1 : 0;
        break;
    }
    case KF_SORT_TYPE: {
        char *sa = NULL, *sb = NULL;
        gtk_tree_model_get(m, a, KF_COL_TYPEDESC, &sa, -1);
        gtk_tree_model_get(m, b, KF_COL_TYPEDESC, &sb, -1);
        r = g_utf8_collate(sa ? sa : "", sb ? sb : "");
        g_free(sa);
        g_free(sb);
        break;
    }
    case KF_SORT_EXT: {
        char *sa = NULL, *sb = NULL;
        gtk_tree_model_get(m, a, KF_COL_EXT, &sa, -1);
        gtk_tree_model_get(m, b, KF_COL_EXT, &sb, -1);
        r = g_strcmp0(sa, sb);
        g_free(sa);
        g_free(sb);
        break;
    }
    case KF_SORT_CREATED:
    case KF_SORT_ACCESSED: {
        int col = c->sort == KF_SORT_CREATED ? KF_COL_CREATED : KF_COL_ACCESSED;
        gint64 ta = 0, tb = 0;
        gtk_tree_model_get(m, a, col, &ta, -1);
        gtk_tree_model_get(m, b, col, &tb, -1);
        r = ta < tb ? -1 : ta > tb ? 1 : 0;
        break;
    }
    case KF_SORT_OWNER:
    case KF_SORT_LINKTARGET: {
        int col = c->sort == KF_SORT_OWNER ? KF_COL_OWNER : KF_COL_LINKTARGET;
        char *sa = NULL, *sb = NULL;
        gtk_tree_model_get(m, a, col, &sa, -1);
        gtk_tree_model_get(m, b, col, &sb, -1);
        r = g_utf8_collate(sa ? sa : "", sb ? sb : "");
        g_free(sa);
        g_free(sb);
        break;
    }
    case KF_SORT_PERMISSIONS: {
        guint ma = 0, mb = 0;
        gtk_tree_model_get(m, a, KF_COL_MODE, &ma, -1);
        gtk_tree_model_get(m, b, KF_COL_MODE, &mb, -1);
        r = (ma & 07777) < (mb & 07777) ? -1 : (ma & 07777) > (mb & 07777) ? 1 : 0;
        break;
    }
    default:
        break;
    }
    if (r == 0) {
        char *ka = NULL, *kb = NULL;
        gtk_tree_model_get(m, a, KF_COL_COLLATE, &ka, -1);
        gtk_tree_model_get(m, b, KF_COL_COLLATE, &kb, -1);
        r = g_strcmp0(ka, kb);
        g_free(ka);
        g_free(kb);
    }
    return c->sort_desc ? -r : r;
}

static void update_sort_indicators(KfPane *p)
{
    const KfViewSettings *c = &p->vs;
    GList *cols = gtk_tree_view_get_columns(GTK_TREE_VIEW(p->treeview));
    for (GList *l = cols; l; l = l->next) {
        int key = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(l->data), "kf-sort"));
        gboolean on = key == c->sort;
        gtk_tree_view_column_set_sort_indicator(l->data, on);
        gtk_tree_view_column_set_sort_order(l->data, c->sort_desc ? GTK_SORT_DESCENDING : GTK_SORT_ASCENDING);
    }
    g_list_free(cols);
}

void kf_pane_apply_sort(KfPane *p)
{
    GtkTreeSortable *s = GTK_TREE_SORTABLE(p->sort);
    gtk_tree_sortable_set_sort_func(s, SORT_ID, sort_cb, p, NULL);
    /* "Unsorted" is the default column with a default function that calls
     * everything equal: GTK2's explicit UNSORTED id trips assertions in
     * GtkTreeModelSort when rows are inserted. */
    if (p->loading) {
        /* Sorting once at the end is much cheaper than on every batch. */
        gtk_tree_sortable_set_sort_column_id(s, GTK_TREE_SORTABLE_DEFAULT_SORT_COLUMN_ID, GTK_SORT_ASCENDING);
    } else {
        /* set_sort_column_id() is a no-op when nothing changed, so go through
         * the default column to force a re-sort with the new key/direction. */
        gtk_tree_sortable_set_sort_column_id(s, GTK_TREE_SORTABLE_DEFAULT_SORT_COLUMN_ID, GTK_SORT_ASCENDING);
        gtk_tree_sortable_set_sort_column_id(s, SORT_ID, GTK_SORT_ASCENDING);
    }
    update_sort_indicators(p);
}

static gint unsorted_cb(GtkTreeModel *m, GtkTreeIter *a, GtkTreeIter *b, gpointer data)
{
    (void)m; (void)a; (void)b; (void)data;
    return 0;
}

/* Pixbuf drawn at half opacity, cached on the original so it dies with it. */
static GdkPixbuf *faded(GdkPixbuf *pb)
{
    GdkPixbuf *f = g_object_get_data(G_OBJECT(pb), "kf-faded");
    if (f)
        return f;
    f = gdk_pixbuf_get_has_alpha(pb) ? gdk_pixbuf_copy(pb) : gdk_pixbuf_add_alpha(pb, FALSE, 0, 0, 0);
    int w = gdk_pixbuf_get_width(f), h = gdk_pixbuf_get_height(f), rs = gdk_pixbuf_get_rowstride(f);
    guchar *px = gdk_pixbuf_get_pixels(f);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            px[y * rs + x * 4 + 3] /= 2;
    g_object_set_data_full(G_OBJECT(pb), "kf-faded", f, g_object_unref);
    return f;
}

/* Icon cell: files waiting on a "cut" show the icon faded. */
static void icon_cell_set(KfPane *p, GtkCellRenderer *r, GtkTreeModel *m, GtkTreeIter *it)
{
    GdkPixbuf *pb = NULL;
    GFile *f = NULL;
    gtk_tree_model_get(m, it, KF_COL_ICON, &pb, KF_COL_FILE, &f, -1);
    if (pb && f && p->app->cut_uris && kf_clip_is_cut(p->app, f)) {
        GdkPixbuf *fd = faded(pb);
        g_object_unref(pb);
        pb = g_object_ref(fd);
    }
    g_object_set(r, "pixbuf", pb, NULL);
    if (pb)
        g_object_unref(pb);
    if (f)
        g_object_unref(f);
}

static void icon_cell(GtkCellLayout *layout, GtkCellRenderer *r, GtkTreeModel *m, GtkTreeIter *it, gpointer data)
{
    (void)layout;
    icon_cell_set(data, r, m, it);
}

static void icon_cell_col(GtkTreeViewColumn *col, GtkCellRenderer *r, GtkTreeModel *m, GtkTreeIter *it, gpointer data)
{
    (void)col;
    icon_cell_set(data, r, m, it);
}

/* ---- details registry --------------------------------------------------- */

/* In KfDetail order: label, default list width, right-aligned, sort key. */
static const struct { const char *label; int width; gboolean right; int sort; } kDetails[KF_DETAIL_N] = {
    { N_("Size"),        90,  TRUE,  KF_SORT_SIZE },
    { N_("Modified"),    140, FALSE, KF_SORT_MTIME },
    { N_("Type"),        150, FALSE, KF_SORT_TYPE },
    { N_("Extension"),   90,  FALSE, KF_SORT_EXT },
    { N_("Created"),     140, FALSE, KF_SORT_CREATED },
    { N_("Accessed"),    140, FALSE, KF_SORT_ACCESSED },
    { N_("Owner"),       110, FALSE, KF_SORT_OWNER },
    { N_("Permissions"), 110, FALSE, KF_SORT_PERMISSIONS },
    { N_("Link Target"), 180, FALSE, KF_SORT_LINKTARGET },
};

const char *kf_detail_label(int detail)
{
    return _(kDetails[detail].label);
}

static char *date_text(gint64 t)
{
    if (t <= 0)
        return g_strdup("");
    GDateTime *dt = g_date_time_new_from_unix_local(t);
    if (!dt)
        return g_strdup("");
    char *txt = g_date_time_format(dt, "%Y-%m-%d %H:%M");
    g_date_time_unref(dt);
    return txt ? txt : g_strdup("");
}

/* The detail as shown in a list column and under the icon name; "" when
 * there is nothing to show (a folder's size, a non-symlink's target...). */
static char *detail_text(int detail, GtkTreeModel *m, GtkTreeIter *it)
{
    switch (detail) {
    case KF_DETAIL_SIZE: {
        gboolean isdir = FALSE;
        guint64 size = 0;
        gtk_tree_model_get(m, it, KF_COL_ISDIR, &isdir, KF_COL_SIZE, &size, -1);
        return isdir ? g_strdup("") : g_format_size_full(size, G_FORMAT_SIZE_IEC_UNITS);
    }
    case KF_DETAIL_MTIME:
    case KF_DETAIL_CREATED:
    case KF_DETAIL_ACCESSED: {
        int col = detail == KF_DETAIL_MTIME ? KF_COL_MTIME
                : detail == KF_DETAIL_CREATED ? KF_COL_CREATED : KF_COL_ACCESSED;
        gint64 t = 0;
        gtk_tree_model_get(m, it, col, &t, -1);
        return date_text(t);
    }
    case KF_DETAIL_TYPE:
    case KF_DETAIL_EXT:
    case KF_DETAIL_OWNER:
    case KF_DETAIL_LINKTARGET: {
        int col = detail == KF_DETAIL_TYPE ? KF_COL_TYPEDESC
                : detail == KF_DETAIL_EXT ? KF_COL_EXT
                : detail == KF_DETAIL_OWNER ? KF_COL_OWNER : KF_COL_LINKTARGET;
        char *txt = NULL;
        gtk_tree_model_get(m, it, col, &txt, -1);
        return txt ? txt : g_strdup("");
    }
    case KF_DETAIL_PERMISSIONS: {
        guint mode = 0;
        gboolean isdir = FALSE, symlink = FALSE;
        gtk_tree_model_get(m, it, KF_COL_MODE, &mode, KF_COL_ISDIR, &isdir, KF_COL_SYMLINK, &symlink, -1);
        if (!mode)
            return g_strdup("");
        char buf[11] = "----------";
        buf[0] = symlink ? 'l' : isdir ? 'd' : '-';
        const char *rwx = "rwxrwxrwx";
        for (int i = 0; i < 9; i++)
            if (mode & (0400 >> i))
                buf[1 + i] = rwx[i];
        if (mode & 04000) buf[3] = mode & 0100 ? 's' : 'S';
        if (mode & 02000) buf[6] = mode & 0010 ? 's' : 'S';
        if (mode & 01000) buf[9] = mode & 0001 ? 't' : 'T';
        return g_strdup(buf);
    }
    default:
        return g_strdup("");
    }
}

/* Icon-view text: the name (italic for a symlink, as in Dolphin), then the
 * chosen details as smaller, fainter lines under it, as in XP's Explorer. */
char *kf_pane_icon_markup(KfPane *p, GtkTreeModel *m, GtkTreeIter *it)
{
    char *name = NULL;
    gboolean symlink = FALSE;
    gtk_tree_model_get(m, it, KF_COL_NAME, &name, KF_COL_SYMLINK, &symlink, -1);
    char *esc = g_markup_escape_text(name ? name : "", -1);
    GString *s = g_string_new(NULL);
    if (symlink)
        g_string_append_printf(s, "<i>%s</i>", esc);
    else
        g_string_append(s, esc);
    g_free(esc);
    g_free(name);
    for (int d = 0; d < KF_DETAIL_N; d++) {
        if (!(p->vs.icon_details & (1u << d)))
            continue;
        char *txt = detail_text(d, m, it);
        if (*txt) {
            char *e = g_markup_escape_text(txt, -1);
            g_string_append_printf(s, "\n<span size=\"smaller\" alpha=\"60%%\">%s</span>", e);
            g_free(e);
        }
        g_free(txt);
    }
    return g_string_free(s, FALSE);
}

static void icon_name_cell(GtkCellLayout *layout, GtkCellRenderer *r, GtkTreeModel *m, GtkTreeIter *it, gpointer data)
{
    (void)layout;
    char *markup = kf_pane_icon_markup(data, m, it);
    g_object_set(r, "markup", markup, "style", PANGO_STYLE_NORMAL, NULL);
    g_free(markup);
}

/* Name cell: a symlink's name is italic, as in Dolphin. */
static void name_cell_set(GtkCellRenderer *r, GtkTreeModel *m, GtkTreeIter *it)
{
    char *name = NULL;
    gboolean symlink = FALSE;
    gtk_tree_model_get(m, it, KF_COL_NAME, &name, KF_COL_SYMLINK, &symlink, -1);
    g_object_set(r, "text", name, "style", symlink ? PANGO_STYLE_ITALIC : PANGO_STYLE_NORMAL, NULL);
    g_free(name);
}

static void name_cell_col(GtkTreeViewColumn *col, GtkCellRenderer *r, GtkTreeModel *m, GtkTreeIter *it, gpointer data)
{
    (void)col; (void)data;
    name_cell_set(r, m, it);
}

static gboolean visible_cb(GtkTreeModel *m, GtkTreeIter *it, gpointer data)
{
    KfPane *p = data;
    gboolean hidden = FALSE;
    gtk_tree_model_get(m, it, KF_COL_HIDDEN, &hidden, -1);
    if (hidden && !p->vs.show_hidden)
        return FALSE;
    if (p->filter_text && *p->filter_text) {
        char *name = NULL;
        gtk_tree_model_get(m, it, KF_COL_NAME, &name, -1);
        gboolean ok = FALSE;
        if (name) {
            char *a = g_utf8_casefold(name, -1), *b = g_utf8_casefold(p->filter_text, -1);
            ok = strstr(a, b) != NULL;
            g_free(a);
            g_free(b);
            g_free(name);
        }
        return ok;
    }
    return TRUE;
}

void kf_pane_apply_filter(KfPane *p)
{
    gtk_tree_model_filter_refilter(GTK_TREE_MODEL_FILTER(p->filter));
    kf_app_pane_changed(p->app, p, KF_CHANGE_CONTENT);
    kf_pane_request_thumbs(p);
}

/* ---- rows --------------------------------------------------------------- */

static GtkTreeIter *row_iter(KfPane *p, const char *name, GtkTreeIter *out)
{
    GtkTreeRowReference *rr = g_hash_table_lookup(p->rows, name);
    if (!rr)
        return NULL;
    GtkTreePath *path = gtk_tree_row_reference_get_path(rr);
    if (!path)
        return NULL;
    gboolean ok = gtk_tree_model_get_iter(GTK_TREE_MODEL(p->store), out, path);
    gtk_tree_path_free(path);
    return ok ? out : NULL;
}

static const char *type_desc(KfPane *p, const char *ctype)
{
    if (!ctype)
        return "";
    char *d = g_hash_table_lookup(p->typedescs, ctype);
    if (!d) {
        d = g_content_type_get_description(ctype);
        g_hash_table_insert(p->typedescs, g_strdup(ctype), d ? d : g_strdup(ctype));
    }
    return d ? d : ctype;
}

static char *lower_ext(const char *name)
{
    const char *dot = strrchr(name, '.');
    if (!dot || dot == name || !dot[1])
        return g_strdup("");
    return g_utf8_strdown(dot + 1, -1);
}

static void fill_row(KfPane *p, GtkTreeIter *it, GFile *child, GFileInfo *info)
{
    const char *name = g_file_info_get_name(info);
    const char *disp = g_file_info_get_display_name(info);
    const char *ctype = g_file_info_get_content_type(info);
    gboolean isdir = g_file_info_get_file_type(info) == G_FILE_TYPE_DIRECTORY;
    gboolean hidden = g_file_info_get_is_hidden(info) || g_file_info_get_is_backup(info);
    GIcon *icon = g_file_info_get_icon(info);
    char *iconstr = icon ? g_icon_to_string(icon) : g_strdup("text-x-generic");
    char *collate = g_utf8_collate_key_for_filename(disp ? disp : name, -1);
    char *ext = isdir ? g_strdup("") : lower_ext(name);
    GdkPixbuf *pb = kf_icon_lookup(iconstr, cur_icon_px(p));
    gtk_list_store_set(p->store, it,
        KF_COL_FILE, child, KF_COL_NAME, disp ? disp : name, KF_COL_ICON, pb,
        KF_COL_SIZE, isdir ? 0 : (guint64)g_file_info_get_size(info),
        KF_COL_MTIME, (gint64)g_file_info_get_attribute_uint64(info, "time::modified"),
        KF_COL_TYPEDESC, type_desc(p, ctype), KF_COL_ISDIR, isdir, KF_COL_HIDDEN, hidden,
        KF_COL_COLLATE, collate, KF_COL_CTYPE, ctype ? ctype : "", KF_COL_ICONSTR, iconstr,
        KF_COL_EXT, ext, KF_COL_SYMLINK, g_file_info_get_is_symlink(info),
        KF_COL_LINKTARGET, g_file_info_get_is_symlink(info) ? g_file_info_get_symlink_target(info) : NULL,
        KF_COL_CREATED, (gint64)g_file_info_get_attribute_uint64(info, "time::created"),
        KF_COL_ACCESSED, (gint64)g_file_info_get_attribute_uint64(info, "time::accessed"),
        KF_COL_OWNER, g_file_info_get_attribute_string(info, "owner::user"),
        KF_COL_MODE, g_file_info_get_attribute_uint32(info, "unix::mode"), -1);
    g_free(iconstr);
    g_free(collate);
    g_free(ext);
}

static void queue_stats(KfPane *p);
static GList *selected_paths(KfPane *p);

static void apply_pending_select(KfPane *p, const char *name)
{
    for (GList *l = p->pending_select; l; l = l->next) {
        if (strcmp(l->data, name) == 0) {
            GList *one = g_list_append(NULL, l->data);
            kf_pane_select_names(p, one);
            g_list_free(one);
            g_free(l->data);
            p->pending_select = g_list_delete_link(p->pending_select, l);
            return;
        }
    }
}

static void add_info(KfPane *p, GFileInfo *info)
{
    const char *name = g_file_info_get_name(info);
    if (!name || g_hash_table_contains(p->rows, name))
        return;
    GFile *child = g_file_get_child(p->dir, name);
    GtkTreeIter it;
    gtk_list_store_append(p->store, &it);
    fill_row(p, &it, child, info);
    g_object_unref(child);
    GtkTreePath *path = gtk_tree_model_get_path(GTK_TREE_MODEL(p->store), &it);
    g_hash_table_insert(p->rows, g_strdup(name), gtk_tree_row_reference_new(GTK_TREE_MODEL(p->store), path));
    gtk_tree_path_free(path);
}

static void remove_row(KfPane *p, const char *name)
{
    GtkTreeIter it;
    if (row_iter(p, name, &it)) {
        gtk_list_store_remove(p->store, &it);
        g_hash_table_remove(p->rows, name);
    }
}

/* ---- loading ------------------------------------------------------------ */

static void show_message(KfPane *p, GtkMessageType type, const char *text)
{
    if (!text) {
        gtk_widget_hide(p->msg_bar);
        return;
    }
    gtk_info_bar_set_message_type(GTK_INFO_BAR(p->msg_bar), type);
    gtk_label_set_text(GTK_LABEL(p->msg_label), text);
    gtk_widget_show(p->msg_bar);
}

static void load_ctx_free(LoadCtx *c)
{
    if (c->en)
        g_object_unref(c->en);
    g_object_unref(c->cancel);
    g_free(c);
}

static GtkAdjustment *pane_vadj(KfPane *p)
{
    GtkWidget *sw = p->view == KF_VIEW_ICONS ? p->sw_icons : p->sw_list;
    return gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(sw));
}

double kf_pane_get_scroll(KfPane *p)
{
    return p->pending_scroll > 0 ? p->pending_scroll : gtk_adjustment_get_value(pane_vadj(p));
}

/* After the resize pass, so the adjustment's range already covers the rows. */
static void schedule_scroll(KfPane *p);

/* A background tab has no allocation yet; it is applied when shown. */
static void on_sw_map(GtkWidget *sw, gpointer data)
{
    g_signal_handlers_disconnect_by_func(sw, on_sw_map, data);
    schedule_scroll(data);
}

static gboolean apply_scroll(gpointer data)
{
    KfPane *p = data;
    p->scroll_idle = 0;
    GtkWidget *sw = p->view == KF_VIEW_ICONS ? p->sw_icons : p->sw_list;
    if (!gtk_widget_get_mapped(sw)) {
        g_signal_connect(sw, "map", G_CALLBACK(on_sw_map), p);
        return G_SOURCE_REMOVE;
    }
    GtkAdjustment *adj = pane_vadj(p);
    double max = gtk_adjustment_get_upper(adj) - gtk_adjustment_get_page_size(adj);
    gtk_adjustment_set_value(adj, CLAMP(p->pending_scroll, 0, MAX(max, 0)));
    p->pending_scroll = 0;
    return G_SOURCE_REMOVE;
}

static void schedule_scroll(KfPane *p)
{
    if (!p->scroll_idle)
        p->scroll_idle = g_idle_add(apply_scroll, p);
}

void kf_pane_restore_scroll(KfPane *p, double value)
{
    p->pending_scroll = value;
    if (!p->loading && value > 0)
        schedule_scroll(p);
}

static void load_finished(KfPane *p)
{
    p->loading = FALSE;
    kf_pane_apply_sort(p);
    /* Put the keyboard cursor on the restored selection, so arrow keys
     * continue from it. Setting the cursor can collapse a multiple
     * selection to that row, so the selection is re-applied after it. */
    GList *sel = selected_paths(p);
    if (sel) {
        if (p->view == KF_VIEW_ICONS) {
            GtkIconView *iv = GTK_ICON_VIEW(p->iconview);
            gtk_icon_view_set_cursor(iv, sel->data, NULL, FALSE);
            for (GList *l = sel; l; l = l->next)
                gtk_icon_view_select_path(iv, l->data);
        } else {
            GtkTreeView *tv = GTK_TREE_VIEW(p->treeview);
            gtk_tree_view_set_cursor(tv, sel->data, NULL, FALSE);
            for (GList *l = sel; l; l = l->next)
                gtk_tree_selection_select_path(gtk_tree_view_get_selection(tv), l->data);
        }
        g_list_free_full(sel, (GDestroyNotify)gtk_tree_path_free);
    }
    if (p->pending_focus) {
        p->pending_focus = FALSE;
        kf_pane_focus_view(p);
    }
    if (p->pending_scroll > 0)
        schedule_scroll(p);
    if (gtk_tree_model_iter_n_children(p->sort, NULL) == 0 && !gtk_widget_get_visible(p->msg_bar))
        show_message(p, GTK_MESSAGE_INFO, _("This folder is empty."));
    kf_app_pane_changed(p->app, p, KF_CHANGE_LOADED);
    kf_pane_request_thumbs(p);
    kf_hover_refresh(p);
}

static void on_next_files(GObject *src, GAsyncResult *res, gpointer data)
{
    LoadCtx *c = data;
    GError *err = NULL;
    GList *infos = g_file_enumerator_next_files_finish(G_FILE_ENUMERATOR(src), res, &err);
    if (g_cancellable_is_cancelled(c->cancel)) {
        g_list_free_full(infos, g_object_unref);
        g_clear_error(&err);
        load_ctx_free(c);
        return;
    }
    KfPane *p = c->pane;
    if (err) {
        show_message(p, GTK_MESSAGE_WARNING, err->message);
        g_clear_error(&err);
    }
    for (GList *l = infos; l; l = l->next) {
        add_info(p, l->data);
        apply_pending_select(p, g_file_info_get_name(l->data));
    }
    gboolean more = infos != NULL;
    g_list_free_full(infos, g_object_unref);
    if (more) {
        g_file_enumerator_next_files_async(c->en, 200, G_PRIORITY_DEFAULT, c->cancel, on_next_files, c);
        queue_stats(p);
        return;
    }
    g_file_enumerator_close_async(c->en, G_PRIORITY_DEFAULT, NULL, NULL, NULL);
    load_ctx_free(c);
    load_finished(p);
}

static void on_mounted(GObject *src, GAsyncResult *res, gpointer data)
{
    LoadCtx *c = data;
    GError *err = NULL;
    gboolean ok = g_file_mount_enclosing_volume_finish(G_FILE(src), res, &err);
    if (g_cancellable_is_cancelled(c->cancel)) {
        g_clear_error(&err);
        load_ctx_free(c);
        return;
    }
    KfPane *p = c->pane;
    load_ctx_free(c);
    if (ok || (err && g_error_matches(err, G_IO_ERROR, G_IO_ERROR_ALREADY_MOUNTED))) {
        g_clear_error(&err);
        load_start(p);
        return;
    }
    p->loading = FALSE;
    show_message(p, GTK_MESSAGE_ERROR, err ? err->message : _("Could not mount this location."));
    g_clear_error(&err);
    kf_app_pane_changed(p->app, p, KF_CHANGE_LOADED);
}

static void on_enumerate(GObject *src, GAsyncResult *res, gpointer data)
{
    LoadCtx *c = data;
    GError *err = NULL;
    GFileEnumerator *en = g_file_enumerate_children_finish(G_FILE(src), res, &err);
    if (g_cancellable_is_cancelled(c->cancel)) {
        if (en)
            g_object_unref(en);
        g_clear_error(&err);
        load_ctx_free(c);
        return;
    }
    KfPane *p = c->pane;
    if (!en) {
        if (g_error_matches(err, G_IO_ERROR, G_IO_ERROR_NOT_MOUNTED)) {
            GMountOperation *mo = gtk_mount_operation_new(GTK_WINDOW(p->app->win));
            g_file_mount_enclosing_volume(p->dir, G_MOUNT_MOUNT_NONE, mo, c->cancel, on_mounted, c);
            g_object_unref(mo);
            g_clear_error(&err);
            return;
        }
        show_message(p, GTK_MESSAGE_ERROR, err->message);
        g_clear_error(&err);
        p->loading = FALSE;
        load_ctx_free(c);
        kf_app_pane_changed(p->app, p, KF_CHANGE_LOADED);
        return;
    }
    c->en = en;
    g_file_enumerator_next_files_async(en, 200, G_PRIORITY_DEFAULT, c->cancel, on_next_files, c);
}

static void on_monitor(GFileMonitor *m, GFile *file, GFile *other, GFileMonitorEvent ev, gpointer data);

static void on_info_added(GObject *src, GAsyncResult *res, gpointer data)
{
    LoadCtx *c = data;
    GFileInfo *info = g_file_query_info_finish(G_FILE(src), res, NULL);
    if (g_cancellable_is_cancelled(c->cancel)) {
        if (info)
            g_object_unref(info);
        load_ctx_free(c);
        return;
    }
    KfPane *p = c->pane;
    if (info) {
        add_info(p, info);
        apply_pending_select(p, g_file_info_get_name(info));
        g_object_unref(info);
        queue_stats(p);
        kf_pane_request_thumbs(p);
    }
    load_ctx_free(c);
}

static void on_info_updated(GObject *src, GAsyncResult *res, gpointer data)
{
    LoadCtx *c = data;
    GFileInfo *info = g_file_query_info_finish(G_FILE(src), res, NULL);
    if (g_cancellable_is_cancelled(c->cancel)) {
        if (info)
            g_object_unref(info);
        load_ctx_free(c);
        return;
    }
    KfPane *p = c->pane;
    if (info) {
        GtkTreeIter it;
        const char *name = g_file_info_get_name(info);
        if (name && row_iter(p, name, &it)) {
            GFile *child = g_file_get_child(p->dir, name);
            fill_row(p, &it, child, info);
            /* The content changed: any thumbnail is stale. */
            gtk_list_store_set(p->store, &it, KF_COL_THSTATE, KF_TH_NONE, -1);
            g_object_unref(child);
            queue_stats(p);
            kf_pane_request_thumbs(p);
        }
        g_object_unref(info);
    }
    load_ctx_free(c);
}

static void query_async(KfPane *p, GFile *file, GAsyncReadyCallback cb)
{
    LoadCtx *c = g_new0(LoadCtx, 1);
    c->pane = p;
    c->cancel = g_object_ref(p->cancel);
    g_file_query_info_async(file, ATTRS, G_FILE_QUERY_INFO_NONE, G_PRIORITY_DEFAULT, c->cancel, cb, c);
}

static void on_monitor(GFileMonitor *m, GFile *file, GFile *other, GFileMonitorEvent ev, gpointer data)
{
    (void)m;
    KfPane *p = data;
    if (p->loading)
        return;     /* the enumeration will see it */
    gboolean in_dir = g_file_has_parent(file, p->dir);
    char *name = g_file_get_basename(file);
    switch (ev) {
    case G_FILE_MONITOR_EVENT_CREATED:
    case G_FILE_MONITOR_EVENT_MOVED_IN:
        if (in_dir)
            query_async(p, file, on_info_added);
        break;
    case G_FILE_MONITOR_EVENT_DELETED:
    case G_FILE_MONITOR_EVENT_MOVED_OUT:
        if (in_dir) {
            remove_row(p, name);
            queue_stats(p);
        }
        break;
    case G_FILE_MONITOR_EVENT_RENAMED:
        if (in_dir)
            remove_row(p, name);
        if (other && g_file_has_parent(other, p->dir))
            query_async(p, other, on_info_added);
        queue_stats(p);
        break;
    case G_FILE_MONITOR_EVENT_CHANGES_DONE_HINT:
    case G_FILE_MONITOR_EVENT_ATTRIBUTE_CHANGED:
        if (in_dir)
            query_async(p, file, on_info_updated);
        break;
    default:
        break;
    }
    g_free(name);
}

static void load_start(KfPane *p)
{
    if (p->cancel) {
        g_cancellable_cancel(p->cancel);
        g_object_unref(p->cancel);
    }
    p->cancel = g_cancellable_new();
    if (p->monitor) {
        g_file_monitor_cancel(p->monitor);
        g_object_unref(p->monitor);
        p->monitor = NULL;
    }
    show_message(p, GTK_MESSAGE_INFO, NULL);
    p->loading = TRUE;
    kf_pane_apply_sort(p);          /* parks the sort while loading */
    gtk_list_store_clear(p->store);
    g_hash_table_remove_all(p->rows);

    LoadCtx *c = g_new0(LoadCtx, 1);
    c->pane = p;
    c->cancel = g_object_ref(p->cancel);
    g_file_enumerate_children_async(p->dir, ATTRS, G_FILE_QUERY_INFO_NONE, G_PRIORITY_DEFAULT,
                                    c->cancel, on_enumerate, c);

    p->monitor = g_file_monitor_directory(p->dir, G_FILE_MONITOR_WATCH_MOVES, NULL, NULL);
    if (p->monitor)
        g_signal_connect(p->monitor, "changed", G_CALLBACK(on_monitor), p);
    queue_stats(p);
}

/* ---- navigation --------------------------------------------------------- */

/* One history step: the folder as it was left, so going back or forward
 * lands on the same selection at the same scroll position. */
typedef struct {
    GFile *dir;
    GList *sel;                 /* basenames */
    double scroll;
} KfHistoryEntry;

static void history_entry_free(gpointer data)
{
    KfHistoryEntry *e = data;
    g_object_unref(e->dir);
    g_list_free_full(e->sel, g_free);
    g_free(e);
}

static void history_list_free(GList *list)
{
    g_list_free_full(list, history_entry_free);
}

/* Remember the pane's current folder, selection and scroll. */
static void history_push(GList **list, KfPane *p)
{
    if (!p->dir)
        return;
    KfHistoryEntry *e;
    if (*list && g_file_equal(((KfHistoryEntry *)(*list)->data)->dir, p->dir)) {
        e = (*list)->data;      /* same folder again: refresh its state */
        g_list_free_full(e->sel, g_free);
        e->sel = NULL;
    } else {
        e = g_new0(KfHistoryEntry, 1);
        e->dir = g_object_ref(p->dir);
        *list = g_list_prepend(*list, e);
    }
    GList *sel = kf_pane_selected(p);
    for (GList *l = sel; l; l = l->next)
        e->sel = g_list_append(e->sel, g_file_get_basename(l->data));
    kf_files_free(sel);
    e->scroll = kf_pane_get_scroll(p);
    if (g_list_length(*list) > 100) {
        GList *last = g_list_last(*list);
        history_entry_free(last->data);
        *list = g_list_delete_link(*list, last);
    }
}

/* Event for the next kf_pane_navigate(): back/forward/up say which one they
 * are, a plain user navigation (crumb, sidebar, double-click) is "folder-open",
 * and startup/split-view navigations (push_history FALSE) are silent. */
static const char *nav_sound;

static void navigate_internal(KfPane *p, GFile *dir, gboolean push_history, GFile *select_after,
                              KfHistoryEntry *restore)
{
    const char *snd = nav_sound ? nav_sound : (push_history ? "folder-open" : NULL);
    nav_sound = NULL;
    if (snd && !(p->dir && g_file_equal(p->dir, dir)))
        xis_sound_play(snd);
    if (p->dir && g_file_equal(p->dir, dir)) {
        kf_pane_reload(p);
        return;
    }
    if (push_history && p->dir) {
        history_push(&p->back, p);
        history_list_free(p->fwd);
        p->fwd = NULL;
    }
    p->pending_scroll = restore ? restore->scroll : 0;
    p->pending_focus = restore != NULL;
    g_list_free_full(p->pending_select, g_free);
    p->pending_select = NULL;
    if (restore && restore->sel) {
        /* The selection as it was left wins over select_after. */
        for (GList *l = restore->sel; l; l = l->next)
            p->pending_select = g_list_append(p->pending_select, g_strdup(l->data));
    } else if (select_after)
        p->pending_select = g_list_append(NULL, g_file_get_basename(select_after));
    if (p->dir)
        g_object_unref(p->dir);
    p->dir = g_object_ref(dir);
    /* Effective settings: the folder's own .kf.conf when per-folder
     * settings are on and it has one, else the global defaults. */
    p->vs = kf_view_from_config(&p->app->cfg);
    if (p->app->cfg.per_folder)
        kf_folder_settings_load(dir, &p->vs);
    kf_pane_apply_settings(p);
    kf_pane_show_filter(p, FALSE);
    kf_crumbs_set_location(p->crumbs, dir);
    load_start(p);
    kf_app_pane_changed(p->app, p, KF_CHANGE_DIR);
}

void kf_pane_navigate(KfPane *p, GFile *dir, gboolean push_history, GFile *select_after)
{
    navigate_internal(p, dir, push_history, select_after, NULL);
}

void kf_pane_go_back(KfPane *p)
{
    if (!p->back)
        return;
    KfHistoryEntry *to = p->back->data;
    p->back = g_list_delete_link(p->back, p->back);
    GFile *from = g_object_ref(p->dir);
    history_push(&p->fwd, p);
    nav_sound = "folder-back";
    /* With no remembered selection, the folder we came from is selected. */
    navigate_internal(p, to->dir, FALSE, from, to);
    g_object_unref(from);
    history_entry_free(to);
}

void kf_pane_go_forward(KfPane *p)
{
    if (!p->fwd)
        return;
    KfHistoryEntry *to = p->fwd->data;
    p->fwd = g_list_delete_link(p->fwd, p->fwd);
    history_push(&p->back, p);
    nav_sound = "folder-forward";
    navigate_internal(p, to->dir, FALSE, NULL, to);
    history_entry_free(to);
}

void kf_pane_go_up(KfPane *p)
{
    GFile *par = g_file_get_parent(p->dir);
    if (!par)
        return;
    GFile *from = g_object_ref(p->dir);
    nav_sound = "folder-up";
    kf_pane_navigate(p, par, TRUE, from);
    g_object_unref(from);
    g_object_unref(par);
}

gboolean kf_pane_can_back(KfPane *p) { return p->back != NULL; }
gboolean kf_pane_can_forward(KfPane *p) { return p->fwd != NULL; }

gboolean kf_pane_can_up(KfPane *p)
{
    GFile *par = p->dir ? g_file_get_parent(p->dir) : NULL;
    if (!par)
        return FALSE;
    g_object_unref(par);
    return TRUE;
}

void kf_pane_reload(KfPane *p)
{
    /* Keep the selection across a reload. */
    GList *sel = kf_pane_selected(p);
    g_list_free_full(p->pending_select, g_free);
    p->pending_select = NULL;
    for (GList *l = sel; l; l = l->next)
        p->pending_select = g_list_append(p->pending_select, g_file_get_basename(l->data));
    kf_files_free(sel);
    load_start(p);
}

/* ---- selection ---------------------------------------------------------- */

static GList *selected_paths(KfPane *p)
{
    if (p->view == KF_VIEW_ICONS)
        return gtk_icon_view_get_selected_items(GTK_ICON_VIEW(p->iconview));
    GtkTreeModel *m;
    return gtk_tree_selection_get_selected_rows(gtk_tree_view_get_selection(GTK_TREE_VIEW(p->treeview)), &m);
}

GList *kf_pane_selected(KfPane *p)
{
    GList *paths = selected_paths(p), *out = NULL;
    for (GList *l = paths; l; l = l->next) {
        GtkTreeIter it;
        GFile *f = NULL;
        if (gtk_tree_model_get_iter(p->sort, &it, l->data)) {
            gtk_tree_model_get(p->sort, &it, KF_COL_FILE, &f, -1);
            if (f)
                out = g_list_append(out, f);
        }
    }
    g_list_free_full(paths, (GDestroyNotify)gtk_tree_path_free);
    return out;
}

guint kf_pane_selection_count(KfPane *p)
{
    GList *paths = selected_paths(p);
    guint n = g_list_length(paths);
    g_list_free_full(paths, (GDestroyNotify)gtk_tree_path_free);
    return n;
}

void kf_pane_select_all(KfPane *p)
{
    if (p->view == KF_VIEW_ICONS)
        gtk_icon_view_select_all(GTK_ICON_VIEW(p->iconview));
    else
        gtk_tree_selection_select_all(gtk_tree_view_get_selection(GTK_TREE_VIEW(p->treeview)));
}

void kf_pane_select_none(KfPane *p)
{
    if (p->view == KF_VIEW_ICONS)
        gtk_icon_view_unselect_all(GTK_ICON_VIEW(p->iconview));
    else
        gtk_tree_selection_unselect_all(gtk_tree_view_get_selection(GTK_TREE_VIEW(p->treeview)));
}

void kf_pane_select_invert(KfPane *p)
{
    GtkTreeIter it;
    gboolean ok = gtk_tree_model_get_iter_first(p->sort, &it);
    while (ok) {
        GtkTreePath *path = gtk_tree_model_get_path(p->sort, &it);
        if (p->view == KF_VIEW_ICONS) {
            GtkIconView *iv = GTK_ICON_VIEW(p->iconview);
            if (gtk_icon_view_path_is_selected(iv, path))
                gtk_icon_view_unselect_path(iv, path);
            else
                gtk_icon_view_select_path(iv, path);
        } else {
            GtkTreeSelection *s = gtk_tree_view_get_selection(GTK_TREE_VIEW(p->treeview));
            if (gtk_tree_selection_path_is_selected(s, path))
                gtk_tree_selection_unselect_path(s, path);
            else
                gtk_tree_selection_select_path(s, path);
        }
        gtk_tree_path_free(path);
        ok = gtk_tree_model_iter_next(p->sort, &it);
    }
}

/* Store path -> the path the views use (NULL while it is filtered out). */
static GtkTreePath *view_path_for(KfPane *p, GtkTreePath *store_path)
{
    GtkTreePath *fp = gtk_tree_model_filter_convert_child_path_to_path(GTK_TREE_MODEL_FILTER(p->filter), store_path);
    if (!fp)
        return NULL;
    GtkTreePath *vp = gtk_tree_model_sort_convert_child_path_to_path(GTK_TREE_MODEL_SORT(p->sort), fp);
    gtk_tree_path_free(fp);
    return vp;
}

void kf_pane_select_names(KfPane *p, GList *names)
{
    gboolean first = TRUE;
    for (GList *l = names; l; l = l->next) {
        GtkTreeRowReference *rr = g_hash_table_lookup(p->rows, l->data);
        if (!rr)
            continue;
        GtkTreePath *sp = gtk_tree_row_reference_get_path(rr);
        if (!sp)
            continue;
        GtkTreePath *vp = view_path_for(p, sp);
        gtk_tree_path_free(sp);
        if (!vp)
            continue;
        if (p->view == KF_VIEW_ICONS) {
            GtkIconView *iv = GTK_ICON_VIEW(p->iconview);
            gtk_icon_view_select_path(iv, vp);
            if (first)
                gtk_icon_view_scroll_to_path(iv, vp, FALSE, 0, 0);
        } else {
            GtkTreeView *tv = GTK_TREE_VIEW(p->treeview);
            gtk_tree_selection_select_path(gtk_tree_view_get_selection(tv), vp);
            if (first)
                gtk_tree_view_scroll_to_cell(tv, vp, NULL, FALSE, 0, 0);
        }
        first = FALSE;
        gtk_tree_path_free(vp);
    }
}

void kf_pane_select_when_added(KfPane *p, const char *name)
{
    if (!p)
        return;                 /* context-menu process: no pane to select in */
    GList *one = g_list_append(NULL, (gpointer)name);
    if (g_hash_table_contains(p->rows, name))
        kf_pane_select_names(p, one);
    else
        p->pending_select = g_list_append(p->pending_select, g_strdup(name));
    g_list_free(one);
}

/* In split view the active pane gets a strip in the selection color. */
void kf_pane_set_active(KfPane *p, gboolean active, gboolean show_marker)
{
    if (!show_marker) {
        gtk_widget_hide(p->active_bar);
        return;
    }
    gtk_widget_show(p->active_bar);
    GtkStyle *st = gtk_widget_get_style(p->box);
    gtk_widget_modify_bg(p->active_bar, GTK_STATE_NORMAL, active ? &st->bg[GTK_STATE_SELECTED] : NULL);
}

void kf_pane_focus_view(KfPane *p)
{
    gtk_widget_grab_focus(p->view == KF_VIEW_ICONS ? p->iconview : p->treeview);
}

gboolean kf_pane_file_info(KfPane *p, GFile *f, gboolean *is_dir, char **ctype)
{
    char *name = g_file_get_basename(f);
    GtkTreeIter it;
    gboolean ok = row_iter(p, name, &it) != NULL;
    g_free(name);
    if (!ok)
        return FALSE;
    gboolean d = FALSE;
    char *ct = NULL;
    gtk_tree_model_get(GTK_TREE_MODEL(p->store), &it, KF_COL_ISDIR, &d, KF_COL_CTYPE, &ct, -1);
    if (is_dir)
        *is_dir = d;
    if (ctype)
        *ctype = ct;
    else
        g_free(ct);
    return TRUE;
}

void kf_pane_stats(KfPane *p, gboolean selection_only, guint *folders, guint *folder_links,
                   guint *files, guint *file_links, guint64 *bytes)
{
    *folders = *folder_links = *files = *file_links = 0;
    *bytes = 0;
    GtkTreeModel *m = selection_only ? p->sort : p->filter;
    GList *paths = selection_only ? selected_paths(p) : NULL;
    GtkTreeIter it;
    gboolean ok = selection_only ? paths != NULL : gtk_tree_model_get_iter_first(m, &it);
    for (GList *l = paths; ok; ok = selection_only ? (l = l->next) != NULL : gtk_tree_model_iter_next(m, &it)) {
        if (selection_only && !gtk_tree_model_get_iter(m, &it, l->data))
            continue;
        gboolean d, link;
        guint64 sz;
        gtk_tree_model_get(m, &it, KF_COL_ISDIR, &d, KF_COL_SYMLINK, &link, KF_COL_SIZE, &sz, -1);
        if (d) {
            (*folders)++;
            if (link)
                (*folder_links)++;
        } else {
            (*files)++;
            if (link)
                (*file_links)++;
            *bytes += sz;
        }
    }
    g_list_free_full(paths, (GDestroyNotify)gtk_tree_path_free);
}

char *kf_pane_selected_link_target(KfPane *p)
{
    GList *paths = selected_paths(p);
    char *out = NULL;
    GtkTreeIter it;
    if (paths && !paths->next && gtk_tree_model_get_iter(p->sort, &it, paths->data)) {
        gboolean link = FALSE;
        char *target = NULL;
        GFile *f = NULL;
        gtk_tree_model_get(p->sort, &it, KF_COL_SYMLINK, &link, KF_COL_LINKTARGET, &target, KF_COL_FILE, &f, -1);
        if (link && target) {
            /* a relative target is shown resolved against the link's folder */
            if (!g_path_is_absolute(target) && f && g_file_is_native(f)) {
                GFile *parent = g_file_get_parent(f);
                GFile *resolved = parent ? g_file_get_child(parent, target) : NULL;
                out = resolved ? g_file_get_path(resolved) : NULL;
                if (resolved)
                    g_object_unref(resolved);
                if (parent)
                    g_object_unref(parent);
            }
            if (!out)
                out = g_strdup(target);
        }
        g_free(target);
        if (f)
            g_object_unref(f);
    }
    g_list_free_full(paths, (GDestroyNotify)gtk_tree_path_free);
    return out;
}

static gboolean stats_idle_cb(gpointer data)
{
    KfPane *p = data;
    p->stats_idle = 0;
    kf_app_pane_changed(p->app, p, KF_CHANGE_CONTENT);
    return FALSE;
}

static void queue_stats(KfPane *p)
{
    if (!p->stats_idle)
        p->stats_idle = g_timeout_add(150, stats_idle_cb, p);
}

/* ---- thumbnails --------------------------------------------------------- */

#define THUMB_KEEP 200      /* rows past the requested range that keep their thumbnail */

static void on_thumb(GFile *file, GdkPixbuf *pb, gpointer data)
{
    KfPane *p = data;
    char *name = g_file_get_basename(file);
    GtkTreeIter it;
    char *ctype = NULL;
    if (row_iter(p, name, &it))
        gtk_tree_model_get(GTK_TREE_MODEL(p->store), &it, KF_COL_CTYPE, &ctype, -1);
    if (!p->vs.thumbnails || (ctype && !kf_thumbs_supported(ctype))) {
        if (row_iter(p, name, &it))
            gtk_list_store_set(p->store, &it, KF_COL_THSTATE, KF_TH_NONE, -1);
    } else if (row_iter(p, name, &it)) {
        if (pb) {
            GdkPixbuf *fit = kf_icon_fit(pb, cur_icon_px(p));
            gtk_list_store_set(p->store, &it, KF_COL_ICON, fit, KF_COL_THSTATE, KF_TH_SHOWN, -1);
            g_object_unref(fit);
        } else {
            gtk_list_store_set(p->store, &it, KF_COL_THSTATE, KF_TH_NOTHUMB, -1);
        }
    }
    g_free(ctype);
    g_free(name);
}

/* Back to the theme icon; the next request asks for the thumbnail again. */
static void row_drop_thumb(KfPane *p, GtkTreeIter *row)
{
    char *iconstr = NULL;
    gtk_tree_model_get(GTK_TREE_MODEL(p->store), row, KF_COL_ICONSTR, &iconstr, -1);
    gtk_list_store_set(p->store, row, KF_COL_ICON, kf_icon_lookup(iconstr, cur_icon_px(p)),
                       KF_COL_THSTATE, KF_TH_NONE, -1);
    g_free(iconstr);
}

/* Thumbnails turned off: every row shows its theme icon again, in place
 * (no directory reload). */
void kf_pane_drop_thumbs(KfPane *p)
{
    GtkTreeIter it;
    gboolean ok = gtk_tree_model_get_iter_first(GTK_TREE_MODEL(p->store), &it);
    while (ok) {
        int st = 0;
        gtk_tree_model_get(GTK_TREE_MODEL(p->store), &it, KF_COL_THSTATE, &st, -1);
        if (st == KF_TH_SHOWN)
            row_drop_thumb(p, &it);
        else if (st == KF_TH_PENDING)
            gtk_list_store_set(p->store, &it, KF_COL_THSTATE, KF_TH_NONE, -1);
        ok = gtk_tree_model_iter_next(GTK_TREE_MODEL(p->store), &it);
    }
}

/* ki-thumbnails.conf changed under us: rows whose type was switched
 * off go back to the theme icon (the cache keeps their thumbnails),
 * rows that may show one again ask anew. */
void kf_pane_refresh_thumbs(KfPane *p)
{
    GtkTreeIter it;
    gboolean ok = gtk_tree_model_get_iter_first(GTK_TREE_MODEL(p->store), &it);
    while (ok) {
        int st = 0;
        char *ctype = NULL;
        gtk_tree_model_get(GTK_TREE_MODEL(p->store), &it,
                           KF_COL_THSTATE, &st, KF_COL_CTYPE, &ctype, -1);
        if (st == KF_TH_SHOWN && ctype && !kf_thumbs_supported(ctype))
            row_drop_thumb(p, &it);
        else if (st == KF_TH_NOTHUMB && ctype && kf_thumbs_supported(ctype))
            gtk_list_store_set(p->store, &it, KF_COL_THSTATE, KF_TH_NONE, -1);
        g_free(ctype);
        ok = gtk_tree_model_iter_next(GTK_TREE_MODEL(p->store), &it);
    }
    if (p->vs.thumbnails)
        kf_pane_request_thumbs(p);
}

static gboolean thumbs_idle_cb(gpointer data)
{
    KfPane *p = data;
    p->thumbs_idle = 0;
    if (!p->vs.thumbnails || p->loading || !p->cancel)
        return FALSE;

    /* Only rows near the visible part: scrolling requests more. */
    GtkTreePath *start = NULL, *end = NULL;
    gboolean have;
    if (p->view == KF_VIEW_ICONS)
        have = gtk_icon_view_get_visible_range(GTK_ICON_VIEW(p->iconview), &start, &end);
    else
        have = gtk_tree_view_get_visible_range(GTK_TREE_VIEW(p->treeview), &start, &end);
    if (!have || !start || !end) {
        if (start) gtk_tree_path_free(start);
        if (end) gtk_tree_path_free(end);
        /* No visible range yet: the pane is in a background tab, or the
         * window has not been laid out since it was shown. Giving up here
         * left such a folder without thumbnails until the user scrolled;
         * the map/size-allocate hooks in kf_pane_new() ask again when the
         * pane is shown, and while it is mapped but still unlaid-out this
         * retries. An empty folder has no range either, so don't spin. */
        GtkWidget *view = p->view == KF_VIEW_ICONS ? p->iconview : p->treeview;
        if (gtk_widget_get_mapped(view) && gtk_tree_model_iter_n_children(p->sort, NULL) > 0)
            kf_pane_request_thumbs(p);
        return FALSE;
    }
    int i0 = gtk_tree_path_get_indices(start)[0], i1 = gtk_tree_path_get_indices(end)[0];
    int margin = 40;
    i0 = i0 > margin ? i0 - margin : 0;
    i1 += margin;
    gtk_tree_path_free(start);
    gtk_tree_path_free(end);

    int px = p->vs.zoom <= 128 ? 128 : 256;

    /* Thumbnails of rows far from the view go back to the theme icon, so a
     * long folder scrolled to the end doesn't keep one image per file. */
    int keep0 = i0 > THUMB_KEEP ? i0 - THUMB_KEEP : 0, keep1 = i1 + THUMB_KEEP;

    /* Collect first, mark/request after: changing the store while iterating
     * the sort model would invalidate the iterators. */
    typedef struct { GFile *f; char *ct; gint64 mt; } Want;
    GList *wants = NULL, *evict = NULL;
    GtkTreeIter it;
    int idx = 0;
    gboolean ok = gtk_tree_model_get_iter_first(p->sort, &it);
    while (ok) {
        int st = 0;
        gboolean d = FALSE;
        gtk_tree_model_get(p->sort, &it, KF_COL_THSTATE, &st, KF_COL_ISDIR, &d, -1);
        if (idx >= i0 && idx <= i1 && st == KF_TH_NONE && !d) {
            Want *w = g_new0(Want, 1);
            gtk_tree_model_get(p->sort, &it, KF_COL_CTYPE, &w->ct, KF_COL_FILE, &w->f, KF_COL_MTIME, &w->mt, -1);
            wants = g_list_prepend(wants, w);
        } else if ((idx < keep0 || idx > keep1) && st == KF_TH_SHOWN) {
            GFile *f = NULL;
            gtk_tree_model_get(p->sort, &it, KF_COL_FILE, &f, -1);
            if (f)
                evict = g_list_prepend(evict, f);
        }
        idx++;
        ok = gtk_tree_model_iter_next(p->sort, &it);
    }
    for (GList *l = evict; l; l = l->next) {
        char *name = g_file_get_basename(l->data);
        GtkTreeIter row;
        if (row_iter(p, name, &row))
            row_drop_thumb(p, &row);
        g_free(name);
    }
    g_list_free_full(evict, g_object_unref);
    for (GList *l = g_list_reverse(wants); l; l = l->next) {
        Want *w = l->data;
        char *name = w->f ? g_file_get_basename(w->f) : NULL;
        GtkTreeIter row;
        if (name && row_iter(p, name, &row)) {
            if (w->ct && kf_thumbs_supported(w->ct)) {
                gtk_list_store_set(p->store, &row, KF_COL_THSTATE, KF_TH_PENDING, -1);
                kf_thumbs_request(w->f, w->ct, w->mt, px, p->cancel, on_thumb, p);
            } else {
                gtk_list_store_set(p->store, &row, KF_COL_THSTATE, KF_TH_NOTHUMB, -1);
            }
        }
        g_free(name);
        g_free(w->ct);
        if (w->f)
            g_object_unref(w->f);
        g_free(w);
    }
    g_list_free(wants);
    return FALSE;
}

void kf_pane_request_thumbs(KfPane *p)
{
    if (!p->thumbs_idle)
        p->thumbs_idle = g_timeout_add(80, thumbs_idle_cb, p);
}

static void on_scrolled(GtkAdjustment *adj, gpointer data)
{
    (void)adj;
    kf_pane_request_thumbs(data);
    kf_hover_refresh(data);
}

/* ---- zoom / view mode ---------------------------------------------------- */

void kf_pane_apply_zoom(KfPane *p)
{
    int z = p->vs.zoom;
    int px = cur_icon_px(p);

    int item_w = z + 40;
    gtk_cell_renderer_set_fixed_size(p->icon_pix_r, item_w - 8, z);   /* as wide as the text, icon centered in it */
    gtk_cell_renderer_set_fixed_size(p->list_pix_r, list_icon_px(p), list_icon_px(p));
    /* A fixed text width makes every item the same width: without it, names that
     * wrap are wider than names that don't, and the grid loses its columns. */
    g_object_set(p->icon_text_r, "wrap-width", item_w - 8, NULL);
    gtk_cell_renderer_set_fixed_size(p->icon_text_r, item_w - 8, -1);
    gtk_icon_view_set_item_width(GTK_ICON_VIEW(p->iconview), -1);

    /* A shown thumbnail keeps its current picture (shrunk if it is now too
     * big) until the request below brings one at the new size. */
    GtkTreeIter it;
    gboolean ok = gtk_tree_model_get_iter_first(GTK_TREE_MODEL(p->store), &it);
    while (ok) {
        GdkPixbuf *icon = NULL;
        char *iconstr = NULL;
        int st = 0;
        gtk_tree_model_get(GTK_TREE_MODEL(p->store), &it, KF_COL_ICON, &icon, KF_COL_ICONSTR, &iconstr,
                           KF_COL_THSTATE, &st, -1);
        if (st == KF_TH_SHOWN && icon) {
            GdkPixbuf *pb = kf_icon_fit(icon, px);
            gtk_list_store_set(p->store, &it, KF_COL_ICON, pb, KF_COL_THSTATE, KF_TH_NONE, -1);
            g_object_unref(pb);
        } else {
            gtk_list_store_set(p->store, &it, KF_COL_ICON, kf_icon_lookup(iconstr, px), -1);
            if (st == KF_TH_PENDING)
                gtk_list_store_set(p->store, &it, KF_COL_THSTATE, KF_TH_NONE, -1);
        }
        if (icon)
            g_object_unref(icon);
        g_free(iconstr);
        ok = gtk_tree_model_iter_next(GTK_TREE_MODEL(p->store), &it);
    }
    gtk_widget_queue_resize(p->iconview);
    gtk_widget_queue_resize(p->treeview);
    kf_pane_request_thumbs(p);
    kf_hover_clear(p);              /* item sizes changed; the next motion recomputes */
}

void kf_pane_set_view(KfPane *p, KfViewMode m)
{
    p->view = m;
    kf_hover_clear(p);
    if (m == KF_VIEW_LIST) {
        gtk_widget_hide(p->sw_icons);
        gtk_widget_show(p->sw_list);
    } else {
        gtk_widget_hide(p->sw_list);
        gtk_widget_show(p->sw_icons);
    }
    kf_pane_apply_zoom(p);
}

/* ---- view events -------------------------------------------------------- */

static gboolean sel_idle_cb(gpointer data)
{
    KfPane *p = data;
    p->sel_idle = 0;
    kf_app_pane_changed(p->app, p, KF_CHANGE_SELECTION);
    return FALSE;
}

/* Deferred: removing a selected row emits this while the filter and sort
 * models are still catching up, and reading the selection then crashes. */
static void on_selection(gpointer a, gpointer data)
{
    (void)a;
    KfPane *p = data;
    if (!p->sel_idle)
        p->sel_idle = g_idle_add(sel_idle_cb, p);
}

/* Launch feedback over the icon of a file that is about to be opened. */
static void launch_feedback(KfPane *p, GtkTreePath *path, GdkPixbuf *icon)
{
    GdkRectangle r;
    GdkWindow *bin;
    if (p->view == KF_VIEW_LIST) {
        bin = gtk_tree_view_get_bin_window(GTK_TREE_VIEW(p->treeview));
        GtkTreeViewColumn *col = gtk_tree_view_get_column(GTK_TREE_VIEW(p->treeview), 0);
        gtk_tree_view_get_cell_area(GTK_TREE_VIEW(p->treeview), path, col, &r);
        r.width = gdk_pixbuf_get_width(icon);       /* the icon sits at the start of the name cell */
    } else {
        GList *kids = gdk_window_get_children(gtk_widget_get_window(p->iconview));
        bin = kids ? kids->data : NULL;
        g_list_free(kids);
        GdkRectangle item;
        if (!kf_hover_item_rect(p, path, &item))
            return;
        /* the icon is the item's first cell, centered across it */
        int pad = gtk_icon_view_get_item_padding(GTK_ICON_VIEW(p->iconview));
        r = (GdkRectangle){ item.x, item.y + pad, item.width, gdk_pixbuf_get_height(icon) };
    }
    xis_launchfx_gtk_play(bin, r.x, r.y, r.width, r.height, icon);
}

static void open_path(KfPane *p, GtkTreePath *path)
{
    GtkTreeIter it;
    GFile *f = NULL;
    if (gtk_tree_model_get_iter(p->sort, &it, path)) {
        GdkPixbuf *icon = NULL;
        gboolean is_dir = FALSE;
        gtk_tree_model_get(p->sort, &it, KF_COL_FILE, &f, KF_COL_ICON, &icon, KF_COL_ISDIR, &is_dir, -1);
        if (f) {
            if (!is_dir && icon && p->app->cfg.launch_fx)
                launch_feedback(p, path, icon);
            kf_app_open(p->app, p, f);
            g_object_unref(f);
        }
        if (icon)
            g_object_unref(icon);
    }
}

static void on_item_activated(GtkIconView *iv, GtkTreePath *path, gpointer data)
{
    (void)iv;
    open_path(data, path);
}

static void on_row_activated(GtkTreeView *tv, GtkTreePath *path, GtkTreeViewColumn *col, gpointer data)
{
    (void)tv; (void)col;
    open_path(data, path);
}

static GtkTreePath *path_at(KfPane *p, GdkEventButton *ev)
{
    if (p->view == KF_VIEW_ICONS)
        return gtk_icon_view_get_path_at_pos(GTK_ICON_VIEW(p->iconview), (gint)ev->x, (gint)ev->y);
    GtkTreePath *path = NULL;
    if (ev->window == gtk_tree_view_get_bin_window(GTK_TREE_VIEW(p->treeview)))
        gtk_tree_view_get_path_at_pos(GTK_TREE_VIEW(p->treeview), (gint)ev->x, (gint)ev->y, &path, NULL, NULL, NULL);
    return path;
}

static gboolean path_selected(KfPane *p, GtkTreePath *path)
{
    if (p->view == KF_VIEW_ICONS)
        return gtk_icon_view_path_is_selected(GTK_ICON_VIEW(p->iconview), path);
    return gtk_tree_selection_path_is_selected(gtk_tree_view_get_selection(GTK_TREE_VIEW(p->treeview)), path);
}

static gboolean on_view_button(GtkWidget *w, GdkEventButton *ev, gpointer data)
{
    (void)w;
    KfPane *p = data;
    kf_app_pane_changed(p->app, p, KF_CHANGE_FOCUS);
    if (ev->type != GDK_BUTTON_PRESS)
        return FALSE;
    if (ev->button == 3) {
        GtkTreePath *path = path_at(p, ev);
        if (path) {
            if (!path_selected(p, path)) {
                kf_pane_select_none(p);
                if (p->view == KF_VIEW_ICONS)
                    gtk_icon_view_select_path(GTK_ICON_VIEW(p->iconview), path);
                else
                    gtk_tree_selection_select_path(gtk_tree_view_get_selection(GTK_TREE_VIEW(p->treeview)), path);
            }
            gtk_tree_path_free(path);
        } else {
            kf_pane_select_none(p);
        }
        kf_app_popup_context(p->app, p, ev, path != NULL);
        return TRUE;
    }
    if (ev->button == 2) {      /* middle click on a folder: open it in a new tab */
        GtkTreePath *path = path_at(p, ev);
        GtkTreeIter it;
        GFile *f = NULL;
        gboolean is_dir = FALSE;
        if (path && gtk_tree_model_get_iter(p->sort, &it, path))
            gtk_tree_model_get(p->sort, &it, KF_COL_FILE, &f, KF_COL_ISDIR, &is_dir, -1);
        if (f && is_dir)
            kf_tabs_open(p->app, f, FALSE);
        if (f)
            g_object_unref(f);
        if (path)
            gtk_tree_path_free(path);
        return f != NULL;
    }
    if (ev->button == 8) { kf_pane_go_back(p); return TRUE; }
    if (ev->button == 9) { kf_pane_go_forward(p); return TRUE; }
    return FALSE;
}

/* Ctrl+wheel zooms (icon size), like most file managers and browsers; a plain
 * wheel keeps scrolling. */
static gboolean on_view_scroll(GtkWidget *w, GdkEventScroll *ev, gpointer data)
{
    (void)w;
    KfPane *p = data;
    if (!(ev->state & GDK_CONTROL_MASK))
        return FALSE;
    if (ev->direction == GDK_SCROLL_UP)
        kf_app_zoom_step(p->app, +1);
    else if (ev->direction == GDK_SCROLL_DOWN)
        kf_app_zoom_step(p->app, -1);
    return TRUE;
}

/* Left/right at a row's end wraps to the neighbouring row, like reading
 * order: from the first column to the last item of the row above, and
 * from the last column to the first item of the row below. GtkIconView
 * stops at the row edge, so only that case is handled here; everything
 * else keeps the view's own key handling. */
static gboolean on_icon_key(GtkWidget *w, GdkEventKey *ev, gpointer data)
{
    KfPane *p = data;
    if (ev->keyval != GDK_KEY_Left && ev->keyval != GDK_KEY_Right &&
        ev->keyval != GDK_KEY_KP_Left && ev->keyval != GDK_KEY_KP_Right)
        return FALSE;
    if (ev->state & (GDK_MOD1_MASK | GDK_SUPER_MASK | GDK_META_MASK))
        return FALSE;
    GtkIconView *iv = GTK_ICON_VIEW(w);
    GtkTreePath *cur = NULL;
    gtk_icon_view_get_cursor(iv, &cur, NULL);
    if (!cur)
        return FALSE;
    int index = gtk_tree_path_get_indices(cur)[0];
    int col = gtk_icon_view_get_item_column(iv, cur);
    int n = gtk_tree_model_iter_n_children(p->sort, NULL);
    /* In a right-to-left layout the first column is on the right. */
    gboolean forward = (ev->keyval == GDK_KEY_Right || ev->keyval == GDK_KEY_KP_Right);
    if (gtk_widget_get_direction(w) == GTK_TEXT_DIR_RTL)
        forward = !forward;
    int target = -1;
    if (!forward && col == 0 && index > 0) {
        target = index - 1;
    } else if (forward && index + 1 < n) {
        /* Wrap only at the end of a full row: the next item starts a row. */
        GtkTreePath *next = gtk_tree_path_new_from_indices(index + 1, -1);
        if (gtk_icon_view_get_item_column(iv, next) == 0)
            target = index + 1;
        gtk_tree_path_free(next);
    }
    gtk_tree_path_free(cur);
    if (target < 0)
        return FALSE;
    GtkTreePath *path = gtk_tree_path_new_from_indices(target, -1);
    if (!(ev->state & GDK_CONTROL_MASK)) {
        if (!(ev->state & GDK_SHIFT_MASK))
            gtk_icon_view_unselect_all(iv);
        gtk_icon_view_select_path(iv, path);
    }
    gtk_icon_view_set_cursor(iv, path, NULL, FALSE);
    gtk_icon_view_scroll_to_path(iv, path, FALSE, 0, 0);
    gtk_tree_path_free(path);
    return TRUE;
}

static gboolean on_view_focus(GtkWidget *w, GdkEventFocus *ev, gpointer data)
{
    (void)w; (void)ev;
    KfPane *p = data;
    kf_app_pane_changed(p->app, p, KF_CHANGE_FOCUS);
    return FALSE;
}

static void on_col_clicked(GtkTreeViewColumn *col, gpointer data)
{
    KfPane *p = data;
    kf_app_sort_by(p->app, GPOINTER_TO_INT(g_object_get_data(G_OBJECT(col), "kf-sort")));
}

static void detail_cell(GtkTreeViewColumn *col, GtkCellRenderer *r, GtkTreeModel *m, GtkTreeIter *it, gpointer d)
{
    (void)col;
    char *txt = detail_text(GPOINTER_TO_INT(d), m, it);
    g_object_set(r, "text", txt, NULL);
    g_free(txt);
}

/* Right-click on a column header chooses the columns, as in Dolphin. */
static gboolean on_header_button(GtkWidget *w, GdkEventButton *ev, gpointer data)
{
    (void)w;
    if (ev->button != 3)
        return FALSE;
    KfPane *p = data;
    kf_app_popup_columns_menu(p->app, ev);
    return TRUE;
}

static void add_detail_col(KfPane *p, int detail)
{
    GtkCellRenderer *r = gtk_cell_renderer_text_new();
    if (kDetails[detail].right)
        g_object_set(r, "xalign", 1.0, NULL);
    GtkTreeViewColumn *col = gtk_tree_view_column_new();
    gtk_tree_view_column_set_title(col, kf_detail_label(detail));
    gtk_tree_view_column_pack_start(col, r, TRUE);
    gtk_tree_view_column_set_cell_data_func(col, r, detail_cell, GINT_TO_POINTER(detail), NULL);
    gtk_tree_view_column_set_resizable(col, TRUE);
    gtk_tree_view_column_set_reorderable(col, TRUE);
    gtk_tree_view_column_set_sizing(col, GTK_TREE_VIEW_COLUMN_FIXED);
    gtk_tree_view_column_set_fixed_width(col, kDetails[detail].width);
    gtk_tree_view_column_set_clickable(col, TRUE);
    gtk_tree_view_column_set_visible(col, (p->vs.list_cols & (1u << detail)) != 0);
    g_object_set_data(G_OBJECT(col), "kf-sort", GINT_TO_POINTER(kDetails[detail].sort));
    g_object_set_data(G_OBJECT(col), "kf-detail", GINT_TO_POINTER(detail));
    g_signal_connect(col, "clicked", G_CALLBACK(on_col_clicked), p);
    gtk_tree_view_append_column(GTK_TREE_VIEW(p->treeview), col);
    GtkWidget *button = col->button;    /* GTK2 has no get_button() */
    if (button)
        g_signal_connect(button, "button-press-event", G_CALLBACK(on_header_button), p);
}

void kf_pane_apply_columns(KfPane *p)
{
    GList *cols = gtk_tree_view_get_columns(GTK_TREE_VIEW(p->treeview));
    for (GList *l = cols; l; l = l->next) {
        int d = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(l->data), "kf-detail"));
        if (d >= 0)
            gtk_tree_view_column_set_visible(l->data, (p->vs.list_cols & (1u << d)) != 0);
    }
    g_list_free(cols);
}

void kf_pane_apply_icon_details(KfPane *p)
{
    p->hl_valid = FALSE;        /* the hover layout measures the text */
    gtk_widget_queue_resize(p->iconview);   /* row heights follow the detail lines */
    kf_hover_refresh(p);
}

void kf_pane_apply_settings(KfPane *p)
{
    kf_pane_set_view(p, p->vs.view);
    kf_pane_apply_sort(p);
    kf_pane_apply_columns(p);
    kf_pane_apply_icon_details(p);
    kf_pane_apply_filter(p);
    kf_pane_apply_zoom(p);
    if (p->vs.thumbnails)
        kf_pane_request_thumbs(p);
    else
        kf_pane_drop_thumbs(p);
}

static void on_msg_response(GtkInfoBar *bar, gint resp, gpointer data)
{
    (void)resp;
    (void)data;
    gtk_widget_hide(GTK_WIDGET(bar));
}

static void on_filter_changed(GtkEditable *e, gpointer data)
{
    KfPane *p = data;
    g_free(p->filter_text);
    p->filter_text = g_strdup(gtk_entry_get_text(GTK_ENTRY(e)));
    kf_pane_apply_filter(p);
}

static gboolean on_filter_key(GtkWidget *w, GdkEventKey *ev, gpointer data)
{
    (void)w;
    if (ev->keyval == GDK_KEY_Escape) {
        kf_pane_show_filter(data, FALSE);
        return TRUE;
    }
    return FALSE;
}

static void on_filter_close(GtkButton *b, gpointer data)
{
    (void)b;
    kf_pane_show_filter(data, FALSE);
}

void kf_pane_show_filter(KfPane *p, gboolean show)
{
    if (show) {
        gtk_widget_show(p->filter_bar);
        gtk_widget_grab_focus(p->filter_entry);
        return;
    }
    gboolean had = gtk_widget_get_visible(p->filter_bar);
    gtk_widget_hide(p->filter_bar);
    if (p->filter_text && *p->filter_text) {
        g_free(p->filter_text);
        p->filter_text = NULL;
        gtk_entry_set_text(GTK_ENTRY(p->filter_entry), "");
        kf_pane_apply_filter(p);
    }
    if (had)
        kf_pane_focus_view(p);
}

KfPane *kf_pane_new(KfApp *app)
{
    static gboolean rc_done;
    if (!rc_done) {
        /* Scroll bars outside the views' frame, so the right pane's bar ends at
         * the window's edge and a maximized window's is under the screen edge. */
        gtk_rc_parse_string("style \"kifiles-view-sw\" { GtkScrolledWindow::scrollbars-within-bevel = 0 }\n"
                            "widget \"*.kifiles-view-sw\" style \"kifiles-view-sw\"\n");
        rc_done = TRUE;
    }
    KfPane *p = g_new0(KfPane, 1);
    p->app = app;
    p->rows = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)gtk_tree_row_reference_free);
    p->typedescs = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    p->store = gtk_list_store_new(KF_N_COLS, G_TYPE_OBJECT, G_TYPE_STRING, GDK_TYPE_PIXBUF,
                                  G_TYPE_UINT64, G_TYPE_INT64, G_TYPE_STRING, G_TYPE_BOOLEAN, G_TYPE_BOOLEAN,
                                  G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_INT,
                                  G_TYPE_BOOLEAN, G_TYPE_STRING, G_TYPE_INT64, G_TYPE_INT64,
                                  G_TYPE_STRING, G_TYPE_UINT);
    p->filter = gtk_tree_model_filter_new(GTK_TREE_MODEL(p->store), NULL);
    gtk_tree_model_filter_set_visible_func(GTK_TREE_MODEL_FILTER(p->filter), visible_cb, p, NULL);
    p->sort = gtk_tree_model_sort_new_with_model(p->filter);
    gtk_tree_sortable_set_default_sort_func(GTK_TREE_SORTABLE(p->sort), unsorted_cb, NULL, NULL);

    p->box = gtk_vbox_new(FALSE, 0);
    p->crumbs = kf_crumbs_new(p);
    GtkWidget *cb = gtk_hbox_new(FALSE, 0);
    gtk_container_set_border_width(GTK_CONTAINER(cb), 2);
    gtk_box_pack_start(GTK_BOX(cb), p->crumbs, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(p->box), cb, FALSE, FALSE, 0);
    p->active_bar = gtk_event_box_new();
    gtk_widget_set_size_request(p->active_bar, -1, 3);
    gtk_widget_set_no_show_all(p->active_bar, TRUE);
    gtk_box_pack_start(GTK_BOX(p->box), p->active_bar, FALSE, FALSE, 0);

    /* message bar (errors, "empty folder") */
    p->msg_bar = gtk_info_bar_new();
    gtk_info_bar_add_button(GTK_INFO_BAR(p->msg_bar), GTK_STOCK_CLOSE, GTK_RESPONSE_CLOSE);
    p->msg_label = gtk_label_new("");
    gtk_label_set_line_wrap(GTK_LABEL(p->msg_label), TRUE);
    gtk_label_set_selectable(GTK_LABEL(p->msg_label), TRUE);
    gtk_container_add(GTK_CONTAINER(gtk_info_bar_get_content_area(GTK_INFO_BAR(p->msg_bar))), p->msg_label);
    gtk_widget_show(p->msg_label);
    gtk_widget_set_no_show_all(p->msg_bar, TRUE);
    g_signal_connect(p->msg_bar, "response", G_CALLBACK(on_msg_response), NULL);
    gtk_box_pack_start(GTK_BOX(p->box), p->msg_bar, FALSE, FALSE, 0);

    /* icon view */
    p->iconview = gtk_icon_view_new_with_model(p->sort);
    GtkIconView *iv = GTK_ICON_VIEW(p->iconview);
    /* The icon view requests the width of its last layout, which would make the
     * window unable to shrink once it has been wide; it wraps to whatever
     * width it is given, so ask for next to nothing. */
    gtk_widget_set_size_request(p->iconview, 1, -1);
    gtk_icon_view_set_selection_mode(iv, GTK_SELECTION_MULTIPLE);
    gtk_icon_view_set_spacing(iv, 2);
    gtk_icon_view_set_row_spacing(iv, 4);
    gtk_icon_view_set_column_spacing(iv, 2);
    gtk_icon_view_set_margin(iv, 6);
    p->icon_pix_r = gtk_cell_renderer_pixbuf_new();
    g_object_set(p->icon_pix_r, "xalign", 0.5, "yalign", 0.5, NULL);
    gtk_cell_layout_pack_start(GTK_CELL_LAYOUT(iv), p->icon_pix_r, FALSE);
    gtk_cell_layout_set_cell_data_func(GTK_CELL_LAYOUT(iv), p->icon_pix_r, icon_cell, p, NULL);
    p->icon_text_r = gtk_cell_renderer_text_new();
    /* Centered by Pango inside the fixed wrap width; xalign 0.5 on top of that
     * would shift it by the same amount again. */
    g_object_set(p->icon_text_r, "xalign", 0.0, "alignment", PANGO_ALIGN_CENTER, "wrap-mode", PANGO_WRAP_WORD_CHAR, NULL);
    gtk_cell_layout_pack_start(GTK_CELL_LAYOUT(iv), p->icon_text_r, FALSE);
    gtk_cell_layout_set_cell_data_func(GTK_CELL_LAYOUT(iv), p->icon_text_r, icon_name_cell, p, NULL);
    g_signal_connect(iv, "item-activated", G_CALLBACK(on_item_activated), p);
    g_signal_connect(iv, "selection-changed", G_CALLBACK(on_selection), p);
    g_signal_connect(iv, "button-press-event", G_CALLBACK(on_view_button), p);
    g_signal_connect(iv, "focus-in-event", G_CALLBACK(on_view_focus), p);
    g_signal_connect(iv, "scroll-event", G_CALLBACK(on_view_scroll), p);
    g_signal_connect(iv, "key-press-event", G_CALLBACK(on_icon_key), p);
    p->sw_icons = gtk_scrolled_window_new(NULL, NULL);
    gtk_widget_set_name(p->sw_icons, "kifiles-view-sw");
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(p->sw_icons), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_shadow_type(GTK_SCROLLED_WINDOW(p->sw_icons), GTK_SHADOW_IN);
    gtk_container_add(GTK_CONTAINER(p->sw_icons), p->iconview);
    g_signal_connect(gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(p->sw_icons)), "value-changed",
                     G_CALLBACK(on_scrolled), p);
    /* A pane shown after its folder loaded (a restored background tab, the
     * window's first map) never got a visible range when load_finished()
     * asked, so ask again when it is mapped and when it grows. */
    g_signal_connect_swapped(p->sw_icons, "map", G_CALLBACK(kf_pane_request_thumbs), p);
    g_signal_connect_swapped(p->sw_icons, "size-allocate", G_CALLBACK(kf_pane_request_thumbs), p);

    /* list view */
    p->treeview = gtk_tree_view_new_with_model(p->sort);
    GtkTreeView *tv = GTK_TREE_VIEW(p->treeview);
    gtk_tree_view_set_rubber_banding(tv, TRUE);
    gtk_tree_selection_set_mode(gtk_tree_view_get_selection(tv), GTK_SELECTION_MULTIPLE);
    GtkTreeViewColumn *ncol = gtk_tree_view_column_new();
    gtk_tree_view_column_set_title(ncol, _("Name"));
    p->list_pix_r = gtk_cell_renderer_pixbuf_new();
    gtk_tree_view_column_pack_start(ncol, p->list_pix_r, FALSE);
    gtk_tree_view_column_set_cell_data_func(ncol, p->list_pix_r, icon_cell_col, p, NULL);
    GtkCellRenderer *tr = gtk_cell_renderer_text_new();
    g_object_set(tr, "ellipsize", PANGO_ELLIPSIZE_END, NULL);
    gtk_tree_view_column_pack_start(ncol, tr, TRUE);
    gtk_tree_view_column_set_cell_data_func(ncol, tr, name_cell_col, NULL, NULL);
    gtk_tree_view_column_set_expand(ncol, TRUE);
    gtk_tree_view_column_set_resizable(ncol, TRUE);
    gtk_tree_view_column_set_min_width(ncol, 120);
    gtk_tree_view_column_set_clickable(ncol, TRUE);
    g_object_set_data(G_OBJECT(ncol), "kf-sort", GINT_TO_POINTER(KF_SORT_NAME));
    g_object_set_data(G_OBJECT(ncol), "kf-detail", GINT_TO_POINTER(-1));
    g_signal_connect(ncol, "clicked", G_CALLBACK(on_col_clicked), p);
    gtk_tree_view_append_column(tv, ncol);
    GtkWidget *nbutton = ncol->button;
    if (nbutton)
        g_signal_connect(nbutton, "button-press-event", G_CALLBACK(on_header_button), p);
    for (int d = 0; d < KF_DETAIL_N; d++)
        add_detail_col(p, d);
    g_signal_connect(tv, "row-activated", G_CALLBACK(on_row_activated), p);
    g_signal_connect(gtk_tree_view_get_selection(tv), "changed", G_CALLBACK(on_selection), p);
    g_signal_connect(tv, "button-press-event", G_CALLBACK(on_view_button), p);
    g_signal_connect(tv, "focus-in-event", G_CALLBACK(on_view_focus), p);
    g_signal_connect(tv, "scroll-event", G_CALLBACK(on_view_scroll), p);
    p->sw_list = gtk_scrolled_window_new(NULL, NULL);
    gtk_widget_set_name(p->sw_list, "kifiles-view-sw");
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(p->sw_list), GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_shadow_type(GTK_SCROLLED_WINDOW(p->sw_list), GTK_SHADOW_IN);
    gtk_container_add(GTK_CONTAINER(p->sw_list), p->treeview);
    g_signal_connect(gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(p->sw_list)), "value-changed",
                     G_CALLBACK(on_scrolled), p);
    g_signal_connect_swapped(p->sw_list, "map", G_CALLBACK(kf_pane_request_thumbs), p);
    g_signal_connect_swapped(p->sw_list, "size-allocate", G_CALLBACK(kf_pane_request_thumbs), p);

    /* The scrolled windows are shown/hidden by kf_pane_set_view(); show_all
     * must not touch them, so their children are shown here by hand. */
    gtk_widget_show(p->iconview);
    gtk_widget_show(p->treeview);
    gtk_widget_set_no_show_all(p->sw_icons, TRUE);
    gtk_widget_set_no_show_all(p->sw_list, TRUE);
    gtk_box_pack_start(GTK_BOX(p->box), p->sw_icons, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(p->box), p->sw_list, TRUE, TRUE, 0);

    /* quick filter bar */
    p->filter_bar = gtk_hbox_new(FALSE, 4);
    gtk_container_set_border_width(GTK_CONTAINER(p->filter_bar), 3);
    GtkWidget *close = gtk_button_new();
    gtk_button_set_relief(GTK_BUTTON(close), GTK_RELIEF_NONE);
    gtk_container_add(GTK_CONTAINER(close), gtk_image_new_from_stock(GTK_STOCK_CLOSE, GTK_ICON_SIZE_MENU));
    g_signal_connect(close, "clicked", G_CALLBACK(on_filter_close), p);
    gtk_box_pack_start(GTK_BOX(p->filter_bar), close, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(p->filter_bar), gtk_label_new(_("Filter:")), FALSE, FALSE, 0);
    p->filter_entry = gtk_entry_new();
    g_signal_connect(p->filter_entry, "changed", G_CALLBACK(on_filter_changed), p);
    g_signal_connect(p->filter_entry, "key-press-event", G_CALLBACK(on_filter_key), p);
    gtk_box_pack_start(GTK_BOX(p->filter_bar), p->filter_entry, TRUE, TRUE, 0);
    gtk_widget_show_all(p->filter_bar);
    gtk_widget_set_no_show_all(p->filter_bar, TRUE);
    gtk_widget_hide(p->filter_bar);
    gtk_box_pack_end(GTK_BOX(p->box), p->filter_bar, FALSE, FALSE, 0);

    gtk_widget_show_all(p->box);
    gtk_widget_hide(p->msg_bar);
    kf_dnd_setup_pane(p);
    kf_hover_setup(p);
    kf_typeahead_setup(p);
    return p;
}

void kf_pane_destroy(KfPane *p)
{
    if (p->cancel) {
        g_cancellable_cancel(p->cancel);
        g_object_unref(p->cancel);
    }
    if (p->monitor) {
        g_file_monitor_cancel(p->monitor);
        g_object_unref(p->monitor);
    }
    if (p->scroll_idle)
        g_source_remove(p->scroll_idle);
    if (p->thumbs_idle)
        g_source_remove(p->thumbs_idle);
    if (p->stats_idle)
        g_source_remove(p->stats_idle);
    history_list_free(p->back);
    history_list_free(p->fwd);
    g_list_free_full(p->pending_select, g_free);
    g_free(p->filter_text);
    kf_typeahead_free(p);
    if (p->dir)
        g_object_unref(p->dir);
    gtk_widget_destroy(p->box);
    if (p->sel_idle)                    /* destroying the views can still queue it */
        g_source_remove(p->sel_idle);
    g_hash_table_destroy(p->rows);
    g_hash_table_destroy(p->typedescs);
    if (p->hl_rows)
        g_array_free(p->hl_rows, TRUE);
    g_object_unref(p->sort);
    g_object_unref(p->filter);
    g_object_unref(p->store);
    g_free(p);
}
