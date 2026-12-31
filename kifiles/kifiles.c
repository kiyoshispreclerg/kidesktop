/* kifiles - file manager for KiDesktop (GTK2 + GIO).
 *
 * The window: menu bar, tabs (kf_tabs.c) holding the toolbar, places sidebar
 * and one or two panes (split view), status bar with totals, free space and
 * the zoom slider. The panes (kf_pane.c) report back through
 * kf_app_pane_changed(); file operations live in kf_ops.c / kf_clip.c, the
 * sidebar in kf_places.c, thumbnails in kf_thumbs.c. */
#include "kf.h"
#include "../shared/xis_i18n.h"
#include "../shared/xis_winstate.h"
#include "../shared/xis_appchooser.h"
#include "../shared/xis_outputs.h"
#include <gdk/gdkx.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <unistd.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <glib-unix.h>
#include <gio/gunixsocketaddress.h>

static KfApp *the_app;

static KfPane *active(KfApp *app) { return app->active; }
static gboolean in_trash(KfPane *p) { return p->dir && g_file_has_uri_scheme(p->dir, "trash"); }
static GtkAction *act(KfApp *app, const char *name) { return gtk_action_group_get_action(app->actions, name); }

/* The selection the file actions act on: the active pane's, or, in a
 * --context-menu process, the paths it was given. Owned refs, free
 * with kf_files_free(). */
static GList *app_selected(KfApp *app)
{
    if (!app->context_only)
        return kf_pane_selected(active(app));
    GList *out = NULL;
    for (GList *l = app->ctx_sel; l; l = l->next)
        out = g_list_append(out, g_object_ref(l->data));
    return out;
}

/* is_dir/ctype for one file: the pane's store when there is a pane
 * that knows it, else the file itself (links followed, like the
 * pane's listing). */
static void app_file_info(KfApp *app, GFile *f, gboolean *is_dir, char **ctype)
{
    if (is_dir)
        *is_dir = FALSE;
    if (ctype)
        *ctype = NULL;
    if (!app->context_only && active(app) &&
        kf_pane_file_info(active(app), f, is_dir, ctype))
        return;
    GFileInfo *info = g_file_query_info(f, "standard::type,standard::content-type",
                                        G_FILE_QUERY_INFO_NONE, NULL, NULL);
    if (!info)
        return;
    if (is_dir)
        *is_dir = g_file_info_get_file_type(info) == G_FILE_TYPE_DIRECTORY;
    if (ctype)
        *ctype = g_strdup(g_file_info_get_content_type(info));
    g_object_unref(info);
}

/* The folder file actions treat as "here". */
static GFile *app_dir(KfApp *app)
{
    return app->context_only ? app->ctx_dir : active(app)->dir;
}

/* ---- status bar ---------------------------------------------------------- */

/* "3 folders", or "3 folders (1 symlink)" when some of them are links. */
static char *with_links(char *base, guint links)
{
    if (!links)
        return base;
    char *ln = g_strdup_printf(ngettext("%u symlink", "%u symlinks", links), links);
    char *out = g_strdup_printf("%s (%s)", base, ln);
    g_free(base);
    g_free(ln);
    return out;
}

static char *format_counts(guint folders, guint folder_links, guint files, guint file_links, guint64 bytes)
{
    char *fo = with_links(g_strdup_printf(ngettext("%u folder", "%u folders", folders), folders), folder_links);
    char *fi = with_links(g_strdup_printf(ngettext("%u file", "%u files", files), files), file_links);
    char *sz = g_format_size_full(bytes, G_FORMAT_SIZE_IEC_UNITS);
    char *out = files ? g_strdup_printf("%s, %s (%s)", fo, fi, sz) : g_strdup_printf("%s, %s", fo, fi);
    g_free(fo);
    g_free(fi);
    g_free(sz);
    return out;
}

static void update_status(KfApp *app)
{
    KfPane *p = active(app);
    if (!p)
        return;
    guint folders, folder_links, files, file_links;
    guint64 bytes;
    guint sel = kf_pane_selection_count(p);
    char *txt;
    if (sel > 0) {
        kf_pane_stats(p, TRUE, &folders, &folder_links, &files, &file_links, &bytes);
        char *counts = format_counts(folders, folder_links, files, file_links, bytes);
        char *head = g_strdup_printf(ngettext("%u item selected", "%u items selected", sel), sel);
        char *target = sel == 1 ? kf_pane_selected_link_target(p) : NULL;
        txt = target ? g_strdup_printf(_("%s -- %s -- symlink to %s"), head, counts, target)
                     : g_strdup_printf("%s -- %s", head, counts);
        g_free(head);
        g_free(counts);
        g_free(target);
    } else {
        kf_pane_stats(p, FALSE, &folders, &folder_links, &files, &file_links, &bytes);
        txt = p->loading ? g_strdup(_("Loading..."))
                         : format_counts(folders, folder_links, files, file_links, bytes);
    }
    gtk_label_set_text(GTK_LABEL(app->status_left), txt);
    g_free(txt);
}

static GCancellable *free_cancel;

static void on_free_info(GObject *src, GAsyncResult *res, gpointer data)
{
    (void)data;
    GFileInfo *info = g_file_query_filesystem_info_finish(G_FILE(src), res, NULL);
    if (!info)
        return;
    if (the_app && !g_cancellable_is_cancelled(free_cancel)) {
        guint64 total = g_file_info_get_attribute_uint64(info, G_FILE_ATTRIBUTE_FILESYSTEM_SIZE);
        guint64 free_b = g_file_info_get_attribute_uint64(info, G_FILE_ATTRIBUTE_FILESYSTEM_FREE);
        kf_app_status_free(the_app, free_b, total);
    }
    g_object_unref(info);
}

static void refresh_free(KfApp *app)
{
    KfPane *p = active(app);
    if (!p || !p->dir)
        return;
    if (free_cancel) {
        g_cancellable_cancel(free_cancel);
        g_object_unref(free_cancel);
    }
    free_cancel = g_cancellable_new();
    /* trash:/// and friends have no meaningful size */
    if (!g_file_is_native(p->dir)) {
        gtk_label_set_text(GTK_LABEL(app->status_free), "");
        gtk_widget_hide(app->free_bar);
        return;
    }
    g_file_query_filesystem_info_async(p->dir, G_FILE_ATTRIBUTE_FILESYSTEM_SIZE "," G_FILE_ATTRIBUTE_FILESYSTEM_FREE,
                                       G_PRIORITY_LOW, free_cancel, on_free_info, NULL);
}

void kf_app_status_free(KfApp *app, guint64 free_b, guint64 total_b)
{
    if (total_b == 0) {
        refresh_free(app);      /* "something changed": ask again */
        return;
    }
    char *f = g_format_size_full(free_b, G_FORMAT_SIZE_IEC_UNITS);
    char *t = g_format_size_full(total_b, G_FORMAT_SIZE_IEC_UNITS);
    char *txt = g_strdup_printf(_("%s free of %s"), f, t);
    gtk_label_set_text(GTK_LABEL(app->status_free), txt);
    /* An ellipsizing label asks for almost nothing and the left one takes the
     * slack: size this one by its text so it is never cut to "6...". */
    PangoLayout *layout = gtk_widget_create_pango_layout(app->status_free, txt);
    int w;
    pango_layout_get_pixel_size(layout, &w, NULL);
    g_object_unref(layout);
    gtk_widget_set_size_request(app->status_free, w, -1);
    gtk_widget_set_tooltip_text(app->status_free, txt);
    gtk_widget_show(app->free_bar);
    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(app->free_bar),
                                  (double)(total_b - (free_b > total_b ? total_b : free_b)) / (double)total_b);
    g_free(f);
    g_free(t);
    g_free(txt);
}

/* ---- actions state ---------------------------------------------------------- */

static void sync_toggle(KfApp *app, const char *name, gboolean on)
{
    GtkToggleAction *a = GTK_TOGGLE_ACTION(act(app, name));
    if (gtk_toggle_action_get_active(a) != on)
        gtk_toggle_action_set_active(a, on);
}

static void update_actions(KfApp *app)
{
    if (app->context_only) {
        guint sel = g_list_length(app->ctx_sel);
        gboolean native = app->ctx_dir && g_file_is_native(app->ctx_dir);
        gtk_action_set_sensitive(act(app, "Open"), sel > 0);
        gtk_action_set_sensitive(act(app, "Rename"), sel == 1);
        gtk_action_set_sensitive(act(app, "Trash"), sel > 0);
        gtk_action_set_sensitive(act(app, "Delete"), sel > 0);
        gtk_action_set_sensitive(act(app, "Cut"), sel > 0);
        gtk_action_set_sensitive(act(app, "Copy"), sel > 0);
        gtk_action_set_sensitive(act(app, "Duplicate"), sel > 0);
        gtk_action_set_sensitive(act(app, "CopyPath"), sel > 0);
        gtk_action_set_sensitive(act(app, "Paste"), TRUE);
        gtk_action_set_sensitive(act(app, "NewFolder"), app->ctx_dir != NULL);
        gtk_action_set_sensitive(act(app, "OpenTerminal"), native);
        gtk_action_set_sensitive(act(app, "Properties"), TRUE);
        return;
    }
    KfPane *p = active(app);
    if (!p)
        return;
    guint sel = kf_pane_selection_count(p);
    gboolean trash = in_trash(p);
    gboolean native = p->dir && g_file_is_native(p->dir);
    gtk_action_set_sensitive(act(app, "Back"), kf_pane_can_back(p));
    gtk_action_set_sensitive(act(app, "Forward"), kf_pane_can_forward(p));
    gtk_action_set_sensitive(act(app, "Up"), kf_pane_can_up(p));
    gtk_action_set_sensitive(act(app, "Open"), sel > 0);
    gtk_action_set_sensitive(act(app, "Rename"), sel == 1 && !trash);
    gtk_action_set_sensitive(act(app, "Trash"), sel > 0 && !trash);
    gtk_action_set_sensitive(act(app, "Delete"), sel > 0);
    gtk_action_set_sensitive(act(app, "Cut"), sel > 0 && !trash);
    gtk_action_set_sensitive(act(app, "Copy"), sel > 0);
    gtk_action_set_sensitive(act(app, "Duplicate"), sel > 0 && !trash);
    gtk_action_set_sensitive(act(app, "CopyPath"), sel > 0);
    gtk_action_set_sensitive(act(app, "Paste"), !trash);
    gtk_action_set_sensitive(act(app, "NewFolder"), !trash);
    gtk_action_set_sensitive(act(app, "NewFile"), !trash);
    gtk_action_set_sensitive(act(app, "OpenTerminal"), native);
    gtk_action_set_sensitive(act(app, "Undo"), kf_ops_can_undo(app));
    gtk_action_set_sensitive(act(app, "Restore"), trash && sel > 0);
    gtk_action_set_sensitive(act(app, "EmptyTrash"), trash);
    gtk_action_set_sensitive(act(app, "Properties"), TRUE);
    gboolean tabs = kf_tabs_count(app) > 1;
    gtk_action_set_sensitive(act(app, "NextTab"), tabs);
    gtk_action_set_sensitive(act(app, "PrevTab"), tabs);
    gtk_action_set_sensitive(act(app, "DetachTab"), tabs);
}

char *kf_app_dir_name(GFile *dir)
{
    GFileInfo *info = g_file_query_info(dir, "standard::display-name", G_FILE_QUERY_INFO_NONE, NULL, NULL);
    char *name = NULL;
    if (info) {
        name = g_strdup(g_file_info_get_display_name(info));
        g_object_unref(info);
    }
    if (!name || !*name) {
        g_free(name);
        name = g_file_get_parse_name(dir);
    }
    return name;
}

static void update_title(KfApp *app)
{
    KfPane *p = active(app);
    if (!p || !p->dir)
        return;
    char *name = kf_app_dir_name(p->dir);
    char *title = g_strdup_printf("%s - kifiles", name);
    gtk_window_set_title(GTK_WINDOW(app->win), title);
    g_free(name);
    g_free(title);
}

static void sync_view_ui(KfApp *app);

static void set_active(KfApp *app, KfPane *p)
{
    if (app->active == p)
        return;
    KfTab *t = app->tab;
    app->active = t->active = p;
    gboolean split = t->panes[1] != NULL;
    for (int i = 0; i < 2; i++)
        if (t->panes[i])
            kf_pane_set_active(t->panes[i], t->panes[i] == p, split);
    kf_tabs_update_label(t);
    update_title(app);
    update_actions(app);
    update_status(app);
    refresh_free(app);
    if (p->dir)
        kf_places_set_current(app->places, p->dir);
    sync_view_ui(app);
}

void kf_app_pane_changed(KfApp *app, KfPane *p, KfChange what)
{
    if (!app->win || !p || app->context_only)
        return;
    if (what == KF_CHANGE_DIR && p == p->tab->active)
        kf_tabs_update_label(p->tab);
    if (what == KF_CHANGE_FOCUS) {
        if (p->tab == app->tab)
            set_active(app, p);
        return;
    }
    if (p != active(app))
        return;
    switch (what) {
    case KF_CHANGE_DIR:
        sync_view_ui(app);
        update_title(app);
        if (p->dir)
            kf_places_set_current(app->places, p->dir);
        refresh_free(app);
        /* fall through */
    case KF_CHANGE_LOADED:
    case KF_CHANGE_CONTENT:
    case KF_CHANGE_SELECTION:
        update_actions(app);
        update_status(app);
        break;
    default:
        break;
    }
}

GFile *kf_app_dir(KfApp *app) { return app_dir(app); }

void kf_app_navigate(KfApp *app, GFile *dir)
{
    kf_pane_navigate(active(app), dir, TRUE, NULL);
    kf_pane_focus_view(active(app));
}

void kf_app_message(KfApp *app, GtkMessageType type, const char *primary, const char *secondary)
{
    GtkWidget *d = gtk_message_dialog_new(kf_app_parent(app), GTK_DIALOG_MODAL, type, GTK_BUTTONS_CLOSE, "%s", primary);
    if (secondary && *secondary)
        gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(d), "%s", secondary);
    gtk_dialog_run(GTK_DIALOG(d));
    gtk_widget_destroy(d);
}

static gboolean handover_to_running(GPtrArray *folders);
static void spawn_self_plain(GFile *dir);

/* A folder opened from a context-menu process goes to the session
 * window when there is one (a new tab there), else a plain kifiles
 * starts and becomes the session. */
static void open_folder_external(GFile *dir)
{
    GPtrArray *folders = g_ptr_array_new();
    g_ptr_array_add(folders, dir);
    gboolean taken = handover_to_running(folders);
    g_ptr_array_free(folders, TRUE);
    if (!taken)
        spawn_self_plain(dir);
}

/* ---- opening ---------------------------------------------------------------- */

static void launch_uri(KfApp *app, GFile *f)
{
    char *uri = g_file_get_uri(f);
    GError *err = NULL;
    GdkAppLaunchContext *ctx = gdk_app_launch_context_new();
    gdk_app_launch_context_set_screen(ctx, gtk_widget_get_screen(app->win));
    gdk_app_launch_context_set_timestamp(ctx, gtk_get_current_event_time());
    if (!g_app_info_launch_default_for_uri(uri, G_APP_LAUNCH_CONTEXT(ctx), &err)) {
        kf_app_message(app, GTK_MESSAGE_ERROR, _("Could not open the file"), err ? err->message : NULL);
        g_clear_error(&err);
    }
    g_object_unref(ctx);
    g_free(uri);
}

/* A local regular file with the execute bit that is a program or script (not a
 * document on a filesystem that marks everything +x). */
