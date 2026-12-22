/* ks_window.c - the kishot window and what its commands do.
 *
 * Like Spectacle: launching takes a shot of the area used last time and
 * shows it here, with Save / Copy / New screenshot. On a fresh launch the
 * shot is taken (and saved, when auto-save is on) before this window is
 * even built, ignoring the configured delay, so it is the screen at
 * invocation, not after GTK and the window loaded; see
 * ks_early_shot_take(). The options are in two
 * tabs, Screenshot and Recording, each with its own area; the Recording tab
 * can show a live preview of what would be recorded. While a recording runs
 * the window hides itself (so it is not in the video) and a tray icon stops
 * it -- as does running `kishot --record` again, which is what the hotkey
 * does. Whatever a launch asks for picks the tab the window shows. */
#include "ks.h"
#include "../shared/xis_i18n.h"
#include "../shared/xis_winstate.h"
#include <gdk/gdkx.h>
#include <gdk/gdkkeysyms.h>
#include <string.h>
#include <time.h>

struct KsApp {
    KsConfig *cfg;
    GtkWidget *win;
    GtkWidget *paned, *notebook;
    GtkWidget *preview, *preview_hint;
    GtkWidget *area_combo, *delay_spin, *pointer_check, *deco_check;
    GtkWidget *rec_area_combo, *rec_deco_check, *rec_pointer_check;
    GtkWidget *sys_check, *mic_check, *rec_preview_check, *rec_hide_check;
    GtkWidget *rec_preview_fps_row, *rec_preview_fps_combo;
    GtkWidget *rec_button, *save_button, *saveas_button, *copy_button, *edit_button;
    GtkWidget *status;
    GtkListStore *censor_store;
    GtkWidget *censor_view;
    GtkWidget *censor_note;
    GdkPixbuf *shot;
    GFileMonitor *edit_mon;     /* watches shot_path while an editor has it open */
    guint edit_reload;          /* debounce timer for the reload */
    char *shot_path;            /* where the current shot was saved, if it was */
    char *last_dir;             /* folder of the last saved screenshot */
    char *last_video_dir;       /* ... and recording */
    KsTab tab;                  /* the tab shown */
    gboolean background;        /* launched with -b: no window, quit when done */
    gboolean busy;              /* a shot is being taken */
    guint rec_timer;
    guint live_timer;           /* live recording preview */
    int live_ms;                /* its current interval */
    int preview_hz;             /* lowest refresh of the screens recorded, 0 = unknown */
    int preview_monitor;        /* monitor preview_hz was read for (current-monitor area) */
};

static void fill_area_combo(KsApp *app, gboolean record);
static void on_area_changed(GtkComboBox *c, KsApp *app);
static void on_rec_area_changed(GtkComboBox *c, KsApp *app);
static void on_preview_fps_changed(GtkComboBox *c, KsApp *app);
static void refresh_preview_fps(KsApp *app);
static void live_sync(KsApp *app);

static void set_status(KsApp *app, const char *text)
{
    gtk_label_set_text(GTK_LABEL(app->status), text ? text : "");
}

/* ---- preview ------------------------------------------------------------- */

/* ks_area_rect() plus a named monitor, which falls back to the one under the
 * pointer when it is not connected any more */
static void area_rect(KsArea area, const char *output, gboolean deco, unsigned long except, KsRect *r)
{
    if (area == KS_AREA_OUTPUT) {
        if (ks_monitor_rect_by_name(output, r))
            return;
        area = KS_AREA_MONITOR;
    }
    ks_area_rect_except(area, deco, except, r);
}

/* the space the preview has, minus a small margin */
static void preview_room(KsApp *app, int *mw, int *mh)
{
    GtkAllocation a;
    gtk_widget_get_allocation(app->preview, &a);
    *mw = MAX(a.width - 8, 32);
    *mh = MAX(a.height - 8, 32);
}

static void live_frame(KsApp *app)
{
    GdkWindow *gw = gtk_widget_get_window(app->win);
    if (!gw || (gdk_window_get_state(gw) & GDK_WINDOW_STATE_ICONIFIED))
        return;
    KsRect r;
    /* "active window" while kishot itself is active falls back to the monitor */
    area_rect(app->cfg->rec_area, app->cfg->rec_output, app->cfg->decorations, GDK_WINDOW_XID(gw), &r);
    int mw, mh;
    preview_room(app, &mw, &mh);
    double sc = MIN(1.0, MIN((double)mw / r.w, (double)mh / r.h));
    GdkPixbuf *pb = ks_grab_scaled(&r, MAX(1, (int)(r.w * sc)), MAX(1, (int)(r.h * sc)), app->cfg->rec_pointer);
    if (!pb)
        return;
    gtk_image_set_from_pixbuf(GTK_IMAGE(app->preview), pb);
    g_object_unref(pb);
}

static gboolean live_tick(gpointer data)
{
    KsApp *app = data;
    /* the current-monitor area follows the pointer: crossing to a screen
     * with another refresh rate relabels the rate combo and retimes us */
    if (app->cfg->rec_area == KS_AREA_MONITOR) {
        int px, py;
        gdk_display_get_pointer(gdk_display_get_default(), NULL, &px, &py, NULL);
        if (gdk_screen_get_monitor_at_point(gdk_screen_get_default(), px, py) != app->preview_monitor) {
            int old_ms = app->live_ms;
            refresh_preview_fps(app);
            live_sync(app);     /* restarts the timer, with a frame, if the interval moved */
            if (app->live_ms != old_ms)
                return TRUE;
        }
    }
    live_frame(app);
    return TRUE;
}

/* The preview runs at a fraction of the lowest refresh rate of the
 * screens being recorded (half by default): a 60 Hz screen previews at
 * 30 fps, and a 144 + 60 Hz pair also offers fractions of 60, the rate
 * the slower screen can actually feed. Unknown refresh, assume 60. */
static int preview_interval_ms(KsApp *app)
{
    int hz = app->preview_hz > 0 ? app->preview_hz : 60;
    int div = CLAMP(app->cfg->rec_preview_divisor, 1, 4);
    return MAX(1, (1000 * div + hz / 2) / hz);
}

/* The live preview runs only while it can be seen and nothing is captured. */
static void live_sync(KsApp *app)
{
    gboolean want = app->tab == KS_TAB_RECORD && app->cfg->rec_preview && !app->busy &&
                    !ks_rec_active() && gtk_widget_get_mapped(app->win);
    int ms = preview_interval_ms(app);
    if (want && app->live_timer && app->live_ms != ms) {
        g_source_remove(app->live_timer);
        app->live_timer = 0;
    }
    if (want && !app->live_timer) {
        app->live_ms = ms;
        app->live_timer = g_timeout_add(ms, live_tick, app);
        live_frame(app);
    } else if (!want && app->live_timer) {
        g_source_remove(app->live_timer);
        app->live_timer = 0;
    }
}

/* The rate combo under "Show a live preview": full, half, a third or a
 * quarter of preview_hz, each labelled with the frame rate it gives. */
static void fill_preview_fps(KsApp *app)
{
    GtkComboBox *c = GTK_COMBO_BOX(app->rec_preview_fps_combo);
    const char *names[4] = { _("Full rate"), _("Half rate"), _("A third"), _("A quarter") };
    g_signal_handlers_block_matched(c, G_SIGNAL_MATCH_FUNC, 0, 0, NULL,
                                    (gpointer)on_preview_fps_changed, NULL);
    gtk_list_store_clear(GTK_LIST_STORE(gtk_combo_box_get_model(c)));
    for (int div = 1; div <= 4; div++) {
        char *label;
        if (app->preview_hz > 0) {
            char *fps = app->preview_hz % div == 0
                ? g_strdup_printf("%d", app->preview_hz / div)
                : g_strdup_printf("%.1f", (double)app->preview_hz / div);
            label = g_strdup_printf(_("%s (%s fps)"), names[div - 1], fps);
            g_free(fps);
        } else {
            label = g_strdup(names[div - 1]);
        }
        gtk_combo_box_append_text(c, label);
        g_free(label);
    }
    gtk_combo_box_set_active(c, CLAMP(app->cfg->rec_preview_divisor, 1, 4) - 1);
    g_signal_handlers_unblock_matched(c, G_SIGNAL_MATCH_FUNC, 0, 0, NULL,
                                      (gpointer)on_preview_fps_changed, NULL);
}

