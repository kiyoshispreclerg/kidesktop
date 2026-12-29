/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The window: the area where the plugin draws, the footer with its buttons,
 * and everything the user does, turned into messages for the plugin.
 *
 * The plugin draws into an X window of ours, a child of the area's own
 * window that GDK doesn't know about (like Kiplay's video window). It
 * selects no input, so clicks and the wheel go on to the area. */
#include <fcntl.h>
#include <gdk/gdkkeysyms.h>
#include <gdk/gdkx.h>
#include <gtk/gtk.h>
#include <math.h>
#include <string.h>
#include <unistd.h>

#include "../shared/xis_density_source.h"
#include "../shared/xis_i18n.h"
#include "../shared/xis_winstate.h"
#include "kv.h"

#define ZOOM_STEP 1.25
#define SCROLL_STEP 80.0
#define OPEN_TIMEOUT_SECONDS 10
#define HELD_MAX 4
#define CURSOR_HIDE_SECONDS 2
#define BG_FULLSCREEN "#000000"

static struct {
    GtkWidget *win, *area, *footer, *zoom_lbl, *pos_lbl;
    KvConfig cfg;
    GtkToolItem *prev, *next, *edit_btn, *trash_btn;
    GtkToolItem *fit_btn, *actual_btn, *zoom_out_btn, *zoom_in_btn;
    KvFolder *folder;
    KvProc *proc;
    Window xwin;
    int aw, ah;
    long seq;
    long next_id, cur_id;
    guint open_timeout;
    char *message; /* shown in the area instead of a document */
    char *format;
    double zoom;
    gboolean scroll_x, scroll_y, fit;
    gboolean fullscreen, dragging, started;
    double lx, ly;
    GFile *pending; /* what to open once realized */

    /* the documents the plugin holds: the one shown and its neighbours,
     * by full path (a dropped list can hold same-named files) */
    struct {
        char *path;
        long id;
    } held[HELD_MAX];

    /* slideshow */
    gboolean slideshow, slide_paused, slide_entered_fullscreen;
    gboolean cur_anim, anim_looped, slide_waiting;
    guint slide_timer, cursor_timer;
    gboolean cursor_hidden;
    GtkToolItem *slide_btn;
} kv;

static void held_clear(void);
static void slide_arm(void);

/* ---- sending ---- */

static void to_plugin(GString *m)
{
    if (kv.proc)
        kv_proc_send(kv.proc, m, -1);
    else
        g_string_free(m, TRUE);
}

static void send_surface(void)
{
    if (!kv.proc || !kv.xwin || kv.aw < 1 || kv.ah < 1)
        return;
    GString *m = kvp_out("surface");
    kvp_out_i(m, "xid", (long)kv.xwin);
    kvp_out_i(m, "w", kv.aw);
    kvp_out_i(m, "h", kv.ah);
    long num, den;
    xis_density_source_ratio(&num, &den);
    char *dens = g_strdup_printf("%ld/%ld", num, den);
    kvp_out_s(m, "density", dens);
    g_free(dens);
    kvp_out_i(m, "seq", ++kv.seq);
    to_plugin(m);
}

static void send_style(void)
{
    GString *m = kvp_out("style");
    kvp_out_s(m, "bg", kv.fullscreen ? BG_FULLSCREEN : kv.cfg.background);
    kvp_out_i(m, "checker", kv.cfg.checkerboard);
    to_plugin(m);
}

static void send_zoom(const char *mode, double factor, double x, double y)
{
    GString *m = kvp_out("zoom");
    kvp_out_s(m, "mode", mode);
    if (factor > 0)
        kvp_out_d(m, "factor", factor);
    if (x >= 0) {
        kvp_out_d(m, "x", x);
        kvp_out_d(m, "y", y);
    }
    to_plugin(m);
}

static void zoom_centered(double factor)
{
    send_zoom("by", factor, kv.aw / 2.0, kv.ah / 2.0);
}

static void send_pan(double dx, double dy)
{
    GString *m = kvp_out("pan");
    kvp_out_d(m, "dx", dx);
    kvp_out_d(m, "dy", dy);
    to_plugin(m);
}

static void send_rotate(int by)
{
    GString *m = kvp_out("rotate");
    kvp_out_i(m, "by", by);
    to_plugin(m);
}

/* ---- state shown ---- */

/* Accessible name/description for a screen reader, the xisserve_a11y
 * shape: for widgets whose visible text alone doesn't say what they
 * are (icon-only footer buttons, the image area, a bare "100%").
 * Either may be NULL. The tooltip already becomes the description
 * through gail, so buttons mostly need the name: the stock one is
 * generic ("Back", "Play", "Delete") where the action is not. */
static void kv_a11y(GtkWidget *w, const char *name, const char *desc)
{
    AtkObject *acc = gtk_widget_get_accessible(w);
    if (name)
        atk_object_set_name(acc, name);
    if (desc)
        atk_object_set_description(acc, desc);
}

static void sync_slide_button(void);

/* The image area as a screen reader meets it: the file's name, and a
 * description with what the footer shows (format and size from the
 * plugin, position, zoom). A message in the area is the description,
 * so an empty or failed view says why. */
static void update_area_a11y(const char *name, int pos, int n)
{
    if (!kv.area)
        return;
    GString *d = g_string_new(NULL);
    if (kv.message) {
        g_string_append(d, kv.message);
    } else {
        if (kv.format && *kv.format)
            g_string_append(d, kv.format);
        if (n > 0 && pos >= 0) {
            if (d->len)
                g_string_append(d, ", ");
            g_string_append_printf(d, _("%d of %d"), pos + 1, n);
        }
        if (kv.cur_id) {
            if (d->len)
                g_string_append(d, ", ");
            g_string_append_printf(d, _("%d%% zoom"), (int)round(kv.zoom * 100));
        }
    }
    kv_a11y(kv.area, name ? name : _("No image"), d->len ? d->str : NULL);
    g_string_free(d, TRUE);
}

static void update_labels(void)
{
    char *t;
    if (kv.cur_id && !kv.message) {
        t = g_strdup_printf("%d%%", (int)round(kv.zoom * 100));
        gtk_label_set_text(GTK_LABEL(kv.zoom_lbl), t);
        g_free(t);
    } else {
        gtk_label_set_text(GTK_LABEL(kv.zoom_lbl), "");
    }
    int n = kv.folder ? kv_folder_count(kv.folder) : 0, pos = kv.folder ? kv_folder_pos(kv.folder) : -1;
    if (n > 0 && pos >= 0) {
        /* TRANSLATORS: position in the folder, e.g. "3 of 12" */
        t = g_strdup_printf(_("%d of %d"), pos + 1, n);
        gtk_label_set_text(GTK_LABEL(kv.pos_lbl), t);
        g_free(t);
    } else {
        gtk_label_set_text(GTK_LABEL(kv.pos_lbl), "");
    }
    gtk_widget_set_sensitive(GTK_WIDGET(kv.prev), n > 1);
    gtk_widget_set_sensitive(GTK_WIDGET(kv.next), n > 1);
    /* the zoom buttons act on the shown document; with none they
     * would only look alive. The slideshow needs a file to start. */
    gboolean shown = kv.cur_id && !kv.message;
    if (kv.fit_btn)
        gtk_widget_set_sensitive(GTK_WIDGET(kv.fit_btn), shown);
    if (kv.actual_btn)
        gtk_widget_set_sensitive(GTK_WIDGET(kv.actual_btn), shown);
    if (kv.zoom_out_btn)
        gtk_widget_set_sensitive(GTK_WIDGET(kv.zoom_out_btn), shown);
    if (kv.zoom_in_btn)
        gtk_widget_set_sensitive(GTK_WIDGET(kv.zoom_in_btn), shown);
    if (kv.slide_btn)
        gtk_widget_set_sensitive(GTK_WIDGET(kv.slide_btn), n >= 1 || kv.slideshow);

    const char *name = kv.folder ? kv_folder_current(kv.folder) : NULL;
    update_area_a11y(name, pos, n);
    if (kv.edit_btn)
        gtk_widget_set_sensitive(GTK_WIDGET(kv.edit_btn), name != NULL);
    if (kv.trash_btn)
        gtk_widget_set_sensitive(GTK_WIDGET(kv.trash_btn), name != NULL);
    t = name ? g_strdup_printf("%s — kiview", name) : g_strdup("kiview");
    gtk_window_set_title(GTK_WINDOW(kv.win), t);
    g_free(t);
}