static gboolean is_launchable(GFile *f)
{
    if (!g_file_is_native(f))
        return FALSE;
    GFileInfo *fi = g_file_query_info(f, "standard::type,standard::content-type,access::can-execute",
                                      G_FILE_QUERY_INFO_NONE, NULL, NULL);
    if (!fi)
        return FALSE;
    const char *ct = g_file_info_get_content_type(fi);
    gboolean ok = g_file_info_get_file_type(fi) == G_FILE_TYPE_REGULAR &&
                  g_file_info_get_attribute_boolean(fi, "access::can-execute") && ct &&
                  (g_content_type_is_a(ct, "application/x-executable") ||
                   g_content_type_is_a(ct, "application/x-sharedlib") ||
                   g_content_type_is_a(ct, "application/x-pie-executable") ||
                   g_content_type_is_a(ct, "application/x-shellscript") ||
                   g_content_type_is_a(ct, "application/vnd.appimage") ||
                   g_content_type_is_a(ct, "application/x-iso9660-appimage") ||
                   g_content_type_is_a(ct, "text/plain"));
    g_object_unref(fi);
    return ok;
}

static void spawn_detached(const char *cwd, char **argv);

static void run_file(KfApp *app, GFile *f, gboolean in_terminal)
{
    char *path = g_file_get_path(f), *dir = g_path_get_dirname(path);
    const char *term = g_find_program_in_path("kiterm") ? "kiterm" : "x-terminal-emulator";
    char *argv[] = { (char *)term, "-e", path, NULL };
    char *direct[] = { path, NULL };
    (void)app;
    spawn_detached(dir, in_terminal ? argv : direct);
    g_free(dir);
    g_free(path);
}

static void open_with_chooser(KfApp *app, GList *files, const char *ctype);

void kf_app_open(KfApp *app, KfPane *p, GFile *f)
{
    gboolean is_dir = FALSE;
    char *ctype = NULL;
    app_file_info(app, f, &is_dir, &ctype);
    if (is_dir) {
        if (app->context_only)
            open_folder_external(f);
        else
            kf_pane_navigate(p, f, TRUE, NULL);
    } else if (is_launchable(f)) {
        run_file(app, f, FALSE);
    } else {
        GAppInfo *def = ctype ? g_app_info_get_default_for_type(ctype, FALSE) : NULL;
        if (ctype && !def) {
            /* Nothing registered for this type: ask instead of failing. */
            GList *one = g_list_prepend(NULL, f);
            open_with_chooser(app, one, ctype);
            g_list_free(one);
        } else {
            launch_uri(app, f);
        }
        if (def)
            g_object_unref(def);
    }
    g_free(ctype);
}

static void spawn_detached(const char *cwd, char **argv)
{
    g_spawn_async(cwd, argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL,
                  NULL, NULL, NULL, NULL);
}

static void open_terminal_in(GFile *dir)
{
    char *path = dir && g_file_is_native(dir) ? g_file_get_path(dir) : NULL;
    if (!path)
        return;
    const char *prog = g_find_program_in_path("kiterm") ? "kiterm" : "x-terminal-emulator";
    char *argv[] = { (char *)prog, NULL };
    spawn_detached(path, argv);
    g_free(path);
}

void kf_app_open_window(GFile *dir)
{
    char self[4096];
    ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
    if (n <= 0)
        return;
    self[n] = 0;
    char *uri = g_file_get_uri(dir);
    /* --new-window: a window of its own, not a tab of the session window */
    char *argv[] = { self, (char *)"--new-window", (char *)"--", uri, NULL };
    spawn_detached(NULL, argv);
    g_free(uri);
}

static void spawn_self_plain(GFile *dir)
{
    char self[4096];
    ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
    if (n <= 0)
        return;
    self[n] = 0;
    char *uri = g_file_get_uri(dir);
    char *argv[] = { self, (char *)"--", uri, NULL };
    spawn_detached(NULL, argv);
    g_free(uri);
}

/* ---- action callbacks ---------------------------------------------------------- */

static void a_back(GtkAction *a, gpointer d) { (void)a; kf_pane_go_back(active(d)); }
static void a_forward(GtkAction *a, gpointer d) { (void)a; kf_pane_go_forward(active(d)); }
static void a_up(GtkAction *a, gpointer d) { (void)a; kf_pane_go_up(active(d)); }
static void a_reload(GtkAction *a, gpointer d) { (void)a; kf_pane_reload(active(d)); kf_app_status_free(d, 0, 0); }

static void a_home(GtkAction *a, gpointer d)
{
    (void)a;
    GFile *h = g_file_new_for_path(g_get_home_dir());
    kf_app_navigate(d, h);
    g_object_unref(h);
}

static void a_trash_go(GtkAction *a, gpointer d)
{
    (void)a;
    GFile *t = g_file_new_for_uri("trash:///");
    kf_app_navigate(d, t);
    g_object_unref(t);
}

static void a_location(GtkAction *a, gpointer d) { (void)a; kf_crumbs_edit(active(d)->crumbs); }

static void a_open(GtkAction *a, gpointer d)
{
    (void)a;
    KfApp *app = d;
    GList *sel = app_selected(app);
    for (GList *l = sel; l; l = l->next)
        kf_app_open(app, active(app), l->data);
    kf_files_free(sel);
}

static void a_open_terminal(GtkAction *a, gpointer d)
{
    (void)a;
    KfApp *app = d;
    GList *sel = app_selected(app);
    gboolean is_dir = FALSE;
    if (sel && !sel->next) {
        app_file_info(app, sel->data, &is_dir, NULL);
    }
    if (sel && !sel->next && is_dir)
        open_terminal_in(sel->data);
    else
        open_terminal_in(app_dir(app));
    kf_files_free(sel);
}

static void a_new_window(GtkAction *a, gpointer d)
{
    (void)a;
    kf_app_open_window(active(d)->dir);
}

static void a_new_tab(GtkAction *a, gpointer d)
{
    (void)a;
    kf_tabs_open(d, active(d)->dir, TRUE);
}

static void a_close_tab(GtkAction *a, gpointer d) { (void)a; kf_tabs_close(((KfApp *)d)->tab); }
static void a_detach_tab(GtkAction *a, gpointer d) { (void)a; kf_tabs_detach(((KfApp *)d)->tab); }
static void a_next_tab(GtkAction *a, gpointer d) { (void)a; kf_tabs_step(d, +1); }
static void a_prev_tab(GtkAction *a, gpointer d) { (void)a; kf_tabs_step(d, -1); }

static void a_new_folder(GtkAction *a, gpointer d) { (void)a; kf_ops_new_folder(d, app_dir(d)); }
static void a_new_file(GtkAction *a, gpointer d) { (void)a; kf_ops_new_file(d, app_dir(d)); }

static void a_rename(GtkAction *a, gpointer d)
{
    (void)a;
    GList *sel = app_selected(d);
    if (sel && !sel->next)
        kf_ops_rename(d, sel->data);
    kf_files_free(sel);
}

static void a_trash(GtkAction *a, gpointer d)
{
    (void)a;
    GList *sel = app_selected(d);
    kf_ops_trash(d, sel);
    kf_files_free(sel);
}

static void a_delete(GtkAction *a, gpointer d)
{
    (void)a;
    GList *sel = app_selected(d);
    kf_ops_delete(d, sel);
    kf_files_free(sel);
}

static void a_restore(GtkAction *a, gpointer d)
{
    (void)a;
    GList *sel = app_selected(d);
    kf_ops_restore(d, sel);
    kf_files_free(sel);
}

static void a_empty_trash(GtkAction *a, gpointer d) { (void)a; kf_ops_empty_trash(d); }
static void a_undo(GtkAction *a, gpointer d) { (void)a; kf_ops_undo(d); }

static void a_cut(GtkAction *a, gpointer d)
{
    (void)a;
    GList *sel = app_selected(d);
    kf_clip_set(d, sel, TRUE);
    kf_files_free(sel);
}

static void a_copy(GtkAction *a, gpointer d)
{
    (void)a;
    GList *sel = app_selected(d);
    kf_clip_set(d, sel, FALSE);
    kf_files_free(sel);
}

/* Copying onto the same folder already names the result "name (copy)",
 * selects it when it lands and records it for undo, so duplicate is
 * just that transfer without the clipboard round trip. */
static void a_duplicate(GtkAction *a, gpointer d)
{
    (void)a;
    GList *sel = app_selected(d);
    if (sel)
        kf_ops_transfer(d, sel, app_dir(d), FALSE);
    kf_files_free(sel);
}

static void a_paste(GtkAction *a, gpointer d) { (void)a; kf_clip_paste(d, app_dir(d)); }

static void a_paste_into(GtkAction *a, gpointer d)
{
    (void)a;
    GList *sel = app_selected(d);
    if (sel && !sel->next)
        kf_clip_paste(d, sel->data);
    kf_files_free(sel);
}

static void a_copy_path(GtkAction *a, gpointer d)
{
    (void)a;
    GList *sel = app_selected(d);
    GString *s = g_string_new(NULL);
    for (GList *l = sel; l; l = l->next) {
        char *p = g_file_is_native(l->data) ? g_file_get_path(l->data) : g_file_get_uri(l->data);
        if (s->len)
            g_string_append_c(s, '\n');
        g_string_append(s, p);
        g_free(p);
    }
    kf_clip_set_text(d, s->str);
    g_string_free(s, TRUE);
    kf_files_free(sel);
}

static void a_select_all(GtkAction *a, gpointer d) { (void)a; kf_pane_select_all(active(d)); }
static void a_invert(GtkAction *a, gpointer d) { (void)a; kf_pane_select_invert(active(d)); }
static void a_filter(GtkAction *a, gpointer d) { (void)a; kf_pane_show_filter(active(d), TRUE); }

/* The search itself is a separate program, started in the current folder. */
static void a_find(GtkAction *a, gpointer d)
{
    (void)a;
    KfApp *app = d;
    GFile *dir = active(app)->dir;
    char *path = dir && g_file_is_native(dir) ? g_file_get_path(dir) : NULL;
    char *argv[] = { "kifind", path, NULL };
    GError *err = NULL;
    if (!g_spawn_async(path, argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL,
                       NULL, NULL, NULL, &err)) {
        kf_app_message(app, GTK_MESSAGE_ERROR, _("Could not start the file search"), err->message);
        g_error_free(err);
    }
    g_free(path);
}

static void a_add_bookmark(GtkAction *a, gpointer d)
{
    (void)a;
    KfApp *app = d;
    GList *sel = kf_pane_selected(active(app));
    gboolean is_dir = FALSE;
    if (sel && !sel->next && kf_pane_file_info(active(app), sel->data, &is_dir, NULL) && is_dir)
        kf_places_add_bookmark(app->places, sel->data);
    else
        kf_places_add_bookmark(app->places, active(app)->dir);
    kf_files_free(sel);
}

GList *kf_app_panes(KfApp *app)
{
    GList *out = NULL, *tabs = kf_tabs_all(app);
    for (GList *l = tabs; l; l = l->next)
        for (int i = 0; i < 2; i++)
            if (((KfTab *)l->data)->panes[i])
                out = g_list_append(out, ((KfTab *)l->data)->panes[i]);
    g_list_free(tabs);
    return out;
}

static void each_pane(KfApp *app, void (*fn)(KfPane *))
{
    GList *panes = kf_app_panes(app);
    for (GList *l = panes; l; l = l->next)
        fn(l->data);
    g_list_free(panes);
}

/* ki-thumbnails.conf flipped in kiconf: every pane re-decides which
 * rows show a thumbnail and which go back to the theme icon. */
static void on_thumbs_conf_changed(gpointer data)
{
    each_pane(data, kf_pane_refresh_thumbs);
}

/* View settings live per pane (the folder's effective settings). A
 * change in global mode updates the global defaults and every pane;
 * with per-folder settings on it touches only the active pane's folder
 * and is saved in that folder's .kf.conf. */
static KfViewSettings *cur_vs(KfApp *app)
{
    return active(app) ? &active(app)->vs : NULL;
}

static void settings_changed(KfApp *app, void (*fn)(KfPane *))
{
    if (app->cfg.per_folder) {
        KfPane *p = active(app);
        if (!p)
            return;
        if (p->dir)
            kf_folder_settings_save(p->dir, &p->vs);
        if (fn)
            fn(p);
    } else {
        if (cur_vs(app))
            kf_view_to_config(cur_vs(app), &app->cfg);
        GList *panes = kf_app_panes(app);
        for (GList *l = panes; l; l = l->next) {
            KfPane *p = l->data;
            p->vs = kf_view_from_config(&app->cfg);
            if (fn)
                fn(p);
        }
        g_list_free(panes);
    }
}

static void sync_sort_actions(KfApp *app)
{
    if (!cur_vs(app))
        return;
    app->updating_ui = TRUE;
    gtk_radio_action_set_current_value(GTK_RADIO_ACTION(act(app, "SortName")), cur_vs(app)->sort);
    sync_toggle(app, "SortDesc", cur_vs(app)->sort_desc);
    app->updating_ui = FALSE;
}

static void a_sort_changed(GtkRadioAction *a, GtkRadioAction *cur, gpointer d)
{
    (void)a;
    KfApp *app = d;
    if (app->updating_ui)
        return;
    if (!cur_vs(app))
        return;
    cur_vs(app)->sort = gtk_radio_action_get_current_value(cur);
    settings_changed(app, kf_pane_apply_sort);
}

void kf_app_sort_by(KfApp *app, KfSortKey key)
{
    if (!cur_vs(app))
        return;
    if (cur_vs(app)->sort == (int)key)
        cur_vs(app)->sort_desc = !cur_vs(app)->sort_desc;
    else {
        cur_vs(app)->sort = key;
        cur_vs(app)->sort_desc = FALSE;
    }
    sync_sort_actions(app);
    settings_changed(app, kf_pane_apply_sort);
}

static void a_sort_desc(GtkToggleAction *a, gpointer d)
{
    KfApp *app = d;
    if (app->updating_ui)
        return;
    if (!cur_vs(app))
        return;
    cur_vs(app)->sort_desc = gtk_toggle_action_get_active(a);
    settings_changed(app, kf_pane_apply_sort);
}

static void a_folders_first(GtkToggleAction *a, gpointer d)
{
    KfApp *app = d;
    if (app->updating_ui || !cur_vs(app))
        return;
    cur_vs(app)->folders_first = gtk_toggle_action_get_active(a);
    settings_changed(app, kf_pane_apply_sort);
}

/* ---- list columns / icon details ------------------------------------------ */

static void sync_detail_checks(KfApp *app)
{
    app->updating_ui = TRUE;
    for (int d = 0; d < KF_DETAIL_N; d++) {
        if (app->col_checks[d])
            gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(app->col_checks[d]),
                                           (cur_vs(app) && (cur_vs(app)->list_cols & (1u << d))) != 0);
        if (app->icon_checks[d])
            gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(app->icon_checks[d]),
                                           (cur_vs(app) && (cur_vs(app)->icon_details & (1u << d))) != 0);
        if (app->toolbar_checks[d]) {
            guint mask = !cur_vs(app) ? 0 : cur_vs(app)->view == KF_VIEW_ICONS ? cur_vs(app)->icon_details : cur_vs(app)->list_cols;
            gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(app->toolbar_checks[d]),
                                           (mask & (1u << d)) != 0);
        }
    }
    app->updating_ui = FALSE;
}

static void on_detail_toggled(GtkCheckMenuItem *mi, gpointer d)
{
    KfApp *app = d;
    if (app->updating_ui)
        return;
    int detail = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(mi), "kf-detail"));
    gboolean icon = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(mi), "kf-icon"));
    if (!cur_vs(app))
        return;
    guint *mask = icon ? &cur_vs(app)->icon_details : &cur_vs(app)->list_cols;
    if (gtk_check_menu_item_get_active(mi))
        *mask |= 1u << detail;
    else
        *mask &= ~(1u << detail);
    settings_changed(app, icon ? kf_pane_apply_icon_details : kf_pane_apply_columns);
    sync_detail_checks(app);
}

