/* kizip - archive manager for KiDesktop (GTK2), in the spirit of Ark.
 *
 * Zip only for now, over the external zip/unzip tools -- no new
 * library dependency. Opening lists the contents, Extract asks a
 * destination (and what to do about existing files), Compress asks a
 * name. Long operations run in a child process and report progress
 * through the desktop's job server (shared/xis_jobview, so they show
 * in the xispanel like a kifiles copy), falling back to a progress
 * dialog when no server answers. kizip also installs the kifiles
 * service menus that call the command line below.
 */
#include <gtk/gtk.h>
#include <gio/gio.h>
#include <glib/gstdio.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../shared/xis_i18n.h"
#include "../shared/xis_jobview.h"

#define KIZIP_VERSION "0.2.0"

enum { COL_NAME, COL_SIZE, COL_MODIFIED, COL_N };

typedef struct {
    GtkWidget *win;
    GtkWidget *view;
    GtkListStore *store;
    GtkWidget *status;
    GtkWidget *extract_btn;
    char *archive;              /* currently open archive, or NULL */
    int entries;
    gboolean quit_when_done;    /* CLI modes: no main window interaction */
} App;

/* --- running a child with line-by-line output ------------------------- */

typedef void (*LineFunc)(const char *line, gpointer data);
typedef void (*DoneFunc)(int status, const char *output, gpointer data);

typedef struct {
    GPid pid;
    GString *output;
    LineFunc on_line;
    DoneFunc on_done;
    gpointer data;
    int watches;
    int status;
    gboolean child_done;
} Runner;

static void runner_maybe_done(Runner *r)
{
    if (!r->child_done || r->watches > 0)
        return;
    DoneFunc done = r->on_done;
    gpointer data = r->data;
    int status = r->status;
    char *output = g_string_free(r->output, FALSE);
    g_free(r);
    done(status, output, data);
    g_free(output);
}

static gboolean on_runner_io(GIOChannel *ch, GIOCondition cond, gpointer data)
{
    Runner *r = data;
    char *line = NULL;
    gsize len = 0;
    GIOStatus st;
    while ((st = g_io_channel_read_line(ch, &line, &len, NULL, NULL)) == G_IO_STATUS_NORMAL) {
        g_string_append(r->output, line);
        g_strchomp(line);
        if (r->on_line)
            r->on_line(line, r->data);
        g_free(line);
        line = NULL;
    }
    if (cond & (G_IO_HUP | G_IO_ERR) || st == G_IO_STATUS_EOF) {
        r->watches--;
        runner_maybe_done(r);
        return FALSE;
    }
    return TRUE;
}

static void on_runner_child(GPid pid, int status, gpointer data)
{
    Runner *r = data;
    r->status = status;
    r->child_done = TRUE;
    g_spawn_close_pid(pid);
    runner_maybe_done(r);
}

/* argv is NULL-terminated; cwd may be NULL. Returns the Runner (for
 * cancelling) or NULL when the program could not start. */
static Runner *run_async(char **argv, const char *cwd, LineFunc on_line, DoneFunc on_done, gpointer data)
{
    GPid pid;
    int out_fd, err_fd;
    GError *err = NULL;
    if (!g_spawn_async_with_pipes(cwd, argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_DO_NOT_REAP_CHILD,
                                  NULL, NULL, &pid, NULL, &out_fd, &err_fd, &err)) {
        char *msg = g_strdup_printf("%s: %s", argv[0], err->message);
        g_error_free(err);
        on_done(-1, msg, data);
        g_free(msg);
        return NULL;
    }
    Runner *r = g_new0(Runner, 1);
    r->pid = pid;
    r->output = g_string_new(NULL);
    r->on_line = on_line;
    r->on_done = on_done;
    r->data = data;
    r->watches = 2;
    int fds[2] = { out_fd, err_fd };
    for (int i = 0; i < 2; i++) {
        GIOChannel *ch = g_io_channel_unix_new(fds[i]);
        g_io_channel_set_encoding(ch, NULL, NULL);
        g_io_channel_set_flags(ch, G_IO_FLAG_NONBLOCK, NULL);
        g_io_add_watch(ch, G_IO_IN | G_IO_HUP | G_IO_ERR, on_runner_io, r);
        g_io_channel_unref(ch);
    }
    g_child_watch_add(pid, on_runner_child, r);
    return r;
}