static void set_message(const char *msg)
{
    g_free(kv.message);
    kv.message = g_strdup(msg);
    if (kv.xwin)
        xis_density_source_set_shown(msg == NULL);
    gtk_widget_queue_draw(kv.area);
    update_labels();
}

static void cancel_open_timeout(void)
{
    if (kv.open_timeout)
        g_source_remove(kv.open_timeout);
    kv.open_timeout = 0;
}

static void drop_proc(void)
{
    if (kv.proc)
        kv_proc_stop(kv.proc);
    kv.proc = NULL;
    held_clear();
    cancel_open_timeout();
}

/* ---- what the plugin holds ---- */

static long held_find(const char *path)
{
    for (int i = 0; i < HELD_MAX; i++)
        if (kv.held[i].path && !strcmp(kv.held[i].path, path))
            return kv.held[i].id;
    return 0;
}

static void held_add(const char *path, long id)
{
    for (int i = 0; i < HELD_MAX; i++) {
        if (!kv.held[i].path) {
            kv.held[i].path = g_strdup(path);
            kv.held[i].id = id;
            return;
        }
    }
}

static void held_clear(void)
{
    for (int i = 0; i < HELD_MAX; i++) {
        g_free(kv.held[i].path);
        kv.held[i].path = NULL;
        kv.held[i].id = 0;
    }
}

static gboolean wanted_path(const char *path, const char *const *want)
{
    for (int i = 0; want[i]; i++)
        if (!strcmp(path, want[i]))
            return TRUE;
    return FALSE;
}

/* The paths the plugin should hold: the shown one and its two neighbours. */
static void wanted_paths(const char *want[4])
{
    int n = kv_folder_count(kv.folder), pos = kv_folder_pos(kv.folder);
    want[0] = kv_folder_current_path(kv.folder);
    want[1] = want[2] = want[3] = NULL;
    if (!want[0] || pos < 0)
        return;
    if (n > 1)
        want[1] = kv_folder_path(kv.folder, pos + 1);
    if (n > 2)
        want[2] = kv_folder_path(kv.folder, pos - 1);
}

static void close_unwanted(const char *const *want)
{
    for (int i = 0; i < HELD_MAX; i++) {
        if (kv.held[i].path && !wanted_path(kv.held[i].path, want)) {
            GString *m = kvp_out("close");
            kvp_out_i(m, "id", kv.held[i].id);
            kv_proc_send(kv.proc, m, -1);
            g_free(kv.held[i].path);
            kv.held[i].path = NULL;
        }
    }
}

/* Has the neighbours decoded ahead, and lets go of the rest. */
static void sync_prefetch(void)
{
    if (!kv.proc || !kv.folder)
        return;
    const char *want[4];
    wanted_paths(want);
    if (!want[0])
        return;
    close_unwanted(want);
    for (int i = 1; want[i]; i++) {
        if (held_find(want[i]))
            continue;
        const char *path = want[i];
        char *name = g_path_get_basename(path);
        GFile *file = g_file_new_for_path(path);
        GFileInfo *info = g_file_query_info(file, "standard::content-type", G_FILE_QUERY_INFO_NONE, NULL, NULL);
        const char *mime = info ? g_file_info_get_content_type(info) : NULL;
        int fd = -1;
        /* only what this plugin shows */
        if (kv_plugins_for(mime, name) == kv_proc_manifest(kv.proc))
            fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            GString *m = kvp_out("prefetch");
            kvp_out_i(m, "id", ++kv.next_id);
            kvp_out_s(m, "name", name);
            kvp_out_s(m, "mime", mime ? mime : "");
            kv_proc_send(kv.proc, m, fd);
            close(fd);
            held_add(path, kv.next_id);
        }
        if (info)
            g_object_unref(info);
        g_object_unref(file);
        g_free(name);
    }
}

/* ---- slideshow ---- */

static void slideshow_stop(void);
static void step(int delta);

/* ---- plugin messages ---- */

static const char *failure_text(const char *reason)
{
    if (!strcmp(reason, "unsupported"))
        return _("This kind of image is not supported.");
    if (!strcmp(reason, "toolarge"))
        return _("This file is too large to show.");
    if (!strcmp(reason, "corrupt"))
        return _("This file is damaged or incomplete.");
    return _("This file could not be read.");
}

static void on_plugin(KvProc *p, const KvpMsg *m, gpointer ud)
{
    (void)ud;
    if (!m) {
        kv_proc_stop(p);
        if (kv.proc == p) {
            kv.proc = NULL;
            held_clear();
            cancel_open_timeout();
            set_message(_("The viewer stopped unexpectedly. Pick another file to try again."));
        }
        return;
    }
    if (p != kv.proc)
        return;
    const char *v = m->verb;
    if (!strcmp(v, "opened") && kvp_msg_get_int(m, "id", 0) == kv.cur_id) {
        cancel_open_timeout();
        g_free(kv.format);
        kv.format = g_strdup(kvp_msg_get(m, "format"));
        kv.cur_anim = kvp_msg_get_int(m, "anim", 0) != 0;
        set_message(NULL);
        sync_prefetch();
        if (kv.slideshow)
            slide_arm();
    } else if (!strcmp(v, "failed") && kvp_msg_get_int(m, "id", 0) == kv.cur_id) {
        cancel_open_timeout();
        set_message(failure_text(kvp_msg_get(m, "reason") ? kvp_msg_get(m, "reason") : ""));
        sync_prefetch();
        if (kv.slideshow)
            slide_arm();
    } else if (!strcmp(v, "anim_loop") && kvp_msg_get_int(m, "id", 0) == kv.cur_id) {
        kv.anim_looped = TRUE;
        if (kv.slide_waiting) {
            kv.slide_waiting = FALSE;
            step(1);
        }
    } else if (!strcmp(v, "view") && kvp_msg_get_int(m, "id", 0) == kv.cur_id) {
        kv.zoom = kvp_msg_get_double(m, "zoom", 1);
        kv.fit = kvp_msg_get_int(m, "fit", 0) != 0;
        kv.scroll_x = kvp_msg_get_int(m, "scroll_x", 0) != 0;
        kv.scroll_y = kvp_msg_get_int(m, "scroll_y", 0) != 0;
        update_labels();
    }
}

static gboolean open_timed_out(gpointer data);
static gboolean open_timed_out(gpointer data)
{
    (void)data;
    kv.open_timeout = 0;
    drop_proc();
    set_message(_("The viewer did not answer. Pick another file to try again."));
    return G_SOURCE_REMOVE;
}

/* ---- opening ---- */

static void show_current(void)
{
    const char *name = kv.folder ? kv_folder_current(kv.folder) : NULL;
    kv.zoom = 1;
    kv.scroll_x = kv.scroll_y = FALSE;
    update_labels();
    if (!name) {
        set_message(_("Nothing to show. Use Ctrl+O to open an image."));
        return;
    }
    kv.cur_anim = kv.anim_looped = kv.slide_waiting = FALSE;
    const char *cur_path = kv_folder_current_path(kv.folder);
    long held = kv.proc && cur_path ? held_find(cur_path) : 0;
    if (held) {
        /* already decoded (or being) ahead of time */
        GString *m = kvp_out("show");
        kvp_out_i(m, "id", held);
        kv.cur_id = held;
        kv_proc_send(kv.proc, m, -1);
        cancel_open_timeout();
        kv.open_timeout = g_timeout_add_seconds(OPEN_TIMEOUT_SECONDS, open_timed_out, NULL);
        return;
    }
    char *path = g_strdup(cur_path);
    GFile *file = g_file_new_for_path(path);
    GFileInfo *info = g_file_query_info(file, "standard::content-type", G_FILE_QUERY_INFO_NONE, NULL, NULL);
    const char *mime = info ? g_file_info_get_content_type(info) : NULL;
    const KvManifest *man = kv_plugins_for(mime, name);
    if (!man) {
        set_message(_("There is no viewer for this kind of file."));
        goto out;
    }
    if (kv.proc && kv_proc_manifest(kv.proc) != man)
        drop_proc();
    if (!kv.proc) {
        kv.proc = kv_proc_start(man, on_plugin, NULL);
        if (!kv.proc) {
            set_message(_("The viewer could not be started."));
            goto out;
        }
        GString *h = kvp_out("hello");
        kvp_out_i(h, "version", 1);
        to_plugin(h);
        send_surface();
        send_style();
    }
    {
        const char *want[4];
        wanted_paths(want);
        close_unwanted(want);
    }
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        set_message(failure_text("io"));
        goto out;
    }
    GString *m = kvp_out("open");
    kvp_out_i(m, "id", ++kv.next_id);
    kvp_out_s(m, "name", name);
    kvp_out_s(m, "mime", mime ? mime : "");
    kv.cur_id = kv.next_id;
    held_add(path, kv.cur_id);
    kv_proc_send(kv.proc, m, fd);
    close(fd);
    cancel_open_timeout();
    kv.open_timeout = g_timeout_add_seconds(OPEN_TIMEOUT_SECONDS, open_timed_out, NULL);
