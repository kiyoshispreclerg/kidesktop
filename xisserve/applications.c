/*
 * applications.c - `xisserve --applications [<x> <y>]`: pop up a
 * cascading menu listing every installed application, grouped by
 * freedesktop category, at the coordinates the caller asks for.
 *
 * This is appmenu.c's sibling: same one-shot-popup shape (no singleton
 * lock, no control socket, no launcher window -- build a menu, pop it,
 * run its own gtk_main(), exit when it goes away), but listing every
 * scanned .desktop entry instead of one window's own DBusMenu tree.
 *
 * It exists to be bound as an xisback click action: xisback's
 * run_action() already sets XISBACK_CLICK_X/XISBACK_CLICK_Y on the child
 * it execs (see xisback.c), so `xisback --on-right-click 'xisserve
 * --applications'` pops the list right where the desktop was clicked --
 * the same "right-click bare desktop space for an Applications menu"
 * escape hatch Plasma/kickoff-style shells offer, without needing
 * per-binding coordinate wiring. --apps-x/--apps-y or two positional
 * arguments (same spelling convention as --menu) override the env vars
 * when given.
 */
#include <gtk/gtk.h>

#include "xisserve.h"

#include "../shared/xis_namespace.h" /* xis_ns_strerror() */
#include "../shared/xis_spawn.h"
#include "../shared/xis_desktop_actions.h"

#include <limits.h>

#include <stdio.h>
#include <stdlib.h>

static void on_app_activate(GtkMenuItem *item, gpointer data)
{
    (void)item;
    ResultEntry *e = data;
    run_detached(e->exec);
}


/* ---- "open in container" submenus --------------------------------------
 *
 * When the server offers X-NAMESPACE, each application item gains a
 * submenu: "Abrir" (the normal launch, in the root namespace), the
 * app's own [Desktop Action] jumplist entries, plus one
 * entry per container target. What those targets are -- anonymous,
 * the namespaces that exist right now, one new container per
 * configured type -- is shared/xis_spawn.c's xis_spawn_ns_targets(),
 * so xispanel's menu will offer exactly the same list; this file only
 * renders it as GTK items and translates the labels. Without the
 * protocol the list is empty and the menu is exactly what it always
 * was: items launch on click, no submenu.
 *
 * This process is one-shot, so asking for the targets once at startup
 * is asking at menu-open time; nothing is cached across invocations.
 * Submenus are filled lazily on first show: with ~550 applications,
 * building every container submenu up front would multiply the widget
 * count for menus almost nobody opens. */

#define MAX_CONTAINER_TARGETS 96

static XisSpawnNsTarget g_targets[MAX_CONTAINER_TARGETS];
static int g_n_targets;

typedef struct {
    ResultEntry *entry;
    XisSpawnNsTarget target;
} ContainerLaunch;

static void on_container_activate(GtkMenuItem *item, gpointer data)
{
    (void)item;
    ContainerLaunch *launch = data;
    XisSpawnNs target = { launch->target.kind,
                          launch->target.name[0] ? launch->target.name : NULL,
                          launch->target.capabilities };
    int rc = xis_spawn_detached_ns(launch->entry->exec, NULL, &target);
    if (rc != 0)
        fprintf(stderr, "xisserve: could not launch %s in container: %s\n",
                launch->entry->name,
                rc > 0 ? xis_ns_strerror(rc) : "local failure");
}

static void on_desktop_action_activate(GtkMenuItem *item, gpointer data)
{
    (void)data;
    run_detached(g_object_get_data(G_OBJECT(item), "action-exec"));
}