static void runner_cancel(Runner *r)
{
    if (r && !r->child_done)
        kill(r->pid, SIGTERM);
}

/* --- progress dialog --------------------------------------------------- */

typedef struct Job Job;
static void job_show_dialog(Job *j);

struct Job {
    App *app;
    GtkWidget *dialog;          /* NULL while the job server shows it */
    GtkWidget *bar;
    GtkWidget *label;
    XisJobView *view;
    Runner *runner;
    int total;                  /* entries expected, 0 = unknown */
    int done;
    gboolean cancelled;
    void (*on_finish)(int status, const char *output, gpointer data);
    gpointer finish_data;
    char *title;
};

static void job_line(const char *line, gpointer data)
{
    Job *j = data;
    const char *colon = strchr(line, ':');
    if (!colon)
        return;
    const char *name = colon + 1;
    while (*name == ' ')
        name++;
    if (!*name)
        return;
    j->done++;
    if (j->view) {
        int percent = j->total > 0 ? CLAMP(j->done * 100 / j->total, 0, 100) : -1;
        xis_jobview_update(j->view, name, percent, j->done, j->total, FALSE, FALSE, NULL, NULL);
        if (xis_jobview_lost(j->view)) {
            xis_jobview_free(j->view);
            j->view = NULL;
            job_show_dialog(j);
        }
    }
    if (j->dialog) {
        gtk_label_set_text(GTK_LABEL(j->label), name);
        if (j->total > 0)
            gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(j->bar),
                                          CLAMP((double)j->done / j->total, 0.0, 1.0));
        else
            gtk_progress_bar_pulse(GTK_PROGRESS_BAR(j->bar));
    }
}

static void job_done(int status, const char *output, gpointer data)
{
    Job *j = data;
    if (j->view) {
        gboolean ok = status == 0 || (WIFEXITED(status) && WEXITSTATUS(status) <= 1);
        xis_jobview_finish(j->view, j->cancelled ? 1 : ok ? 0 : 100,
                           ok || j->cancelled ? NULL : _("The operation failed"));
        j->view = NULL;
    }
    if (j->dialog)
        gtk_widget_destroy(j->dialog);
    if (j->on_finish)
        j->on_finish(j->cancelled ? -2 : status, output, j->finish_data);
    g_free(j->title);
    g_free(j);
}

static void on_job_cancel(GtkButton *b, gpointer data)
{
    (void)b;
    Job *j = data;
    j->cancelled = TRUE;
    runner_cancel(j->runner);
}

static void job_show_dialog(Job *j)
{
    j->dialog = gtk_dialog_new_with_buttons(j->title, j->app->win ? GTK_WINDOW(j->app->win) : NULL,
                                            GTK_DIALOG_DESTROY_WITH_PARENT, NULL);
    GtkWidget *box = gtk_dialog_get_content_area(GTK_DIALOG(j->dialog));
    gtk_box_set_spacing(GTK_BOX(box), 6);
    gtk_container_set_border_width(GTK_CONTAINER(box), 12);
    j->label = gtk_label_new("");
    gtk_misc_set_alignment(GTK_MISC(j->label), 0.0, 0.5);
    gtk_label_set_ellipsize(GTK_LABEL(j->label), PANGO_ELLIPSIZE_MIDDLE);
    gtk_widget_set_size_request(j->label, 420, -1);
    gtk_box_pack_start(GTK_BOX(box), j->label, FALSE, FALSE, 0);
    j->bar = gtk_progress_bar_new();
    gtk_box_pack_start(GTK_BOX(box), j->bar, FALSE, FALSE, 0);
    GtkWidget *cancel = gtk_button_new_from_stock(GTK_STOCK_CANCEL);
    g_signal_connect(cancel, "clicked", G_CALLBACK(on_job_cancel), j);
    gtk_dialog_add_action_widget(GTK_DIALOG(j->dialog), cancel, GTK_RESPONSE_CANCEL);
    gtk_widget_show_all(j->dialog);
}