out:
    if (info)
        g_object_unref(info);
    g_object_unref(file);
    g_free(path);
}

static void step(int delta)
{
    if (!kv.folder || kv_folder_count(kv.folder) < 2)
        return;
    kv_folder_step(kv.folder, delta);
    show_current();
}

static void goto_index(int index)
{
    if (!kv.folder || kv_folder_count(kv.folder) < 1)
        return;
    kv_folder_goto(kv.folder, index);
    show_current();
}

/* ---- slideshow ---- */

static void slide_arm(void);

static gboolean slide_tick(gpointer ud)
{
    (void)ud;
    kv.slide_timer = 0;
    if (!kv.slideshow || kv.slide_paused)
        return G_SOURCE_REMOVE;
    if (!kv.folder || kv_folder_count(kv.folder) < 2) {
        slide_arm();
    } else if (kv.cur_anim && !kv.anim_looped) {
        kv.slide_waiting = TRUE; /* an animation plays through once; anim_loop moves on */
    } else {
        step(1);
    }
    return G_SOURCE_REMOVE;
}

static void slide_arm(void)
{
    if (kv.slide_timer)
        g_source_remove(kv.slide_timer);
    kv.slide_timer = 0;
    kv.slide_waiting = FALSE;
    if (kv.slideshow && !kv.slide_paused)
        kv.slide_timer = g_timeout_add((guint)(kv.cfg.slideshow_interval * 1000 + 0.5),
                                       slide_tick, NULL);
}

static void update_cursor(void);

static gboolean hide_cursor(gpointer ud)
{
    (void)ud;
    kv.cursor_timer = 0;
    kv.cursor_hidden = TRUE;
    update_cursor();
    return G_SOURCE_REMOVE;
}

/* The pointer shows while it moves and hides after a pause. */
static void cursor_activity(void)
{
    if (kv.cursor_timer)
        g_source_remove(kv.cursor_timer);
    kv.cursor_timer = 0;
    if (kv.cursor_hidden) {
        kv.cursor_hidden = FALSE;
        update_cursor();
    }
    if (kv.slideshow)
        kv.cursor_timer = g_timeout_add_seconds(CURSOR_HIDE_SECONDS, hide_cursor, NULL);
}

static void set_fullscreen(gboolean on);

/* The slideshow button is a toggle: pressed while it runs, and its
 * name says which way the next press goes. Called after every state
 * change, however it was triggered (button, F5, Esc). Setting the
 * active state re-emits "toggled", which the handler ignores when it
 * already matches kv.slideshow. */
static void sync_slide_button(void)
{
    if (!kv.slide_btn)
        return;
    gtk_toggle_tool_button_set_active(GTK_TOGGLE_TOOL_BUTTON(kv.slide_btn), kv.slideshow);
    gtk_tool_button_set_stock_id(GTK_TOOL_BUTTON(kv.slide_btn),
                                 kv.slideshow ? GTK_STOCK_MEDIA_STOP : GTK_STOCK_MEDIA_PLAY);
    gtk_tool_item_set_tooltip_text(kv.slide_btn,
                                   kv.slideshow ? _("Stop slideshow (F5)")
                                                : _("Start slideshow (F5)"));
    GtkWidget *b = gtk_bin_get_child(GTK_BIN(kv.slide_btn));
    if (b)
        kv_a11y(b, kv.slideshow ? _("Stop slideshow") : _("Start slideshow"), NULL);
}

static void slideshow_start(void)
{
    if (kv.slideshow || !kv.folder || kv_folder_count(kv.folder) < 1) {
        sync_slide_button(); /* a press that could not start un-presses */
        return;
    }
    kv.slideshow = TRUE;
    kv.slide_paused = FALSE;
    kv.slide_entered_fullscreen = !kv.fullscreen;
    if (!kv.fullscreen)
        set_fullscreen(TRUE);
    slide_arm();
    cursor_activity();
    sync_slide_button();
}

static void slideshow_stop(void)
{
    if (!kv.slideshow)
        return;
    kv.slideshow = FALSE;
    slide_arm(); /* disarms */
    cursor_activity();
    sync_slide_button();
    if (kv.slide_entered_fullscreen)
        set_fullscreen(FALSE);
}

static void slideshow_toggle(void)
{
    if (kv.slideshow)
        slideshow_stop();
    else
        slideshow_start();
}

static void slideshow_pause_toggle(void)
{
    kv.slide_paused = !kv.slide_paused;
    slide_arm();
}

static void folder_changed(gpointer ud)
{
    (void)ud;
    update_labels();
}

static void open_file(GFile *file)
{
    GFileInfo *info = g_file_query_info(file, "standard::type", G_FILE_QUERY_INFO_NONE, NULL, NULL);
    gboolean is_dir = info && g_file_info_get_file_type(info) == G_FILE_TYPE_DIRECTORY;
    if (info)
        g_object_unref(info);
    GFile *dir = is_dir ? g_object_ref(file) : g_file_get_parent(file);
    char *base = is_dir ? NULL : g_file_get_basename(file);
    if (!dir || !g_file_peek_path(dir)) {
        /* the plugins read files by descriptor: only what the system can open() */
        if (dir)
            g_object_unref(dir);
        g_free(base);
        set_message(_("Only files on this computer can be opened."));
        return;
    }
    kv_folder_free(kv.folder);
    kv.folder = kv_folder_new(dir, base, folder_changed, NULL);
    g_object_unref(dir);
    g_free(base);
    show_current();
}

static void choose_file(void)
{
    GtkWidget *dlg = gtk_file_chooser_dialog_new(_("Open"), GTK_WINDOW(kv.win), GTK_FILE_CHOOSER_ACTION_OPEN,
                                                 GTK_STOCK_CANCEL, GTK_RESPONSE_CANCEL, GTK_STOCK_OPEN,
                                                 GTK_RESPONSE_ACCEPT, NULL);
    if (gtk_dialog_run(GTK_DIALOG(dlg)) == GTK_RESPONSE_ACCEPT) {
        GFile *f = gtk_file_chooser_get_file(GTK_FILE_CHOOSER(dlg));
        if (f) {
            open_file(f);
            g_object_unref(f);
        }
    }
    gtk_widget_destroy(dlg);
}

/* ---- drag and drop ----
 * One file dropped opens in its folder, one folder opens at its
 * first image, and two or more dropped items step through just
 * those images (folders among them expanded in place), in drop
 * order. Dropping again replaces the list; Ctrl+O and the command
 * line go back to a folder. */

static void show_error(const char *primary, const char *secondary);

static void open_list(GPtrArray *paths) /* takes over paths */
{
    kv_folder_free(kv.folder);
    kv.folder = kv_folder_new_list(paths);
    show_current();
}

/* Adds path (taken over) unless the list already has it. */
static void list_add(GPtrArray *list, char *path)
{
    for (guint i = 0; i < list->len; i++) {
        if (!strcmp(list->pdata[i], path)) {
            g_free(path);
            return;
        }
    }
    g_ptr_array_add(list, path);
}

static GFileType path_type(const char *path)
{
    GFile *file = g_file_new_for_path(path);
    GFileInfo *info = g_file_query_info(file, "standard::type", G_FILE_QUERY_INFO_NONE, NULL, NULL);
    GFileType type = info ? g_file_info_get_file_type(info) : G_FILE_TYPE_UNKNOWN;
    if (info)
        g_object_unref(info);
    g_object_unref(file);
    return type;
}

/* One dropped URI to a local path; NULL for anything else (a web
 * address is not downloaded). A plain absolute path is taken as is:
 * some sources offer those instead of file:// URIs. */
static char *uri_to_path(const char *uri)
{
    if (uri[0] == '/')
        return g_strdup(uri);
    return g_filename_from_uri(uri, NULL, NULL);
}

