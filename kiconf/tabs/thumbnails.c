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
 * The fine allow_mime/deny_mime lists have no widgets here: they are
 * hand-edited in the file, and saving from this tab preserves them
 * (the shared save merges instead of rewriting). */
#include "../common.h"
#include "../tabs.h"
#include "../../shared/xis_thumbs_conf.h"

#include <glib/gstdio.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static GtkWidget *g_chk[4];
static GtkWidget *g_cache_label;
static GtkWidget *g_status;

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

GtkWidget *build_thumbnails_tab(void)
{
    XisThumbsConf c;
    xis_thumbs_conf_load(&c, NULL);
    const int values[4] = {c.images, c.videos, c.documents, c.other};
    xis_thumbs_conf_free(&c);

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
    GtkWidget *fine = gtk_label_new(
        _("Para refinar por tipo exato, edite allow_mime/deny_mime em "
          "~/.config/ki-thumbnails.conf (lista de tipos MIME separados por "
          "virgula; deny_mime vence allow_mime, que vence as categorias)."));
    gtk_misc_set_alignment(GTK_MISC(fine), 0.0, 0.5);
    gtk_label_set_line_wrap(GTK_LABEL(fine), TRUE);
    gtk_box_pack_start(GTK_BOX(types_box), fine, FALSE, FALSE, 4);
    gtk_box_pack_start(GTK_BOX(outer), frame_with(_("Tipos de arquivo"), types_box),
                       FALSE, FALSE, 0);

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