/* Re-read which screens the recording area covers and what their lowest
 * refresh is, relabel the combo, and show it only with the preview on.
 * The caller runs live_sync()/update_preview() after, which restarts the
 * timer if the interval moved. */
static void refresh_preview_fps(KsApp *app)
{
    if (!app->rec_preview_fps_combo)
        return;
    GdkWindow *gw = gtk_widget_get_window(app->win);
    KsRect r;
    area_rect(app->cfg->rec_area, app->cfg->rec_output, app->cfg->decorations,
              gw ? GDK_WINDOW_XID(gw) : 0, &r);
    app->preview_hz = ks_lowest_refresh_rate_for_rect(&r);
    if (app->cfg->rec_area == KS_AREA_MONITOR) {
        int px, py;
        gdk_display_get_pointer(gdk_display_get_default(), NULL, &px, &py, NULL);
        app->preview_monitor = gdk_screen_get_monitor_at_point(gdk_screen_get_default(), px, py);
    } else {
        app->preview_monitor = -1;
    }
    fill_preview_fps(app);
    gtk_widget_set_visible(app->rec_preview_fps_row, app->cfg->rec_preview);
}

static void update_hint(KsApp *app)
{
    const char *hint = NULL;
    char *size = NULL;
    if (app->tab == KS_TAB_RECORD) {
        if (app->cfg->rec_area == KS_AREA_REGION)
            hint = app->cfg->rec_preview ? _("The region is selected when the recording starts.") : NULL;
        else if (app->cfg->rec_area == KS_AREA_WINDOW)
            hint = app->cfg->rec_preview ? _("The window active when the recording starts is recorded.") : NULL;
        else if (app->cfg->rec_physical) {
            /* the preview is the logical screen either way: say what the
             * option does to the video */
            GdkWindow *gw = gtk_widget_get_window(app->win);
            KsRect r;
            int w, h;
            area_rect(app->cfg->rec_area, app->cfg->rec_output, app->cfg->decorations,
                      gw ? GDK_WINDOW_XID(gw) : 0, &r);
            const char *why = ks_rec_physical_size(&r, &w, &h);
            size = why ? g_strdup_printf(_("Recorded at the logical size: %s."), why)
                       : g_strdup_printf(_("Recorded at %dx%d, the screens' physical size."), w, h);
            hint = size;
        }
    }
    gtk_label_set_text(GTK_LABEL(app->preview_hint), hint ? hint : "");
    gtk_widget_set_visible(app->preview_hint, hint != NULL);
    g_free(size);
}

static void update_preview(KsApp *app)
{
    update_hint(app);
    if (app->tab == KS_TAB_RECORD) {
        if (!app->cfg->rec_preview)
            gtk_image_set_from_icon_name(GTK_IMAGE(app->preview), "camera-video", GTK_ICON_SIZE_DIALOG);
        else if (app->live_timer)
            live_frame(app);
        live_sync(app);
        return;
    }
    live_sync(app);
    if (!app->shot) {
        gtk_image_set_from_icon_name(GTK_IMAGE(app->preview), "camera-photo", GTK_ICON_SIZE_DIALOG);
        return;
    }
    int W = gdk_pixbuf_get_width(app->shot), H = gdk_pixbuf_get_height(app->shot);
    int mw, mh;
    preview_room(app, &mw, &mh);
    double s = MIN(1.0, MIN((double)mw / W, (double)mh / H));
    GdkPixbuf *scaled = gdk_pixbuf_scale_simple(app->shot, MAX(1, (int)(W * s)), MAX(1, (int)(H * s)),
                                                GDK_INTERP_BILINEAR);
    gtk_image_set_from_pixbuf(GTK_IMAGE(app->preview), scaled);
    g_object_unref(scaled);
}

static void on_preview_alloc(GtkWidget *w, GtkAllocation *a, KsApp *app)
{
    (void)w;
    static int lw, lh;
    if (a->width == lw && a->height == lh)
        return;
    lw = a->width;
    lh = a->height;
    update_preview(app);
}

static void update_sensitivity(KsApp *app)
{
    gboolean have = app->shot != NULL;
    /* Save / Copy are about the screenshot */
    gboolean shot_tab = app->tab == KS_TAB_SHOT;
    gtk_widget_set_visible(app->save_button, shot_tab);
    gtk_widget_set_visible(app->saveas_button, shot_tab);
    gtk_widget_set_visible(app->copy_button, shot_tab);
    gtk_widget_set_visible(app->edit_button, shot_tab);
    gtk_widget_set_sensitive(app->save_button, have);
    gtk_widget_set_sensitive(app->saveas_button, have);
    gtk_widget_set_sensitive(app->copy_button, have);
    gtk_widget_set_sensitive(app->edit_button, have);
    gtk_widget_set_sensitive(app->deco_check, app->cfg->area == KS_AREA_WINDOW);
    gtk_widget_set_sensitive(app->rec_deco_check, app->cfg->rec_area == KS_AREA_WINDOW);
}

/* ---- saving -------------------------------------------------------------- */

static const char *format_ext(const char *fmt)
{
    return !strcmp(fmt, "jpeg") ? "jpg" : !strcmp(fmt, "tiff") ? "tif" : fmt;
}

static char *unique_path(const char *dir_cfg, const char *pattern, const char *ext)
{
    char *dir = ks_config_expand_dir(dir_cfg);
    g_mkdir_with_parents(dir, 0755);
    char name[256];
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    if (!strftime(name, sizeof(name), pattern, &tm))
        g_strlcpy(name, "kishot", sizeof(name));
    char *path = NULL;
    for (int i = 0; i < 1000; i++) {
        /* a second shot in the same second gets the milliseconds, then a counter */
        char *base = !i ? g_strdup_printf("%s.%s", name, ext)
                   : i == 1 ? g_strdup_printf("%s_%03d.%s", name, (int)(g_get_real_time() / 1000 % 1000), ext)
                   : g_strdup_printf("%s_%d.%s", name, i, ext);
        g_free(path);
        path = g_build_filename(dir, base, NULL);
        g_free(base);
        if (!g_file_test(path, G_FILE_TEST_EXISTS))
            break;
    }
    g_free(dir);
    return path;
}

/* No KsApp: the early capture saves before the window exists. */
static gboolean save_pixbuf(const KsConfig *cfg, GdkPixbuf *pb, const char *path, const char *fmt,
                            GError **err)
{
    if (!strcmp(fmt, "jpeg")) {
        char q[8];
        g_snprintf(q, sizeof(q), "%d", cfg->jpeg_quality);
        /* jpeg has no alpha */
        GdkPixbuf *rgb = gdk_pixbuf_get_has_alpha(pb)
            ? gdk_pixbuf_composite_color_simple(pb, gdk_pixbuf_get_width(pb),
                                                gdk_pixbuf_get_height(pb), GDK_INTERP_NEAREST,
                                                255, 8, 0xffffff, 0xffffff)
            : g_object_ref(pb);
        gboolean ok = gdk_pixbuf_save(rgb, path, fmt, err, "quality", q, NULL);
        g_object_unref(rgb);
        return ok;
    }
    return gdk_pixbuf_save(pb, path, fmt, err, NULL);
}