static gboolean drop_uris(char **uris, const char **err)
{
    guint n = g_strv_length(uris);
    if (n == 1) {
        char *path = uri_to_path(uris[0]);
        if (!path) {
            *err = _("Only files on this computer can be opened.");
            return FALSE;
        }
        GFileType type = path_type(path);
        gboolean ok = FALSE;
        if (type == G_FILE_TYPE_DIRECTORY) {
            GFile *dir = g_file_new_for_path(path);
            GPtrArray *images = kv_folder_scan_dir(dir);
            if (images->len) {
                open_file(dir); /* the folder, at its first image */
                ok = TRUE;
            } else {
                *err = _("There are no images in that folder.");
            }
            g_ptr_array_free(images, TRUE);
            g_object_unref(dir);
        } else if (type == G_FILE_TYPE_UNKNOWN) {
            *err = _("This file could not be read.");
        } else if (kv_path_viewable(path)) {
            GFile *file = g_file_new_for_path(path);
            open_file(file); /* the file, in its folder */
            g_object_unref(file);
            ok = TRUE;
        } else {
            *err = _("There is no viewer for this kind of file.");
        }
        g_free(path);
        return ok;
    }
    /* Two or more: just the dropped images, in drop order. What a
     * plugin cannot show, and what is not on this computer, is left
     * out; only a drop with nothing usable is an error. */
    GPtrArray *list = g_ptr_array_new_with_free_func(g_free);
    for (guint i = 0; i < n; i++) {
        char *path = uri_to_path(uris[i]);
        if (!path)
            continue;
        if (path_type(path) == G_FILE_TYPE_DIRECTORY) {
            GFile *dir = g_file_new_for_path(path);
            GPtrArray *images = kv_folder_scan_dir(dir);
            for (guint j = 0; j < images->len; j++)
                list_add(list, g_strdup(images->pdata[j]));
            g_ptr_array_free(images, TRUE);
            g_object_unref(dir);
            g_free(path);
        } else if (kv_path_viewable(path)) {
            list_add(list, path);
        } else {
            g_free(path);
        }
    }
    if (!list->len) {
        g_ptr_array_free(list, TRUE);
        *err = _("None of the dropped files can be shown.");
        return FALSE;
    }
    open_list(list);
    return TRUE;
}

static void on_drag_data_received(GtkWidget *w, GdkDragContext *ctx, gint x, gint y,
                                  GtkSelectionData *sel, guint info, guint time, gpointer ud)
{
    (void)w;
    (void)x;
    (void)y;
    (void)info;
    (void)ud;
    char **uris = gtk_selection_data_get_uris(sel);
    const char *err = NULL;
    gboolean ok = uris && drop_uris(uris, &err);
    if (!uris)
        err = _("None of the dropped files can be shown.");
    /* never delete: opening is not moving, whatever action was picked */
    gtk_drag_finish(ctx, ok, FALSE, time);
    g_strfreev(uris);
    if (!ok && err)
        show_error(err, NULL); /* the view stays as it was */
}

static void setup_drop(GtkWidget *w)
{
    static const GtkTargetEntry targets[] = { { (gchar *)"text/uri-list", 0, 0 } };
    gtk_drag_dest_set(w, GTK_DEST_DEFAULT_ALL, targets, G_N_ELEMENTS(targets),
                      GDK_ACTION_COPY | GDK_ACTION_LINK);
    g_signal_connect(w, "drag-data-received", G_CALLBACK(on_drag_data_received), NULL);
}

/* ---- file actions: trash and edit ---- */

static char *current_path(void)
{
    const char *path = kv.folder ? kv_folder_current_path(kv.folder) : NULL;
    return path ? g_strdup(path) : NULL;
}

static void show_error(const char *primary, const char *secondary)
{
    GtkWidget *d = gtk_message_dialog_new(GTK_WINDOW(kv.win), GTK_DIALOG_MODAL, GTK_MESSAGE_ERROR,
                                          GTK_BUTTONS_CLOSE, "%s", primary);
    if (secondary && *secondary)
        gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(d), "%s", secondary);
    gtk_dialog_run(GTK_DIALOG(d));
    gtk_widget_destroy(d);
}

/* Delete: the shown file goes to the trash (GIO, like kifiles), after
 * asking, and the next one in the folder takes its place. */
static void trash_current(void)
{
    const char *name = kv.folder ? kv_folder_current(kv.folder) : NULL;
    if (!name)
        return;
    char *path = current_path();
    /* the dialog runs a nested main loop: don't let the slideshow
     * advance to another file while it asks about this one */
    gboolean was_paused = kv.slide_paused;
    if (kv.slideshow) {
        kv.slide_paused = TRUE;
        slide_arm();
    }
    char *msg = g_strdup_printf(_("Move \"%s\" to the trash?"), name);
    GtkWidget *d = gtk_message_dialog_new(GTK_WINDOW(kv.win), GTK_DIALOG_MODAL, GTK_MESSAGE_QUESTION,
                                          GTK_BUTTONS_NONE, "%s", msg);
    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(d),
                                             _("It can be restored from the trash."));
    gtk_dialog_add_buttons(GTK_DIALOG(d), GTK_STOCK_CANCEL, GTK_RESPONSE_CANCEL, _("Move to _Trash"),
                           GTK_RESPONSE_ACCEPT, NULL);
    gtk_dialog_set_default_response(GTK_DIALOG(d), GTK_RESPONSE_CANCEL);
    gboolean emptied = FALSE;
    gboolean accepted = gtk_dialog_run(GTK_DIALOG(d)) == GTK_RESPONSE_ACCEPT;
    gtk_widget_destroy(d); /* before any error dialog, so they don't stack */
    if (accepted) {
        GFile *file = g_file_new_for_path(path);
        GError *err = NULL;
        if (g_file_trash(file, NULL, &err)) {
            if (kv_folder_remove_current(kv.folder))
                show_current();
            else
                emptied = TRUE;
        } else {
            show_error(_("Could not move the file to the trash."), err ? err->message : NULL);
        }
        g_clear_error(&err);
        g_object_unref(file);
    }
    g_free(msg);
    g_free(path);
    if (emptied) {
        slideshow_stop();
        drop_proc();
        kv.cur_id = 0;
        show_current(); /* nothing left: the area says so */
    } else if (kv.slideshow) {
        kv.slide_paused = was_paused;
        slide_arm();
    }
}

/* Ctrl+E: edit the shown file in kipaint, without blocking kiview.
 * Without kipaint, the default app for the type takes over (unless
 * that is kiview itself). */
static void edit_current(void)
{
    char *path = current_path();
    if (!path)
        return;
    char *kipaint = g_find_program_in_path("kipaint");
    if (kipaint) {
        char *argv[] = { kipaint, path, NULL };
        GError *err = NULL;
        if (!g_spawn_async(NULL, argv, NULL, G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL,
                           NULL, NULL, NULL, &err))
            show_error(_("Could not start kipaint."), err ? err->message : NULL);
        g_clear_error(&err);
        g_free(kipaint);
        g_free(path);
        return;
    }
    GFile *file = g_file_new_for_path(path);
    GFileInfo *info = g_file_query_info(file, "standard::content-type", G_FILE_QUERY_INFO_NONE, NULL, NULL);
    const char *mime = info ? g_file_info_get_content_type(info) : NULL;
    GAppInfo *ai = mime ? g_app_info_get_default_for_type(mime, FALSE) : NULL;
    const char *exe = ai ? g_app_info_get_executable(ai) : NULL;
    char *base = exe ? g_path_get_basename(exe) : NULL;
    if (ai && base && strcmp(base, "kiview")) {
        GdkAppLaunchContext *ctx = gdk_app_launch_context_new();
        gdk_app_launch_context_set_screen(ctx, gtk_widget_get_screen(kv.win));
        gdk_app_launch_context_set_timestamp(ctx, gtk_get_current_event_time());
        GList *files = g_list_prepend(NULL, file);
        GError *err = NULL;
        if (!g_app_info_launch(ai, files, G_APP_LAUNCH_CONTEXT(ctx), &err))
            show_error(_("Could not open the file for editing."), err ? err->message : NULL);
        g_clear_error(&err);
        g_list_free(files);
        g_object_unref(ctx);
    } else {
        show_error(_("kipaint was not found, and no other editor is set for this kind of file."), NULL);
    }
    g_free(base);
    if (ai)
        g_object_unref(ai);
    if (info)
        g_object_unref(info);
    g_object_unref(file);
    g_free(path);
}

/* The arrow beside Edit: open the shown file with another program.
 * The list is GIO's for the file's type (the same source as kifiles'
 * Open With), minus kiview itself; kipaint comes first when it is
 * around, even if it does not claim the type, then alphabetical. */