/* Cancel/pause from the xispanel job view. */
static void on_view_request(XisJobViewRequest what, gpointer data)
{
    Job *j = data;
    if (what == XIS_JOBVIEW_CANCEL) {
        j->cancelled = TRUE;
        runner_cancel(j->runner);
    } else if (j->runner && !j->runner->child_done) {
        kill(j->runner->pid, what == XIS_JOBVIEW_SUSPEND ? SIGSTOP : SIGCONT);
    }
}

/* Runs argv reporting progress through the desktop's job server when
 * one answers, else in a dialog. on_finish gets the wait status
 * (-1 could not start, -2 cancelled) and everything the tool printed. */
static void job_run(App *app, const char *title, char **argv, const char *cwd, int total,
                    void (*on_finish)(int, const char *, gpointer), gpointer finish_data)
{
    Job *j = g_new0(Job, 1);
    j->app = app;
    j->total = total;
    j->on_finish = on_finish;
    j->finish_data = finish_data;
    j->title = g_strdup(title);
    j->view = xis_jobview_new("kizip", "kizip", title, on_view_request, j);
    if (!j->view)
        job_show_dialog(j);
    j->runner = run_async(argv, cwd, job_line, job_done, j);
}

static void show_error(App *app, const char *title, const char *detail)
{
    GtkWidget *d = gtk_message_dialog_new(app->win ? GTK_WINDOW(app->win) : NULL,
                                          GTK_DIALOG_DESTROY_WITH_PARENT, GTK_MESSAGE_ERROR,
                                          GTK_BUTTONS_OK, "%s", title);
    if (detail && *detail)
        gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(d), "%s", detail);
    gtk_dialog_run(GTK_DIALOG(d));
    gtk_widget_destroy(d);
}

/* Last lines of a tool's output, for error dialogs. */
static char *output_tail(const char *output)
{
    if (!output)
        return g_strdup("");
    const char *p = output + strlen(output);
    int lines = 0;
    while (p > output && lines < 6) {
        p--;
        if (*p == '\n')
            lines++;
    }
    if (*p == '\n')
        p++;
    return g_strstrip(g_strdup(p));
}

/* --- listing ------------------------------------------------------------ */

/* Parses `unzip -l` output into the list store. Returns entry count,
 * or -1 when the archive could not be listed. */
static int parse_listing(App *app, const char *output)
{
    gtk_list_store_clear(app->store);
    int count = 0;
    gint64 total = 0;
    char **lines = g_strsplit(output, "\n", -1);
    for (int i = 0; lines[i]; i++) {
        long long length;
        char date[16], time_[16];
        int consumed = 0;
        if (sscanf(lines[i], " %lld %15s %15s %n", &length, date, time_, &consumed) != 3)
            continue;
        if (!strchr(date, '-') || consumed == 0 || !lines[i][consumed])
            continue;
        char *size = g_format_size_full(length, G_FORMAT_SIZE_IEC_UNITS);
        char *modified = g_strdup_printf("%s %s", date, time_);
        GtkTreeIter iter;
        gtk_list_store_append(app->store, &iter);
        gtk_list_store_set(app->store, &iter, COL_NAME, lines[i] + consumed,
                           COL_SIZE, size, COL_MODIFIED, modified, -1);
        g_free(size);
        g_free(modified);
        count++;
        total += length;
    }
    g_strfreev(lines);
    if (count > 0) {
        char *size = g_format_size_full(total, G_FORMAT_SIZE_IEC_UNITS);
        char *msg = g_strdup_printf(_("%d items, %s uncompressed"), count, size);
        gtk_label_set_text(GTK_LABEL(app->status), msg);
        g_free(size);
        g_free(msg);
    }
    app->entries = count;
    return count;
}

