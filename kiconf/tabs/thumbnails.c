/* kiconf - Miniaturas tab: which file types get thumbnails.
 *
 * Edits the shared ki-thumbnails.conf (shared/xis_thumbs_conf.h) --
 * not a kifiles-only setting: kifiles applies it to its listings
 * today, xisdesk will read the same file when its icons learn
 * thumbnails. Switching a type off only brings the theme icon back;
 * the freedesktop thumbnail cache is left alone, so switching it
 * back on is instant. Clearing that cache is the separate button
 * below, next to the space it occupies.
 *
 * Below the category switches, every type with a thumbnail
 * generator (shared/xis_thumb_types.h -- the same enumeration
 * kifiles generates from) gets its own checkbox showing its
 * effective state. Toggling one writes the fine allow_mime/
 * deny_mime lists minimally: a type that ends up matching its
 * category has no fine entry at all, one that differs carries
 * exactly one. Flipping a category never erases the exceptions,
 * and fine entries for types not listed here (hand-edited, or a
 * thumbnailer since uninstalled) are preserved untouched. */
#include "../common.h"
#include "../tabs.h"
#include "../../shared/xis_thumbs_conf.h"
#include "../../shared/xis_thumb_types.h"

#include <dirent.h>
#include <fcntl.h>
#include <glib/gstdio.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static GtkWidget *g_chk[4];
static GtkWidget *g_cache_label;
static GtkWidget *g_clear_btn;
static GtkWidget *g_status;
static GtkListStore *g_mime_store;
static GtkTreeModelFilter *g_mime_filter;
static GtkWidget *g_mime_search;
/* COL_STATE: -1 follows the category, 0 deny_mime, 1 allow_mime. */
enum { COL_ON, COL_MIME, COL_CATEGORY, COL_STATE, COL_CAT, N_COLS };

/* ---- the thumbnail cache -------------------------------------------------- */

/* The directories kifiles writes (kf_thumbs.c): the freedesktop
 * normal/large cache, shared with every other file manager, plus
 * kifiles' own failure markers. The size shown and cleared is
 * exactly these three. */
static const char *const cache_subs[] = {"normal", "large", "fail/kifiles", NULL};

static char *cache_dir(const char *sub)
{
    return g_build_filename(g_get_user_cache_dir(), "thumbnails", sub, NULL);
}

/* Walking the cache can mean stat()ing tens of thousands of files
 * (and clearing it, unlinking them): far too much to do before the
 * tab paints, and the tab is rebuilt on every visit. Both walks run
 * in idle slices with a deadline, in the same mold as the
 * Associacoes tab's app fill, and stop the moment the tab is left.
 * One fstatat per file (the old walk stat()ed twice). */
#define SLICE_US 8000

static gint64 slice_deadline(void)
{
    return g_get_monotonic_time() + SLICE_US;
}

typedef struct {
    GPtrArray *stack;   /* directory paths still to open */
    GPtrArray *subdirs; /* clearing only: rmdir()ed at the end */
    DIR *dir;
    char *dir_path;
    guint64 bytes;
    guint files;
} CacheWalk;

static CacheWalk g_walk;
static guint g_walk_source;
static int g_walk_clearing;
static int g_cache_ready;
static guint64 g_cache_bytes;
static guint g_cache_files;

static void walk_reset(void)
{
    if (g_walk.dir)
        closedir(g_walk.dir);
    g_free(g_walk.dir_path);
    if (g_walk.stack)
        g_ptr_array_free(g_walk.stack, TRUE);
    if (g_walk.subdirs)
        g_ptr_array_free(g_walk.subdirs, TRUE);
    memset(&g_walk, 0, sizeof(g_walk));
}

static void show_cache_totals(void)
{
    char *size = g_format_size(g_cache_bytes);
    char *text = g_strdup_printf(_("%u miniaturas em cache, %s"), g_cache_files, size);
    gtk_label_set_text(GTK_LABEL(g_cache_label), text);
    g_free(text);
    g_free(size);
}

