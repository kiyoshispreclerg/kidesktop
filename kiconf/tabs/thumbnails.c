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

#include <glib/gstdio.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static GtkWidget *g_chk[4];
static GtkWidget *g_cache_label;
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

static void dir_size(const char *path, guint64 *bytes, guint *files)
{
    GDir *dir = g_dir_open(path, 0, NULL);
    if (!dir)
        return;
    const char *name;
    while ((name = g_dir_read_name(dir))) {
        char *child = g_build_filename(path, name, NULL);
        if (g_file_test(child, G_FILE_TEST_IS_DIR))
            dir_size(child, bytes, files);
        else {
            struct stat st;
            if (g_stat(child, &st) == 0) {
                *bytes += (guint64)st.st_size;
                (*files)++;
            }
        }
        g_free(child);
    }
    g_dir_close(dir);
}

static void cache_totals(guint64 *bytes, guint *files)
{
    *bytes = 0;
    *files = 0;
    for (int i = 0; cache_subs[i]; i++) {
        char *dir = cache_dir(cache_subs[i]);
        dir_size(dir, bytes, files);
        g_free(dir);
    }
}

static void refresh_cache_label(void)
{
    guint64 bytes;
    guint files;
    cache_totals(&bytes, &files);
    char *size = g_format_size(bytes);
    char *text = g_strdup_printf(_("%u miniaturas em cache, %s"), files, size);
    gtk_label_set_text(GTK_LABEL(g_cache_label), text);
    g_free(text);
    g_free(size);
}

static void dir_clear(const char *path)
{
    GDir *dir = g_dir_open(path, 0, NULL);
    if (!dir)
        return;
    const char *name;
    while ((name = g_dir_read_name(dir))) {
        char *child = g_build_filename(path, name, NULL);
        if (g_file_test(child, G_FILE_TEST_IS_DIR)) {
            dir_clear(child);
            g_rmdir(child);
        } else {
            g_unlink(child);
        }
        g_free(child);
    }
    g_dir_close(dir);
}

static void on_clear_cache(GtkWidget *widget, gpointer data)
{
    (void)widget;
    (void)data;
    guint64 bytes;
    guint files;
    cache_totals(&bytes, &files);
    if (!files)
        return;
    char *size = g_format_size(bytes);
    char *msg = g_strdup_printf(
        _("Apagar as %u miniaturas em cache (%s)? Elas serao geradas de novo "
          "quando forem necessarias. Isso nao pode ser desfeito."),
        files, size);
    GtkWidget *dlg = gtk_message_dialog_new(NULL, GTK_DIALOG_MODAL, GTK_MESSAGE_WARNING,
                                            GTK_BUTTONS_NONE, "%s", msg);
    dialog_add_answers(dlg, GTK_BUTTONS_YES_NO);
    int resp = gtk_dialog_run(GTK_DIALOG(dlg));
    gtk_widget_destroy(dlg);
    g_free(msg);
    g_free(size);
    if (resp != GTK_RESPONSE_YES)
        return;
    for (int i = 0; cache_subs[i]; i++) {
        char *dir = cache_dir(cache_subs[i]);
        dir_clear(dir);
        g_free(dir);
    }
    refresh_cache_label();
    gtk_label_set_text(GTK_LABEL(g_status), _("Cache de miniaturas limpo."));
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
    gchar *mime, *category;
    gtk_tree_model_get(model, iter, COL_MIME, &mime, COL_CATEGORY, &category, -1);
    gboolean visible = (mime && contains_ci(mime, needle)) ||
                       (category && contains_ci(category, needle));
    g_free(mime);
    g_free(category);
    return visible;
}

static void on_mime_search_changed(GtkWidget *widget, gpointer data)
{
    (void)widget;
    (void)data;
    gtk_tree_model_filter_refilter(g_mime_filter);
}

static GtkWidget *build_mime_list(const XisThumbsConf *c)
{
    g_mime_store = gtk_list_store_new(N_COLS, G_TYPE_BOOLEAN, G_TYPE_STRING,
                                      G_TYPE_STRING, G_TYPE_INT, G_TYPE_INT);
    XisThumbType *types = NULL;
    int n = xis_thumb_types_list(&types);
    for (int i = 0; i < n; i++) {
        int cat = category_index(types[i].mime);
        GtkTreeIter it;
        gtk_list_store_append(g_mime_store, &it);
        gtk_list_store_set(g_mime_store, &it,
                           COL_ON, (gboolean)xis_thumbs_conf_allows(c, types[i].mime),
                           COL_MIME, types[i].mime,
                           COL_CATEGORY, _(category_labels[cat]),
                           COL_STATE, xis_thumbs_conf_mime_state(c, types[i].mime),
                           COL_CAT, cat, -1);
    }
    xis_thumb_types_free(types, n);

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

    GtkWidget *outer = gtk_vbox_new(FALSE, 8);
    gtk_container_set_border_width(GTK_CONTAINER(outer), 12);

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
                       frame_with(_("Tipos individuais"), build_mime_list(&c)),
                       TRUE, TRUE, 0);
    xis_thumbs_conf_free(&c);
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
    GtkWidget *clear_btn = gtk_button_new_with_label(_("Limpar cache"));
    g_signal_connect(clear_btn, "clicked", G_CALLBACK(on_clear_cache), NULL);
    gtk_box_pack_end(GTK_BOX(cache_box), clear_btn, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(outer), frame_with(_("Cache de miniaturas"), cache_box),
                       FALSE, FALSE, 0);
    refresh_cache_label();
    /* The cache readout and its button act right away; they are not
     * pending edits of the switches above. */
    kiconf_track_ignore(cache_box);

    return outer;
}