static gboolean load_archive(App *app, const char *path)
{
    char *argv[] = { "unzip", "-l", "--", (char *)path, NULL };
    char *out = NULL, *err_out = NULL;
    int status = 0;
    GError *err = NULL;
    if (!g_spawn_sync(NULL, argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, &out, &err_out, &status, &err)) {
        show_error(app, _("Could not run unzip"), err->message);
        g_error_free(err);
        return FALSE;
    }
    int count = parse_listing(app, out ? out : "");
    if (count <= 0) {
        char *tail = output_tail(err_out && *err_out ? err_out : out);
        show_error(app, _("Could not open the archive"), tail);
        g_free(tail);
        g_free(out);
        g_free(err_out);
        return FALSE;
    }
    g_free(out);
    g_free(err_out);
    g_free(app->archive);
    app->archive = g_strdup(path);
    char *base = g_path_get_basename(path);
    gtk_window_set_title(GTK_WINDOW(app->win), base);
    g_free(base);
    gtk_widget_set_sensitive(app->extract_btn, TRUE);
    return TRUE;
}

/* --- extracting --------------------------------------------------------- */

typedef struct {
    App *app;
    char *archive;
    char *dest;
    char *password;             /* NULL until asked */
    gboolean replace;
    int total;
    gboolean last;              /* quit after this one (CLI modes) */
} ExtractJob;

static void extract_start(ExtractJob *e);

static void extract_finish(int status, const char *output, gpointer data)
{
    ExtractJob *e = data;
    App *app = e->app;
    gboolean ok = status == 0 || (WIFEXITED(status) && WEXITSTATUS(status) == 0);
    /* unzip exit 1 is a warning (skipped files etc.), still extracted. */
    if (!ok && WIFEXITED(status) && WEXITSTATUS(status) == 1)
        ok = TRUE;
    if (!ok && status != -2 && !e->password &&
        output && (strstr(output, "password") || strstr(output, "encrypted"))) {
        GtkWidget *d = gtk_dialog_new_with_buttons(_("Password required"),
                                                   app->win ? GTK_WINDOW(app->win) : NULL,
                                                   GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
                                                   GTK_STOCK_CANCEL, GTK_RESPONSE_CANCEL,
                                                   GTK_STOCK_OK, GTK_RESPONSE_OK, NULL);
        GtkWidget *box = gtk_dialog_get_content_area(GTK_DIALOG(d));
        GtkWidget *label = gtk_label_new(_("This archive is password-protected:"));
        gtk_box_pack_start(GTK_BOX(box), label, FALSE, FALSE, 6);
        GtkWidget *entry = gtk_entry_new();
        gtk_entry_set_visibility(GTK_ENTRY(entry), FALSE);
        gtk_box_pack_start(GTK_BOX(box), entry, FALSE, FALSE, 6);
        gtk_widget_show_all(d);
        int resp = gtk_dialog_run(GTK_DIALOG(d));
        if (resp == GTK_RESPONSE_OK)
            e->password = g_strdup(gtk_entry_get_text(GTK_ENTRY(entry)));
        gtk_widget_destroy(d);
        if (e->password) {
            extract_start(e);
            return;
        }
        ok = FALSE;
    }
    if (!ok && status != -2) {
        char *tail = output_tail(output);
        show_error(app, _("Extraction failed"), tail);
        g_free(tail);
    }
    gboolean last = e->last;
    g_free(e->archive);
    g_free(e->dest);
    g_free(e->password);
    g_free(e);
    if (last)
        gtk_main_quit();
}