static gboolean walk_idle(gpointer data);

static void start_walk(int clearing)
{
    if (g_walk_source) {
        g_source_remove(g_walk_source);
        g_walk_source = 0;
    }
    walk_reset();
    g_walk_clearing = clearing;
    g_walk.stack = g_ptr_array_new_with_free_func(g_free);
    g_walk.subdirs = g_ptr_array_new_with_free_func(g_free);
    /* Pushed in reverse so the walk visits them in cache_subs order. */
    for (int i = 2; i >= 0; i--)
        g_ptr_array_add(g_walk.stack, cache_dir(cache_subs[i]));
    gtk_widget_set_sensitive(g_clear_btn, FALSE);
    if (!clearing) {
        g_cache_ready = 0;
        gtk_label_set_text(GTK_LABEL(g_cache_label),
                           _("Calculando o tamanho do cache..."));
    }
    g_walk_source = g_idle_add(walk_idle, NULL);
}

static void walk_finish(void)
{
    g_walk_source = 0;
    if (g_walk_clearing) {
        /* Deepest first: subdirs were recorded parent before child. */
        for (guint i = g_walk.subdirs->len; i-- > 0;)
            g_rmdir(g_ptr_array_index(g_walk.subdirs, i));
        walk_reset();
        gtk_label_set_text(GTK_LABEL(g_status), _("Cache de miniaturas limpo."));
        start_walk(0);
        return;
    }
    g_cache_bytes = g_walk.bytes;
    g_cache_files = g_walk.files;
    g_cache_ready = 1;
    walk_reset();
    show_cache_totals();
    gtk_widget_set_sensitive(g_clear_btn, TRUE);
}

static gboolean walk_idle(gpointer data)
{
    (void)data;
    gint64 deadline = slice_deadline();
    int since_check = 0;
    for (;;) {
        if (!g_walk.dir) {
            if (g_walk.stack->len == 0) {
                walk_finish();
                return FALSE;
            }
            g_walk.dir_path = g_ptr_array_steal_index(
                g_walk.stack, g_walk.stack->len - 1);
            g_walk.dir = opendir(g_walk.dir_path);
            if (!g_walk.dir) {
                g_free(g_walk.dir_path);
                g_walk.dir_path = NULL;
            }
            continue;
        }
        struct dirent *ent = readdir(g_walk.dir);
        if (!ent) {
            closedir(g_walk.dir);
            g_walk.dir = NULL;
            g_free(g_walk.dir_path);
            g_walk.dir_path = NULL;
            continue;
        }
        if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, ".."))
            continue;
        int is_dir = ent->d_type == DT_DIR;
        struct stat st;
        int have_stat = 0;
        if (ent->d_type == DT_UNKNOWN || ent->d_type == DT_LNK) {
            have_stat = fstatat(dirfd(g_walk.dir), ent->d_name, &st, 0) == 0;
            is_dir = have_stat && S_ISDIR(st.st_mode);
        }
        if (is_dir) {
            char *child = g_build_filename(g_walk.dir_path, ent->d_name, NULL);
            if (g_walk_clearing)
                g_ptr_array_add(g_walk.subdirs, g_strdup(child));
            g_ptr_array_add(g_walk.stack, child);
        } else if (g_walk_clearing) {
            unlinkat(dirfd(g_walk.dir), ent->d_name, 0);
        } else {
            if (!have_stat)
                have_stat = fstatat(dirfd(g_walk.dir), ent->d_name, &st, 0) == 0;
            if (have_stat) {
                g_walk.bytes += (guint64)st.st_size;
                g_walk.files++;
            }
        }
        if (++since_check >= 32) {
            since_check = 0;
            if (g_get_monotonic_time() >= deadline)
                return TRUE;
        }
    }
}