static gboolean app_is(GAppInfo *ai, const char *prog)
{
    const char *exe = g_app_info_get_executable(ai);
    if (!exe)
        return FALSE;
    char *base = g_path_get_basename(exe);
    gboolean yes = !strcmp(base, prog);
    g_free(base);
    return yes;
}

static gint compare_open_with(gconstpointer a, gconstpointer b)
{
    GAppInfo *aa = (GAppInfo *)a, *bb = (GAppInfo *)b;
    gboolean ka = app_is(aa, "kipaint"), kb = app_is(bb, "kipaint");
    if (ka != kb)
        return ka ? -1 : 1;
    return g_utf8_collate(g_app_info_get_display_name(aa), g_app_info_get_display_name(bb));
}

static void on_open_with_item(GtkMenuItem *mi, gpointer ud)
{
    (void)ud;
    GAppInfo *ai = g_object_get_data(G_OBJECT(mi), "kv-appinfo");
    const char *path = g_object_get_data(G_OBJECT(mi), "kv-path");
    GFile *file = g_file_new_for_path(path);
    GdkAppLaunchContext *ctx = gdk_app_launch_context_new();
    gdk_app_launch_context_set_screen(ctx, gtk_widget_get_screen(kv.win));
    gdk_app_launch_context_set_timestamp(ctx, gtk_get_current_event_time());
    GList *files = g_list_prepend(NULL, file);
    GError *err = NULL;
    if (!g_app_info_launch(ai, files, G_APP_LAUNCH_CONTEXT(ctx), &err)) {
        char *msg = g_strdup_printf(_("Could not open the file with %s."),
                                    g_app_info_get_display_name(ai));
        show_error(msg, err ? err->message : NULL);
        g_free(msg);
    }
    g_clear_error(&err);
    g_list_free(files);
    g_object_unref(ctx);
    g_object_unref(file);
}

static GtkWidget *build_open_with_menu(void)
{
    GtkWidget *menu = gtk_menu_new();
    char *path = current_path();
    if (!path)
        return menu; /* the button is insensitive then; just in case */
    GFile *file = g_file_new_for_path(path);
    GFileInfo *info = g_file_query_info(file, "standard::content-type", G_FILE_QUERY_INFO_NONE, NULL, NULL);
    const char *mime = info ? g_file_info_get_content_type(info) : NULL;
    GList *apps = mime ? g_app_info_get_all_for_type(mime) : NULL;
    GList *keep = NULL;
    gboolean have_kipaint = FALSE;
    for (GList *l = apps; l; l = l->next) {
        GAppInfo *ai = l->data;
        if (!g_app_info_should_show(ai) || app_is(ai, "kiview"))
            continue;
        gboolean dup = FALSE;
        for (GList *k = keep; k && !dup; k = k->next)
            dup = g_app_info_equal(k->data, ai);
        if (dup)
            continue;
        keep = g_list_prepend(keep, g_object_ref(ai));
        if (app_is(ai, "kipaint"))
            have_kipaint = TRUE;
    }
    g_list_free_full(apps, g_object_unref);
    if (!have_kipaint) {
        /* the house editor belongs in the list even for types it does
         * not claim: its desktop entry if there is one, else the PATH */
        GList *all = g_app_info_get_all();
        for (GList *l = all; l && !have_kipaint; l = l->next) {
            if (g_app_info_should_show(l->data) && app_is(l->data, "kipaint")) {
                keep = g_list_prepend(keep, g_object_ref(l->data));
                have_kipaint = TRUE;
            }
        }
        g_list_free_full(all, g_object_unref);
    }
    if (!have_kipaint) {
        char *kipaint = g_find_program_in_path("kipaint");
        if (kipaint) {
            GAppInfo *ai = g_app_info_create_from_commandline("kipaint %f", "kipaint",
                                                              G_APP_INFO_CREATE_NONE, NULL);
            if (ai)
                keep = g_list_prepend(keep, ai);
            g_free(kipaint);
        }
    }
    keep = g_list_sort(keep, compare_open_with);
    if (!keep) {
        GtkWidget *mi = gtk_menu_item_new_with_label(_("No other program for this kind of file"));
        gtk_widget_set_sensitive(mi, FALSE);
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), mi);
    }
    for (GList *l = keep; l; l = l->next) {
        GAppInfo *ai = l->data;
        GtkWidget *mi;
        GIcon *icon = g_app_info_get_icon(ai);
        if (icon) {
            mi = gtk_image_menu_item_new_with_label(g_app_info_get_display_name(ai));
            gtk_image_menu_item_set_image(GTK_IMAGE_MENU_ITEM(mi),
                                          gtk_image_new_from_gicon(icon, GTK_ICON_SIZE_MENU));
        } else {
            mi = gtk_menu_item_new_with_label(g_app_info_get_display_name(ai));
        }
        g_object_set_data_full(G_OBJECT(mi), "kv-appinfo", g_object_ref(ai), g_object_unref);
        /* the path from when the menu was built: a slideshow may have
         * moved on by the time an item is picked */
        g_object_set_data_full(G_OBJECT(mi), "kv-path", g_strdup(path), g_free);
        g_signal_connect(mi, "activate", G_CALLBACK(on_open_with_item), NULL);
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), mi);
    }
    g_list_free_full(keep, g_object_unref);
    if (info)
        g_object_unref(info);
    g_object_unref(file);
    g_free(path);
    gtk_widget_show_all(menu);
    return menu;
}

static void on_show_open_with(GtkMenuToolButton *b, gpointer ud)
{
    (void)ud;
    /* rebuilt each time: the shown file, and its type, may differ */
    gtk_menu_tool_button_set_menu(b, build_open_with_menu());
}

/* ---- preferences: kiview's own dialog over kiview.conf ---- */

/* The saved config, live: style to the plugin, the area repainted
 * (its message background), footer labels shown or hidden. The wheel
 * reads kv.cfg at scroll time and the slideshow timer is re-armed by
 * the dialog, so those need nothing here. */
static void apply_config(void)
{
    gtk_widget_set_visible(kv.pos_lbl, kv.cfg.show_position);
    gtk_widget_set_visible(kv.zoom_lbl, kv.cfg.show_zoom);
    update_labels();
    send_style();
    gtk_widget_queue_draw(kv.area);
}

static void prefs_row(GtkWidget *table, int r, const char *label, GtkWidget *w)
{
    GtkWidget *l = gtk_label_new_with_mnemonic(label);
    gtk_misc_set_alignment(GTK_MISC(l), 0, 0.5);
    gtk_label_set_mnemonic_widget(GTK_LABEL(l), w);
    gtk_table_attach(GTK_TABLE(table), l, 0, 1, r, r + 1, GTK_FILL, 0, 0, 0);
    gtk_table_attach(GTK_TABLE(table), w, 1, 2, r, r + 1, GTK_FILL | GTK_EXPAND, 0, 0, 0);
}

