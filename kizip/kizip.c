/* kizip - archive manager for KiDesktop (GTK2).
 *
 * 0.0.1 is a skeleton: the window, the command line and the build
 * plumbing, with no archive code yet. The command line is already the
 * one the kifiles service menus will call (see README.md), so the
 * names do not change when the implementation lands.
 */
#include <gtk/gtk.h>
#include <stdio.h>
#include <string.h>
#include "../shared/xis_i18n.h"

#define KIZIP_VERSION "0.0.1"

enum {
    COL_NAME,
    COL_SIZE,
    COL_MODIFIED,
    COL_N
};

static void usage(FILE *out)
{
    fprintf(out,
            "kizip %s - archive manager for KiDesktop\n"
            "\n"
            "Usage:\n"
            "  kizip [ARCHIVE]               open an archive\n"
            "  kizip --compress FILE...      compress files (asks name and options)\n"
            "  kizip --extract-here ARCHIVE...      extract next to each archive\n"
            "  kizip --extract-subfolder ARCHIVE... extract to a subfolder\n"
            "  kizip --extract-to ARCHIVE...        extract to a chosen folder\n"
            "  kizip --version\n"
            "  kizip --help\n",
            KIZIP_VERSION);
}

static GtkWidget *build_window(const char *archive)
{
    GtkWidget *win = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(win), archive ? archive : "kizip");
    gtk_window_set_default_size(GTK_WINDOW(win), 640, 420);
    g_signal_connect(win, "destroy", G_CALLBACK(gtk_main_quit), NULL);

    GtkWidget *vbox = gtk_vbox_new(FALSE, 0);
    gtk_container_add(GTK_CONTAINER(win), vbox);

    GtkListStore *store = gtk_list_store_new(COL_N, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING);
    GtkWidget *view = gtk_tree_view_new_with_model(GTK_TREE_MODEL(store));
    g_object_unref(store);
    const char *titles[COL_N] = { _("Name"), _("Size"), _("Modified") };
    for (int i = 0; i < COL_N; i++) {
        GtkCellRenderer *cell = gtk_cell_renderer_text_new();
        GtkTreeViewColumn *col = gtk_tree_view_column_new_with_attributes(titles[i], cell, "text", i, NULL);
        gtk_tree_view_column_set_resizable(col, TRUE);
        gtk_tree_view_append_column(GTK_TREE_VIEW(view), col);
    }

    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_container_add(GTK_CONTAINER(scroll), view);
    gtk_box_pack_start(GTK_BOX(vbox), scroll, TRUE, TRUE, 0);

    GtkWidget *status = gtk_label_new(_("Archive support is not implemented yet (0.0.1 skeleton)."));
    gtk_misc_set_alignment(GTK_MISC(status), 0.0, 0.5);
    gtk_box_pack_start(GTK_BOX(vbox), status, FALSE, FALSE, 2);

    return win;
}

int main(int argc, char **argv)
{
    xis_i18n_init("kizip");

    const char *archive = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--version")) {
            printf("kizip %s\n", KIZIP_VERSION);
            return 0;
        }
        if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
            usage(stdout);
            return 0;
        }
        if (!strcmp(argv[i], "--compress") || !strcmp(argv[i], "--extract-here") ||
            !strcmp(argv[i], "--extract-subfolder") || !strcmp(argv[i], "--extract-to")) {
            fprintf(stderr, "kizip: %s is not implemented yet (0.0.1 skeleton)\n", argv[i]);
            return 1;
        }
        if (argv[i][0] == '-') {
            fprintf(stderr, "kizip: unknown option %s\n", argv[i]);
            usage(stderr);
            return 2;
        }
        if (!archive)
            archive = argv[i];
    }

    gtk_init(&argc, &argv);
    GtkWidget *win = build_window(archive);
    gtk_widget_show_all(win);
    gtk_main();
    return 0;
}