static gboolean save_to(KsApp *app, const char *path, const char *fmt, GError **err)
{
    gboolean ok = save_pixbuf(app->cfg, app->shot, path, fmt, err);
    if (ok) {
        g_free(app->shot_path);
        app->shot_path = g_strdup(path);
        g_free(app->last_dir);
        app->last_dir = g_path_get_dirname(path);
    }
    return ok;
}

static void notify(const char *summary, const char *body, const char *icon)
{
    char *prog = g_find_program_in_path("notify-send");
    if (!prog)
        return;
    char *argv[] = { prog, "-a", "kishot", "-i", (char *)icon, (char *)summary, (char *)body, NULL };
    g_spawn_async(NULL, argv, NULL, G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL,
                  NULL, NULL, NULL, NULL);
    g_free(prog);
}

static gboolean save_auto(KsApp *app)
{
    if (!app->shot)
        return FALSE;
    char *path = unique_path(app->cfg->shot_dir, app->cfg->name_pattern, format_ext(app->cfg->shot_format));
    GError *err = NULL;
    gboolean ok = save_to(app, path, app->cfg->shot_format, &err);
    char *msg = ok ? g_strdup_printf(_("Saved to %s"), path)
                   : g_strdup_printf(_("Could not save: %s"), err->message);
    set_status(app, msg);
    if (app->background)
        notify(ok ? _("Screenshot saved") : _("Screenshot failed"), ok ? path : err->message,
               ok ? "camera-photo" : "dialog-error");
    if (err)
        g_error_free(err);
    g_free(msg);
    g_free(path);
    return ok;
}

static void on_save(GtkWidget *w, KsApp *app)
{
    (void)w;
    save_auto(app);
}

/* ---- watching the file while an editor has it ---------------------------- */

static void edit_watch_stop(KsApp *app)
{
    if (app->edit_reload) {
        g_source_remove(app->edit_reload);
        app->edit_reload = 0;
    }
    if (app->edit_mon) {
        g_file_monitor_cancel(app->edit_mon);
        g_object_unref(app->edit_mon);
        app->edit_mon = NULL;
    }
}

static gboolean edit_reload_now(gpointer data)
{
    KsApp *app = data;
    app->edit_reload = 0;
    if (!app->shot_path)
        return FALSE;
    GdkPixbuf *pb = gdk_pixbuf_new_from_file(app->shot_path, NULL);
    if (!pb)
        return FALSE;     /* half written; the next change tries again */
    if (app->shot)
        g_object_unref(app->shot);
    app->shot = pb;
    update_preview(app);
    update_sensitivity(app);
    set_status(app, _("Reloaded after editing"));
    return FALSE;
}

/* The editors replace the file as often as they rewrite it, so a rename or
 * a creation counts too. Bursts of events become one reload. */
static void on_edit_file_event(GFileMonitor *m, GFile *f, GFile *other, GFileMonitorEvent ev, KsApp *app)
{
    (void)m; (void)f; (void)other;
    if (ev != G_FILE_MONITOR_EVENT_CHANGES_DONE_HINT && ev != G_FILE_MONITOR_EVENT_CREATED &&
        ev != G_FILE_MONITOR_EVENT_RENAMED && ev != G_FILE_MONITOR_EVENT_MOVED_IN)
        return;
    if (app->edit_reload)
        g_source_remove(app->edit_reload);
    app->edit_reload = g_timeout_add(300, edit_reload_now, app);
}

/* inotify through GIO: nothing is read or polled, and it only exists from
 * the Edit click until another shot replaces this one. */
static void edit_watch_start(KsApp *app)
{
    edit_watch_stop(app);
    GFile *f = g_file_new_for_path(app->shot_path);
    app->edit_mon = g_file_monitor_file(f, G_FILE_MONITOR_WATCH_MOVES, NULL, NULL);
    g_object_unref(f);
    if (app->edit_mon)
        g_signal_connect(app->edit_mon, "changed", G_CALLBACK(on_edit_file_event), app);
}

/* Opens the shot in the user's editor, saving it first when it has not been
 * (the editor works on a file). The editor is a command line the file is
 * appended to; empty, it is the default application for the image type. */
static void on_edit(GtkWidget *w, KsApp *app)
{
    (void)w;
    if (!app->shot)
        return;
    if (!app->shot_path && !save_auto(app))
        return;
    GError *err = NULL;
    gboolean ok;
    const char *ed = app->cfg->editor;
    if (ed && *ed) {
        char *quoted = g_shell_quote(app->shot_path);
        char *full = g_strdup_printf("%s %s", ed, quoted);
        ok = g_spawn_command_line_async(full, &err);
        g_free(full);
        g_free(quoted);
    } else {
        GFile *f = g_file_new_for_path(app->shot_path);
        char *uri = g_file_get_uri(f);
        ok = g_app_info_launch_default_for_uri(uri, NULL, &err);
        g_free(uri);
        g_object_unref(f);
    }
    if (!ok) {
        char *msg = g_strdup_printf(_("Could not open the editor: %s"), err ? err->message : "?");
        set_status(app, msg);
        g_free(msg);
    } else {
        set_status(app, _("Opened in the editor"));
        edit_watch_start(app);
    }
    if (err)
        g_error_free(err);
}

static void on_save_as(GtkWidget *w, KsApp *app)
{
    (void)w;
    GtkWidget *dlg = gtk_file_chooser_dialog_new(_("Save Screenshot"), GTK_WINDOW(app->win),
                                                 GTK_FILE_CHOOSER_ACTION_SAVE,
                                                 GTK_STOCK_CANCEL, GTK_RESPONSE_CANCEL,
                                                 GTK_STOCK_SAVE, GTK_RESPONSE_ACCEPT, NULL);
    gtk_file_chooser_set_do_overwrite_confirmation(GTK_FILE_CHOOSER(dlg), TRUE);
    char *suggest = unique_path(app->cfg->shot_dir, app->cfg->name_pattern, format_ext(app->cfg->shot_format));
    char *dir = g_path_get_dirname(suggest), *base = g_path_get_basename(suggest);
    gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(dlg), app->last_dir ? app->last_dir : dir);
    gtk_file_chooser_set_current_name(GTK_FILE_CHOOSER(dlg), base);
    g_free(suggest);
    g_free(dir);
    g_free(base);
    if (gtk_dialog_run(GTK_DIALOG(dlg)) == GTK_RESPONSE_ACCEPT) {
        char *path = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dlg));
        /* the format follows the extension the user typed */
        const char *dot = strrchr(path, '.');
        const char *fmt = app->cfg->shot_format;
        if (dot) {
            if (!g_ascii_strcasecmp(dot, ".jpg") || !g_ascii_strcasecmp(dot, ".jpeg")) fmt = "jpeg";
            else if (!g_ascii_strcasecmp(dot, ".png")) fmt = "png";
            else if (!g_ascii_strcasecmp(dot, ".bmp")) fmt = "bmp";
            else if (!g_ascii_strcasecmp(dot, ".tif") || !g_ascii_strcasecmp(dot, ".tiff")) fmt = "tiff";
            else if (!g_ascii_strcasecmp(dot, ".webp")) fmt = "webp";
        }
        GError *err = NULL;
        char *msg = save_to(app, path, fmt, &err) ? g_strdup_printf(_("Saved to %s"), path)
                                                  : g_strdup_printf(_("Could not save: %s"), err->message);
        set_status(app, msg);
        g_free(msg);
        if (err)
            g_error_free(err);
        g_free(path);
    }
    gtk_widget_destroy(dlg);
}

static void on_copy(GtkWidget *w, KsApp *app)
{
    (void)w;
    if (!app->shot)
        return;
    gtk_clipboard_set_image(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD), app->shot);
    set_status(app, _("Copied to the clipboard"));
}