static GtkWidget *build_detail_menu(KfApp *app, gboolean icon, gboolean store_checks)
{
    GtkWidget *menu = gtk_menu_new();
    guint mask = !cur_vs(app) ? 0 : icon ? cur_vs(app)->icon_details : cur_vs(app)->list_cols;
    for (int d = 0; d < KF_DETAIL_N; d++) {
        GtkWidget *mi = gtk_check_menu_item_new_with_label(kf_detail_label(d));
        gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(mi), (mask & (1u << d)) != 0);
        g_object_set_data(G_OBJECT(mi), "kf-detail", GINT_TO_POINTER(d));
        g_object_set_data(G_OBJECT(mi), "kf-icon", GINT_TO_POINTER(icon));
        g_signal_connect(mi, "toggled", G_CALLBACK(on_detail_toggled), app);
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), mi);
        gtk_widget_show(mi);
        if (store_checks == 1)
            (icon ? app->icon_checks : app->col_checks)[d] = mi;
        else if (store_checks == 2)
            app->toolbar_checks[d] = mi;
    }
    /* Show the items, not the menu: a popup menu shown by hand never gets
     * the pointer grab, so its items cannot be clicked. gtk_menu_popup()
     * (or the submenu mechanism) shows the menu itself. */
    return menu;
}

void kf_app_popup_columns_menu(KfApp *app, GdkEventButton *ev)
{
    GtkWidget *menu = build_detail_menu(app, FALSE, 0);
    g_signal_connect(menu, "hide", G_CALLBACK(gtk_widget_destroy), NULL);
    gtk_menu_popup(GTK_MENU(menu), NULL, NULL, NULL, NULL, ev->button, ev->time);
}

static void a_hidden(GtkToggleAction *a, gpointer d)
{
    KfApp *app = d;
    if (app->updating_ui || !cur_vs(app))
        return;
    cur_vs(app)->show_hidden = gtk_toggle_action_get_active(a);
    settings_changed(app, kf_pane_apply_filter);
}

static void a_hover(GtkToggleAction *a, gpointer d)
{
    KfApp *app = d;
    app->cfg.hover = gtk_toggle_action_get_active(a);
    each_pane(app, kf_hover_apply);
}

static void a_drop_menu(GtkToggleAction *a, gpointer d)
{
    ((KfApp *)d)->cfg.drop_menu = gtk_toggle_action_get_active(a);
}

static void a_thumbs(GtkToggleAction *a, gpointer d)
{
    KfApp *app = d;
    if (app->updating_ui || !cur_vs(app))
        return;
    cur_vs(app)->thumbnails = gtk_toggle_action_get_active(a);
    settings_changed(app, cur_vs(app)->thumbnails ? kf_pane_request_thumbs : kf_pane_drop_thumbs);
    if (!cur_vs(app)->thumbnails)
        kf_thumbs_trim_soon();
}

static void pane_view(KfPane *p) { kf_pane_set_view(p, p->vs.view); }

void kf_app_setup_pane(KfApp *app, KfPane *p)
{
    p->vs = kf_view_from_config(&app->cfg);
    kf_pane_set_view(p, p->vs.view);
    kf_pane_apply_sort(p);
}

static GtkWidget *build_columns_menu(KfApp *app);

static void a_view_changed(GtkRadioAction *a, GtkRadioAction *cur, gpointer d)
{
    (void)a;
    KfApp *app = d;
    if (app->updating_ui)
        return;
    if (!cur_vs(app))
        return;
    cur_vs(app)->view = gtk_radio_action_get_current_value(cur);
    if (app->columns_button)
        gtk_menu_tool_button_set_menu(GTK_MENU_TOOL_BUTTON(app->columns_button), build_columns_menu(app));
    settings_changed(app, pane_view);
    if (active(app))
        kf_pane_focus_view(active(app));
}

static void a_view_icons(GtkAction *a, gpointer d)
{
    (void)a;
    gtk_radio_action_set_current_value(GTK_RADIO_ACTION(act(d, "ViewIcons")), KF_VIEW_ICONS);
}

static void a_view_list(GtkAction *a, gpointer d)
{
    (void)a;
    gtk_radio_action_set_current_value(GTK_RADIO_ACTION(act(d, "ViewIcons")), KF_VIEW_LIST);
}

static void a_places_toggle(GtkToggleAction *a, gpointer d)
{
    KfApp *app = d;
    app->cfg.show_places = gtk_toggle_action_get_active(a);
    gtk_widget_set_visible(app->places, app->cfg.show_places);
}

/* Split view is centred on the paned that holds the panes (the places panel
 * and any future side panel sit outside it). On a cold start that paned has
 * no size yet, so the centring follows its allocations until the user drags
 * the handle. */
static void on_split_allocate(GtkWidget *w, GtkAllocation *al, gpointer d)
{
    KfTab *t = d;
    if (!t->center_split || !t->panes[1] || al->width <= 1)
        return;
    int want = al->width / 2;
    if (gtk_paned_get_position(GTK_PANED(w)) != want)
        gtk_paned_set_position(GTK_PANED(w), want);
}

static gboolean on_split_press(GtkWidget *w, GdkEventButton *ev, gpointer d)
{
    KfTab *t = d;
    if (ev->window == GTK_PANED(w)->handle)
        t->center_split = FALSE;
    return FALSE;
}

static void set_split(KfApp *app, gboolean on)
{
    KfTab *t = app->tab;
    if (on && !t->panes[1]) {
        KfPane *p = kf_pane_new(app);
        p->tab = t;
        t->panes[1] = p;
        gtk_paned_pack2(GTK_PANED(t->panes_paned), p->box, TRUE, FALSE);
        kf_app_setup_pane(app, p);
        GFile *dir = t->panes[0]->dir ? g_object_ref(t->panes[0]->dir) : g_file_new_for_path(g_get_home_dir());
        kf_pane_navigate(p, dir, FALSE, NULL);
        g_object_unref(dir);
        if (!g_object_get_data(G_OBJECT(t->panes_paned), "kf-split-hooked")) {
            g_object_set_data(G_OBJECT(t->panes_paned), "kf-split-hooked", GINT_TO_POINTER(1));
            g_signal_connect(t->panes_paned, "size-allocate", G_CALLBACK(on_split_allocate), t);
            g_signal_connect(t->panes_paned, "button-press-event", G_CALLBACK(on_split_press), t);
        }
        t->center_split = TRUE;
        GtkAllocation al;
        gtk_widget_get_allocation(t->panes_paned, &al);
        if (al.width > 1)
            gtk_paned_set_position(GTK_PANED(t->panes_paned), al.width / 2);
        for (int i = 0; i < 2; i++)
            kf_pane_set_active(t->panes[i], t->panes[i] == app->active, TRUE);
    } else if (!on && t->panes[1]) {
        KfPane *gone = t->panes[1];
        t->panes[1] = NULL;
        t->center_split = FALSE;
        if (app->active == gone) {
            app->active = NULL;
            set_active(app, t->panes[0]);
        } else {
            kf_pane_set_active(t->panes[0], TRUE, FALSE);
        }
        kf_pane_destroy(gone);      /* also takes its box out of the paned */
        kf_pane_focus_view(t->panes[0]);
        update_actions(app);
        update_status(app);
    }
    app->cfg.split = t->panes[1] != NULL;
}

void kf_app_tab_switched(KfApp *app)
{
    KfTab *t = app->tab;
    app->active = NULL;
    set_active(app, t->active);
    app->updating_ui = TRUE;
    sync_toggle(app, "Split", t->panes[1] != NULL);
    app->updating_ui = FALSE;
    app->cfg.split = t->panes[1] != NULL;
    kf_pane_focus_view(t->active);
}

static void a_split(GtkToggleAction *a, gpointer d)
{
    if (((KfApp *)d)->updating_ui)
        return;
    set_split(d, gtk_toggle_action_get_active(a));
}

static void zoom_tooltip(KfApp *app)
{
    char *tip = g_strdup_printf(_("Icon size: %d px (Ctrl+Plus / Ctrl+Minus)"), (cur_vs(app) ? cur_vs(app)->zoom : app->cfg.zoom));
    gtk_widget_set_tooltip_text(app->zoom_scale, tip);
    g_free(tip);
}

static const int kZoomSteps[] = { 16, 24, 32, 48, 64, 80, 96, 128, 160, 192, 256 };

static void set_zoom(KfApp *app, int z)
{
    z = CLAMP(z, KF_ZOOM_MIN, KF_ZOOM_MAX);
    if (z == (cur_vs(app) ? cur_vs(app)->zoom : app->cfg.zoom))
        return;
    if (!cur_vs(app))
        return;
    cur_vs(app)->zoom = z;
    zoom_tooltip(app);
    gtk_range_set_value(GTK_RANGE(app->zoom_scale), z);
    settings_changed(app, kf_pane_apply_zoom);
}

void kf_app_zoom_step(KfApp *app, int dir)
{
    if (dir > 0) {
        for (guint i = 0; i < G_N_ELEMENTS(kZoomSteps); i++)
            if (kZoomSteps[i] > (cur_vs(app) ? cur_vs(app)->zoom : app->cfg.zoom)) {
                set_zoom(app, kZoomSteps[i]);
                return;
            }
    } else {
        for (int i = G_N_ELEMENTS(kZoomSteps) - 1; i >= 0; i--)
            if (kZoomSteps[i] < (cur_vs(app) ? cur_vs(app)->zoom : app->cfg.zoom)) {
                set_zoom(app, kZoomSteps[i]);
                return;
            }
    }
}

static void a_zoom_in(GtkAction *a, gpointer d) { (void)a; kf_app_zoom_step(d, +1); }
static void a_zoom_out(GtkAction *a, gpointer d) { (void)a; kf_app_zoom_step(d, -1); }

static void a_zoom_reset(GtkAction *a, gpointer d) { (void)a; set_zoom(d, 64); }

static guint zoom_timer;
static void on_zoom_scale(GtkRange *r, gpointer d);

static gboolean zoom_apply(gpointer d)
{
    KfApp *app = d;
    zoom_timer = 0;
    settings_changed(app, kf_pane_apply_zoom);
    return FALSE;
}

static void on_zoom_scale(GtkRange *r, gpointer d)
{
    KfApp *app = d;
    int v = (int)gtk_range_get_value(r);
    if (v == (cur_vs(app) ? cur_vs(app)->zoom : app->cfg.zoom))
        return;
    if (!cur_vs(app))
        return;
    cur_vs(app)->zoom = v;
    zoom_tooltip(app);
    if (zoom_timer)
        g_source_remove(zoom_timer);
    zoom_timer = g_timeout_add(90, zoom_apply, app);   /* coalesce while dragging */
}

/* The menus/toolbar always show the active pane's effective settings. */
static void sync_view_ui(KfApp *app)
{
    if (!cur_vs(app) || !app->win)
        return;
    KfViewSettings *vs = cur_vs(app);
    app->updating_ui = TRUE;
    gtk_radio_action_set_current_value(GTK_RADIO_ACTION(act(app, "ViewIcons")), vs->view);
    sync_toggle(app, "ShowHidden", vs->show_hidden);
    sync_toggle(app, "Thumbnails", vs->thumbnails);
    sync_toggle(app, "FoldersFirst", vs->folders_first);
    sync_toggle(app, "PerFolder", app->cfg.per_folder);
    app->updating_ui = FALSE;
    sync_sort_actions(app);
    sync_detail_checks(app);
    if (app->columns_button)
        gtk_menu_tool_button_set_menu(GTK_MENU_TOOL_BUTTON(app->columns_button), build_columns_menu(app));
    if (app->zoom_scale) {
        gtk_range_set_value(GTK_RANGE(app->zoom_scale), vs->zoom);
        zoom_tooltip(app);
    }
}

static void a_per_folder(GtkToggleAction *a, gpointer d)
{
    KfApp *app = d;
    if (app->updating_ui)
        return;
    app->cfg.per_folder = gtk_toggle_action_get_active(a);
    /* Every open pane re-reads its folder: with the option on, a folder
     * with a .kf.conf adopts it at once; off, all back to the global. */
    GList *panes = kf_app_panes(app);
    for (GList *l = panes; l; l = l->next) {
        KfPane *p = l->data;
        p->vs = kf_view_from_config(&app->cfg);
        if (app->cfg.per_folder && p->dir)
            kf_folder_settings_load(p->dir, &p->vs);
        kf_pane_apply_settings(p);
    }
    g_list_free(panes);
    sync_view_ui(app);
}

static void a_about(GtkAction *a, gpointer d)
{
    (void)a;
    KfApp *app = d;
    gtk_show_about_dialog(GTK_WINDOW(app->win), "program-name", "kifiles", "version", KIFILES_VERSION,
                          "comments", _("File manager for KiDesktop"), "logo-icon-name", "system-file-manager",
                          "website", "https://github.com/kiyoshispreclerg/kidesktop", NULL);
}

/* ---- session: open tabs and split panes ---------------------------------------
 * The session window restores the saved tabs and records its own. Folders
 * given on the command line are added as tabs after the restored ones, and
 * a later plain kifiles hands its folders to the running session window
 * instead of starting another (single instance, below). Only a
 * --new-window window ("New Window", a detached tab) stands apart: it
 * opens just its folder and leaves the saved session alone. */

#define KF_MAX_TABS 64

static gboolean owns_session;
static gboolean state_saved;

static void session_collect(KfApp *app)
{
    GPtrArray *out = g_ptr_array_new();
    GList *all = kf_tabs_all(app);
    for (GList *l = all; l; l = l->next) {
        KfTab *t = l->data;
        GString *entry = g_string_new(NULL);
        for (int i = 0; i < 2; i++) {
            if (!t->panes[i] || !t->panes[i]->dir)
                continue;
            char *uri = g_file_get_uri(t->panes[i]->dir);
            g_string_append_printf(entry, "%s%s", entry->len ? " " : "", uri);
            g_free(uri);
        }
        /* Scroll offsets follow the folders: "URI URI |120 0". */
        if (entry->len) {
            g_string_append(entry, " |");
            for (int i = 0; i < 2; i++)
                if (t->panes[i] && t->panes[i]->dir)
                    g_string_append_printf(entry, "%s%d", i ? " " : "", (int)kf_pane_get_scroll(t->panes[i]));
        }
        if (entry->len)
            g_ptr_array_add(out, g_string_free(entry, FALSE));
        else
            g_string_free(entry, TRUE);
    }
    g_list_free(all);
    g_ptr_array_add(out, NULL);
    g_strfreev(app->cfg.tabs);
    app->cfg.tabs = (char **)g_ptr_array_free(out, FALSE);
    app->cfg.cur_tab = gtk_notebook_get_current_page(GTK_NOTEBOOK(app->notebook));
}

/* Idempotent and free of X round trips, so it is also safe from a signal
 * handler and from atexit() after the X connection is gone. */
static void save_state(KfApp *app)
{
    if (state_saved)
        return;
    state_saved = TRUE;
    int w, h;
    gtk_window_get_size(GTK_WINDOW(app->win), &w, &h);
    app->cfg.win_w = w;
    app->cfg.win_h = h;
    if (app->cfg.show_places)
        app->cfg.places_w = gtk_paned_get_position(GTK_PANED(app->main_paned));
    if (owns_session)
        session_collect(app);
    else {
        /* The saved tabs are the session window's, and it may have recorded
         * newer ones since this window loaded the config: write back what
         * is on disk now, not the stale copy. */
        KfConfig fresh;
        kf_config_load(&fresh);
        if (fresh.tabs) {
            g_strfreev(app->cfg.tabs);
            app->cfg.tabs = fresh.tabs;
            app->cfg.cur_tab = fresh.cur_tab;
        }
    }
    kf_config_save(&app->cfg);
}

/* A saved directory is usable when it is remote (not worth blocking to
 * check) or a local folder that still exists. */
static GFile *session_dir(const char *uri)
{
    GFile *f = g_file_new_for_uri(uri);
    if (g_file_is_native(f) && g_file_query_file_type(f, G_FILE_QUERY_INFO_NONE, NULL) != G_FILE_TYPE_DIRECTORY) {
        g_object_unref(f);
        return NULL;
    }
    return f;
}