static void on_clear_cache(GtkWidget *widget, gpointer data)
{
    (void)widget;
    (void)data;
    if (!g_cache_ready || !g_cache_files)
        return;
    char *size = g_format_size(g_cache_bytes);
    char *msg = g_strdup_printf(
        _("Apagar as %u miniaturas em cache (%s)? Elas serao geradas de novo "
          "quando forem necessarias. Isso nao pode ser desfeito."),
        g_cache_files, size);
    GtkWidget *dlg = gtk_message_dialog_new(NULL, GTK_DIALOG_MODAL, GTK_MESSAGE_WARNING,
                                            GTK_BUTTONS_NONE, "%s", msg);
    dialog_add_answers(dlg, GTK_BUTTONS_YES_NO);
    int resp = gtk_dialog_run(GTK_DIALOG(dlg));
    gtk_widget_destroy(dlg);
    g_free(msg);
    g_free(size);
    if (resp != GTK_RESPONSE_YES)
        return;
    start_walk(1);
}

/* ---- the switches --------------------------------------------------------- */

static void on_apply(GtkWidget *widget, gpointer data)
{
    (void)widget;
    XisThumbsConf c;
    /* Load first so hand-edited allow_mime/deny_mime ride along. */
    xis_thumbs_conf_load(&c, NULL);
    c.images = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_chk[0]));
    c.videos = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_chk[1]));
    c.documents = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_chk[2]));
    c.other = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_chk[3]));
    /* The per-type rows: write each listed type's fine state
     * minimally. Types not listed keep whatever the file had. */
    GtkTreeIter it;
    gboolean ok = gtk_tree_model_get_iter_first(GTK_TREE_MODEL(g_mime_store), &it);
    while (ok) {
        gchar *mime;
        gint state;
        gtk_tree_model_get(GTK_TREE_MODEL(g_mime_store), &it, COL_MIME, &mime,
                           COL_STATE, &state, -1);
        xis_thumbs_conf_set_mime(&c, mime, state);
        g_free(mime);
        ok = gtk_tree_model_iter_next(GTK_TREE_MODEL(g_mime_store), &it);
    }
    int rc = xis_thumbs_conf_save(&c, NULL);
    xis_thumbs_conf_free(&c);
    if (rc == 0) {
        gtk_label_set_text(GTK_LABEL(g_status),
                           _("Salvo. O kifiles aplica na hora, sem reiniciar."));
        kiconf_track_rebase(GTK_WIDGET(data));
    } else {
        gtk_label_set_text(GTK_LABEL(g_status),
                           _("Nao foi possivel salvar ki-thumbnails.conf."));
    }
}


/* ---- the per-type list ---------------------------------------------------- */

static const char *const category_labels[4] = {
    N_("Imagens"),
    N_("Videos"),
    N_("PDFs e documentos"),
    N_("Outros tipos"),
};

static int category_index(const char *mime)
{
    switch (xis_thumbs_category(mime)) {
    case XIS_THUMB_IMAGES: return 0;
    case XIS_THUMB_VIDEOS: return 1;
    case XIS_THUMB_DOCUMENTS: return 2;
    case XIS_THUMB_OTHER: return 3;
    }
    return 3;
}

static int category_checked(int cat)
{
    return gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_chk[cat]));
}

/* A row toggled by hand: matching the category switch means "follow
 * the category" (no fine entry), differing means an exception. */
static void on_mime_toggled(GtkCellRendererToggle *renderer, gchar *path_str,
                            gpointer data)
{
    (void)renderer;
    (void)data;
    GtkTreeIter filter_it, it;
    if (!gtk_tree_model_get_iter_from_string(GTK_TREE_MODEL(g_mime_filter),
                                             &filter_it, path_str))
        return;
    gtk_tree_model_filter_convert_iter_to_child_iter(g_mime_filter, &it, &filter_it);
    gboolean on;
    gint cat;
    gtk_tree_model_get(GTK_TREE_MODEL(g_mime_store), &it, COL_ON, &on,
                       COL_CAT, &cat, -1);
    on = !on;
    int state = (on == category_checked(cat)) ? -1 : (int)on;
    gtk_list_store_set(g_mime_store, &it, COL_ON, on, COL_STATE, state, -1);
}