static void extract_start(ExtractJob *e)
{
    char *argv[10];
    int n = 0;
    argv[n++] = "unzip";
    argv[n++] = e->replace ? "-o" : "-n";
    if (e->password) {
        argv[n++] = "-P";
        argv[n++] = e->password;
    }
    argv[n++] = "--";
    argv[n++] = e->archive;
    argv[n++] = "-d";
    argv[n++] = e->dest;
    argv[n] = NULL;
    char *title = g_strdup_printf(_("Extracting %s"), e->archive);
    job_run(e->app, title, argv, NULL, e->total, extract_finish, e);
    g_free(title);
}

/* Counts entries and checks for existing files before extracting. */
static void extract_archive(App *app, const char *archive, const char *dest, gboolean last)
{
    /* Entry names from a fresh listing, so CLI modes work too. */
    char *argv[] = { "unzip", "-Z1", "--", (char *)archive, NULL };
    char *out = NULL;
    int status = 0;
    if (!g_spawn_sync(NULL, argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, &out, NULL, &status, NULL) || !out) {
        show_error(app, _("Could not list the archive"), archive);
        g_free(out);
        if (last)
            gtk_main_quit();
        return;
    }
    char **names = g_strsplit(out, "\n", -1);
    int total = 0, existing = 0;
    for (int i = 0; names[i]; i++) {
        if (!*names[i])
            continue;
        total++;
        char *target = g_build_filename(dest, names[i], NULL);
        if (g_file_test(target, G_FILE_TEST_EXISTS) && !g_str_has_suffix(names[i], "/"))
            existing++;
        g_free(target);
    }
    g_strfreev(names);
    g_free(out);

    ExtractJob *e = g_new0(ExtractJob, 1);
    e->app = app;
    e->archive = g_strdup(archive);
    e->dest = g_strdup(dest);
    e->total = total;
    e->last = last;
    e->replace = TRUE;
    if (existing > 0) {
        GtkWidget *d = gtk_message_dialog_new(app->win ? GTK_WINDOW(app->win) : NULL,
                                              GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
                                              GTK_MESSAGE_QUESTION, GTK_BUTTONS_NONE,
                                              _("%d files already exist in the destination."), existing);
        gtk_dialog_add_buttons(GTK_DIALOG(d), _("Skip existing"), 1,
                               _("Replace all"), 2, GTK_STOCK_CANCEL, GTK_RESPONSE_CANCEL, NULL);
        int resp = gtk_dialog_run(GTK_DIALOG(d));
        gtk_widget_destroy(d);
        if (resp == GTK_RESPONSE_CANCEL || resp == GTK_RESPONSE_DELETE_EVENT) {
            g_free(e->archive);
            g_free(e->dest);
            g_free(e);
            if (last)
                gtk_main_quit();
            return;
        }
        e->replace = resp == 2;
    }
    extract_start(e);
}

/* --- compressing -------------------------------------------------------- */

typedef struct {
    App *app;
    char *archive;
    gboolean last;
} CompressJob;

static void compress_finish(int status, const char *output, gpointer data)
{
    CompressJob *c = data;
    gboolean ok = status == 0 || (WIFEXITED(status) && WEXITSTATUS(status) == 0);
    if (!ok && status != -2) {
        char *tail = output_tail(output);
        show_error(c->app, _("Compression failed"), tail);
        g_free(tail);
    } else if (ok && !c->last && c->app->win) {
        load_archive(c->app, c->archive);
    }
    gboolean last = c->last;
    g_free(c->archive);
    g_free(c);
    if (last)
        gtk_main_quit();
}

static int count_files_recursive(const char *path)
{
    if (!g_file_test(path, G_FILE_TEST_IS_DIR))
        return 1;
    GDir *dir = g_dir_open(path, 0, NULL);
    if (!dir)
        return 1;
    int n = 1;
    const char *name;
    while ((name = g_dir_read_name(dir)) != NULL) {
        char *child = g_build_filename(path, name, NULL);
        n += count_files_recursive(child);
        g_free(child);
    }
    g_dir_close(dir);
    return n;
}

/* files: NULL-terminated absolute paths. Asks the archive name, then
 * zips them relative to their common parent folder. */