/* Directories of saved tab `n`: [0] left/only pane, [1] right pane or NULL. */
static void session_entry(KfApp *app, int n, GFile *dirs[2], double scroll[2])
{
    dirs[0] = dirs[1] = NULL;
    scroll[0] = scroll[1] = 0;
    char *copy = g_strdup(app->cfg.tabs[n]);
    char *bar = strstr(copy, " |");
    if (bar) {
        *bar = '\0';
        char **nums = g_strsplit(bar + 2, " ", 2);
        for (int i = 0; i < 2 && nums[i]; i++)
            scroll[i] = MAX(atof(nums[i]), 0);
        g_strfreev(nums);
    }
    char **uris = g_strsplit(copy, " ", 2);
    for (int i = 0; i < 2 && uris[i]; i++)
        dirs[i] = session_dir(uris[i]);
    g_strfreev(uris);
    g_free(copy);
}

static gboolean have_session(KfApp *app)
{
    return app->cfg.tabs && app->cfg.tabs[0];
}

/* The first tab is already open (on entry 0's left folder); this opens the
 * rest, re-splits the tabs that were split, and goes back to the one that
 * was showing. */
static void session_restore(KfApp *app)
{
    int shown = app->cfg.cur_tab;
    for (int i = 0; i < KF_MAX_TABS && app->cfg.tabs[i]; i++) {
        GFile *dirs[2];
        double scroll[2];
        session_entry(app, i, dirs, scroll);
        if (i > 0) {
            if (!dirs[0]) {
                if (dirs[1])
                    g_object_unref(dirs[1]);
                if (i < shown)
                    shown--;
                continue;
            }
            kf_tabs_open(app, dirs[0], TRUE);
        }
        if (dirs[0])
            kf_pane_restore_scroll(app->tab->panes[0], scroll[0]);
        if (dirs[1]) {
            app->updating_ui = TRUE;
            sync_toggle(app, "Split", TRUE);
            app->updating_ui = FALSE;
            set_split(app, TRUE);
            kf_pane_navigate(app->tab->panes[1], dirs[1], FALSE, NULL);
            kf_pane_restore_scroll(app->tab->panes[1], scroll[1]);
        }
        for (int k = 0; k < 2; k++)
            if (dirs[k])
                g_object_unref(dirs[k]);
    }
    int count = kf_tabs_count(app);
    gtk_notebook_set_current_page(GTK_NOTEBOOK(app->notebook), CLAMP(shown, 0, count - 1));
}

/* ---- single instance ----------------------------------------------------------
 * The session window of a display listens on a Unix socket; a later plain
 * kifiles hands it its folders (NUL-separated URIs, none to just raise the
 * window) and exits. A leftover socket from a crash is told apart by the
 * refused connection. Same scheme as kipad's. */
static GSocketService *g_service;
static char *g_sock_path;

static char *sock_path(void)
{
    const char *rt = g_getenv("XDG_RUNTIME_DIR"), *disp = g_getenv("DISPLAY");
    char *name = g_strdup_printf("kifiles%s.sock", disp ? disp : "");
    for (char *p = name; *p; p++)
        if (*p == ':' || *p == '/')
            *p = '_';
    char *path = g_build_filename(rt && *rt ? rt : g_get_tmp_dir(), name, NULL);
    g_free(name);
    return path;
}

static gboolean on_service_incoming(GSocketService *svc, GSocketConnection *conn, GObject *src, gpointer data)
{
    (void)svc;
    (void)src;
    KfApp *app = data;
    g_socket_set_timeout(g_socket_connection_get_socket(conn), 2);
    GInputStream *in = g_io_stream_get_input_stream(G_IO_STREAM(conn));
    GString *blob = g_string_new(NULL);
    char buf[4096];
    gssize n;
    while (blob->len < (1 << 20) && (n = g_input_stream_read(in, buf, sizeof(buf), NULL, NULL)) > 0)
        g_string_append_len(blob, buf, n);
    if (!app->quitting) {
        for (gsize i = 0; i < blob->len;) {
            gsize len = strnlen(blob->str + i, blob->len - i);
            if (len) {
                GFile *dir = g_file_new_for_uri(blob->str + i);
                kf_tabs_open_end(app, dir);
                g_object_unref(dir);
            }
            i += len + 1;
        }
        gtk_window_deiconify(GTK_WINDOW(app->win));
        gtk_window_present(GTK_WINDOW(app->win));
        if (app->active)
            kf_pane_focus_view(app->active);
    }
    g_string_free(blob, TRUE);
    return TRUE;
}

/* TRUE when a running session window took the folders. */
static gboolean handover_to_running(GPtrArray *folders)
{
    char *path = sock_path();
    GSocketClient *client = g_socket_client_new();
    g_socket_client_set_timeout(client, 2);
    GSocketAddress *addr = g_unix_socket_address_new(path);
    GSocketConnection *conn = g_socket_client_connect(client, G_SOCKET_CONNECTABLE(addr), NULL, NULL);
    gboolean ok = conn != NULL;
    if (conn) {
        GOutputStream *out = g_io_stream_get_output_stream(G_IO_STREAM(conn));
        for (guint i = 0; i < folders->len && ok; i++) {
            char *uri = g_file_get_uri(g_ptr_array_index(folders, i));
            ok = g_output_stream_write_all(out, uri, strlen(uri) + 1, NULL, NULL, NULL);
            g_free(uri);
        }
        g_io_stream_close(G_IO_STREAM(conn), NULL, NULL);
        g_object_unref(conn);
    }
    g_object_unref(addr);
    g_object_unref(client);
    g_free(path);
    return ok;
}

static void service_stop(void)
{
    if (!g_service)
        return;
    g_socket_service_stop(g_service);
    g_socket_listener_close(G_SOCKET_LISTENER(g_service));
    g_object_unref(g_service);
    g_service = NULL;
    unlink(g_sock_path);
    g_clear_pointer(&g_sock_path, g_free);
}

/* FALSE only when another kifiles won the startup race and took the
 * folders: this window should go away without touching the session. */
static gboolean service_start(KfApp *app, GPtrArray *folders)
{
    if (g_service)
        return TRUE;
    char *path = sock_path();
    for (int attempt = 0; attempt < 2; attempt++) {
        GSocketService *svc = g_socket_service_new();
        GSocketAddress *addr = g_unix_socket_address_new(path);
        GError *err = NULL;
        gboolean ok = g_socket_listener_add_address(G_SOCKET_LISTENER(svc), addr, G_SOCKET_TYPE_STREAM,
                                                    G_SOCKET_PROTOCOL_DEFAULT, NULL, NULL, &err);
        g_object_unref(addr);
        if (ok) {
            chmod(path, 0600);
            g_signal_connect(svc, "incoming", G_CALLBACK(on_service_incoming), app);
            g_socket_service_start(svc);
            g_service = svc;
            g_sock_path = path;
            return TRUE;
        }
        g_clear_error(&err);
        g_object_unref(svc);
        if (attempt == 0) {
            /* Address in use: a live window that started meanwhile, or a
             * stale file from a crash (nobody answers the hand-over). */
            if (handover_to_running(folders)) {
                g_free(path);
                return FALSE;
            }
            unlink(path);
        }
    }
    g_free(path);
    return TRUE;   /* no socket: the window still works, it just takes no hand-overs */
}

void kf_app_quit(KfApp *app)
{
    /* No hand-overs into a closing window, even while jobs finish. */
    service_stop();
    save_state(app);
    /* Running copies/moves finish on their own, with their progress
     * dialogs standing alone; the last one to end quits (kf_ops.c). */
    if (app->jobs) {
        app->quitting = TRUE;
        gtk_widget_hide(app->win);
        kf_ops_detach(app);
        return;
    }
    gtk_main_quit();
}

/* Logging out or killing the program still records the session. */
static gboolean on_term_signal(gpointer d)
{
    service_stop();
    save_state(d);
    exit(0);
    return G_SOURCE_REMOVE;
}

static void save_at_exit(void)
{
    if (the_app)
        save_state(the_app);
}

GtkWindow *kf_app_parent(KfApp *app)
{
    return app->quitting ? NULL : GTK_WINDOW(app->win);
}

static void a_quit(GtkAction *a, gpointer d) { (void)a; kf_app_quit(d); }

static gboolean on_delete(GtkWidget *w, GdkEvent *e, gpointer d)
{
    (void)w; (void)e;
    kf_app_quit(d);
    return TRUE;
}

static void a_properties(GtkAction *a, gpointer d);

/* The places panel may take up to half of the window: GtkPaned has no maximum
 * of its own, so a position past that is pulled back. */
static void clamp_places(KfApp *app)
{
    static gboolean busy;
    GtkAllocation a;
    gtk_widget_get_allocation(app->main_paned, &a);
    if (busy || a.width <= 1)
        return;
    int max = a.width / 2;
    if (gtk_paned_get_position(GTK_PANED(app->main_paned)) > max) {
        busy = TRUE;
        gtk_paned_set_position(GTK_PANED(app->main_paned), max);
        busy = FALSE;
    }
}

static void on_places_position(GObject *o, GParamSpec *ps, gpointer d)
{
    (void)o; (void)ps;
    clamp_places(d);
}

static void on_main_allocate(GtkWidget *w, GtkAllocation *a, gpointer d)
{
    (void)w; (void)a;
    clamp_places(d);       /* the window got narrower under the panel */
}

/* ---- context menu -------------------------------------------------------------- */

static void launch_with(KfApp *app, GAppInfo *ai, GList *files)
{
    GError *err = NULL;
    GdkAppLaunchContext *ctx = gdk_app_launch_context_new();
    gdk_app_launch_context_set_screen(ctx, gtk_widget_get_screen(app->win));
    gdk_app_launch_context_set_timestamp(ctx, gtk_get_current_event_time());
    if (!g_app_info_launch(ai, files, G_APP_LAUNCH_CONTEXT(ctx), &err)) {
        kf_app_message(app, GTK_MESSAGE_ERROR, _("Could not open the file"), err ? err->message : NULL);
        g_clear_error(&err);
    }
    g_object_unref(ctx);
}

/* The shared chooser, for "Other..." and for types nothing is registered for. */
static void open_with_chooser(KfApp *app, GList *files, const char *ctype)
{
    gboolean remember = FALSE;
    GAppInfo *ai = xis_app_chooser_run(GTK_WINDOW(app->win), ctype, &remember);
    if (!ai)
        return;
    if (remember && ctype) {
        GError *err = NULL;
        if (!g_app_info_set_as_default_for_type(ai, ctype, &err)) {
            kf_app_message(app, GTK_MESSAGE_ERROR,
                           _("Could not change the default application"),
                           err ? err->message : NULL);
            g_clear_error(&err);
        }
    }
    launch_with(app, ai, files);
    g_object_unref(ai);
}

static void on_open_with(GtkMenuItem *mi, gpointer d)
{
    KfApp *app = d;
    GAppInfo *ai = g_object_get_data(G_OBJECT(mi), "kf-appinfo");
    GList *sel = app_selected(app);
    launch_with(app, ai, sel);
    kf_files_free(sel);
}

static void on_open_with_other(GtkMenuItem *mi, gpointer d)
{
    KfApp *app = d;
    const char *ctype = g_object_get_data(G_OBJECT(mi), "kf-ctype");
    GList *sel = app_selected(app);
    open_with_chooser(app, sel, ctype);
    kf_files_free(sel);
}

static void on_run_in_terminal(GtkMenuItem *mi, gpointer d)
{
    (void)mi;
    GList *sel = app_selected(d);
    for (GList *l = sel; l; l = l->next)
        run_file(d, l->data, TRUE);
    kf_files_free(sel);
}

static void a_open_new_window_sel(GtkAction *a, gpointer d)
{
    (void)a;
    GList *sel = app_selected(d);
    for (GList *l = sel; l; l = l->next)
        kf_app_open_window(l->data);
    kf_files_free(sel);
}

static void a_open_new_tab_sel(GtkAction *a, gpointer d)
{
    (void)a;
    KfApp *app = d;
    GList *sel = app_selected(app);
    for (GList *l = sel; l; l = l->next) {
        gboolean is_dir = FALSE;
        app_file_info(app, l->data, &is_dir, NULL);
        if (is_dir) {
            /* No session of our own in a context-menu process: the
             * folder joins the running session as a tab, or starts it. */
            if (app->context_only)
                open_folder_external(l->data);
            else
                kf_tabs_open(app, l->data, FALSE);
        }
    }
    kf_files_free(sel);
}

static void add_action_item(KfApp *app, GtkWidget *menu, const char *name)
{
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_action_create_menu_item(act(app, name)));
}

static void add_sep(GtkWidget *menu)
{
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());
}

/* The item context menu over `sel` (owned by the caller), the same
 * menu in the window and in a --context-menu process. */
static GtkWidget *build_item_menu(KfApp *app, GList *sel, gboolean trash)
{
    GtkWidget *menu = gtk_menu_new();
    {
        gboolean one_dir = FALSE;
        char *ctype = NULL;
        if (sel && !sel->next) {
            app_file_info(app, sel->data, &one_dir, &ctype);
        } else if (sel) {
            app_file_info(app, sel->data, NULL, &ctype);
        }
        add_action_item(app, menu, "Open");
        if (sel && !sel->next && one_dir) {
            add_action_item(app, menu, "OpenNewTabSel");
            add_action_item(app, menu, "OpenNewWindowSel");
        }
        if (sel) {
            GList *apps = ctype ? g_app_info_get_all_for_type(ctype) : NULL;
            GtkWidget *sub = gtk_menu_new();
            int n = 0;
            for (GList *l = apps; l; l = l->next) {
                if (!g_app_info_should_show(l->data))
                    continue;
                GtkWidget *mi = gtk_menu_item_new_with_label(g_app_info_get_display_name(l->data));
                g_object_set_data_full(G_OBJECT(mi), "kf-appinfo", g_object_ref(l->data), g_object_unref);
                g_signal_connect(mi, "activate", G_CALLBACK(on_open_with), app);
                gtk_menu_shell_append(GTK_MENU_SHELL(sub), mi);
                n++;
            }
            if (n)
                gtk_menu_shell_append(GTK_MENU_SHELL(sub), gtk_separator_menu_item_new());
            GtkWidget *other = gtk_menu_item_new_with_mnemonic(_("_Other..."));
            g_object_set_data_full(G_OBJECT(other), "kf-ctype", g_strdup(ctype), g_free);
            g_signal_connect(other, "activate", G_CALLBACK(on_open_with_other), app);
            gtk_menu_shell_append(GTK_MENU_SHELL(sub), other);
            GtkWidget *top = gtk_menu_item_new_with_mnemonic(_("Open _With"));
            gtk_menu_item_set_submenu(GTK_MENU_ITEM(top), sub);
            gtk_menu_shell_append(GTK_MENU_SHELL(menu), top);
            g_list_free_full(apps, g_object_unref);
        }
        if (sel && !sel->next && !one_dir && is_launchable(sel->data)) {
            GtkWidget *mi = gtk_menu_item_new_with_mnemonic(_("Run in _Terminal"));
            g_signal_connect(mi, "activate", G_CALLBACK(on_run_in_terminal), app);
            gtk_menu_shell_append(GTK_MENU_SHELL(menu), mi);
        }
        if (one_dir)
            add_action_item(app, menu, "OpenTerminal");
        if (sel && !trash)
            kf_actions_add_to_menu(app, menu, sel, app_dir(app));
        add_sep(menu);
        if (trash) {
            add_action_item(app, menu, "Restore");
            add_action_item(app, menu, "Delete");
        } else {
            add_action_item(app, menu, "Cut");
            add_action_item(app, menu, "Copy");
            add_action_item(app, menu, "Duplicate");
            if (one_dir)
                gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_action_create_menu_item(act(app, "PasteInto")));
            add_sep(menu);
            add_action_item(app, menu, "Rename");
            add_action_item(app, menu, "Trash");
            add_action_item(app, menu, "Delete");
        }
        add_sep(menu);
        add_action_item(app, menu, "CopyPath");
        add_action_item(app, menu, "Properties");
        g_free(ctype);
    }
    return menu;
}