static void fill_container_submenu(GtkWidget *submenu, gpointer data)
{
    ResultEntry *e = data;
    if (g_object_get_data(G_OBJECT(submenu), "filled"))
        return;
    g_object_set_data(G_OBJECT(submenu), "filled", GINT_TO_POINTER(1));

    GtkWidget *open_item = gtk_menu_item_new_with_label(_("Abrir"));
    g_signal_connect(open_item, "activate", G_CALLBACK(on_app_activate), e);
    gtk_menu_shell_append(GTK_MENU_SHELL(submenu), open_item);

    /* The app's own [Desktop Action] jumplist (Firefox's private
     * window and friends), same as the launcher's context menu --
     * read from the .desktop file now, on first show, never cached. */
    char desktop_path[PATH_MAX];
    if (e->id[0] && xisserve_find_desktop_file_path(e->id, desktop_path,
                                                    sizeof(desktop_path))) {
        char names[6][128];
        char execs[6][512];
        int n = xis_desktop_load_actions(desktop_path, names, execs, 6);
        for (int i = 0; i < n; i++) {
            GtkWidget *aitem = gtk_menu_item_new_with_label(names[i]);
            g_object_set_data_full(G_OBJECT(aitem), "action-exec",
                                   g_strdup(execs[i]), g_free);
            g_signal_connect(aitem, "activate",
                             G_CALLBACK(on_desktop_action_activate), NULL);
            gtk_menu_shell_append(GTK_MENU_SHELL(submenu), aitem);
        }
    }
    gtk_menu_shell_append(GTK_MENU_SHELL(submenu), gtk_separator_menu_item_new());

    gboolean separated_types = FALSE;
    for (int i = 0; i < g_n_targets; i++) {
        const XisSpawnNsTarget *t = &g_targets[i];
        char *label;
        switch (t->kind) {
        case XIS_SPAWN_NS_ANON:
            label = g_strdup(_("An\xc3\xb4nimo (anon)"));
            break;
        case XIS_SPAWN_NS_NEW:
            if (!separated_types) {
                gtk_menu_shell_append(GTK_MENU_SHELL(submenu),
                                      gtk_separator_menu_item_new());
                separated_types = TRUE;
            }
            label = g_strdup_printf(_("Novo container: %s"), t->name);
            break;
        default: /* EXISTING: the namespace's own name */
            label = g_strdup(t->name);
            break;
        }
        GtkWidget *item = gtk_menu_item_new_with_label(label);
        g_free(label);
        ContainerLaunch *launch = g_new(ContainerLaunch, 1);
        launch->entry = e;
        launch->target = *t;
        g_object_set_data_full(G_OBJECT(item), "container-launch", launch, g_free);
        g_signal_connect(item, "activate", G_CALLBACK(on_container_activate), launch);
        gtk_menu_shell_append(GTK_MENU_SHELL(submenu), item);
    }
    gtk_widget_show_all(submenu);
}

static void on_selection_done(GtkMenuShell *shell, gpointer data)
{
    (void)shell;
    (void)data;
    /* Dismissed (Escape, a click outside) *or* an item chosen -- the
     * activate handler above has already run by then, so quitting here
     * covers both endings with one signal, same as appmenu.c. */
    gtk_main_quit();
}

/* gtk_menu_popup()'s position callback -- put the top-level menu exactly
 * where the click happened; GTK keeps it (and each submenu) on screen by
 * itself if that would run off an edge. */
static void position_menu(GtkMenu *menu, gint *x, gint *y, gboolean *push_in, gpointer data)
{
    (void)menu;
    const gint *pos = data;
    *x = pos[0];
    *y = pos[1];
    *push_in = TRUE;
}

/* Icons land on items that are already built and (for the top-level
 * menu) already on screen -- so unlike the show_all() pass, the image
 * itself has to be shown by hand. Items are created as image menu items
 * up front whenever the .desktop had an Icon= at all, precisely so
 * there's something here to hang the image on later. */
static void apply_menu_icon(gpointer target, GdkPixbuf *icon, gpointer user_data)
{
    (void)user_data;
    GtkWidget *img = gtk_image_new_from_pixbuf(icon);
    gtk_widget_show(img);
    gtk_image_menu_item_set_image(GTK_IMAGE_MENU_ITEM(target), img);
}

static gint compare_keys_by_label(gconstpointer a, gconstpointer b)
{
    const char *ka = *(const char **)a;
    const char *kb = *(const char **)b;
    return g_utf8_collate(xisserve_category_label(ka), xisserve_category_label(kb));
}