static void preferences_dialog(void)
{
    /* re-read the file over the running values, so hand edits since
     * startup are what the dialog shows; a key the file does not set
     * (or sets badly, warned) keeps its running value. Cancelling
     * changes nothing, live or on disk. */
    KvConfig shown = kv.cfg;
    kv_config_reload(&shown);

    GtkWidget *d = gtk_dialog_new_with_buttons(
        _("Preferences"), GTK_WINDOW(kv.win), GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
        GTK_STOCK_CANCEL, GTK_RESPONSE_CANCEL, GTK_STOCK_SAVE, GTK_RESPONSE_ACCEPT, NULL);
    gtk_dialog_set_default_response(GTK_DIALOG(d), GTK_RESPONSE_ACCEPT);
    gtk_window_set_resizable(GTK_WINDOW(d), FALSE);

    GtkWidget *table = gtk_table_new(6, 2, FALSE);
    gtk_table_set_row_spacings(GTK_TABLE(table), 6);
    gtk_table_set_col_spacings(GTK_TABLE(table), 12);
    gtk_container_set_border_width(GTK_CONTAINER(table), 12);
    int r = 0;

    GtkWidget *interval = gtk_spin_button_new_with_range(0.5, 3600, 0.5);
    gtk_spin_button_set_digits(GTK_SPIN_BUTTON(interval), 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(interval), shown.slideshow_interval);
    prefs_row(table, r++, _("_Slideshow interval (seconds):"), interval);

    GdkColor bg;
    gdk_color_parse(shown.background, &bg);
    GtkWidget *background = gtk_color_button_new_with_color(&bg);
    gtk_color_button_set_title(GTK_COLOR_BUTTON(background), _("Background colour"));
    prefs_row(table, r++, _("_Background colour:"), background);

    GtkWidget *checker = gtk_check_button_new_with_mnemonic(_("_Checkerboard under transparency"));
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(checker), shown.checkerboard);
    prefs_row(table, r++, "", checker);

    GtkWidget *show_zoom = gtk_check_button_new_with_mnemonic(_("Show _zoom in the footer"));
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(show_zoom), shown.show_zoom);
    prefs_row(table, r++, "", show_zoom);

    GtkWidget *show_pos = gtk_check_button_new_with_mnemonic(_("Show _position in the footer"));
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(show_pos), shown.show_position);
    prefs_row(table, r++, "", show_pos);

    GtkWidget *wheel = gtk_combo_box_new_text();
    gtk_combo_box_append_text(GTK_COMBO_BOX(wheel), _("Automatic"));
    gtk_combo_box_append_text(GTK_COMBO_BOX(wheel), _("Previous/next image"));
    gtk_combo_box_append_text(GTK_COMBO_BOX(wheel), _("Pan the image"));
    gtk_combo_box_set_active(GTK_COMBO_BOX(wheel), CLAMP(shown.wheel, 0, 2));
    gtk_widget_set_tooltip_text(
        wheel, _("Automatic steps to the previous/next image when it fits and pans when it "
                 "does not. Ctrl+wheel always zooms."));
    kv_a11y(wheel, NULL,
            _("Automatic steps to the previous/next image when it fits and pans when it "
              "does not. Ctrl+wheel always zooms."));
    prefs_row(table, r++, _("Mouse _wheel:"), wheel);

    gtk_box_pack_start(GTK_BOX(GTK_DIALOG(d)->vbox), table, FALSE, FALSE, 0);
    gtk_widget_show_all(d);

    /* the dialog runs a nested main loop: don't let the slideshow
     * advance under it (same as the trash confirmation) */
    gboolean was_paused = kv.slide_paused;
    if (kv.slideshow) {
        kv.slide_paused = TRUE;
        slide_arm();
    }
    while (gtk_dialog_run(GTK_DIALOG(d)) == GTK_RESPONSE_ACCEPT) {
        KvConfig next = shown;
        gtk_spin_button_update(GTK_SPIN_BUTTON(interval));
        next.slideshow_interval = gtk_spin_button_get_value(GTK_SPIN_BUTTON(interval));
        gtk_color_button_get_color(GTK_COLOR_BUTTON(background), &bg);
        g_snprintf(next.background, sizeof(next.background), "#%02x%02x%02x", bg.red >> 8,
                   bg.green >> 8, bg.blue >> 8);
        next.checkerboard = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(checker));
        next.show_zoom = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(show_zoom));
        next.show_position = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(show_pos));
        int w = gtk_combo_box_get_active(GTK_COMBO_BOX(wheel));
        if (w >= 0)
            next.wheel = w;
        char *error = NULL;
        if (kv_config_save(&next, &error)) {
            kv.cfg = next;
            apply_config();
            break;
        }
        /* stay open on the values the user picked; nothing was applied */
        show_error(_("Could not save the preferences."), error);
        g_free(error);
    }
    gtk_widget_destroy(d);
    if (kv.slideshow) {
        /* re-armed from here, so a new interval counts in full from
         * the save; a slideshow paused before stays paused */
        kv.slide_paused = was_paused;
        slide_arm();
    }
}

/* ---- window ---- */

static void set_fullscreen(gboolean on)
{
    if (on)
        gtk_window_fullscreen(GTK_WINDOW(kv.win));
    else
        gtk_window_unfullscreen(GTK_WINDOW(kv.win));
}

static gboolean on_window_state(GtkWidget *w, GdkEventWindowState *e, gpointer ud)
{
    (void)w;
    (void)ud;
    if (e->changed_mask & GDK_WINDOW_STATE_FULLSCREEN) {
        kv.fullscreen = (e->new_window_state & GDK_WINDOW_STATE_FULLSCREEN) != 0;
        gtk_widget_set_visible(kv.footer, !kv.fullscreen);
        send_style();
    }
    return FALSE;
}

/* The density source resized the window (a new size or a new density):
 * the plugin draws again at it. */
static void on_density_changed(gpointer ud)
{
    (void)ud;
    send_surface();
}

static void on_realize(GtkWidget *area, gpointer ud)
{
    (void)ud;
    kv.aw = MAX(area->allocation.width, 1);
    kv.ah = MAX(area->allocation.height, 1);
    /* the plugin's window, in the density the desktop asks for;
     * KIVIEW_DENSITY=2 forces one, to try it without a compositor */
    kv.xwin = xis_density_source_create(area, GTK_WINDOW(kv.win), "KIVIEW_DENSITY", on_density_changed, NULL);
    if (kv.message)
        xis_density_source_set_shown(FALSE);
}

static void on_unrealize(GtkWidget *area, gpointer ud)
{
    (void)area;
    (void)ud;
    kv.xwin = 0; /* the server destroys it with the area's window */
}

static void on_allocate(GtkWidget *area, GtkAllocation *a, gpointer ud)
{
    (void)area;
    (void)ud;
    /* the density source resizes the plugin's window after this and
     * sends the plugin its new surface */
    kv.aw = MAX(a->width, 1);
    kv.ah = MAX(a->height, 1);
}

static gboolean on_expose(GtkWidget *area, GdkEventExpose *e, gpointer ud)
{
    (void)e;
    (void)ud;
    if (!kv.message) {
        /* nothing of ours: the plugin's window covers the area, and when
         * dense what shows here is the 1x copy of it */
        xis_density_source_expose();
        return TRUE;
    }
    cairo_t *cr = gdk_cairo_create(area->window);
    GdkColor c;
    gdk_color_parse(kv.fullscreen ? BG_FULLSCREEN : kv.cfg.background, &c);
    gdk_cairo_set_source_color(cr, &c);
    cairo_paint(cr);
    if (kv.message) {
        PangoLayout *l = gtk_widget_create_pango_layout(area, kv.message);
        pango_layout_set_alignment(l, PANGO_ALIGN_CENTER);
        pango_layout_set_width(l, MAX(area->allocation.width - 40, 100) * PANGO_SCALE);
        int w, h;
        pango_layout_get_pixel_size(l, &w, &h);
        cairo_set_source_rgb(cr, 0.8, 0.8, 0.8);
        cairo_move_to(cr, (area->allocation.width - MAX(area->allocation.width - 40, 100)) / 2.0 + 0,
                      (area->allocation.height - h) / 2.0);
        pango_cairo_show_layout(cr, l);
        g_object_unref(l);
    }
    cairo_destroy(cr);
    return TRUE;
}

static void update_cursor(void)
{
    GdkCursor *c = NULL;
    if (kv.cursor_hidden)
        c = gdk_cursor_new(GDK_BLANK_CURSOR);
    else if (kv.dragging)
        c = gdk_cursor_new(GDK_FLEUR);
    else if (kv.scroll_x || kv.scroll_y)
        c = gdk_cursor_new(GDK_HAND1);
    gdk_window_set_cursor(kv.area->window, c);
    if (c)
        gdk_cursor_unref(c);
}

static gboolean on_button_press(GtkWidget *w, GdkEventButton *e, gpointer ud)
{
    (void)w;
    (void)ud;
    if (e->button == 1 && e->type == GDK_2BUTTON_PRESS) {
        set_fullscreen(!kv.fullscreen);
        return TRUE;
    }
    if (e->button == 1 && e->type == GDK_BUTTON_PRESS) {
        gtk_widget_grab_focus(kv.area);
        kv.dragging = kv.scroll_x || kv.scroll_y;
        kv.lx = e->x;
        kv.ly = e->y;
        update_cursor();
    }
    return TRUE;
}

static gboolean on_button_release(GtkWidget *w, GdkEventButton *e, gpointer ud)
{
    (void)w;
    (void)ud;
    if (e->button == 1) {
        kv.dragging = FALSE;
        update_cursor();
    }
    return TRUE;
}

static gboolean on_motion(GtkWidget *w, GdkEventMotion *e, gpointer ud)
{
    (void)w;
    (void)ud;
    if (kv.dragging) {
        send_pan(kv.lx - e->x, kv.ly - e->y);
        kv.lx = e->x;
        kv.ly = e->y;
    }
    return TRUE;
}