void kf_app_popup_context(KfApp *app, KfPane *p, GdkEventButton *ev, gboolean on_item)
{
    if (p != active(app))
        set_active(app, p);
    update_actions(app);
    gboolean trash = in_trash(p);
    GtkWidget *menu;
    if (on_item) {
        GList *sel = kf_pane_selected(p);
        menu = build_item_menu(app, sel, trash);
        kf_files_free(sel);
    } else if (trash) {
        menu = gtk_menu_new();
        add_action_item(app, menu, "EmptyTrash");
        add_sep(menu);
        add_action_item(app, menu, "Reload");
    } else {
        menu = gtk_menu_new();
        add_action_item(app, menu, "NewFolder");
        add_action_item(app, menu, "NewFile");
        add_sep(menu);
        add_action_item(app, menu, "Paste");
        add_sep(menu);
        add_action_item(app, menu, "OpenTerminal");
        add_action_item(app, menu, "ShowHidden");
        add_action_item(app, menu, "Reload");
        add_sep(menu);
        add_action_item(app, menu, "Properties");
    }
    gtk_widget_show_all(menu);
    g_signal_connect(menu, "selection-done", G_CALLBACK(gtk_widget_destroy), NULL);
    gtk_menu_popup(GTK_MENU(menu), NULL, NULL, NULL, NULL, ev ? ev->button : 0,
                   ev ? ev->time : gtk_get_current_event_time());
}

/* ---- properties (compact) -------------------------------------------------------- */

static void a_properties(GtkAction *a, gpointer d)
{
    (void)a;
    KfApp *app = d;
    KfPane *p = active(app);
    GList *sel = app_selected(app);
    GFile *f = sel ? sel->data : app_dir(app);
    GString *s = g_string_new(NULL);
    if (sel && sel->next) {
        guint fo = 0, fol = 0, fi = 0, fil = 0;
        guint64 b = 0;
        if (app->context_only) {
            /* No pane store to sum: query each selected file. */
            for (GList *l = sel; l; l = l->next) {
                GFileInfo *info = g_file_query_info(l->data,
                    "standard::type,standard::is-symlink,standard::size",
                    G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, NULL, NULL);
                if (!info)
                    continue;
                gboolean link = g_file_info_get_is_symlink(info);
                if (g_file_info_get_file_type(info) == G_FILE_TYPE_DIRECTORY) {
                    fo++;
                    if (link)
                        fol++;
                } else {
                    fi++;
                    if (link)
                        fil++;
                    b += g_file_info_get_size(info);
                }
                g_object_unref(info);
            }
        } else {
            kf_pane_stats(p, TRUE, &fo, &fol, &fi, &fil, &b);
        }
        char *counts = format_counts(fo, fol, fi, fil, b);
        g_string_append(s, counts);
        g_free(counts);
    } else {
        GFileInfo *info = g_file_query_info(f, "standard::*,time::*,access::*,owner::*,unix::mode", G_FILE_QUERY_INFO_NONE, NULL, NULL);
        if (info) {
            char *path = g_file_is_native(f) ? g_file_get_path(f) : g_file_get_uri(f);
            const char *ct = g_file_info_get_content_type(info);
            char *desc = ct ? g_content_type_get_description(ct) : NULL;
            char *size = g_format_size_full(g_file_info_get_size(info), G_FORMAT_SIZE_IEC_UNITS);
            g_string_append_printf(s, _("Name: %s\n"), g_file_info_get_display_name(info));
            g_string_append_printf(s, _("Location: %s\n"), path);
            g_string_append_printf(s, _("Type: %s\n"), desc ? desc : (ct ? ct : "?"));
            if (g_file_info_get_file_type(info) != G_FILE_TYPE_DIRECTORY)
                g_string_append_printf(s, _("Size: %s\n"), size);
            guint64 mt = g_file_info_get_attribute_uint64(info, "time::modified");
            if (mt) {
                GDateTime *dt = g_date_time_new_from_unix_local(mt);
                char *when = g_date_time_format(dt, "%Y-%m-%d %H:%M:%S");
                g_string_append_printf(s, _("Modified: %s\n"), when);
                g_free(when);
                g_date_time_unref(dt);
            }
            const char *owner = g_file_info_get_attribute_string(info, "owner::user");
            if (owner)
                g_string_append_printf(s, _("Owner: %s\n"), owner);
            g_free(path);
            g_free(desc);
            g_free(size);
            g_object_unref(info);
        }
    }
    GList *targets = sel;
    if (!sel)
        targets = g_list_append(NULL, g_object_ref(app_dir(app)));
    gboolean native = TRUE;
    for (GList *l = targets; l; l = l->next)
        native = native && g_file_is_native(l->data);
    kf_props_show(app, s->str, targets, native);
    g_string_free(s, TRUE);
    kf_files_free(targets);
}

/* ---- window / keyboard ---------------------------------------------------------- */

/* GTK2 runs accelerators before the focus widget sees a key, so Delete or
 * BackSpace would act on files while typing in an entry. Give editable
 * widgets first refusal. */
static gboolean on_key_press(GtkWidget *win, GdkEventKey *ev, gpointer d)
{
    /* Ctrl+Tab cycles the tabs; GTK won't take Tab as an accelerator. */
    if ((ev->state & GDK_CONTROL_MASK) &&
        (ev->keyval == GDK_KEY_Tab || ev->keyval == GDK_KEY_ISO_Left_Tab || ev->keyval == GDK_KEY_KP_Tab)) {
        kf_tabs_step(d, (ev->state & GDK_SHIFT_MASK) ? -1 : +1);
        return TRUE;
    }
    GtkWidget *focus = gtk_window_get_focus(GTK_WINDOW(win));
    if (focus && GTK_IS_EDITABLE(focus) && gtk_window_propagate_key_event(GTK_WINDOW(win), ev))
        return TRUE;
    /* The tree view's type-ahead search entry is not an editable we can see. */
    return FALSE;
}

/* The Columns toolbar button drops the same checklist as View > List
 * Columns / Icon Details, for whichever view mode is showing. It is a
 * GtkMenuToolButton: a plain gtk_menu_popup() from a tool button's
 * "clicked" handler never gets the pointer grab in GTK2, so the menu
 * shows but its items cannot be clicked. The Sort button had the same
 * latent bug and is a menu tool button too. */
/* Clicking the body of a menu tool button drops its menu too, not just
 * the arrow: the body has no other job. The arrow is a toggle button
 * nested inside the tool item; flipping it is what opens the menu. */
static GtkToggleButton *find_arrow_toggle(GtkWidget *w)
{
    if (GTK_IS_TOGGLE_BUTTON(w))
        return GTK_TOGGLE_BUTTON(w);
    if (GTK_IS_CONTAINER(w)) {
        GList *children = gtk_container_get_children(GTK_CONTAINER(w));
        GtkToggleButton *found = NULL;
        for (GList *l = children; l && !found; l = l->next)
            found = find_arrow_toggle(l->data);
        g_list_free(children);
        return found;
    }
    return NULL;
}

static void on_menu_button_clicked(GtkToolButton *b, gpointer d)
{
    (void)d;
    GtkToggleButton *arrow = find_arrow_toggle(GTK_WIDGET(b));
    if (arrow)
        gtk_toggle_button_set_active(arrow, !gtk_toggle_button_get_active(arrow));
}

/* One button, not two: the arrow half of the menu tool button is hidden
 * and clicking the body drops the menu, flipping the hidden toggle.
 * (A plain tool button with gtk_menu_popup() from "clicked" shows the
 * menu without the pointer grab, so its items cannot be clicked.) */
static void menu_button_glue(GtkToolItem *item)
{
    GtkToggleButton *arrow = find_arrow_toggle(GTK_WIDGET(item));
    if (arrow) {
        /* no-show-all, or the main window's show_all brings it back */
        gtk_widget_set_no_show_all(GTK_WIDGET(arrow), TRUE);
        gtk_widget_hide(GTK_WIDGET(arrow));
    }
    g_signal_connect(item, "clicked", G_CALLBACK(on_menu_button_clicked), NULL);
}

static GtkWidget *build_columns_menu(KfApp *app)
{
    gboolean icon = app->cfg.view == KF_VIEW_ICONS;
    GtkWidget *menu = build_detail_menu(app, icon, 2);
    GtkWidget *head = gtk_menu_item_new_with_label(icon ? _("Icon details shown:") : _("List columns shown:"));
    gtk_widget_set_sensitive(head, FALSE);
    GtkWidget *sep = gtk_separator_menu_item_new();
    gtk_menu_shell_prepend(GTK_MENU_SHELL(menu), sep);
    gtk_menu_shell_prepend(GTK_MENU_SHELL(menu), head);
    gtk_widget_show(head);
    gtk_widget_show(sep);
    return menu;
}

static const GtkActionEntry kEntries[] = {
    { "FileMenu", NULL, N_("_File"), NULL, NULL, NULL }, { "EditMenu", NULL, N_("_Edit"), NULL, NULL, NULL },
    { "ViewMenu", NULL, N_("_View"), NULL, NULL, NULL }, { "GoMenu", NULL, N_("_Go"), NULL, NULL, NULL },
    { "HelpMenu", NULL, N_("_Help"), NULL, NULL, NULL }, { "SortMenu", NULL, N_("_Sort By"), NULL, NULL, NULL },

    { "NewWindow", GTK_STOCK_NEW, N_("New _Window"), "<control>N", NULL, G_CALLBACK(a_new_window) },
    { "NewTab", NULL, N_("New _Tab"), "<control>T", NULL, G_CALLBACK(a_new_tab) },
    { "CloseTab", GTK_STOCK_CLOSE, N_("_Close Tab"), "<control>W", NULL, G_CALLBACK(a_close_tab) },
    { "DetachTab", NULL, N_("_Detach Tab"), NULL, N_("Move the tab to a new window"), G_CALLBACK(a_detach_tab) },
    { "NextTab", NULL, N_("_Next Tab"), "<control>Page_Down", NULL, G_CALLBACK(a_next_tab) },
    { "PrevTab", NULL, N_("_Previous Tab"), "<control>Page_Up", NULL, G_CALLBACK(a_prev_tab) },
    { "NewFolder", "folder-new", N_("New _Folder..."), "<control><shift>N", N_("Create a new folder"), G_CALLBACK(a_new_folder) },
    { "NewFile", GTK_STOCK_FILE, N_("New _File..."), "<control><alt>N", NULL, G_CALLBACK(a_new_file) },
    { "Open", GTK_STOCK_OPEN, N_("_Open"), "<control>O", NULL, G_CALLBACK(a_open) },
    { "OpenNewWindowSel", NULL, N_("Open in New _Window"), NULL, NULL, G_CALLBACK(a_open_new_window_sel) },
    { "OpenNewTabSel", NULL, N_("Open in New _Tab"), NULL, NULL, G_CALLBACK(a_open_new_tab_sel) },
    { "OpenTerminal", "utilities-terminal", N_("Open _Terminal Here"), "F4", NULL, G_CALLBACK(a_open_terminal) },
    { "Rename", NULL, N_("_Rename..."), "F2", NULL, G_CALLBACK(a_rename) },
    { "Trash", "user-trash", N_("Move to _Trash"), "Delete", NULL, G_CALLBACK(a_trash) },
    { "Delete", GTK_STOCK_DELETE, N_("_Delete"), "<shift>Delete", N_("Delete permanently"), G_CALLBACK(a_delete) },
    { "Restore", NULL, N_("_Restore"), NULL, NULL, G_CALLBACK(a_restore) },
    { "EmptyTrash", NULL, N_("E_mpty Trash"), NULL, NULL, G_CALLBACK(a_empty_trash) },
    { "Properties", GTK_STOCK_PROPERTIES, N_("_Properties"), "<alt>Return", NULL, G_CALLBACK(a_properties) },
    { "Quit", GTK_STOCK_QUIT, NULL, "<control>Q", NULL, G_CALLBACK(a_quit) },

    { "Undo", GTK_STOCK_UNDO, NULL, "<control>Z", NULL, G_CALLBACK(a_undo) },
    { "Cut", GTK_STOCK_CUT, NULL, "<control>X", NULL, G_CALLBACK(a_cut) },
    { "Copy", GTK_STOCK_COPY, NULL, "<control>C", NULL, G_CALLBACK(a_copy) },
    { "Paste", GTK_STOCK_PASTE, NULL, "<control>V", NULL, G_CALLBACK(a_paste) },
    { "PasteInto", GTK_STOCK_PASTE, N_("Paste Into _Folder"), NULL, NULL, G_CALLBACK(a_paste_into) },
    { "Duplicate", NULL, N_("D_uplicate"), "<control><shift>D", N_("Copy the selected items next to the originals"), G_CALLBACK(a_duplicate) },
    { "CopyPath", NULL, N_("Copy _Path"), "<control><shift>C", NULL, G_CALLBACK(a_copy_path) },
    { "SelectAll", GTK_STOCK_SELECT_ALL, NULL, "<control>A", NULL, G_CALLBACK(a_select_all) },
    { "InvertSel", NULL, N_("_Invert Selection"), "<control><shift>A", NULL, G_CALLBACK(a_invert) },
    { "Filter", GTK_STOCK_FIND, N_("_Filter..."), "<control>I", N_("Filter the files by name"), G_CALLBACK(a_filter) },
    { "Find", NULL, N_("Fi_nd Files..."), "<control>F", N_("Search this folder and its subfolders"), G_CALLBACK(a_find) },

    { "ViewIconsBtn", NULL, N_("Icons"), "<control>1", NULL, G_CALLBACK(a_view_icons) },
    { "ViewListBtn", NULL, N_("List"), "<control>2", NULL, G_CALLBACK(a_view_list) },
    { "ZoomIn", GTK_STOCK_ZOOM_IN, N_("Zoom _In"), "<control>equal", NULL, G_CALLBACK(a_zoom_in) },
    { "ZoomOut", GTK_STOCK_ZOOM_OUT, N_("Zoom _Out"), "<control>minus", NULL, G_CALLBACK(a_zoom_out) },
    { "ZoomReset", GTK_STOCK_ZOOM_100, N_("_Reset Zoom"), "<control>0", NULL, G_CALLBACK(a_zoom_reset) },
    { "Reload", GTK_STOCK_REFRESH, N_("_Reload"), "F5", NULL, G_CALLBACK(a_reload) },

    { "Back", GTK_STOCK_GO_BACK, N_("_Back"), "<alt>Left", NULL, G_CALLBACK(a_back) },
    { "Forward", GTK_STOCK_GO_FORWARD, N_("_Forward"), "<alt>Right", NULL, G_CALLBACK(a_forward) },
    { "Up", GTK_STOCK_GO_UP, N_("_Up"), "<alt>Up", NULL, G_CALLBACK(a_up) },
    { "UpBackspace", NULL, NULL, "BackSpace", NULL, G_CALLBACK(a_up) },
    { "Home", GTK_STOCK_HOME, N_("_Home"), "<alt>Home", NULL, G_CALLBACK(a_home) },
    { "GoTrash", "user-trash", N_("_Trash"), NULL, NULL, G_CALLBACK(a_trash_go) },
    { "Location", NULL, N_("_Location..."), "<control>L", NULL, G_CALLBACK(a_location) },
    { "AddBookmark", GTK_STOCK_ADD, N_("Add to _Places"), "<control>D", NULL, G_CALLBACK(a_add_bookmark) },
    { "About", GTK_STOCK_ABOUT, NULL, NULL, NULL, G_CALLBACK(a_about) },
};

static const GtkToggleActionEntry kToggles[] = {
    { "SortDesc", NULL, N_("_Descending"), NULL, NULL, G_CALLBACK(a_sort_desc), FALSE },
    { "FoldersFirst", NULL, N_("_Folders First"), NULL, NULL, G_CALLBACK(a_folders_first), TRUE },
    { "ShowHidden", NULL, N_("Show _Hidden Files"), "<control>H", NULL, G_CALLBACK(a_hidden), FALSE },
    { "Thumbnails", NULL, N_("_Thumbnails"), NULL, N_("Show or hide thumbnails (hidden, they use no memory)"), G_CALLBACK(a_thumbs), TRUE },
    { "Split", GTK_STOCK_DND_MULTIPLE, N_("S_plit View"), "F3", N_("Show two folders side by side"), G_CALLBACK(a_split), FALSE },
    { "PlacesPanel", NULL, N_("_Places Panel"), "F9", NULL, G_CALLBACK(a_places_toggle), TRUE },
    { "HoverHighlight", NULL, N_("Highlight Item Under _Pointer"), NULL, NULL, G_CALLBACK(a_hover), TRUE },
    { "PerFolder", NULL, N_("_Save View Settings per Folder"), NULL, N_("Each folder remembers its own view mode, zoom, sorting, columns and thumbnails in a hidden .kf.conf inside it; folders without one use the global settings"), G_CALLBACK(a_per_folder), FALSE },
    { "DropMenu", NULL, N_("_Ask What to Do on Drop"), NULL, N_("After a drag and drop, ask whether to move, copy or link instead of acting at once (hold Ctrl/Shift to skip the menu)"), G_CALLBACK(a_drop_menu), TRUE },
};