static void on_open_folder(GtkWidget *w, KsApp *app)
{
    (void)w;
    char *dir;
    if (app->tab == KS_TAB_RECORD)
        dir = app->last_video_dir ? g_strdup(app->last_video_dir) : ks_config_expand_dir(app->cfg->video_dir);
    else
        dir = app->last_dir ? g_strdup(app->last_dir) : ks_config_expand_dir(app->cfg->shot_dir);
    g_mkdir_with_parents(dir, 0755);
    char *uri = g_filename_to_uri(dir, NULL, NULL);
    if (uri)
        gtk_show_uri(NULL, uri, GDK_CURRENT_TIME, NULL);
    g_free(uri);
    g_free(dir);
}

/* ---- taking a shot ------------------------------------------------------- */

typedef struct { KsApp *app; KsArea area; char *output; gboolean record; GdkPixbuf *frozen; } Pending;

/* saved_path/save_error: the early capture already saved it (or tried),
 * before the window existed; both NULL, saving happens here as before. */
static void shot_ready(KsApp *app, GdkPixbuf *pb, const char *saved_path, const char *save_error)
{
    app->busy = FALSE;
    if (app->shot)
        g_object_unref(app->shot);
    app->shot = pb;
    edit_watch_stop(app);
    g_free(app->shot_path);
    app->shot_path = g_strdup(saved_path);
    if (saved_path) {
        g_free(app->last_dir);
        app->last_dir = g_path_get_dirname(saved_path);
    }
    set_status(app, pb ? NULL : _("The screen could not be read"));
    if (pb && app->cfg->auto_copy)
        on_copy(NULL, app);
    if (pb && (saved_path || save_error)) {
        char *msg = saved_path ? g_strdup_printf(_("Saved to %s"), saved_path)
                               : g_strdup_printf(_("Could not save: %s"), save_error);
        set_status(app, msg);
        if (app->background)
            notify(saved_path ? _("Screenshot saved") : _("Screenshot failed"),
                   saved_path ? saved_path : save_error,
                   saved_path ? "camera-photo" : "dialog-error");
        g_free(msg);
    } else if (pb && (app->cfg->auto_save || app->background)) {
        save_auto(app);
    }
    if (app->background) {
        /* a recording in progress keeps the process (its end quits it);
         * otherwise the clipboard owner has to outlive the copy a little,
         * for a clipboard manager (kimemory) to take it */
        if (!ks_rec_active())
            g_timeout_add(app->cfg->auto_copy ? 1500 : 0, (GSourceFunc)gtk_main_quit, NULL);
        return;
    }
    update_preview(app);
    update_sensitivity(app);
    gtk_window_present(GTK_WINDOW(app->win));
}

static void start_recording(KsApp *app, const KsRect *r);

static void region_done(gboolean ok, const KsRect *r, void *data)
{
    Pending *p = data;
    KsApp *app = p->app;
    KsRect rr = *r;
    if (!ok || !ks_rect_clip_to_screen(&rr)) {
        app->busy = FALSE;
        live_sync(app);
        if (app->background && !ks_rec_active())
            gtk_main_quit();
        else if (!ks_rec_active())
            gtk_window_present(GTK_WINDOW(app->win));
    } else if (p->record) {
        app->busy = FALSE;
        start_recording(app, &rr);
    } else {
        /* crop the frozen frame: it is what the user saw while selecting */
        GdkPixbuf *sub = gdk_pixbuf_new_subpixbuf(p->frozen, rr.x, rr.y, rr.w, rr.h);
        shot_ready(app, gdk_pixbuf_copy(sub), NULL, NULL);
        g_object_unref(sub);
    }
    g_object_unref(p->frozen);
    g_free(p->output);
    g_free(p);
}

static gboolean do_capture(gpointer data)
{
    Pending *p = data;
    KsApp *app = p->app;
    if (p->area == KS_AREA_REGION) {
        KsRect full;
        ks_area_rect(KS_AREA_FULL, FALSE, &full);
        GdkPixbuf *frozen = ks_grab_rect(&full, p->record ? FALSE : app->cfg->pointer);
        if (!frozen) {
            g_free(p->output);
            g_free(p);
            shot_ready(app, NULL, NULL, NULL);
            return FALSE;
        }
        p->frozen = frozen;
        ks_region_select(frozen, region_done, p);
        return FALSE;
    }
    KsRect r;
    area_rect(p->area, p->output, app->cfg->decorations, 0, &r);
    g_free(p->output);
    if (p->record) {
        app->busy = FALSE;
        start_recording(app, &r);
    } else {
        shot_ready(app, ks_grab_rect(&r, app->cfg->pointer), NULL, NULL);
    }
    g_free(p);
    return FALSE;
}

/* ---- the shot before the window ------------------------------------------ */

/* Called from main() on a fresh launch with no delay, with only GDK
 * initialized: nothing here may touch GTK. The config is already loaded --
 * it has to be, it says which area to grab and where a saved shot goes --
 * so auto_save is known too, and a shot that is not to be saved is never
 * written to disk just to be deleted again. */
void ks_early_shot_take(KsConfig *cfg, int area, gboolean background, KsEarlyShot *out)
{
    memset(out, 0, sizeof(*out));
    if (area >= 0 && area < KS_AREA_N)
        cfg->area = area;
    out->region = cfg->area == KS_AREA_REGION;
    if (out->region) {
        /* freeze the screen now; the crop -- the actual shot -- is only
         * known once the user has dragged over the frozen frame, and the
         * full screen is not written to disk in the meantime */
        KsRect full;
        ks_area_rect(KS_AREA_FULL, FALSE, &full);
        out->shot = ks_grab_rect(&full, cfg->pointer);
        return;
    }
    KsRect r;
    area_rect(cfg->area, cfg->output, cfg->decorations, 0, &r);
    out->shot = ks_grab_rect(&r, cfg->pointer);
    if (out->shot && (cfg->auto_save || background)) {
        char *path = unique_path(cfg->shot_dir, cfg->name_pattern, format_ext(cfg->shot_format));
        GError *err = NULL;
        if (save_pixbuf(cfg, out->shot, path, cfg->shot_format, &err)) {
            out->saved_path = path;
        } else {
            out->save_error = g_strdup(err->message);
            g_error_free(err);
            g_free(path);
        }
    }
}

static gboolean clear_busy(gpointer data)
{
    ((KsApp *)data)->busy = FALSE;
    return FALSE;
}

void ks_app_early_shot(KsApp *app, KsEarlyShot *out, gboolean background)
{
    gtk_notebook_set_current_page(GTK_NOTEBOOK(app->notebook), KS_TAB_SHOT);
    app->background = background;    /* the window has never been shown */
    if (out->region && out->shot) {
        app->busy = TRUE;
        live_sync(app);
        Pending *p = g_new0(Pending, 1);
        p->app = app;
        p->area = KS_AREA_REGION;
        p->frozen = out->shot;
        out->shot = NULL;
        ks_region_select(p->frozen, region_done, p);
        return;
    }
    shot_ready(app, out->shot, out->saved_path, out->save_error);
    out->shot = NULL;
    /* A command forwarded while the early shot was being taken is still
     * sitting in the socket, unread: stay busy until the main loop has
     * had it, so it is ignored exactly as one arriving during a normal
     * capture is, instead of taking a second shot. The socket watch runs
     * before this idle. */
    app->busy = TRUE;
    g_idle_add(clear_busy, app);
}