static void compress_files(App *app, char **files, int n_files, gboolean last)
{
    if (n_files == 0) {
        if (last)
            gtk_main_quit();
        return;
    }
    char *parent = g_path_get_dirname(files[0]);
    char *base = g_path_get_basename(files[0]);
    char *suggested = g_strdup_printf("%s.zip", n_files == 1 ? base : _("Archive"));
    g_free(base);

    GtkWidget *chooser = gtk_file_chooser_dialog_new(_("Compress to"), app->win ? GTK_WINDOW(app->win) : NULL,
                                                     GTK_FILE_CHOOSER_ACTION_SAVE,
                                                     GTK_STOCK_CANCEL, GTK_RESPONSE_CANCEL,
                                                     GTK_STOCK_SAVE, GTK_RESPONSE_OK, NULL);
    gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(chooser), parent);
    gtk_file_chooser_set_current_name(GTK_FILE_CHOOSER(chooser), suggested);
    gtk_file_chooser_set_do_overwrite_confirmation(GTK_FILE_CHOOSER(chooser), TRUE);
    g_free(suggested);
    int resp = gtk_dialog_run(GTK_DIALOG(chooser));
    char *archive = resp == GTK_RESPONSE_OK ? gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(chooser)) : NULL;
    gtk_widget_destroy(chooser);
    if (!archive) {
        g_free(parent);
        if (last)
            gtk_main_quit();
        return;
    }
    if (!g_str_has_suffix(archive, ".zip")) {
        char *with_ext = g_strdup_printf("%s.zip", archive);
        g_free(archive);
        archive = with_ext;
    }
    g_unlink(archive);          /* zip would update an existing archive in place */

    int total = 0;
    char **argv = g_new0(char *, n_files + 5);
    int n = 0;
    argv[n++] = "zip";
    argv[n++] = "-r";
    argv[n++] = archive;
    for (int i = 0; i < n_files; i++) {
        total += count_files_recursive(files[i]);
        if (g_str_has_prefix(files[i], parent) && files[i][strlen(parent)] == '/')
            argv[n++] = files[i] + strlen(parent) + 1;
        else
            argv[n++] = files[i];
    }
    argv[n] = NULL;

    CompressJob *c = g_new0(CompressJob, 1);
    c->app = app;
    c->archive = archive;
    c->last = last;
    char *title = g_strdup_printf(_("Compressing to %s"), archive);
    job_run(app, title, argv, parent, total, compress_finish, c);
    g_free(title);
    g_free(argv);
    g_free(parent);
}

/* --- main window -------------------------------------------------------- */

static void on_open(GtkButton *b, gpointer data)
{
    (void)b;
    App *app = data;
    GtkWidget *chooser = gtk_file_chooser_dialog_new(_("Open archive"), GTK_WINDOW(app->win),
                                                     GTK_FILE_CHOOSER_ACTION_OPEN,
                                                     GTK_STOCK_CANCEL, GTK_RESPONSE_CANCEL,
                                                     GTK_STOCK_OPEN, GTK_RESPONSE_OK, NULL);
    GtkFileFilter *filter = gtk_file_filter_new();
    gtk_file_filter_set_name(filter, _("Zip archives"));
    gtk_file_filter_add_mime_type(filter, "application/zip");
    gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(chooser), filter);
    if (gtk_dialog_run(GTK_DIALOG(chooser)) == GTK_RESPONSE_OK) {
        char *path = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(chooser));
        load_archive(app, path);
        g_free(path);
    }
    gtk_widget_destroy(chooser);
}