static gboolean on_scroll(GtkWidget *w, GdkEventScroll *e, gpointer ud)
{
    (void)w;
    (void)ud;
    int dir = e->direction == GDK_SCROLL_UP || e->direction == GDK_SCROLL_LEFT ? -1 : 1;
    gboolean horizontal = e->direction == GDK_SCROLL_LEFT || e->direction == GDK_SCROLL_RIGHT ||
                          (e->state & GDK_SHIFT_MASK);
    if (e->state & GDK_CONTROL_MASK) {
        send_zoom("by", dir < 0 ? ZOOM_STEP : 1 / ZOOM_STEP, e->x, e->y);
    } else if (kv.cfg.wheel == KV_WHEEL_NAVIGATE) {
        step(dir);
    } else if (kv.cfg.wheel == KV_WHEEL_SCROLL || kv.scroll_x || kv.scroll_y) {
        if (horizontal)
            send_pan(dir * SCROLL_STEP, 0);
        else
            send_pan(0, dir * SCROLL_STEP);
    } else {
        step(dir);
    }
    return TRUE;
}

/* Whether keyboard focus is in the footer. There the navigation
 * keys belong to the buttons (Space/Enter activates the focused one,
 * arrows move between them, the GtkToolbar way) and must not also
 * step the image: Space on the focused Previous button used to show
 * the next image. With focus on the image area, the same keys are
 * the viewer's shortcuts, as before. */
static gboolean focus_in_footer(void)
{
    GtkWidget *f = kv.win ? gtk_window_get_focus(GTK_WINDOW(kv.win)) : NULL;
    for (; f; f = gtk_widget_get_parent(f))
        if (f == kv.footer)
            return TRUE;
    return FALSE;
}

static gboolean on_key(GtkWidget *w, GdkEventKey *e, gpointer ud)
{
    (void)w;
    (void)ud;
    gboolean ctrl = (e->state & GDK_CONTROL_MASK) != 0;
    if (!ctrl && focus_in_footer()) {
        switch (e->keyval) {
        case GDK_Left: case GDK_Right: case GDK_Up: case GDK_Down:
        case GDK_Home: case GDK_End: case GDK_space:
            return FALSE; /* the footer's, not the image's */
        default:
            break;
        }
    }
    switch (e->keyval) {
    case GDK_Left: case GDK_Page_Up: case GDK_BackSpace:
        step(-1);
        return TRUE;
    case GDK_space:
        if (kv.slideshow) {
            slideshow_pause_toggle();
            return TRUE;
        }
        step(1);
        return TRUE;
    case GDK_Right: case GDK_Page_Down:
        step(1);
        return TRUE;
    case GDK_F5:
        slideshow_toggle();
        return TRUE;
    case GDK_Home:
        goto_index(0);
        return TRUE;
    case GDK_End:
        goto_index(kv.folder ? kv_folder_count(kv.folder) - 1 : 0);
        return TRUE;
    case GDK_Up:
        send_pan(0, -SCROLL_STEP);
        return TRUE;
    case GDK_Down:
        send_pan(0, SCROLL_STEP);
        return TRUE;
    case GDK_f: case GDK_F: case GDK_KP_Multiply:
        send_zoom("fit", 0, -1, -1);
        return TRUE;
    case GDK_1: case GDK_KP_Divide:
        send_zoom("actual", 0, -1, -1);
        return TRUE;
    case GDK_plus: case GDK_equal: case GDK_KP_Add:
        zoom_centered(ZOOM_STEP);
        return TRUE;
    case GDK_minus: case GDK_KP_Subtract:
        zoom_centered(1 / ZOOM_STEP);
        return TRUE;
    case GDK_comma:
        if (ctrl) {
            send_rotate(-90);
            return TRUE;
        }
        break;
    case GDK_period:
        if (ctrl) {
            send_rotate(90);
            return TRUE;
        }
        break;
    case GDK_F11:
        set_fullscreen(!kv.fullscreen);
        return TRUE;
    case GDK_Escape:
        if (kv.slideshow) {
            slideshow_stop();
            return TRUE;
        }
        if (kv.fullscreen) {
            set_fullscreen(FALSE);
            return TRUE;
        }
        break;
    case GDK_Delete: case GDK_KP_Delete:
        trash_current();
        return TRUE;
    case GDK_e: case GDK_E:
        if (ctrl) {
            edit_current();
            return TRUE;
        }
        break;
    case GDK_o:
        if (ctrl) {
            choose_file();
            return TRUE;
        }
        break;
    case GDK_q: case GDK_w:
        if (ctrl) {
            gtk_main_quit();
            return TRUE;
        }
        break;
    }
    return FALSE;
}

/* ---- footer ---- */

static void on_prev(GtkToolButton *b, gpointer ud) { (void)b; (void)ud; step(-1); }
static void on_next(GtkToolButton *b, gpointer ud) { (void)b; (void)ud; step(1); }
static void on_fit(GtkToolButton *b, gpointer ud) { (void)b; (void)ud; send_zoom("fit", 0, -1, -1); }
static void on_actual(GtkToolButton *b, gpointer ud) { (void)b; (void)ud; send_zoom("actual", 0, -1, -1); }
static void on_zoom_in(GtkToolButton *b, gpointer ud) { (void)b; (void)ud; zoom_centered(ZOOM_STEP); }
static void on_zoom_out(GtkToolButton *b, gpointer ud) { (void)b; (void)ud; zoom_centered(1 / ZOOM_STEP); }
static void on_slide(GtkToggleToolButton *b, gpointer ud)
{
    (void)ud;
    /* also fires when sync_slide_button sets the state: only a press
     * that disagrees with kv.slideshow is a toggle request */
    if (gtk_toggle_tool_button_get_active(b) != kv.slideshow)
        slideshow_toggle();
}
static void on_full(GtkToolButton *b, gpointer ud) { (void)b; (void)ud; set_fullscreen(TRUE); }
static void on_edit(GtkToolButton *b, gpointer ud) { (void)b; (void)ud; edit_current(); }
static void on_trash(GtkToolButton *b, gpointer ud) { (void)b; (void)ud; trash_current(); }
static void on_prefs(GtkToolButton *b, gpointer ud) { (void)b; (void)ud; preferences_dialog(); }

/* An icon-only footer button: the tooltip (with its shortcut) becomes
 * the accessible description through gail; the name is set on the
 * inner button, the focusable widget a screen reader lands on, since
 * the stock name ("Back", "Delete") doesn't say the action here. */
static GtkToolItem *add_button(GtkWidget *bar, const char *stock, const char *name,
                               const char *tip, GCallback cb)
{
    GtkToolItem *it = gtk_tool_button_new_from_stock(stock);
    gtk_tool_item_set_tooltip_text(it, tip);
    GtkWidget *b = gtk_bin_get_child(GTK_BIN(it));
    if (b)
        kv_a11y(b, name, NULL);
    g_signal_connect(it, "clicked", cb, NULL);
    gtk_toolbar_insert(GTK_TOOLBAR(bar), it, -1);
    return it;
}

static GtkToolItem *add_slide_button(GtkWidget *bar)
{
    GtkToolItem *it = gtk_toggle_tool_button_new_from_stock(GTK_STOCK_MEDIA_PLAY);
    gtk_tool_item_set_tooltip_text(it, _("Start slideshow (F5)"));
    GtkWidget *b = gtk_bin_get_child(GTK_BIN(it));
    if (b)
        kv_a11y(b, _("Start slideshow"), NULL);
    g_signal_connect(it, "toggled", G_CALLBACK(on_slide), NULL);
    gtk_toolbar_insert(GTK_TOOLBAR(bar), it, -1);
    return it;
}

/* Edit is a split button: the button itself is Ctrl+E (kipaint), the
 * arrow beside it lists the other programs for the file's type. */
static GtkToolItem *add_edit_button(GtkWidget *bar)
{
    GtkToolItem *it = gtk_menu_tool_button_new_from_stock(GTK_STOCK_EDIT);
    /* a menu must exist or the arrow stays insensitive; show-menu
     * replaces it with a fresh one for the file shown then */
    gtk_menu_tool_button_set_menu(GTK_MENU_TOOL_BUTTON(it), gtk_menu_new());
    gtk_tool_item_set_tooltip_text(it, _("Edit in kipaint (Ctrl+E)"));
    gtk_menu_tool_button_set_arrow_tooltip_text(GTK_MENU_TOOL_BUTTON(it),
                                                _("Open with another program"));
    /* the split button is two focusable buttons in a box: the main
     * one edits, the arrow (a toggle with no stock name at all)
     * opens the menu */
    GList *kids = gtk_container_get_children(GTK_CONTAINER(gtk_bin_get_child(GTK_BIN(it))));
    if (kids) {
        kv_a11y(kids->data, _("Edit in kipaint"), _("Edit in kipaint (Ctrl+E)"));
        if (kids->next)
            kv_a11y(kids->next->data, _("Open with another program"), NULL);
    }
    g_list_free(kids);
    g_signal_connect(it, "clicked", G_CALLBACK(on_edit), NULL);
    g_signal_connect(it, "show-menu", G_CALLBACK(on_show_open_with), NULL);
    gtk_toolbar_insert(GTK_TOOLBAR(bar), it, -1);
    return it;
}