static const GtkRadioActionEntry kViewRadio[] = {
    { "ViewIcons", NULL, N_("_Icons"), NULL, NULL, KF_VIEW_ICONS },
    { "ViewList", NULL, N_("_List"), NULL, NULL, KF_VIEW_LIST },
};

static const GtkRadioActionEntry kSortRadio[] = {
    { "SortName", NULL, N_("By _Name"), NULL, NULL, KF_SORT_NAME },
    { "SortSize", NULL, N_("By _Size"), NULL, NULL, KF_SORT_SIZE },
    { "SortMtime", NULL, N_("By _Modified"), NULL, NULL, KF_SORT_MTIME },
    { "SortType", NULL, N_("By _Type"), NULL, NULL, KF_SORT_TYPE },
    { "SortExt", NULL, N_("By _Extension"), NULL, NULL, KF_SORT_EXT },
    { "SortCreated", NULL, N_("By _Created"), NULL, NULL, KF_SORT_CREATED },
    { "SortAccessed", NULL, N_("By _Accessed"), NULL, NULL, KF_SORT_ACCESSED },
    { "SortOwner", NULL, N_("By _Owner"), NULL, NULL, KF_SORT_OWNER },
};

static const char *kUI =
"<ui>"
" <menubar name='MenuBar'>"
"  <menu action='FileMenu'>"
"   <menuitem action='NewWindow'/><menuitem action='NewTab'/><menuitem action='NewFolder'/><menuitem action='NewFile'/><separator/>"
"   <menuitem action='Open'/><menuitem action='OpenTerminal'/><separator/>"
"   <menuitem action='Rename'/><menuitem action='Trash'/><menuitem action='Delete'/><separator/>"
"   <menuitem action='Restore'/><menuitem action='EmptyTrash'/><separator/>"
"   <menuitem action='Properties'/><separator/>"
"   <menuitem action='DetachTab'/><menuitem action='CloseTab'/><menuitem action='Quit'/>"
"  </menu>"
"  <menu action='EditMenu'>"
"   <menuitem action='Undo'/><separator/>"
"   <menuitem action='Cut'/><menuitem action='Copy'/><menuitem action='Paste'/><menuitem action='Duplicate'/><menuitem action='CopyPath'/><separator/>"
"   <menuitem action='SelectAll'/><menuitem action='InvertSel'/><menuitem action='Filter'/><menuitem action='Find'/>"
"  </menu>"
"  <menu action='ViewMenu'>"
"   <menuitem action='ViewIcons'/><menuitem action='ViewList'/><separator/>"
"   <menu action='SortMenu'>"
"    <menuitem action='SortName'/><menuitem action='SortSize'/><menuitem action='SortMtime'/>"
"    <menuitem action='SortType'/><menuitem action='SortExt'/><menuitem action='SortCreated'/>"
"    <menuitem action='SortAccessed'/><menuitem action='SortOwner'/><separator/>"
"    <menuitem action='SortDesc'/><menuitem action='FoldersFirst'/>"
"   </menu>"
"   <menuitem action='ShowHidden'/><menuitem action='Thumbnails'/><menuitem action='PerFolder'/><menuitem action='HoverHighlight'/><menuitem action='DropMenu'/><separator/>"
"   <menuitem action='Split'/><menuitem action='PlacesPanel'/><separator/>"
"   <menuitem action='ZoomIn'/><menuitem action='ZoomOut'/><menuitem action='ZoomReset'/><separator/>"
"   <menuitem action='Reload'/>"
"  </menu>"
"  <menu action='GoMenu'>"
"   <menuitem action='Back'/><menuitem action='Forward'/><menuitem action='Up'/><menuitem action='Home'/>"
"   <menuitem action='GoTrash'/><separator/><menuitem action='Location'/><menuitem action='AddBookmark'/><separator/>"
"   <menuitem action='NextTab'/><menuitem action='PrevTab'/>"
"  </menu>"
"  <menu action='HelpMenu'><menuitem action='About'/></menu>"
" </menubar>"
" <toolbar name='ToolBar'>"
"  <toolitem action='Back'/><toolitem action='Forward'/><toolitem action='Up'/><toolitem action='Reload'/>"
"  <separator/><toolitem action='NewFolder'/><separator/>"
"  <toolitem action='Split'/>"
" </toolbar>"
" <popup name='SortPopup'>"
"  <menuitem action='SortName'/><menuitem action='SortSize'/><menuitem action='SortMtime'/>"
"  <menuitem action='SortType'/><menuitem action='SortExt'/><menuitem action='SortCreated'/>"
"  <menuitem action='SortAccessed'/><menuitem action='SortOwner'/><separator/>"
"  <menuitem action='SortDesc'/><menuitem action='FoldersFirst'/>"
" </popup>"
"</ui>";

static gchar *translate_label(const gchar *s, gpointer data)
{
    (void)data;
    return (gchar *)gettext(s);
}

static void translate_entries(GtkActionGroup *g)
{
    gtk_action_group_set_translate_func(g, translate_label, NULL, NULL);
}

static void create_actions(KfApp *app)
{
    app->actions = gtk_action_group_new("kifiles");
    translate_entries(app->actions);
    gtk_action_group_add_actions(app->actions, kEntries, G_N_ELEMENTS(kEntries), app);
    gtk_action_group_add_toggle_actions(app->actions, kToggles, G_N_ELEMENTS(kToggles), app);
    gtk_action_group_add_radio_actions(app->actions, kViewRadio, G_N_ELEMENTS(kViewRadio), app->cfg.view,
                                       G_CALLBACK(a_view_changed), app);
    gtk_action_group_add_radio_actions(app->actions, kSortRadio, G_N_ELEMENTS(kSortRadio), app->cfg.sort,
                                       G_CALLBACK(a_sort_changed), app);
}

static void build_ui(KfApp *app, GtkWidget *vbox, GtkWidget *body)
{
    create_actions(app);
    app->ui = gtk_ui_manager_new();
    gtk_ui_manager_insert_action_group(app->ui, app->actions, 0);
    GError *err = NULL;
    if (!gtk_ui_manager_add_ui_from_string(app->ui, kUI, -1, &err)) {
        g_printerr("kifiles: UI: %s\n", err->message);
        g_clear_error(&err);
    }
    gtk_window_add_accel_group(GTK_WINDOW(app->win), gtk_ui_manager_get_accel_group(app->ui));
    gtk_box_pack_start(GTK_BOX(vbox), gtk_ui_manager_get_widget(app->ui, "/MenuBar"), FALSE, FALSE, 0);

    /* View > List Columns / Icon Details, built from the detail registry. */
    GtkWidget *view_item = gtk_ui_manager_get_widget(app->ui, "/MenuBar/ViewMenu");
    GtkWidget *view_menu = view_item ? gtk_menu_item_get_submenu(GTK_MENU_ITEM(view_item)) : NULL;
    if (view_menu) {
        gtk_menu_shell_append(GTK_MENU_SHELL(view_menu), gtk_separator_menu_item_new());
        GtkWidget *cols = gtk_menu_item_new_with_mnemonic(_("List _Columns"));
        gtk_menu_item_set_submenu(GTK_MENU_ITEM(cols), build_detail_menu(app, FALSE, 1));
        gtk_menu_shell_append(GTK_MENU_SHELL(view_menu), cols);
        GtkWidget *icons = gtk_menu_item_new_with_mnemonic(_("Icon _Details"));
        gtk_menu_item_set_submenu(GTK_MENU_ITEM(icons), build_detail_menu(app, TRUE, 1));
        gtk_menu_shell_append(GTK_MENU_SHELL(view_menu), icons);
        gtk_widget_show_all(view_menu);
    }

    /* The extra accelerators nothing displays: Ctrl+1/2 for the view buttons,
     * Backspace for "up". Registered on the same group. */
    GtkAccelGroup *ag = gtk_ui_manager_get_accel_group(app->ui);
    static const char *hidden[] = { "ViewIconsBtn", "ViewListBtn", "UpBackspace" };
    for (guint i = 0; i < G_N_ELEMENTS(hidden); i++) {
        gtk_action_set_accel_group(act(app, hidden[i]), ag);
        gtk_action_connect_accelerator(act(app, hidden[i]));
    }

    GtkWidget *tb = gtk_ui_manager_get_widget(app->ui, "/ToolBar");
    gtk_toolbar_set_style(GTK_TOOLBAR(tb), GTK_TOOLBAR_BOTH_HORIZ);   /* only "important" items keep a label */
    gtk_toolbar_set_icon_size(GTK_TOOLBAR(tb), GTK_ICON_SIZE_SMALL_TOOLBAR);

    /* View mode buttons, then the Sort and Columns dropdowns, next to the
     * stock ones. The UI toolbar's own separator (after Reload) is the one
     * before the view buttons; one more goes between them and the
     * dropdowns. Inserting at 5 pushes New Folder / Split View after. */
    GtkToolItem *vi = gtk_radio_tool_button_new(NULL);
    GtkIconTheme *th = gtk_icon_theme_get_default();
    /* A theme without these icons gets a text button instead of a broken image. */
    if (gtk_icon_theme_has_icon(th, "view-list-icons"))
        gtk_tool_button_set_icon_name(GTK_TOOL_BUTTON(vi), "view-list-icons");
    else {
        gtk_tool_button_set_label(GTK_TOOL_BUTTON(vi), _("Icons"));
        gtk_tool_item_set_is_important(vi, TRUE);
    }
    gtk_widget_set_tooltip_text(GTK_WIDGET(vi), _("Icons (Ctrl+1)"));
    GSList *grp = gtk_radio_tool_button_get_group(GTK_RADIO_TOOL_BUTTON(vi));
    GtkToolItem *vl = gtk_radio_tool_button_new(grp);
    if (gtk_icon_theme_has_icon(th, "view-list-details"))
        gtk_tool_button_set_icon_name(GTK_TOOL_BUTTON(vl), "view-list-details");
    else {
        gtk_tool_button_set_label(GTK_TOOL_BUTTON(vl), _("List"));
        gtk_tool_item_set_is_important(vl, TRUE);
    }
    gtk_widget_set_tooltip_text(GTK_WIDGET(vl), _("List (Ctrl+2)"));
    gtk_toolbar_insert(GTK_TOOLBAR(tb), vi, 5);
    gtk_toolbar_insert(GTK_TOOLBAR(tb), vl, 6);
    app->view_toggle_icons = GTK_WIDGET(vi);
    app->view_toggle_list = GTK_WIDGET(vl);
    GtkToolItem *sep2 = gtk_separator_tool_item_new();
    gtk_toolbar_insert(GTK_TOOLBAR(tb), sep2, 7);
    GtkToolItem *sortb = gtk_menu_tool_button_new(NULL, _("Sort"));
    if (gtk_icon_theme_has_icon(th, "view-sort-ascending"))
        gtk_tool_button_set_icon_name(GTK_TOOL_BUTTON(sortb), "view-sort-ascending");
    else
        gtk_tool_item_set_is_important(sortb, TRUE);
    gtk_widget_set_tooltip_text(GTK_WIDGET(sortb), _("Sort by..."));
    gtk_menu_tool_button_set_menu(GTK_MENU_TOOL_BUTTON(sortb),
                                  gtk_ui_manager_get_widget(app->ui, "/SortPopup"));
    menu_button_glue(sortb);
    gtk_toolbar_insert(GTK_TOOLBAR(tb), sortb, 8);
    GtkToolItem *colb = gtk_menu_tool_button_new(NULL, _("Columns"));
    const char *colicon = gtk_icon_theme_has_icon(th, "view-column") ? "view-column"
                        : gtk_icon_theme_has_icon(th, "view-list-details") ? "view-list-details" : NULL;
    if (colicon)
        gtk_tool_button_set_icon_name(GTK_TOOL_BUTTON(colb), colicon);
    else
        gtk_tool_item_set_is_important(colb, TRUE);
    gtk_widget_set_tooltip_text(GTK_WIDGET(colb), _("Columns / details shown..."));
    gtk_menu_tool_button_set_menu(GTK_MENU_TOOL_BUTTON(colb), build_columns_menu(app));
    app->columns_button = GTK_WIDGET(colb);
    menu_button_glue(colb);
    gtk_toolbar_insert(GTK_TOOLBAR(tb), colb, 9);
    /* Bound to the menu's Thumbnails action, so both stay in step. */
    GtkToolItem *thb = gtk_toggle_tool_button_new();
    gtk_activatable_set_use_action_appearance(GTK_ACTIVATABLE(thb), FALSE);   /* keep its own icon */
    gtk_activatable_set_related_action(GTK_ACTIVATABLE(thb), act(app, "Thumbnails"));
    gtk_tool_button_set_label(GTK_TOOL_BUTTON(thb), _("Thumbnails"));
    const char *thicon = gtk_icon_theme_has_icon(th, "view-preview") ? "view-preview"
                       : gtk_icon_theme_has_icon(th, "image-x-generic") ? "image-x-generic" : NULL;
    if (thicon)
        gtk_tool_button_set_icon_name(GTK_TOOL_BUTTON(thb), thicon);
    else
        gtk_tool_item_set_is_important(thb, TRUE);
    gtk_widget_set_tooltip_text(GTK_WIDGET(thb), _("Show or hide thumbnails"));
    gtk_toolbar_insert(GTK_TOOLBAR(tb), thb, 10);
    gtk_box_pack_start(GTK_BOX(body), tb, FALSE, FALSE, 0);
}

static void on_toolbar_view(GtkToggleToolButton *b, gpointer d)
{
    KfApp *app = d;
    if (!gtk_toggle_tool_button_get_active(b) || app->updating_ui)
        return;
    int v = GTK_WIDGET(b) == app->view_toggle_list ? KF_VIEW_LIST : KF_VIEW_ICONS;
    gtk_radio_action_set_current_value(GTK_RADIO_ACTION(act(app, "ViewIcons")), v);
}

static void on_view_action_changed(GtkRadioAction *a, GtkRadioAction *cur, gpointer d)
{
    (void)a;
    KfApp *app = d;
    int v = gtk_radio_action_get_current_value(cur);
    app->updating_ui = TRUE;
    gtk_toggle_tool_button_set_active(GTK_TOGGLE_TOOL_BUTTON(v == KF_VIEW_LIST ? app->view_toggle_list : app->view_toggle_icons), TRUE);
    app->updating_ui = FALSE;
}

static GFile *file_from_arg(const char *arg)
{
    if (strstr(arg, "://"))
        return g_file_new_for_uri(arg);
    char *cwd = g_get_current_dir();
    GFile *f = g_file_new_for_commandline_arg_and_cwd(arg, cwd);
    g_free(cwd);
    return f;
}

/* ---- --context-menu / --trash / --desktop-menu: ephemeral, no session -----------------------
 * Another program (xisdesk) hands us a selection and a point; we show
 * the same item menu the window would, run what was picked, and stay
 * alive invisibly while a job runs, a dialog is open, or we own the
 * clipboard -- then exit. No handover, no socket, no config or
 * session saved: this process must never become the session window.
 * Exit 2 means "never opened" (bad use, no display), so the caller
 * can fall back to its own menu; 0 is every other ending. */

static gboolean ctx_menu_done;

static void ctx_menu_position(GtkMenu *menu, gint *x, gint *y, gboolean *push_in, gpointer data)
{
    (void)menu;
    int *pt = data;
    *x = pt[0];
    *y = pt[1];
    *push_in = TRUE;    /* clamp inside the screen, like a pointer popup */
}