/* A category flipped: rows following it move with it, exceptions
 * stay exactly as they were. */
static void on_category_toggled(GtkWidget *widget, gpointer data)
{
    (void)widget;
    int cat = GPOINTER_TO_INT(data);
    int on = category_checked(cat);
    GtkTreeIter it;
    gboolean ok = gtk_tree_model_get_iter_first(GTK_TREE_MODEL(g_mime_store), &it);
    while (ok) {
        gint row_cat, state;
        gtk_tree_model_get(GTK_TREE_MODEL(g_mime_store), &it, COL_CAT, &row_cat,
                           COL_STATE, &state, -1);
        if (row_cat == cat && state < 0)
            gtk_list_store_set(g_mime_store, &it, COL_ON, (gboolean)on, -1);
        ok = gtk_tree_model_iter_next(GTK_TREE_MODEL(g_mime_store), &it);
    }
}

/* Case-insensitive substring, same as the Associacoes search. */
static int contains_ci(const char *haystack, const char *needle)
{
    size_t hlen = strlen(haystack), nlen = strlen(needle);
    if (nlen == 0)
        return 1;
    for (size_t i = 0; i + nlen <= hlen; i++)
        if (!g_ascii_strncasecmp(haystack + i, needle, nlen))
            return 1;
    return 0;
}

static gboolean mime_filter_visible(GtkTreeModel *model, GtkTreeIter *iter,
                                    gpointer data)
{
    (void)data;
    const gchar *needle = gtk_entry_get_text(GTK_ENTRY(g_mime_search));
    if (!needle || !*needle)
        return TRUE;
    /* Peeked, not copied: this runs per row per keystroke. */
    GValue mime = {0}, category = {0};
    gtk_tree_model_get_value(model, iter, COL_MIME, &mime);
    gtk_tree_model_get_value(model, iter, COL_CATEGORY, &category);
    const char *m = g_value_get_string(&mime);
    const char *cat = g_value_get_string(&category);
    gboolean visible = (m && contains_ci(m, needle)) ||
                       (cat && contains_ci(cat, needle));
    g_value_unset(&mime);
    g_value_unset(&category);
    return visible;
}

static void on_mime_search_changed(GtkWidget *widget, gpointer data)
{
    (void)widget;
    (void)data;
    gtk_tree_model_filter_refilter(g_mime_filter);
}

/* Enumerating the generators and inserting a row per type is also
 * sliced in idle: the tab paints (and answers) first, rows stream
 * in. Applying mid-fill is safe -- on_apply() reloads the file and
 * only rewrites listed types, so a type not inserted yet keeps its
 * saved fine state -- and a category flipped mid-fill is honored by
 * rows inserted after it, which read the switch, not the file. */
static XisThumbType *g_types;
static int g_n_types, g_next_type, g_types_loaded;
static XisThumbsConf g_mime_conf;
static guint g_mime_source;

static void mime_fill_reset(void)
{
    if (g_types) {
        xis_thumb_types_free(g_types, g_n_types);
        g_types = NULL;
    }
    g_n_types = g_next_type = g_types_loaded = 0;
    xis_thumbs_conf_free(&g_mime_conf);
    memset(&g_mime_conf, 0, sizeof(g_mime_conf));
}

static gboolean mime_fill_idle(gpointer data)
{
    (void)data;
    if (!g_types_loaded) {
        g_n_types = xis_thumb_types_list(&g_types);
        g_types_loaded = 1;
    }
    gint64 deadline = slice_deadline();
    while (g_next_type < g_n_types) {
        const char *mime = g_types[g_next_type].mime;
        int cat = category_index(mime);
        int state = xis_thumbs_conf_mime_state(&g_mime_conf, mime);
        GtkTreeIter it;
        gtk_list_store_append(g_mime_store, &it);
        gtk_list_store_set(g_mime_store, &it,
                           COL_ON, (gboolean)(state >= 0 ? state
                                                          : category_checked(cat)),
                           COL_MIME, mime,
                           COL_CATEGORY, _(category_labels[cat]),
                           COL_STATE, state,
                           COL_CAT, cat, -1);
        g_next_type++;
        if ((g_next_type & 31) == 0 && g_get_monotonic_time() >= deadline)
            return TRUE;
    }
    mime_fill_reset();
    g_mime_source = 0;
    return FALSE;
}