static void on_extract(GtkButton *b, gpointer data)
{
    (void)b;
    App *app = data;
    if (!app->archive)
        return;
    GtkWidget *chooser = gtk_file_chooser_dialog_new(_("Extract to"), GTK_WINDOW(app->win),
                                                     GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER,
                                                     GTK_STOCK_CANCEL, GTK_RESPONSE_CANCEL,
                                                     _("Extract"), GTK_RESPONSE_OK, NULL);
    char *dir = g_path_get_dirname(app->archive);
    gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(chooser), dir);
    g_free(dir);
    if (gtk_dialog_run(GTK_DIALOG(chooser)) == GTK_RESPONSE_OK) {
        char *dest = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(chooser));
        extract_archive(app, app->archive, dest, FALSE);
        g_free(dest);
    }
    gtk_widget_destroy(chooser);
}

static void on_compress(GtkButton *b, gpointer data)
{
    (void)b;
    App *app = data;
    GtkWidget *chooser = gtk_file_chooser_dialog_new(_("Files to compress"), GTK_WINDOW(app->win),
                                                     GTK_FILE_CHOOSER_ACTION_OPEN,
                                                     GTK_STOCK_CANCEL, GTK_RESPONSE_CANCEL,
                                                     _("Compress"), GTK_RESPONSE_OK, NULL);
    gtk_file_chooser_set_select_multiple(GTK_FILE_CHOOSER(chooser), TRUE);
    if (gtk_dialog_run(GTK_DIALOG(chooser)) == GTK_RESPONSE_OK) {
        GSList *names = gtk_file_chooser_get_filenames(GTK_FILE_CHOOSER(chooser));
        int n = g_slist_length(names);
        char **files = g_new0(char *, n + 1);
        int i = 0;
        for (GSList *l = names; l; l = l->next)
            files[i++] = l->data;
        compress_files(app, files, n, FALSE);
        for (i = 0; i < n; i++)
            g_free(files[i]);
        g_free(files);
        g_slist_free(names);
    }
    gtk_widget_destroy(chooser);
}

static GtkWidget *build_window(App *app)
{
    GtkWidget *win = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(win), "kizip");
    gtk_window_set_default_size(GTK_WINDOW(win), 640, 420);
    g_signal_connect(win, "destroy", G_CALLBACK(gtk_main_quit), NULL);
    app->win = win;

    GtkWidget *vbox = gtk_vbox_new(FALSE, 0);
    gtk_container_add(GTK_CONTAINER(win), vbox);

    GtkWidget *toolbar = gtk_hbox_new(FALSE, 6);
    gtk_container_set_border_width(GTK_CONTAINER(toolbar), 6);
    struct { const char *label; GCallback cb; GtkWidget **store; } buttons[] = {
        { _("_Open"), G_CALLBACK(on_open), NULL },
        { _("_Extract"), G_CALLBACK(on_extract), &app->extract_btn },
        { _("_Compress"), G_CALLBACK(on_compress), NULL },
    };
    for (guint i = 0; i < G_N_ELEMENTS(buttons); i++) {
        GtkWidget *btn = gtk_button_new_with_mnemonic(buttons[i].label);
        g_signal_connect(btn, "clicked", buttons[i].cb, app);
        gtk_box_pack_start(GTK_BOX(toolbar), btn, FALSE, FALSE, 0);
        if (buttons[i].store)
            *buttons[i].store = btn;
    }
    gtk_widget_set_sensitive(app->extract_btn, FALSE);
    gtk_box_pack_start(GTK_BOX(vbox), toolbar, FALSE, FALSE, 0);

    app->store = gtk_list_store_new(COL_N, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING);
    app->view = gtk_tree_view_new_with_model(GTK_TREE_MODEL(app->store));
    const char *titles[COL_N] = { _("Name"), _("Size"), _("Modified") };
    for (int i = 0; i < COL_N; i++) {
        GtkCellRenderer *cell = gtk_cell_renderer_text_new();
        GtkTreeViewColumn *col = gtk_tree_view_column_new_with_attributes(titles[i], cell, "text", i, NULL);
        gtk_tree_view_column_set_resizable(col, TRUE);
        gtk_tree_view_append_column(GTK_TREE_VIEW(app->view), col);
    }
    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_container_add(GTK_CONTAINER(scroll), app->view);
    gtk_box_pack_start(GTK_BOX(vbox), scroll, TRUE, TRUE, 0);

    app->status = gtk_label_new(_("Open a zip archive, or compress files."));
    gtk_misc_set_alignment(GTK_MISC(app->status), 0.0, 0.5);
    gtk_box_pack_start(GTK_BOX(vbox), app->status, FALSE, FALSE, 2);

    return win;
}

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