static void ctx_selection_done(GtkMenuShell *shell, gpointer data)
{
    (void)data;
    ctx_menu_done = TRUE;
    gtk_widget_destroy(GTK_WIDGET(shell));
}

static gboolean ctx_still_busy(KfApp *app)
{
    if (!ctx_menu_done || app->jobs || app->clip_owned)
        return TRUE;
    /* A dialog (rename, properties, conflict, chooser, job progress)
     * is a visible top-level besides our hidden window. */
    GList *tops = gtk_window_list_toplevels();
    gboolean busy = FALSE;
    for (GList *l = tops; l && !busy; l = l->next)
        if (l->data != app->win && gtk_widget_get_visible(l->data))
            busy = TRUE;
    g_list_free(tops);
    return busy;
}

static gboolean ctx_poll(gpointer data)
{
    if (!ctx_still_busy(data)) {
        gtk_main_quit();
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

/* ---- --desktop-menu: the empty-desktop right-click menu ------------------
 * xisback's default right-click action runs `kifiles --desktop-menu`
 * (click point and output arrive as XISBACK_CLICK_X/Y and
 * XISBACK_OUTPUT). The menu is generic -- next wallpaper, configure
 * desktop/panels -- plus, when the clicked output actually shows
 * desktop icons, the folder items for the folder xisdesk shows
 * there. Which folder that is comes from a plain parse of
 * xisdesk.conf (a few key=value lines; reading it costs nothing next
 * to starting GTK), mirroring xisdesk's own resolution: a section's
 * enabled= wins either way, then outputs = primary|all|list, folder
 * from the section, else the global desktop_dir, else
 * XDG_DESKTOP_DIR, else ~/Desktop. An output without icons (or a
 * folder that does not exist) gets the generic menu only. */

typedef struct {
    char id[XIS_OUTPUT_STR_LEN];
    int has_enabled;
    int enabled;
    char *dir;                  /* desktop_dir, expanded, or NULL */
} DeskSection;

static char *desk_expand_home(const char *val)
{
    const char *home = g_get_home_dir();
    if (home && val[0] == '~' && (val[1] == '/' || val[1] == '\0'))
        return g_strconcat(home, val + 1, NULL);
    return g_strdup(val);
}

static char *desk_user_dirs_folder(void)
{
    char *path = g_build_filename(g_get_user_config_dir(), "user-dirs.dirs", NULL);
    char *contents = NULL;
    char *out = NULL;
    if (g_file_get_contents(path, &contents, NULL, NULL)) {
        char **lines = g_strsplit(contents, "\n", -1);
        for (char **l = lines; *l && !out; l++) {
            char *eq = strchr(*l, '=');
            if (!eq)
                continue;
            *eq = '\0';
            if (strcmp(g_strstrip(*l), "XDG_DESKTOP_DIR") != 0)
                continue;
            char *val = g_strstrip(eq + 1);
            size_t len = strlen(val);
            if (len >= 2 && val[0] == '"' && val[len - 1] == '"') {
                val[len - 1] = '\0';
                val++;
            }
            const char *home = g_get_home_dir();
            if (home && strncmp(val, "$HOME", 5) == 0 &&
                (val[5] == '/' || val[5] == '\0'))
                out = g_strconcat(home, val + 5, NULL);
            else if (val[0] == '/')
                out = g_strdup(val);
        }
        g_strfreev(lines);
        g_free(contents);
    }
    g_free(path);
    return out;
}

/* The desktop folder for the click at (x, y), or NULL for the
 * generic menu. */
static GFile *desktop_folder_for_click(int x, int y)
{
    enum { MODE_PRIMARY, MODE_ALL, MODE_LIST } mode = MODE_PRIMARY;
    GPtrArray *list = g_ptr_array_new_with_free_func(g_free);
    GArray *sections = g_array_new(FALSE, FALSE, sizeof(DeskSection));
    char *global_dir = NULL;

    char *conf = g_build_filename(g_get_user_config_dir(), "xisdesk.conf", NULL);
    char *contents = NULL;
    if (g_file_get_contents(conf, &contents, NULL, NULL)) {
        DeskSection *section = NULL;
        int unknown_section = 0;
        char **lines = g_strsplit(contents, "\n", -1);
        for (char **l = lines; *l; l++) {
            char *hash = strchr(*l, '#');
            if (hash)
                *hash = '\0';
            char *line = g_strstrip(*l);
            if (!*line)
                continue;
            if (line[0] == '[') {
                section = NULL;
                unknown_section = 1;
                size_t len = strlen(line);
                if (len > 9 && line[len - 1] == ']' &&
                    strncmp(line, "[output:", 8) == 0) {
                    line[len - 1] = '\0';
                    char *id = g_strstrip(line + 8);
                    if (*id) {
                        DeskSection s;
                        memset(&s, 0, sizeof(s));
                        g_strlcpy(s.id, id, sizeof(s.id));
                        g_array_append_val(sections, s);
                        section = &g_array_index(sections, DeskSection,
                                                 sections->len - 1);
                        unknown_section = 0;
                    }
                }
                continue;
            }
            if (unknown_section)
                continue;
            char *eq = strchr(line, '=');
            if (!eq)
                continue;
            *eq = '\0';
            char *key = g_strstrip(line);
            char *val = g_strstrip(eq + 1);
            if (section) {
                if (strcmp(key, "enabled") == 0) {
                    section->has_enabled = 1;
                    section->enabled = atoi(val) != 0 ||
                        g_ascii_strcasecmp(val, "true") == 0 ||
                        g_ascii_strcasecmp(val, "yes") == 0 ||
                        g_ascii_strcasecmp(val, "on") == 0;
                } else if (strcmp(key, "desktop_dir") == 0) {
                    g_free(section->dir);
                    section->dir = desk_expand_home(val);
                }
            } else if (strcmp(key, "outputs") == 0) {
                g_ptr_array_set_size(list, 0);
                if (!*val || g_ascii_strcasecmp(val, "primary") == 0)
                    mode = MODE_PRIMARY;
                else if (g_ascii_strcasecmp(val, "all") == 0)
                    mode = MODE_ALL;
                else {
                    mode = MODE_LIST;
                    char **toks = g_strsplit(val, ",", -1);
                    for (char **t = toks; *t; t++) {
                        char *tok = g_strstrip(*t);
                        if (*tok)
                            g_ptr_array_add(list, g_strdup(tok));
                    }
                    g_strfreev(toks);
                    if (list->len == 0)
                        mode = MODE_PRIMARY;
                }
            } else if (strcmp(key, "desktop_dir") == 0) {
                g_free(global_dir);
                global_dir = desk_expand_home(val);
            }
        }
        g_strfreev(lines);
        g_free(contents);
    }
    g_free(conf);

    /* The clicked output: XISBACK_OUTPUT names the layer xisback
     * took the click on (an "edid:..." id or a connector name, the
     * same identities xisdesk.conf uses); resolve it against the
     * live outputs so a section/list entry in either form matches.
     * Without it (run by hand) only the point is known. */
    const char *clicked = getenv("XISBACK_OUTPUT");
    XisOutput outs[XIS_MAX_OUTPUTS];
    int n_outs = xis_list_outputs(GDK_DISPLAY_XDISPLAY(gdk_display_get_default()),
                                  outs, XIS_MAX_OUTPUTS, 1);
    const XisOutput *real = NULL;
    if (clicked && *clicked && strcmp(clicked, "*") != 0)
        for (int i = 0; i < n_outs && !real; i++)
            if (xis_output_matches(&outs[i], clicked))
                real = &outs[i];

    DeskSection *section = NULL;
    for (guint i = 0; i < sections->len && !section; i++) {
        DeskSection *s = &g_array_index(sections, DeskSection, i);
        if ((real && xis_output_matches(real, s->id)) ||
            (clicked && strcmp(clicked, s->id) == 0))
            section = s;
    }

    int enabled;
    if (section && section->has_enabled) {
        enabled = section->enabled;
    } else if (mode == MODE_ALL) {
        enabled = 1;
    } else if (mode == MODE_LIST) {
        enabled = 0;
        for (guint i = 0; i < list->len && !enabled; i++) {
            const char *id = g_ptr_array_index(list, i);
            enabled = (real && xis_output_matches(real, id)) ||
                      (clicked && strcmp(clicked, id) == 0);
        }
    } else {
        /* Primary only (also the no-config default): the click
         * point inside the primary monitor's geometry. */
        GdkScreen *screen = gdk_screen_get_default();
        GdkRectangle geo;
        gdk_screen_get_monitor_geometry(screen,
                                        gdk_screen_get_primary_monitor(screen),
                                        &geo);
        enabled = x >= geo.x && x < geo.x + geo.width &&
                  y >= geo.y && y < geo.y + geo.height;
    }

    GFile *folder = NULL;
    if (enabled) {
        char *dir = NULL;
        if (section && section->dir && *section->dir)
            dir = g_strdup(section->dir);
        else if (global_dir && *global_dir)
            dir = g_strdup(global_dir);
        else
            dir = desk_user_dirs_folder();
        if (!dir)
            dir = g_build_filename(g_get_home_dir(), "Desktop", NULL);
        if (g_file_test(dir, G_FILE_TEST_IS_DIR))
            folder = g_file_new_for_path(dir);
        g_free(dir);
    }

    for (guint i = 0; i < sections->len; i++)
        g_free(g_array_index(sections, DeskSection, i).dir);
    g_array_free(sections, TRUE);
    g_ptr_array_free(list, TRUE);
    g_free(global_dir);
    return folder;
}

static gboolean clipboard_has_files(KfApp *app)
{
    GtkClipboard *cb = gtk_widget_get_clipboard(app->win, GDK_SELECTION_CLIPBOARD);
    GdkAtom *targets = NULL;
    gint n = 0;
    gboolean has = FALSE;
    if (gtk_clipboard_wait_for_targets(cb, &targets, &n)) {
        GdkAtom gnome = gdk_atom_intern_static_string("x-special/gnome-copied-files");
        GdkAtom uris = gdk_atom_intern_static_string("text/uri-list");
        for (gint i = 0; i < n && !has; i++)
            has = targets[i] == gnome || targets[i] == uris;
        g_free(targets);
    }
    return has;
}

static void on_desktop_open_folder(GtkMenuItem *mi, gpointer d)
{
    (void)mi;
    KfApp *app = d;
    if (app->ctx_dir)
        open_folder_external(app->ctx_dir);
}

static void on_desktop_spawn(GtkMenuItem *mi, gpointer d)
{
    (void)d;
    char **argv = g_object_get_data(G_OBJECT(mi), "kf-desktop-argv");
    spawn_detached(NULL, argv);
}

/* "Configure Panels..." enters xispanel's edit mode (the desktop
 * menu's whole point is configuring the desktop in place). The
 * client call is synchronous so a missing/refusing daemon -- no
 * xispanel running, or no panel to edit -- falls back to kiconf's
 * panels tab instead of doing nothing. */
static void on_desktop_configure_panels(GtkMenuItem *mi, gpointer d)
{
    (void)mi;
    (void)d;
    char *argv[] = { "xispanel", "--edit-mode", NULL };
    gint status = 0;
    GError *err = NULL;
    if (g_spawn_sync(NULL, argv, NULL, G_SPAWN_SEARCH_PATH |
                     G_SPAWN_STDOUT_TO_DEV_NULL, NULL, NULL,
                     NULL, NULL, &status, &err) &&
        WIFEXITED(status) && WEXITSTATUS(status) == 0)
        return;
    g_clear_error(&err);
    char *fallback[] = { "kiconf", "--tab", "Paineis", NULL };
    spawn_detached(NULL, fallback);
}

static GtkWidget *desktop_spawn_item(const char *label, const char *prog,
                                     const char *arg1, const char *arg2)
{
    GtkWidget *mi = gtk_menu_item_new_with_mnemonic(label);
    char **argv = g_new0(char *, 4);
    argv[0] = g_strdup(prog);
    argv[1] = g_strdup(arg1);
    argv[2] = g_strdup(arg2);
    g_object_set_data_full(G_OBJECT(mi), "kf-desktop-argv", argv,
                           (GDestroyNotify)g_strfreev);
    g_signal_connect(mi, "activate", G_CALLBACK(on_desktop_spawn), NULL);
    return mi;
}

/* `dir` is the clicked output's desktop folder, or NULL when that
 * output shows no icons: then only the generic items. */
static GtkWidget *build_desktop_menu(KfApp *app, GFile *dir)
{
    GtkWidget *menu = gtk_menu_new();
    if (dir) {
        GtkWidget *open = gtk_menu_item_new_with_mnemonic(_("_Open Desktop Folder"));
        g_signal_connect(open, "activate", G_CALLBACK(on_desktop_open_folder), app);
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), open);
        add_action_item(app, menu, "NewFolder");
        if (clipboard_has_files(app))
            add_action_item(app, menu, "Paste");
        add_sep(menu);
    }
    /* xisback --next reacts to XISBACK_OUTPUT, inherited as-is. */
    gtk_menu_shell_append(GTK_MENU_SHELL(menu),
        desktop_spawn_item(_("_Next Wallpaper"), "xisback", "--next", NULL));
    add_sep(menu);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu),
        desktop_spawn_item(_("_Configure Desktop..."), "kiconf", "--tab", "Wallpaper"));
    GtkWidget *panels = gtk_menu_item_new_with_mnemonic(_("Configure _Panels..."));
    g_signal_connect(panels, "activate",
                     G_CALLBACK(on_desktop_configure_panels), NULL);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), panels);
    return menu;
}

enum ctx_mode { CTX_ITEMS, CTX_TRASH, CTX_DESKTOP };

static int run_context_mode(enum ctx_mode mode, int x, int y, GFile *dir, GList *sel)
{
    KfApp *app = g_new0(KfApp, 1);
    the_app = app;
    app->context_only = TRUE;
    app->ctx_sel = sel;
    app->ctx_dir = dir;
    kf_config_load(&app->cfg);      /* read-only here: never saved */
    kf_ops_init(app);

    /* Hidden parent for dialogs and clipboard owner, parked at the
     * click point so transient dialogs land near it. Realized, never
     * shown. */
    app->win = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_icon_name(GTK_WINDOW(app->win), "system-file-manager");
    gtk_window_set_role(GTK_WINDOW(app->win), "kifiles-context-menu");
    gtk_window_move(GTK_WINDOW(app->win), x, y);
    gtk_widget_realize(app->win);

    create_actions(app);
    /* Menu items show their accelerators; without an accel group
     * GTK complains for every item. The hidden window carries it. */
    GtkAccelGroup *ag = gtk_accel_group_new();
    gtk_window_add_accel_group(GTK_WINDOW(app->win), ag);
    GList *acts = gtk_action_group_list_actions(app->actions);
    for (GList *l = acts; l; l = l->next)
        gtk_action_set_accel_group(l->data, ag);
    g_list_free(acts);
    g_object_unref(ag);
    update_actions(app);

    ctx_menu_done = mode == CTX_TRASH;
    if (mode != CTX_TRASH) {
        /* The caller spawned us from its button press, so the
         * button may still be down and its window holds the
         * implicit grab; a menu popup then never grabs and never
         * shows. Wait for the release (bounded, in case the mask
         * lies) before popping up. */
        for (int i = 0; i < 60; i++) {
            GdkModifierType mask = 0;
            gdk_display_get_pointer(gdk_display_get_default(), NULL, NULL, NULL, &mask);
            if (!(mask & (GDK_BUTTON1_MASK | GDK_BUTTON2_MASK | GDK_BUTTON3_MASK)))
                break;
            g_usleep(50000);
        }
    }
    if (mode == CTX_TRASH) {
        /* Same trash as the menu item: no confirmation, jobview
         * progress through kf_ops like inside the window. */
        GList *files = app_selected(app);
        kf_ops_trash(app, files);
        kf_files_free(files);
    } else {
        GtkWidget *menu = mode == CTX_DESKTOP ? build_desktop_menu(app, dir)
                                              : build_item_menu(app, sel, FALSE);
        int pt[2] = { x, y };
        gtk_widget_show_all(menu);
        g_signal_connect(menu, "selection-done", G_CALLBACK(ctx_selection_done), NULL);
        gtk_menu_popup(GTK_MENU(menu), NULL, NULL, ctx_menu_position, pt, 3,
                       gtk_get_current_event_time());
    }
    g_timeout_add(200, ctx_poll, app);
    gtk_main();
    return 0;
}