/* The tab is unbuilt when left: no idle slice may touch its
 * widgets afterwards. */
static void on_tab_destroy(GtkWidget *widget, gpointer data)
{
    (void)widget;
    (void)data;
    if (g_mime_source) {
        g_source_remove(g_mime_source);
        g_mime_source = 0;
    }
    mime_fill_reset();
    if (g_walk_source) {
        g_source_remove(g_walk_source);
        g_walk_source = 0;
    }
    walk_reset();
}

static GtkWidget *build_mime_list(void)
{
    g_mime_store = gtk_list_store_new(N_COLS, G_TYPE_BOOLEAN, G_TYPE_STRING,
                                      G_TYPE_STRING, G_TYPE_INT, G_TYPE_INT);
    g_mime_source = g_idle_add(mime_fill_idle, NULL);

    GtkTreeModel *filter = gtk_tree_model_filter_new(GTK_TREE_MODEL(g_mime_store), NULL);
    g_mime_filter = GTK_TREE_MODEL_FILTER(filter);
    gtk_tree_model_filter_set_visible_func(g_mime_filter, mime_filter_visible,
                                           NULL, NULL);

    GtkWidget *view = gtk_tree_view_new_with_model(filter);
    GtkCellRenderer *toggle = gtk_cell_renderer_toggle_new();
    g_signal_connect(toggle, "toggled", G_CALLBACK(on_mime_toggled), NULL);
    gtk_tree_view_append_column(
        GTK_TREE_VIEW(view),
        gtk_tree_view_column_new_with_attributes("", toggle, "active", COL_ON, NULL));
    GtkTreeViewColumn *mime_col = gtk_tree_view_column_new_with_attributes(
        _("Tipo MIME"), gtk_cell_renderer_text_new(), "text", COL_MIME, NULL);
    gtk_tree_view_column_set_expand(mime_col, TRUE);
    gtk_tree_view_append_column(GTK_TREE_VIEW(view), mime_col);
    gtk_tree_view_append_column(
        GTK_TREE_VIEW(view),
        gtk_tree_view_column_new_with_attributes(_("Categoria"),
                                                 gtk_cell_renderer_text_new(),
                                                 "text", COL_CATEGORY, NULL));

    GtkWidget *box = gtk_vbox_new(FALSE, 4);
    GtkWidget *search_row = gtk_hbox_new(FALSE, 4);
    gtk_box_pack_start(GTK_BOX(search_row), gtk_label_new(_("Buscar:")), FALSE, FALSE, 0);
    g_mime_search = gtk_entry_new();
    g_signal_connect(g_mime_search, "changed",
                     G_CALLBACK(on_mime_search_changed), NULL);
    gtk_box_pack_start(GTK_BOX(search_row), g_mime_search, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(box), search_row, FALSE, FALSE, 0);

    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll),
                                   GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_size_request(scroll, -1, 180);
    gtk_container_add(GTK_CONTAINER(scroll), view);
    gtk_box_pack_start(GTK_BOX(box), scroll, TRUE, TRUE, 0);

    GtkWidget *note = gtk_label_new(
        _("Cada tipo segue a sua categoria, salvo excecao: desmarcar um "
          "tipo de categoria ligada (PNG, por exemplo) desliga so ele, e "
          "voltar ao estado da categoria remove a excecao."));
    gtk_misc_set_alignment(GTK_MISC(note), 0.0, 0.5);
    gtk_label_set_line_wrap(GTK_LABEL(note), TRUE);
    gtk_box_pack_start(GTK_BOX(box), note, FALSE, FALSE, 0);
    /* Typing in the search box hides rows; it edits nothing. */
    kiconf_track_ignore(g_mime_search);
    return box;
}