int main(int argc, char **argv)
{
    xis_i18n_init("kizip");

    enum { MODE_OPEN, MODE_COMPRESS, MODE_EXTRACT_HERE, MODE_EXTRACT_SUBFOLDER, MODE_EXTRACT_TO } mode = MODE_OPEN;
    char **files = g_new0(char *, argc + 1);
    int n_files = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--version")) {
            printf("kizip %s\n", KIZIP_VERSION);
            return 0;
        }
        if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
            usage(stdout);
            return 0;
        }
        if (!strcmp(argv[i], "--compress"))
            mode = MODE_COMPRESS;
        else if (!strcmp(argv[i], "--extract-here"))
            mode = MODE_EXTRACT_HERE;
        else if (!strcmp(argv[i], "--extract-subfolder"))
            mode = MODE_EXTRACT_SUBFOLDER;
        else if (!strcmp(argv[i], "--extract-to"))
            mode = MODE_EXTRACT_TO;
        else if (argv[i][0] == '-' && n_files == 0 && mode == MODE_OPEN) {
            fprintf(stderr, "kizip: unknown option %s\n", argv[i]);
            usage(stderr);
            return 2;
        } else {
            char *cwd = g_get_current_dir();
            files[n_files++] = g_path_is_absolute(argv[i]) ? g_strdup(argv[i])
                                                           : g_build_filename(cwd, argv[i], NULL);
            g_free(cwd);
        }
    }

    gtk_init(&argc, &argv);
    App *app = g_new0(App, 1);
    build_window(app);

    if (mode == MODE_OPEN) {
        gtk_widget_show_all(app->win);
        if (n_files > 0)
            load_archive(app, files[0]);
        gtk_main();
        return 0;
    }

    /* CLI modes run without the main window and quit when done. The
     * window exists only as a dialog parent. */
    app->quit_when_done = TRUE;
    if (n_files == 0) {
        fprintf(stderr, "kizip: no files given\n");
        return 2;
    }
    if (mode == MODE_COMPRESS) {
        compress_files(app, files, n_files, TRUE);
        gtk_main();
        return 0;
    }
    char *dest = NULL;
    if (mode == MODE_EXTRACT_TO) {
        GtkWidget *chooser = gtk_file_chooser_dialog_new(_("Extract to"), NULL,
                                                         GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER,
                                                         GTK_STOCK_CANCEL, GTK_RESPONSE_CANCEL,
                                                         _("Extract"), GTK_RESPONSE_OK, NULL);
        if (gtk_dialog_run(GTK_DIALOG(chooser)) == GTK_RESPONSE_OK)
            dest = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(chooser));
        gtk_widget_destroy(chooser);
        if (!dest)
            return 1;
    }
    /* One archive at a time; the dialog chain quits after the last. */
    for (int i = 0; i < n_files; i++) {
        char *dir = g_path_get_dirname(files[i]);
        char *target = dest;
        if (mode == MODE_EXTRACT_HERE)
            target = dir;
        else if (mode == MODE_EXTRACT_SUBFOLDER) {
            char *base = g_path_get_basename(files[i]);
            char *dot = strrchr(base, '.');
            if (dot)
                *dot = '\0';
            target = g_build_filename(dir, base, NULL);
            g_free(base);
            g_mkdir_with_parents(target, 0755);
        }
        extract_archive(app, files[i], target, i == n_files - 1);
        if (mode == MODE_EXTRACT_SUBFOLDER)
            g_free(target);
        g_free(dir);
    }
    g_free(dest);
    gtk_main();
    return 0;
}