void ks_app_command(KsApp *app, KsCmdKind kind, int area, gboolean background)
{
    if (kind == KS_CMD_RECORD && ks_rec_active()) {
        ks_rec_stop();
        return;
    }
    if (app->busy)
        return;
    gboolean record = kind == KS_CMD_RECORD;
    /* the window comes back on the tab of what was asked for */
    gtk_notebook_set_current_page(GTK_NOTEBOOK(app->notebook), record ? KS_TAB_RECORD : KS_TAB_SHOT);
    if (area >= 0 && area < KS_AREA_N) {
        *(record ? &app->cfg->rec_area : &app->cfg->area) = area;
        fill_area_combo(app, record);
        if (record)
            refresh_preview_fps(app);
        ks_config_save(app->cfg);
    }
    /* a second `kishot -b` while the window is open still shows it */
    app->background = background && !gtk_widget_get_visible(app->win);
    app->busy = TRUE;
    live_sync(app);
    gboolean was_visible = gtk_widget_get_visible(app->win);
    /* With the compositor drawing pictures that leave our windows out
     * (HIDE_PID), there is nothing to hide and nothing to wait for. */
    gboolean ours_hidden = ks_capture_hides_own_windows();
    if (g_getenv("KISHOT_DEBUG"))
        fprintf(stderr, "kishot: capture: own windows %s\n", ours_hidden ? "left out by the compositor" : "hidden around the shot");
    /* A recording keeps the window unless asked to hide it: the stop button
     * is in it. Hidden or not, a region is picked over a frozen screen. */
    gboolean keep = record && !app->cfg->hide_on_record && app->cfg->rec_area != KS_AREA_REGION;
    if (keep) {
        /* nothing to hide, nothing to wait for */
    } else if (!ours_hidden) {
        gtk_widget_hide(app->win);
        gdk_flush();
    } else if (app->background) {
        gtk_widget_hide(app->win);      /* -b: it was not on screen to begin with */
        gdk_flush();
    }
    Pending *p = g_new0(Pending, 1);
    p->app = app;
    p->area = record ? app->cfg->rec_area : app->cfg->area;
    p->output = g_strdup(record ? app->cfg->rec_output : app->cfg->output);
    p->record = record;
    /* give the compositor time to repaint without our window, plus the delay */
    int ms = (was_visible && !ours_hidden && !keep ? 300 : 0) + (p->record ? 0 : app->cfg->delay * 1000);
    if (ms)
        g_timeout_add(ms, do_capture, p);
    else
        g_idle_add(do_capture, p);
}

static void on_new_shot(GtkWidget *w, KsApp *app)
{
    (void)w;
    ks_app_command(app, KS_CMD_SHOT, -1, FALSE);
}

/* ---- recording ----------------------------------------------------------- */

static void refresh_rec_ui(KsApp *app)
{
    if (ks_rec_active()) {
        int s = (int)ks_rec_elapsed();
        char *label = g_strdup_printf(_("Stop (%d:%02d)"), s / 60, s % 60);
        gtk_button_set_label(GTK_BUTTON(app->rec_button), label);
        char *tip = g_strdup_printf(_("Recording %d:%02d -- click to stop\n%s"), s / 60, s % 60,
                                    ks_rec_method() ? ks_rec_method() : "");
        ks_tray_set_tooltip(tip);
        g_free(tip);
        g_free(label);
    } else {
        gtk_button_set_label(GTK_BUTTON(app->rec_button), _("Record"));
    }
}

static gboolean rec_tick(gpointer data)
{
    refresh_rec_ui(data);
    return TRUE;
}

static void on_tray_activate(void *app)
{
    (void)app;
    ks_rec_stop();
}

static void rec_finished(const char *path, const char *error, void *data)
{
    KsApp *app = data;
    if (app->rec_timer)
        g_source_remove(app->rec_timer);
    app->rec_timer = 0;
    ks_tray_hide();
    refresh_rec_ui(app);
    char *msg = path ? g_strdup_printf(_("Recording saved to %s"), path)
                     : g_strdup_printf(_("Recording failed: %s"), error ? error : "?");
    g_printerr("kishot: %s\n", msg);
    set_status(app, msg);
    notify(path ? _("Recording saved") : _("Recording failed"), path ? path : error,
           path ? "video-x-generic" : "dialog-error");
    g_free(msg);
    if (path) {
        g_free(app->last_video_dir);
        app->last_video_dir = g_path_get_dirname(path);
    }
    live_sync(app);
    if (app->background) {
        /* started with -b: no window, before or after */
        if (gtk_main_level())
            gtk_main_quit();
        return;
    }
    gtk_window_present(GTK_WINDOW(app->win));
}

static void start_recording(KsApp *app, const KsRect *r)
{
    const char *ext = app->cfg->container;
    char *path = unique_path(app->cfg->video_dir, app->cfg->name_pattern, ext);
    /* the pattern defaults to "Screenshot_..."; recordings read better as such */
    if (g_str_has_prefix(app->cfg->name_pattern, "Screenshot_") ||
        g_str_has_prefix(app->cfg->name_pattern, "Kishot_")) {
        g_free(path);
        path = unique_path(app->cfg->video_dir, "Recording_%Y%m%d_%H%M%S", ext);
    }
    char *error = NULL;
    KsConfig rec_cfg = *app->cfg;
    if (rec_cfg.fps <= 0) {
        rec_cfg.fps = ks_refresh_rate_for_rect(r);
        if (rec_cfg.fps <= 0)
            rec_cfg.fps = 30;
        g_printerr("kishot: fps Auto -> %d\n", rec_cfg.fps);
    }
    if (!ks_rec_start(&rec_cfg, r, path, rec_finished, app, &error)) {
        char *msg = g_strdup_printf(_("Recording failed: %s"), error ? error : "?");
        g_printerr("kishot: %s\n", msg);
        set_status(app, msg);
        notify(_("Recording failed"), error ? error : "?", "dialog-error");
        g_free(msg);
        g_free(error);
        g_free(path);
        live_sync(app);
        if (app->background)
            gtk_main_quit();
        else
            gtk_window_present(GTK_WINDOW(app->win));
        return;
    }
    g_free(path);
    g_printerr("kishot: recording %dx%d+%d+%d via %s\n", r->w, r->h, r->x, r->y, ks_rec_method());
    ks_tray_show(on_tray_activate, app);
    app->rec_timer = g_timeout_add_seconds(1, rec_tick, app);
    refresh_rec_ui(app);
}

static void on_record(GtkWidget *w, KsApp *app)
{
    (void)w;
    ks_app_command(app, KS_CMD_RECORD, -1, FALSE);
}

/* ---- option widgets ------------------------------------------------------ */

/* The Area list: Full screen, Current monitor, one row per connected monitor,
 * Active window, Rectangular region. Combo row <-> (area, output name): */
static void combo_to_area(KsApp *app, int idx, KsArea *area, char **output)
{
    int n = ks_monitor_count();
    if (idx < 0)
        return;
    if (idx >= 2 && idx < 2 + n) {
        char *name = ks_monitor_name(idx - 2);
        g_free(*output);
        *output = name;
        *area = KS_AREA_OUTPUT;
    } else {
        *area = idx < 2 ? (KsArea)idx : (KsArea)(idx - n);
    }
    (void)app;
}