/* ---- --thumbnail: generate thumbnails into the cache, then exit --------
 * xisdesk shows cached thumbnails but never generates them (the
 * decode of a full-size picture belongs in a process that dies and
 * gives the memory back, not in the resident desktop layer). It
 * hands us its cache misses in one batch; we run them through the
 * same kf_thumbs machinery the window uses -- ki-thumbnails.conf
 * switches, fail cache, size caps, EXIF orientation, .thumbnailer
 * timeouts all apply unchanged -- and exit when the queue drains.
 * No window, no session, no handover: a running kifiles is not
 * disturbed. Unsupported or switched-off types, already-cached or
 * previously-failed files and missing paths are all no-ops, so the
 * only failure is bad use (exit 2, like the other ephemeral modes). */

typedef struct {
    GMainLoop *loop;
    int remaining;
} ThumbBatch;

static void thumb_batch_done(GFile *file, GdkPixbuf *pb, gpointer data)
{
    (void)file;
    (void)pb;               /* the cache file is the result */
    ThumbBatch *b = data;
    if (--b->remaining == 0)
        g_main_loop_quit(b->loop);
}

static int run_thumbnail_mode(char **paths, int n_paths)
{
    kf_thumbs_init(NULL, NULL);
    GCancellable *cancel = g_cancellable_new();
    ThumbBatch batch = { NULL, 0 };
    for (int i = 0; i < n_paths; i++) {
        GFile *file = file_from_arg(paths[i]);
        GFileInfo *info = g_file_query_info(
            file, G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE ","
                  G_FILE_ATTRIBUTE_TIME_MODIFIED,
            G_FILE_QUERY_INFO_NONE, NULL, NULL);
        if (info) {
            const char *ctype = g_file_info_get_content_type(info);
            if (ctype && kf_thumbs_supported(ctype)) {
                gint64 mtime = (gint64)g_file_info_get_attribute_uint64(
                    info, G_FILE_ATTRIBUTE_TIME_MODIFIED);
                batch.remaining++;
                /* 128px: the "normal" cache xisdesk reads. */
                kf_thumbs_request(file, ctype, mtime, 128, cancel,
                                  thumb_batch_done, &batch);
            }
            g_object_unref(info);
        }
        g_object_unref(file);
    }
    if (batch.remaining > 0) {
        batch.loop = g_main_loop_new(NULL, FALSE);
        g_main_loop_run(batch.loop);
        g_main_loop_unref(batch.loop);
    }
    g_object_unref(cancel);
    return 0;
}

int main(int argc, char **argv)
{
    xis_i18n_init("kifiles");
    /* The ephemeral modes report "never opened" as exit 2 instead of
     * gtk_init() dying on its own when there is no display. */
    gboolean ephemeral = FALSE;
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "--context-menu") || !strcmp(argv[i], "--trash") ||
            !strcmp(argv[i], "--desktop-menu") || !strcmp(argv[i], "--thumbnail"))
            ephemeral = TRUE;
    if (ephemeral) {
        if (!gtk_init_check(&argc, &argv))
            return 2;
    } else {
        gtk_init(&argc, &argv);
    }
    setlocale(LC_NUMERIC, "C");     /* gtk_init() resets LC_ALL */

    if (ephemeral) {
        enum ctx_mode mode = CTX_ITEMS;
        long x = 0, y = 0;
        GFile *dir = NULL;
        GList *sel = NULL;
        int i = 1;
        if (!strcmp(argv[i], "--thumbnail")) {
            i++;
            if (i < argc && !strcmp(argv[i], "--"))
                i++;
            if (i >= argc)
                return 2;
            return run_thumbnail_mode(argv + i, argc - i);
        } else if (!strcmp(argv[i], "--trash")) {
            mode = CTX_TRASH;
            i++;
        } else if (!strcmp(argv[i], "--desktop-menu")) {
            mode = CTX_DESKTOP;
            i++;
            if (i < argc) {
                /* Explicit point; without one, xisback's click
                 * environment, else wherever the pointer is. */
                if (i + 1 >= argc)
                    return 2;
                char *end;
                x = strtol(argv[i], &end, 10);
                if (*end)
                    return 2;
                y = strtol(argv[i + 1], &end, 10);
                if (*end)
                    return 2;
                i += 2;
                if (i < argc)
                    return 2;
            } else {
                const char *ex = getenv("XISBACK_CLICK_X");
                const char *ey = getenv("XISBACK_CLICK_Y");
                if (ex && ey) {
                    x = strtol(ex, NULL, 10);
                    y = strtol(ey, NULL, 10);
                } else {
                    gint px = 0, py = 0;
                    gdk_display_get_pointer(gdk_display_get_default(),
                                            NULL, &px, &py, NULL);
                    x = px;
                    y = py;
                }
            }
            dir = desktop_folder_for_click((int)x, (int)y);
            return run_context_mode(mode, (int)x, (int)y, dir, NULL);
        } else {
            i++;                    /* --context-menu */
            if (i + 1 >= argc)
                return 2;
            char *end;
            x = strtol(argv[i], &end, 10);
            if (*end)
                return 2;
            y = strtol(argv[i + 1], &end, 10);
            if (*end)
                return 2;
            i += 2;
            if (i + 1 < argc && !strcmp(argv[i], "--desktop-dir")) {
                dir = file_from_arg(argv[i + 1]);
                i += 2;
            }
        }
        if (i < argc && !strcmp(argv[i], "--"))
            i++;
        for (; i < argc; i++)
            sel = g_list_append(sel, file_from_arg(argv[i]));
        if (!sel)
            return 2;
        if (!dir)
            dir = g_file_get_parent(sel->data);
        if (!dir)
            dir = g_file_new_for_path(g_get_home_dir());
        return run_context_mode(mode, (int)x, (int)y, dir, sel);
    }

    gboolean new_window = FALSE;
    GPtrArray *folders = g_ptr_array_new_with_free_func(g_object_unref);
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--")) {
            while (++i < argc)
                g_ptr_array_add(folders, file_from_arg(argv[i]));
        } else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            printf("kifiles %s - file manager\n\nUsage: kifiles [-n|--new-window] [FOLDER|URI...]\n"
                   "       kifiles --context-menu X Y [--desktop-dir FOLDER] [--] PATH...\n"
                   "       kifiles --trash [--] PATH...\n"
                   "       kifiles --thumbnail [--] PATH...\n"
                   "       kifiles --desktop-menu [X Y]\n\n"
                   "Folders open as tabs after the previous session's tabs, in the running\n"
                   "kifiles when there is one; --new-window always starts a window of its own.\n"
                   "--context-menu shows the file context menu for PATH... at root\n"
                   "coordinates X Y and runs the chosen action, without opening a\n"
                   "window; --trash moves PATH... to the trash; --thumbnail generates\n"
                   "the cached thumbnails for PATH... and exits; --desktop-menu shows\n"
                   "the empty-desktop menu (folder items when the clicked output,\n"
                   "from XISBACK_OUTPUT/XISBACK_CLICK_X/Y when X Y are omitted,\n"
                   "shows desktop icons). All exit 2 when they cannot start.\n",
                   KIFILES_VERSION);
            return 0;
        } else if (!strcmp(argv[i], "-v") || !strcmp(argv[i], "--version")) {
            printf("kifiles %s\n", KIFILES_VERSION);
            return 0;
        } else if (!strcmp(argv[i], "-n") || !strcmp(argv[i], "--new-window"))
            new_window = TRUE;
        else if (argv[i][0] != '-')
            g_ptr_array_add(folders, file_from_arg(argv[i]));
    }
    if (!new_window && handover_to_running(folders)) {
        g_ptr_array_free(folders, TRUE);
        return 0;
    }

    KfApp *app = g_new0(KfApp, 1);
    the_app = app;
    kf_config_load(&app->cfg);
    kf_thumbs_init(on_thumbs_conf_changed, app);
    kf_ops_init(app);

    app->win = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_icon_name(GTK_WINDOW(app->win), "system-file-manager");
    gtk_window_set_default_size(GTK_WINDOW(app->win), app->cfg.win_w, app->cfg.win_h);
    gtk_window_set_role(GTK_WINDOW(app->win), "kifiles");
    xis_winstate_restore(GTK_WINDOW(app->win), "kifiles", XIS_WINSTATE_ALL);
    xis_winstate_track(GTK_WINDOW(app->win), "kifiles", XIS_WINSTATE_ALL);
    GtkWidget *vbox = gtk_vbox_new(FALSE, 0);
    gtk_container_add(GTK_CONTAINER(app->win), vbox);
    /* Its own window: moving it between tab pages then moves just that one,
     * instead of every view window of every tab inside it. */
    app->body = gtk_event_box_new();
    GtkWidget *body = gtk_vbox_new(FALSE, 0);
    gtk_container_add(GTK_CONTAINER(app->body), body);
    build_ui(app, vbox, body);
    kf_tabs_setup(app);
    gtk_box_pack_start(GTK_BOX(vbox), app->notebook, TRUE, TRUE, 0);

    app->main_paned = gtk_hpaned_new();
    gtk_box_pack_start(GTK_BOX(body), app->main_paned, TRUE, TRUE, 0);
    app->places = kf_places_new(app);
    gtk_paned_pack1(GTK_PANED(app->main_paned), app->places, FALSE, FALSE);
    gtk_paned_set_position(GTK_PANED(app->main_paned), app->cfg.places_w);
    g_signal_connect(app->main_paned, "notify::position", G_CALLBACK(on_places_position), app);
    g_signal_connect(app->main_paned, "size-allocate", G_CALLBACK(on_main_allocate), app);
    app->panes_box = gtk_hbox_new(FALSE, 0);
    gtk_paned_pack2(GTK_PANED(app->main_paned), app->panes_box, TRUE, TRUE);

    /* status bar */
    GtkWidget *sb = gtk_hbox_new(FALSE, 8);
    gtk_container_set_border_width(GTK_CONTAINER(sb), 3);
    app->status_left = gtk_label_new("");
    gtk_misc_set_alignment(GTK_MISC(app->status_left), 0, 0.5);
    gtk_label_set_ellipsize(GTK_LABEL(app->status_left), PANGO_ELLIPSIZE_END);
    gtk_box_pack_start(GTK_BOX(sb), app->status_left, TRUE, TRUE, 4);
    app->status_free = gtk_label_new("");
    /* Everything in the status bar has to be able to shrink, or its natural
     * width becomes the window's minimum: the free-space text ellipsizes, and
     * the bar and zoom slider are small. */
    gtk_label_set_ellipsize(GTK_LABEL(app->status_free), PANGO_ELLIPSIZE_END);
    gtk_misc_set_alignment(GTK_MISC(app->status_free), 1, 0.5);
    gtk_box_pack_start(GTK_BOX(sb), app->status_free, FALSE, TRUE, 0);
    app->free_bar = gtk_progress_bar_new();
    gtk_widget_set_size_request(app->free_bar, 48, 10);
    gtk_widget_set_no_show_all(app->free_bar, TRUE);
    GtkWidget *bar_box = gtk_vbox_new(FALSE, 0);
    gtk_box_pack_start(GTK_BOX(bar_box), app->free_bar, TRUE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(sb), bar_box, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(sb), gtk_vseparator_new(), FALSE, FALSE, 2);
    gtk_box_pack_start(GTK_BOX(sb), gtk_image_new_from_stock(GTK_STOCK_ZOOM_OUT, GTK_ICON_SIZE_MENU), FALSE, FALSE, 0);
    app->zoom_scale = gtk_hscale_new_with_range(KF_ZOOM_MIN, KF_ZOOM_MAX, 8);
    gtk_scale_set_draw_value(GTK_SCALE(app->zoom_scale), FALSE);
    gtk_widget_set_size_request(app->zoom_scale, 90, -1);
    gtk_range_set_value(GTK_RANGE(app->zoom_scale), (cur_vs(app) ? cur_vs(app)->zoom : app->cfg.zoom));
    zoom_tooltip(app);
    g_signal_connect(app->zoom_scale, "value-changed", G_CALLBACK(on_zoom_scale), app);
    gtk_box_pack_start(GTK_BOX(sb), app->zoom_scale, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(sb), gtk_image_new_from_stock(GTK_STOCK_ZOOM_IN, GTK_ICON_SIZE_MENU), FALSE, FALSE, 0);
    gtk_box_pack_end(GTK_BOX(vbox), sb, FALSE, FALSE, 0);
    gtk_box_pack_end(GTK_BOX(vbox), gtk_hseparator_new(), FALSE, FALSE, 0);

    g_unix_signal_add(SIGTERM, on_term_signal, app);
    g_unix_signal_add(SIGHUP, on_term_signal, app);
    atexit(save_at_exit);
    g_signal_connect(app->win, "delete-event", G_CALLBACK(on_delete), app);
    g_signal_connect(app->win, "key-press-event", G_CALLBACK(on_key_press), app);
    g_signal_connect(act(app, "ViewIcons"), "changed", G_CALLBACK(on_view_action_changed), app);
    g_signal_connect(app->view_toggle_icons, "toggled", G_CALLBACK(on_toolbar_view), app);
    g_signal_connect(app->view_toggle_list, "toggled", G_CALLBACK(on_toolbar_view), app);

    app->updating_ui = TRUE;
    sync_toggle(app, "ShowHidden", app->cfg.show_hidden);
    sync_toggle(app, "Thumbnails", app->cfg.thumbnails);
    sync_toggle(app, "FoldersFirst", app->cfg.folders_first);
    sync_toggle(app, "PlacesPanel", app->cfg.show_places);
    sync_toggle(app, "HoverHighlight", app->cfg.hover);
    sync_toggle(app, "DropMenu", app->cfg.drop_menu);
    sync_toggle(app, "PerFolder", app->cfg.per_folder);
    sync_sort_actions(app);
    gtk_toggle_tool_button_set_active(GTK_TOGGLE_TOOL_BUTTON(app->cfg.view == KF_VIEW_LIST ? app->view_toggle_list : app->view_toggle_icons), TRUE);
    app->updating_ui = FALSE;

    owns_session = !new_window;
    gboolean restoring = owns_session && have_session(app);
    GFile *start = NULL;
    guint first_folder = 0;
    if (restoring) {
        GFile *dirs[2];
        double scroll[2];
        session_entry(app, 0, dirs, scroll);
        start = dirs[0];
        if (dirs[1])
            g_object_unref(dirs[1]);
    }
    if (!start && !restoring && folders->len) {
        start = g_object_ref(g_ptr_array_index(folders, 0));
        first_folder = 1;
    }
    if (!start)
        start = g_file_new_for_path(g_get_home_dir());
    kf_tabs_open(app, start, TRUE);
    g_object_unref(start);
    gtk_widget_show_all(app->win);
    gtk_widget_set_visible(app->places, app->cfg.show_places);
    if (owns_session && !service_start(app, folders)) {
        /* Another kifiles took the folders: leave the session to it. */
        state_saved = TRUE;   /* save_at_exit() must not record this window */
        g_ptr_array_free(folders, TRUE);
        return 0;
    }
    if (restoring) {
        session_restore(app);
    } else if (app->cfg.split) {
        app->updating_ui = TRUE;
        sync_toggle(app, "Split", TRUE);
        app->updating_ui = FALSE;
        set_split(app, TRUE);
    }
    /* The folders asked for join the end of the restored tabs. */
    for (guint i = first_folder; i < folders->len; i++)
        kf_tabs_open_end(app, g_ptr_array_index(folders, i));
    g_ptr_array_free(folders, TRUE);
    kf_pane_focus_view(app->active);
    update_actions(app);
    gtk_main();
    service_stop();
    return 0;
}