int applications_run(int x, int y)
{
    GPtrArray *apps = xisserve_scan_apps();
    if (apps->len == 0) {
        fprintf(stderr, "xisserve: no applications found\n");
        g_ptr_array_free(apps, TRUE);
        return 1;
    }

    /* Bucket by category_key -- apps is already name-sorted, so each
     * bucket comes out name-sorted too. Buckets borrow their entries
     * from `apps`; only the GPtrArray wrappers are hash-table-owned. */
    GHashTable *buckets = g_hash_table_new_full(g_str_hash, g_str_equal, NULL,
                                                 (GDestroyNotify)g_ptr_array_unref);
    GPtrArray *keys = g_ptr_array_new();
    for (guint i = 0; i < apps->len; i++) {
        ResultEntry *e = g_ptr_array_index(apps, i);
        GPtrArray *bucket = g_hash_table_lookup(buckets, e->category_key);
        if (!bucket) {
            bucket = g_ptr_array_new();
            g_hash_table_insert(buckets, e->category_key, bucket);
            g_ptr_array_add(keys, e->category_key);
        }
        g_ptr_array_add(bucket, e);
    }
    g_ptr_array_sort(keys, compare_keys_by_label);

    /* A fresh process resolves every icon from cold, which measured at
     * 570-950ms for ~550 apps -- an order of magnitude more than
     * everything else this program does put together (see icons.c). So
     * the menu is built and popped up with only the icons already in
     * hand, and the rest fill in from an idle while it's on screen. */
    XisserveIconJob *job = xisserve_icon_job_new(apply_menu_icon, NULL);
    g_n_targets = xis_spawn_ns_targets(g_targets, MAX_CONTAINER_TARGETS);

    GtkWidget *top = gtk_menu_new();
    for (guint i = 0; i < keys->len; i++) {
        const char *key = g_ptr_array_index(keys, i);
        GPtrArray *bucket = g_hash_table_lookup(buckets, key);

        GtkWidget *cat_item = gtk_menu_item_new_with_label(xisserve_category_label(key));
        GtkWidget *submenu = gtk_menu_new();
        gtk_menu_item_set_submenu(GTK_MENU_ITEM(cat_item), submenu);

        for (guint j = 0; j < bucket->len; j++) {
            ResultEntry *e = g_ptr_array_index(bucket, j);
            gboolean have_icon = xisserve_icon_resolved(e->icon_spec, &e->icon);
            GtkWidget *item = e->icon_spec[0] ? gtk_image_menu_item_new_with_label(e->name)
                                              : gtk_menu_item_new_with_label(e->name);
            if (e->icon)
                gtk_image_menu_item_set_image(GTK_IMAGE_MENU_ITEM(item),
                                              gtk_image_new_from_pixbuf(e->icon));
            else if (!have_icon)
                xisserve_icon_job_add(job, e, item);
            if (g_n_targets > 0) {
                GtkWidget *container_submenu = gtk_menu_new();
                g_signal_connect(container_submenu, "show",
                                 G_CALLBACK(fill_container_submenu), e);
                gtk_menu_item_set_submenu(GTK_MENU_ITEM(item), container_submenu);
            } else {
                g_signal_connect(item, "activate", G_CALLBACK(on_app_activate), e);
            }
            gtk_menu_shell_append(GTK_MENU_SHELL(submenu), item);
        }
        gtk_menu_shell_append(GTK_MENU_SHELL(top), cat_item);
    }
    gtk_widget_show_all(top);
    g_signal_connect(top, "selection-done", G_CALLBACK(on_selection_done), NULL);

    gint pos[2] = { x, y };
    gtk_menu_popup(GTK_MENU(top), NULL, NULL, position_menu, pos, 0, gtk_get_current_event_time());
    xisserve_icon_job_start(&job);
    gtk_main();

    xisserve_icon_job_cancel(&job); /* it borrows the entries freed just below */
    g_hash_table_destroy(buckets);
    g_ptr_array_free(keys, TRUE);
    for (guint i = 0; i < apps->len; i++) result_entry_free(g_ptr_array_index(apps, i));
    g_ptr_array_free(apps, TRUE);
    return 0;
}