static void fill_area_combo(KsApp *app, gboolean record)
{
    GtkComboBox *c = GTK_COMBO_BOX(record ? app->rec_area_combo : app->area_combo);
    KsArea area = record ? app->cfg->rec_area : app->cfg->area;
    const char *output = record ? app->cfg->rec_output : app->cfg->output;
    int n = ks_monitor_count(), active = 0;
    GtkTreeModel *m = gtk_combo_box_get_model(c);
    /* rebuilding must not look like the user picking rows */
    g_signal_handlers_block_matched(c, G_SIGNAL_MATCH_FUNC, 0, 0, NULL,
                                    record ? (gpointer)on_rec_area_changed : (gpointer)on_area_changed, NULL);
    gtk_list_store_clear(GTK_LIST_STORE(m));
    gtk_combo_box_append_text(c, _("Full screen (all monitors)"));
    gtk_combo_box_append_text(c, _("Current monitor"));
    for (int i = 0; i < n; i++) {
        GdkRectangle g;
        gdk_screen_get_monitor_geometry(gdk_screen_get_default(), i, &g);
        char *name = ks_monitor_name(i);
        /* "Monitor N" is the stand-in for a monitor without a connector name */
        char *label = g_str_has_prefix(name, "Monitor ")
            ? g_strdup_printf(_("Monitor %d (%dx%d)"), i + 1, g.width, g.height)
            : g_strdup_printf(_("Monitor %d: %s (%dx%d)"), i + 1, name, g.width, g.height);
        gtk_combo_box_append_text(c, label);
        /* a config from before RandR names saved "Monitor N" */
        char *legacy = g_strdup_printf("Monitor %d", i + 1);
        if (area == KS_AREA_OUTPUT && output && (!strcmp(output, name) || !strcmp(output, legacy)))
            active = 2 + i;
        g_free(legacy);
        g_free(label);
        g_free(name);
    }
    gtk_combo_box_append_text(c, _("Active window"));
    gtk_combo_box_append_text(c, _("Rectangular region"));
    if (area == KS_AREA_WINDOW || area == KS_AREA_REGION)
        active = area + n;
    else if (area == KS_AREA_FULL || area == KS_AREA_MONITOR)
        active = area;
    /* a monitor that is not connected: shown as the current one, which is
     * what a capture falls back to */
    else if (!active)
        active = KS_AREA_MONITOR;
    gtk_combo_box_set_active(c, active);
    g_signal_handlers_unblock_matched(c, G_SIGNAL_MATCH_FUNC, 0, 0, NULL,
                                      record ? (gpointer)on_rec_area_changed : (gpointer)on_area_changed, NULL);
}

static void on_monitors_changed(GdkScreen *scr, KsApp *app)
{
    (void)scr;
    fill_area_combo(app, FALSE);
    fill_area_combo(app, TRUE);
    refresh_preview_fps(app);
    update_preview(app);
}

static void on_area_changed(GtkComboBox *c, KsApp *app)
{
    combo_to_area(app, gtk_combo_box_get_active(c), &app->cfg->area, &app->cfg->output);
    update_sensitivity(app);
    ks_config_save(app->cfg);
}

static void on_rec_area_changed(GtkComboBox *c, KsApp *app)
{
    combo_to_area(app, gtk_combo_box_get_active(c), &app->cfg->rec_area, &app->cfg->rec_output);
    update_sensitivity(app);
    refresh_preview_fps(app);
    update_preview(app);
    ks_config_save(app->cfg);
}

/* one setting, a checkbox in each tab */
static void on_deco(GtkToggleButton *b, KsApp *app)
{
    app->cfg->decorations = gtk_toggle_button_get_active(b);
    GtkWidget *other = (GtkWidget *)b == app->deco_check ? app->rec_deco_check : app->deco_check;
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(other), app->cfg->decorations);
}

static void on_rec_physical(GtkToggleButton *b, KsApp *app)
{
    app->cfg->rec_physical = gtk_toggle_button_get_active(b);
    update_hint(app);
}

static void on_rec_preview(GtkToggleButton *b, KsApp *app)
{
    app->cfg->rec_preview = gtk_toggle_button_get_active(b);
    refresh_preview_fps(app);
    update_preview(app);
}

static void on_preview_fps_changed(GtkComboBox *c, KsApp *app)
{
    int idx = gtk_combo_box_get_active(c);
    if (idx < 0)
        return;
    app->cfg->rec_preview_divisor = idx + 1;
    ks_config_save(app->cfg);
    live_sync(app);
}

static void on_switch_page(GtkNotebook *nb, gpointer page, guint num, KsApp *app)
{
    (void)nb;
    (void)page;
    app->tab = num == 1 ? KS_TAB_RECORD : KS_TAB_SHOT;
    if (app->tab == KS_TAB_RECORD)
        refresh_preview_fps(app);
    update_preview(app);
    update_sensitivity(app);
}

static void on_map_changed(GtkWidget *w, KsApp *app)
{
    (void)w;
    live_sync(app);
}

static void on_toggle(GtkToggleButton *b, gboolean *field)
{
    *field = gtk_toggle_button_get_active(b);
}

static void on_delay(GtkSpinButton *s, KsApp *app)
{
    app->cfg->delay = gtk_spin_button_get_value_as_int(s);
}

static void refresh_caps(KsApp *app)
{
    const KsRecCaps *caps = ks_rec_probe(app->cfg);
    gtk_widget_set_sensitive(app->rec_button, caps->usable);
    gtk_widget_set_tooltip_text(app->rec_button, caps->usable ? NULL : caps->why_not);
    gboolean audio = caps->audio;
    gtk_widget_set_sensitive(app->sys_check, audio);
    gtk_widget_set_sensitive(app->mic_check, audio);
    const char *why = audio ? NULL : _("Recording sound needs libpulse");
    gtk_widget_set_tooltip_text(app->sys_check, why);
    gtk_widget_set_tooltip_text(app->mic_check, why);
    if (!caps->usable && !app->shot_path)
        set_status(app, caps->why_not);
}

static gboolean probe_idle(gpointer data)
{
    refresh_caps(data);
    return FALSE;
}

static void on_prefs(GtkWidget *w, KsApp *app)
{
    (void)w;
    ks_prefs_run(GTK_WINDOW(app->win), app->cfg, app->tab);
    ks_config_save(app->cfg);
    refresh_caps(app);
}

/* ---- censor list --------------------------------------------------------- */

static void censor_refresh(void *data)
{
    KsApp *app = data;
    gtk_list_store_clear(app->censor_store);
    GArray *a = ks_censor_marked();
    for (guint i = 0; i < a->len; i++) {
        unsigned long w = g_array_index(a, unsigned long, i);
        char *title = ks_censor_title(w);
        GtkTreeIter it;
        gtk_list_store_append(app->censor_store, &it);
        gtk_list_store_set(app->censor_store, &it, 0, title, 1, w, -1);
        g_free(title);
    }
    /* no compositor to leave the windows out of the picture: kishot paints
     * black over the marked ones itself */
    char *note = ks_capture_status();
    gtk_label_set_text(GTK_LABEL(app->censor_note), note);
    g_free(note);
}

static void on_censor_add(GtkWidget *w, KsApp *app)
{
    (void)w;
    gtk_widget_hide(app->win);
    gdk_flush();
    unsigned long picked = ks_censor_pick();
    gtk_window_present(GTK_WINDOW(app->win));
    if (picked)
        ks_censor_add(picked);
}

/* ---- window -------------------------------------------------------------- */

static gboolean on_delete(GtkWidget *w, GdkEvent *ev, KsApp *app)
{
    (void)ev;
    int ww, hh;
    gtk_window_get_size(GTK_WINDOW(w), &ww, &hh);
    app->cfg->win_w = ww;
    app->cfg->win_h = hh;
    app->cfg->pane_pos = gtk_paned_get_position(GTK_PANED(app->paned));
    ks_config_save(app->cfg);
    if (ks_rec_active()) {
        /* keep recording; the tray icon (or kishot --record) stops it */
        gtk_widget_hide(w);
        return TRUE;
    }
    gtk_main_quit();
    return TRUE;
}

/* Esc closes the window like the close button, except while a recording
 * is running or the shot on screen has not been saved yet: those are
 * the two things closing would lose. (Esc in the region selector and
 * in dialogs is theirs; it never reaches here.) */
static gboolean on_key_press(GtkWidget *w, GdkEventKey *ev, KsApp *app)
{
    if (ev->keyval != GDK_Escape)
        return FALSE;
    if (ks_rec_active())
        return TRUE;
    if (app->shot && !app->shot_path) {
        set_status(app, _("Screenshot not saved"));
        return TRUE;
    }
    return on_delete(w, NULL, app);
}

static GtkWidget *button(const char *label, const char *icon, GCallback cb, KsApp *app)
{
    GtkWidget *b = gtk_button_new_with_mnemonic(label);
    if (icon)
        gtk_button_set_image(GTK_BUTTON(b), gtk_image_new_from_icon_name(icon, GTK_ICON_SIZE_BUTTON));
    g_signal_connect(b, "clicked", cb, app);
    return b;
}