static GtkWidget *build_footer(void)
{
    GtkWidget *bar = gtk_toolbar_new();
    gtk_toolbar_set_style(GTK_TOOLBAR(bar), GTK_TOOLBAR_ICONS);
    gtk_toolbar_set_show_arrow(GTK_TOOLBAR(bar), FALSE);
    kv.prev = add_button(bar, GTK_STOCK_GO_BACK, _("Previous image"),
                         _("Previous image (Left)"), G_CALLBACK(on_prev));
    kv.next = add_button(bar, GTK_STOCK_GO_FORWARD, _("Next image"),
                         _("Next image (Right)"), G_CALLBACK(on_next));
    kv.slide_btn = add_slide_button(bar);
    gtk_toolbar_insert(GTK_TOOLBAR(bar), gtk_separator_tool_item_new(), -1);
    kv.fit_btn = add_button(bar, GTK_STOCK_ZOOM_FIT, _("Best fit"),
                            _("Best fit (F)"), G_CALLBACK(on_fit));
    kv.actual_btn = add_button(bar, GTK_STOCK_ZOOM_100, _("Actual size"),
                               _("Actual size (1)"), G_CALLBACK(on_actual));
    kv.zoom_out_btn = add_button(bar, GTK_STOCK_ZOOM_OUT, _("Zoom out"),
                                 _("Zoom out (-, Ctrl+wheel)"), G_CALLBACK(on_zoom_out));
    kv.zoom_in_btn = add_button(bar, GTK_STOCK_ZOOM_IN, _("Zoom in"),
                                _("Zoom in (+, Ctrl+wheel)"), G_CALLBACK(on_zoom_in));
    gtk_toolbar_insert(GTK_TOOLBAR(bar), gtk_separator_tool_item_new(), -1);
    add_button(bar, GTK_STOCK_FULLSCREEN, _("Full screen"),
               _("Full screen (F11)"), G_CALLBACK(on_full));
    gtk_toolbar_insert(GTK_TOOLBAR(bar), gtk_separator_tool_item_new(), -1);
    kv.edit_btn = add_edit_button(bar);
    kv.trash_btn = add_button(bar, GTK_STOCK_DELETE, _("Move to trash"),
                              _("Move to trash (Delete)"), G_CALLBACK(on_trash));
    gtk_toolbar_insert(GTK_TOOLBAR(bar), gtk_separator_tool_item_new(), -1);
    /* always sensitive, shown file or not: the config is not about the
     * image. No Ctrl+, shortcut: that already rotates the view here
     * (kiterm/kitask use it for preferences). */
    add_button(bar, GTK_STOCK_PREFERENCES, _("Preferences"), _("Preferences"),
               G_CALLBACK(on_prefs));

    kv.pos_lbl = gtk_label_new("");
    kv.zoom_lbl = gtk_label_new("");
    /* the label text ("3 of 12", "100%") is the accessible name; the
     * description only says what the number is */
    kv_a11y(kv.pos_lbl, NULL, _("Position in the folder"));
    kv_a11y(kv.zoom_lbl, NULL, _("Zoom level"));
    /* show_all on the window must not resurrect a label the config
     * turned off */
    gtk_widget_set_no_show_all(kv.pos_lbl, TRUE);
    gtk_widget_set_no_show_all(kv.zoom_lbl, TRUE);
    if (kv.cfg.show_position)
        gtk_widget_show(kv.pos_lbl);
    if (kv.cfg.show_zoom)
        gtk_widget_show(kv.zoom_lbl);
    gtk_widget_set_size_request(kv.pos_lbl, 90, -1);
    gtk_widget_set_size_request(kv.zoom_lbl, 90, -1);
    GtkWidget *row = gtk_hbox_new(FALSE, 6);
    gtk_box_pack_start(GTK_BOX(row), kv.pos_lbl, FALSE, FALSE, 6);
    GtkWidget *mid = gtk_alignment_new(0.5, 0.5, 0, 0);
    gtk_container_add(GTK_CONTAINER(mid), bar);
    gtk_box_pack_start(GTK_BOX(row), mid, TRUE, TRUE, 0);
    gtk_box_pack_end(GTK_BOX(row), kv.zoom_lbl, FALSE, FALSE, 6);
    return row;
}

static gboolean on_delete(GtkWidget *w, GdkEvent *e, gpointer ud)
{
    (void)w;
    (void)e;
    (void)ud;
    gtk_main_quit();
    return TRUE;
}

static gboolean start_idle(gpointer ud)
{
    (void)ud;
    if (kv.pending) {
        open_file(kv.pending);
        g_object_unref(kv.pending);
        kv.pending = NULL;
    } else {
        show_current();
    }
    return G_SOURCE_REMOVE;
}

void kv_window_run(GFile *file)
{
    kv_config_load(&kv.cfg);
    kv_plugins_load();
    kv.pending = file ? g_object_ref(file) : NULL;

    kv.win = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_default_size(GTK_WINDOW(kv.win), 900, 650);
    gtk_window_set_icon_name(GTK_WINDOW(kv.win), "kiview");
    xis_winstate_restore(GTK_WINDOW(kv.win), "kiview", XIS_WINSTATE_ALL);
    g_signal_connect(kv.win, "delete-event", G_CALLBACK(on_delete), NULL);
    g_signal_connect(kv.win, "key-press-event", G_CALLBACK(on_key), NULL);
    g_signal_connect(kv.win, "window-state-event", G_CALLBACK(on_window_state), NULL);

    kv.area = gtk_drawing_area_new();
    /* focusable, so Tab reaches the image itself (its accessible name
     * is the file, see update_area_a11y) and the viewer's shortcuts
     * have a home that is not a footer button */
    gtk_widget_set_can_focus(kv.area, TRUE);
    atk_object_set_role(gtk_widget_get_accessible(kv.area), ATK_ROLE_IMAGE);
    gtk_widget_set_double_buffered(kv.area, FALSE);
    gtk_widget_add_events(kv.area, GDK_BUTTON_PRESS_MASK | GDK_BUTTON_RELEASE_MASK |
                                       GDK_POINTER_MOTION_MASK | GDK_SCROLL_MASK);
    g_signal_connect(kv.area, "realize", G_CALLBACK(on_realize), NULL);
    g_signal_connect(kv.area, "unrealize", G_CALLBACK(on_unrealize), NULL);
    g_signal_connect(kv.area, "size-allocate", G_CALLBACK(on_allocate), NULL);
    g_signal_connect(kv.area, "expose-event", G_CALLBACK(on_expose), NULL);
    g_signal_connect(kv.area, "button-press-event", G_CALLBACK(on_button_press), NULL);
    g_signal_connect(kv.area, "button-release-event", G_CALLBACK(on_button_release), NULL);
    g_signal_connect(kv.area, "motion-notify-event", G_CALLBACK(on_motion), NULL);
    g_signal_connect(kv.area, "scroll-event", G_CALLBACK(on_scroll), NULL);

    kv.footer = build_footer();
    GtkWidget *box = gtk_vbox_new(FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), kv.area, TRUE, TRUE, 0);
    gtk_box_pack_end(GTK_BOX(box), kv.footer, FALSE, FALSE, 2);
    gtk_container_add(GTK_CONTAINER(kv.win), box);
    /* the whole window takes drops: the area has its own window and
     * the footer its buttons, so each is a destination of its own */
    setup_drop(kv.win);
    setup_drop(kv.area);
    setup_drop(kv.footer);
    gtk_widget_show_all(kv.win);
    gtk_widget_grab_focus(kv.area);
    xis_winstate_track(GTK_WINDOW(kv.win), "kiview", XIS_WINSTATE_ALL);
    update_labels();

    g_idle_add(start_idle, NULL);
    gtk_main();

    drop_proc();
    kv_folder_free(kv.folder);
}