GtkWidget *build_thumbnails_tab(void)
{
    XisThumbsConf c;
    xis_thumbs_conf_load(&c, NULL);
    const int values[4] = {c.images, c.videos, c.documents, c.other};
    /* Ownership moves to the sliced fill, which frees it. */
    g_mime_conf = c;

    GtkWidget *outer = gtk_vbox_new(FALSE, 8);
    gtk_container_set_border_width(GTK_CONTAINER(outer), 12);
    g_signal_connect(outer, "destroy", G_CALLBACK(on_tab_destroy), NULL);

    GtkWidget *note = gtk_label_new(
        _("Quais tipos de arquivo mostram miniatura nas listagens, em vez do "
          "icone do tema. Vale para o kifiles e, quando ele mostrar "
          "miniaturas, para os icones da area de trabalho. Desligar um tipo "
          "nao apaga o cache: religar traz as miniaturas de volta na hora."));
    gtk_misc_set_alignment(GTK_MISC(note), 0.0, 0.5);
    gtk_label_set_line_wrap(GTK_LABEL(note), TRUE);
    gtk_box_pack_start(GTK_BOX(outer), note, FALSE, FALSE, 0);

    static const char *const labels[4] = {
        N_("Imagens"),
        N_("Videos"),
        N_("PDFs e documentos"),
        N_("Outros tipos (miniaturas de programas externos)"),
    };
    GtkWidget *types_box = gtk_vbox_new(FALSE, 4);
    for (int i = 0; i < 4; i++) {
        g_chk[i] = gtk_check_button_new_with_label(_(labels[i]));
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g_chk[i]), values[i]);
        gtk_box_pack_start(GTK_BOX(types_box), g_chk[i], FALSE, FALSE, 0);
    }
    gtk_box_pack_start(GTK_BOX(outer), frame_with(_("Tipos de arquivo"), types_box),
                       FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(outer),
                       frame_with(_("Tipos individuais"), build_mime_list()),
                       TRUE, TRUE, 0);
    for (int i = 0; i < 4; i++)
        g_signal_connect(g_chk[i], "toggled",
                         G_CALLBACK(on_category_toggled), GINT_TO_POINTER(i));

    GtkWidget *apply_row = gtk_hbox_new(FALSE, 6);
    g_status = gtk_label_new("");
    gtk_misc_set_alignment(GTK_MISC(g_status), 0.0, 0.5);
    gtk_label_set_line_wrap(GTK_LABEL(g_status), TRUE);
    gtk_box_pack_start(GTK_BOX(apply_row), g_status, TRUE, TRUE, 0);
    GtkWidget *apply_btn = gtk_button_new_with_label(_("Aplicar"));
    g_signal_connect(apply_btn, "clicked", G_CALLBACK(on_apply), outer);
    gtk_box_pack_end(GTK_BOX(apply_row), apply_btn, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(outer), apply_row, FALSE, FALSE, 0);

    GtkWidget *cache_box = gtk_hbox_new(FALSE, 6);
    g_cache_label = gtk_label_new("");
    gtk_misc_set_alignment(GTK_MISC(g_cache_label), 0.0, 0.5);
    gtk_box_pack_start(GTK_BOX(cache_box), g_cache_label, TRUE, TRUE, 0);
    g_clear_btn = gtk_button_new_with_label(_("Limpar cache"));
    g_signal_connect(g_clear_btn, "clicked", G_CALLBACK(on_clear_cache), NULL);
    gtk_box_pack_end(GTK_BOX(cache_box), g_clear_btn, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(outer), frame_with(_("Cache de miniaturas"), cache_box),
                       FALSE, FALSE, 0);
    start_walk(0);
    /* The cache readout and its button act right away; they are not
     * pending edits of the switches above. */
    kiconf_track_ignore(cache_box);

    return outer;
}