static GtkWidget *check(GtkWidget *box, const char *label, gboolean active)
{
    GtkWidget *c = gtk_check_button_new_with_mnemonic(label);
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(c), active);
    gtk_box_pack_start(GTK_BOX(box), c, FALSE, FALSE, 0);
    return c;
}

static GtkWidget *area_combo(GtkWidget *tbl, int row)
{
    GtkWidget *l = gtk_label_new_with_mnemonic(_("_Area:"));
    gtk_misc_set_alignment(GTK_MISC(l), 0, 0.5);
    gtk_table_attach(GTK_TABLE(tbl), l, 0, 1, row, row + 1, GTK_FILL, 0, 0, 0);
    GtkWidget *c = gtk_combo_box_new_text();
    gtk_label_set_mnemonic_widget(GTK_LABEL(l), c);
    gtk_table_attach(GTK_TABLE(tbl), c, 1, 2, row, row + 1, GTK_FILL | GTK_EXPAND, 0, 0, 0);
    return c;
}

static GtkWidget *section(const char *title)
{
    GtkWidget *l = gtk_label_new(NULL);
    char *m = g_markup_printf_escaped("<b>%s</b>", title);
    gtk_label_set_markup(GTK_LABEL(l), m);
    g_free(m);
    gtk_misc_set_alignment(GTK_MISC(l), 0, 0.5);
    return l;
}

KsApp *ks_app_new(KsConfig *cfg)
{
    KsApp *app = g_new0(KsApp, 1);
    app->cfg = cfg;
    app->preview_monitor = -1;
    app->win = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(app->win), "kishot");
    gtk_window_set_icon_name(GTK_WINDOW(app->win), "applets-screenshooter");
    gtk_window_set_role(GTK_WINDOW(app->win), "kishot");
    gtk_window_set_default_size(GTK_WINDOW(app->win), cfg->win_w, cfg->win_h);
    xis_winstate_restore(GTK_WINDOW(app->win), "kishot", XIS_WINSTATE_ALL);
    xis_winstate_track(GTK_WINDOW(app->win), "kishot", XIS_WINSTATE_ALL);
    g_signal_connect(app->win, "delete-event", G_CALLBACK(on_delete), app);
    g_signal_connect(app->win, "key-press-event", G_CALLBACK(on_key_press), app);
    g_signal_connect(gdk_screen_get_default(), "monitors-changed", G_CALLBACK(on_monitors_changed), app);

    /* after the default handlers, so gtk_widget_get_mapped() is up to date */
    g_signal_connect_after(app->win, "map", G_CALLBACK(on_map_changed), app);
    g_signal_connect_after(app->win, "unmap", G_CALLBACK(on_map_changed), app);

    GtkWidget *outer = gtk_vbox_new(FALSE, 6);
    gtk_container_set_border_width(GTK_CONTAINER(outer), 8);
    gtk_container_add(GTK_CONTAINER(app->win), outer);
    app->paned = gtk_hpaned_new();
    gtk_box_pack_start(GTK_BOX(outer), app->paned, TRUE, TRUE, 0);

    /* preview: growing the window grows it, not the options */
    GtkWidget *left = gtk_vbox_new(FALSE, 4);
    GtkWidget *frame = gtk_frame_new(NULL);
    gtk_frame_set_shadow_type(GTK_FRAME(frame), GTK_SHADOW_IN);
    app->preview = gtk_image_new();
    gtk_widget_set_size_request(app->preview, 240, 160);
    g_signal_connect(app->preview, "size-allocate", G_CALLBACK(on_preview_alloc), app);
    gtk_container_add(GTK_CONTAINER(frame), app->preview);
    gtk_box_pack_start(GTK_BOX(left), frame, TRUE, TRUE, 0);
    app->preview_hint = gtk_label_new(NULL);
    gtk_label_set_line_wrap(GTK_LABEL(app->preview_hint), TRUE);
    gtk_box_pack_start(GTK_BOX(left), app->preview_hint, FALSE, FALSE, 0);
    gtk_paned_pack1(GTK_PANED(app->paned), left, TRUE, FALSE);

    /* side panel */
    GtkWidget *side = gtk_vbox_new(FALSE, 6);
    gtk_widget_set_size_request(side, 250, -1);
    gtk_paned_pack2(GTK_PANED(app->paned), side, FALSE, FALSE);
    if (cfg->pane_pos > 0)
        gtk_paned_set_position(GTK_PANED(app->paned), cfg->pane_pos);

    app->notebook = gtk_notebook_new();
    gtk_box_pack_start(GTK_BOX(side), app->notebook, FALSE, FALSE, 0);

    /* Screenshot tab */
    GtkWidget *page = gtk_vbox_new(FALSE, 6);
    gtk_container_set_border_width(GTK_CONTAINER(page), 6);
    gtk_notebook_append_page(GTK_NOTEBOOK(app->notebook), page, gtk_label_new_with_mnemonic(_("Scr_eenshot")));
    GtkWidget *tbl = gtk_table_new(2, 2, FALSE);
    gtk_table_set_row_spacings(GTK_TABLE(tbl), 4);
    gtk_table_set_col_spacings(GTK_TABLE(tbl), 6);
    app->area_combo = area_combo(tbl, 0);
    fill_area_combo(app, FALSE);
    g_signal_connect(app->area_combo, "changed", G_CALLBACK(on_area_changed), app);
    GtkWidget *l = gtk_label_new_with_mnemonic(_("_Delay:"));
    gtk_misc_set_alignment(GTK_MISC(l), 0, 0.5);
    gtk_table_attach(GTK_TABLE(tbl), l, 0, 1, 1, 2, GTK_FILL, 0, 0, 0);
    app->delay_spin = gtk_spin_button_new_with_range(0, 60, 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(app->delay_spin), cfg->delay);
    gtk_label_set_mnemonic_widget(GTK_LABEL(l), app->delay_spin);
    g_signal_connect(app->delay_spin, "value-changed", G_CALLBACK(on_delay), app);
    gtk_table_attach(GTK_TABLE(tbl), app->delay_spin, 1, 2, 1, 2, GTK_FILL | GTK_EXPAND, 0, 0, 0);
    gtk_box_pack_start(GTK_BOX(page), tbl, FALSE, FALSE, 0);
    app->pointer_check = check(page, _("Include the mouse _pointer"), cfg->pointer);
    g_signal_connect(app->pointer_check, "toggled", G_CALLBACK(on_toggle), &cfg->pointer);
    app->deco_check = check(page, _("Include window _borders"), cfg->decorations);
    g_signal_connect(app->deco_check, "toggled", G_CALLBACK(on_deco), app);
    gtk_box_pack_end(GTK_BOX(page), button(_("_New Screenshot"), "camera-photo", G_CALLBACK(on_new_shot), app),
                     FALSE, FALSE, 0);

    /* Recording tab */
    page = gtk_vbox_new(FALSE, 6);
    gtk_container_set_border_width(GTK_CONTAINER(page), 6);
    gtk_notebook_append_page(GTK_NOTEBOOK(app->notebook), page, gtk_label_new_with_mnemonic(_("Reco_rding")));
    tbl = gtk_table_new(1, 2, FALSE);
    gtk_table_set_col_spacings(GTK_TABLE(tbl), 6);
    app->rec_area_combo = area_combo(tbl, 0);
    fill_area_combo(app, TRUE);
    g_signal_connect(app->rec_area_combo, "changed", G_CALLBACK(on_rec_area_changed), app);
    gtk_box_pack_start(GTK_BOX(page), tbl, FALSE, FALSE, 0);
    app->rec_pointer_check = check(page, _("Record the mouse _pointer"), cfg->rec_pointer);
    g_signal_connect(app->rec_pointer_check, "toggled", G_CALLBACK(on_toggle), &cfg->rec_pointer);
    app->rec_deco_check = check(page, _("Include window _borders"), cfg->decorations);
    g_signal_connect(app->rec_deco_check, "toggled", G_CALLBACK(on_deco), app);
    app->sys_check = check(page, _("_System sound"), cfg->audio_system);
    g_signal_connect(app->sys_check, "toggled", G_CALLBACK(on_toggle), &cfg->audio_system);
    app->mic_check = check(page, _("_Microphone"), cfg->audio_mic);
    g_signal_connect(app->mic_check, "toggled", G_CALLBACK(on_toggle), &cfg->audio_mic);
    GtkWidget *phys = check(page, _("Record at the screens' physical si_ze"), cfg->rec_physical);
    gtk_widget_set_tooltip_text(phys, _("A scaled screen is recorded at the monitor's real resolution "
                                        "instead of its logical size. Needs X-SCALE in the X server."));
    g_signal_connect(phys, "toggled", G_CALLBACK(on_rec_physical), app);
    app->rec_hide_check = check(page, _("_Hide this window while recording"), cfg->hide_on_record);
    g_signal_connect(app->rec_hide_check, "toggled", G_CALLBACK(on_toggle), &cfg->hide_on_record);
    app->rec_preview_check = check(page, _("Show a _live preview"), cfg->rec_preview);
    g_signal_connect(app->rec_preview_check, "toggled", G_CALLBACK(on_rec_preview), app);
    /* the preview's frame rate, only while the preview is on */
    GtkWidget *fps_row = gtk_hbox_new(FALSE, 6);
    GtkWidget *fps_label = gtk_label_new_with_mnemonic(_("Preview _frame rate:"));
    gtk_misc_set_alignment(GTK_MISC(fps_label), 0, 0.5);
    gtk_box_pack_start(GTK_BOX(fps_row), fps_label, FALSE, FALSE, 0);
    app->rec_preview_fps_combo = gtk_combo_box_new_text();
    gtk_label_set_mnemonic_widget(GTK_LABEL(fps_label), app->rec_preview_fps_combo);
    gtk_widget_set_tooltip_text(app->rec_preview_fps_combo,
                                _("Frame rate of the live preview, as a fraction of the lowest "
                                  "refresh rate of the screens being recorded"));
    gtk_box_pack_start(GTK_BOX(fps_row), app->rec_preview_fps_combo, TRUE, TRUE, 0);
    app->rec_preview_fps_row = gtk_alignment_new(0, 0.5, 1, 1);
    gtk_alignment_set_padding(GTK_ALIGNMENT(app->rec_preview_fps_row), 0, 0, 18, 0);
    gtk_container_add(GTK_CONTAINER(app->rec_preview_fps_row), fps_row);
    gtk_box_pack_start(GTK_BOX(page), app->rec_preview_fps_row, FALSE, FALSE, 0);
    g_signal_connect(app->rec_preview_fps_combo, "changed", G_CALLBACK(on_preview_fps_changed), app);
    refresh_preview_fps(app);
    gtk_widget_show_all(app->rec_preview_fps_row);
    gtk_widget_set_no_show_all(app->rec_preview_fps_row, TRUE);
    gtk_widget_set_visible(app->rec_preview_fps_row, cfg->rec_preview);
    app->rec_button = button(_("Record"), "media-record", G_CALLBACK(on_record), app);
    gtk_box_pack_end(GTK_BOX(page), app->rec_button, FALSE, FALSE, 0);
    g_signal_connect(app->notebook, "switch-page", G_CALLBACK(on_switch_page), app);

    gtk_box_pack_start(GTK_BOX(side), section(_("Hidden windows")), FALSE, FALSE, 4);
    app->censor_store = gtk_list_store_new(2, G_TYPE_STRING, G_TYPE_ULONG);
    app->censor_view = gtk_tree_view_new_with_model(GTK_TREE_MODEL(app->censor_store));
    gtk_tree_view_set_headers_visible(GTK_TREE_VIEW(app->censor_view), FALSE);
    GtkCellRenderer *cr = gtk_cell_renderer_text_new();
    g_object_set(cr, "ellipsize", PANGO_ELLIPSIZE_END, NULL);
    gtk_tree_view_append_column(GTK_TREE_VIEW(app->censor_view),
                                gtk_tree_view_column_new_with_attributes(NULL, cr, "text", 0, NULL));
    gtk_widget_set_tooltip_text(app->censor_view,
                                _("These windows are painted black in screenshots and recordings. "
                                  "The screen itself is not changed. To stop hiding one, untick "
                                  "\"Hide from screen capture\" in its title-bar menu."));
    GtkWidget *sw = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(sw), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_shadow_type(GTK_SCROLLED_WINDOW(sw), GTK_SHADOW_IN);
    gtk_container_add(GTK_CONTAINER(sw), app->censor_view);
    gtk_widget_set_size_request(sw, -1, 70);
    gtk_box_pack_start(GTK_BOX(side), sw, TRUE, TRUE, 0);
    GtkWidget *cb = gtk_hbox_new(TRUE, 4);
    gtk_box_pack_start(GTK_BOX(cb), button(_("_Hide a Window..."), "list-add", G_CALLBACK(on_censor_add), app),
                       TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(side), cb, FALSE, FALSE, 0);
    app->censor_note = gtk_label_new(NULL);
    gtk_misc_set_alignment(GTK_MISC(app->censor_note), 0, 0.5);
    gtk_label_set_ellipsize(GTK_LABEL(app->censor_note), PANGO_ELLIPSIZE_END);
    gtk_box_pack_start(GTK_BOX(side), app->censor_note, FALSE, FALSE, 0);

    /* bottom bar */
    GtkWidget *bar = gtk_hbox_new(FALSE, 6);
    gtk_box_pack_start(GTK_BOX(outer), bar, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(bar), button(_("Settings"), "preferences-system", G_CALLBACK(on_prefs), app),
                       FALSE, FALSE, 0);
    app->status = gtk_label_new(NULL);
    gtk_misc_set_alignment(GTK_MISC(app->status), 0, 0.5);
    gtk_label_set_ellipsize(GTK_LABEL(app->status), PANGO_ELLIPSIZE_MIDDLE);
    gtk_box_pack_start(GTK_BOX(bar), app->status, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(bar), button(_("_Open Folder"), "folder", G_CALLBACK(on_open_folder), app),
                       FALSE, FALSE, 0);
    app->copy_button = button(_("_Copy"), "edit-copy", G_CALLBACK(on_copy), app);
    gtk_box_pack_start(GTK_BOX(bar), app->copy_button, FALSE, FALSE, 0);
    app->edit_button = button(_("_Edit"), "document-edit", G_CALLBACK(on_edit), app);
    gtk_widget_set_tooltip_text(app->edit_button, _("Open the screenshot in an image editor (set in Settings), "
                                                    "to annotate it before sending"));
    gtk_box_pack_start(GTK_BOX(bar), app->edit_button, FALSE, FALSE, 0);
    app->saveas_button = button(_("Save _As..."), "document-save-as", G_CALLBACK(on_save_as), app);
    gtk_box_pack_start(GTK_BOX(bar), app->saveas_button, FALSE, FALSE, 0);
    app->save_button = button(_("_Save"), "document-save", G_CALLBACK(on_save), app);
    gtk_box_pack_start(GTK_BOX(bar), app->save_button, FALSE, FALSE, 0);

    gtk_widget_show_all(outer);
    update_preview(app);
    update_sensitivity(app);
    ks_censor_init(censor_refresh, app);
    /* loading the plugin and asking ffmpeg/VAAPI what they can do takes a
     * moment; never before the first shot */
    g_timeout_add(400, probe_idle, app);
    return app;
}
