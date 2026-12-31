/*
 * kistory.c - search plugin: matches the query against kistoryd's activity
 * log (../../kistory/, $XDG_DATA_HOME/kistory/events/YYYY-MM-DD.tsv) --
 * files the user opened and window titles they had focused, most recent
 * first. A file result opens it with xdg-open (only files that still
 * exist are offered); a window result activates that window when one with
 * the same title is still open, and otherwise starts its program again.
 *
 * The log is read straight from the day files, like the kistory CLI, not
 * through kistoryd: it works whether the daemon runs or not. The last
 * KISTORY search_days (default 30) are parsed into a de-duplicated
 * in-memory list and only re-read when a day file changed, so typing in
 * the launcher costs a scan of that list, not of the files. Parsing is
 * sliced through idle callbacks (8ms a slice, the icons.c IconJob mold):
 * 30 days of log is hundreds of ms of work, and doing it synchronously
 * on the first search froze typing until it finished. The previous
 * list keeps serving while a re-parse runs; the new one publishes
 * atomically at the end and refreshes the visible results. Warming
 * starts on the launcher's first show, so the parse is usually done
 * before the query reaches MIN_QUERY_CHARS; a search that beats it
 * simply shows no history results yet.
 *
 * xisserve.conf: "KISTORY\tsearch_days\t<n>", "KISTORY\tsearch_max\t<n>"
 * (default 6), "PLUGIN\tkistory\tno" turns it off.
 */
#define _GNU_SOURCE   /* strptime */
#include "../xisserve.h"

#include <X11/Xatom.h>
#include <dirent.h>
#include <gdk/gdkx.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#define MIN_QUERY_CHARS 3
#define RELOAD_CHECK_S 5
#define PARSE_BUDGET_US 8000   /* per idle slice, icons.c's ICON_FILL_BUDGET_US */

enum { HIT_FILE, HIT_WINDOW };

typedef struct {
    int kind;
    char *text;       /* path, or window title */
    char *text_cf;    /* casefolded, for matching */
    char *app;
    char *exe;
    time_t ts;        /* last time seen */
} Hit;

static GPtrArray *g_hits;      /* Hit*, newest first */
static char g_signature[256];  /* day-file names+mtimes the cache was built from */
static time_t g_checked_at;

static void hit_free(gpointer p)
{
    Hit *h = p;
    g_free(h->text);
    g_free(h->text_cf);
    g_free(h->app);
    g_free(h->exe);
    g_free(h);
}

static void events_dir(char *out, size_t outsz)
{
    const char *xdg = getenv("XDG_DATA_HOME");
    if (xdg && *xdg)
        snprintf(out, outsz, "%s/kistory/events", xdg);
    else
        snprintf(out, outsz, "%s/.local/share/kistory/events", g_get_home_dir());
}

static int cmp_names(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

/* Day files within the window, oldest first, and a signature of their
 * names/sizes/mtimes to tell whether the cache is stale. */
static GPtrArray *day_files(char *signature, size_t sigsz)
{
    char dir[PATH_MAX];
    events_dir(dir, sizeof(dir));
    int days = xisserve_config_get_int("KISTORY", "search_days", 30);
    time_t cutoff = time(NULL) - (time_t)days * 86400;
    struct tm tm;
    localtime_r(&cutoff, &tm);
    char oldest[16];
    strftime(oldest, sizeof(oldest), "%Y-%m-%d", &tm);

    GPtrArray *names = g_ptr_array_new_with_free_func(g_free);
    DIR *d = opendir(dir);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d))) {
            if (strlen(e->d_name) == 14 && !strcmp(e->d_name + 10, ".tsv") && strncmp(e->d_name, oldest, 10) >= 0)
                g_ptr_array_add(names, g_build_filename(dir, e->d_name, NULL));
        }
        closedir(d);
    }
    qsort(names->pdata, names->len, sizeof(char *), cmp_names);

    guint64 h = 1469598103934665603ULL;
    for (guint i = 0; i < names->len; i++) {
        struct stat st;
        if (stat(g_ptr_array_index(names, i), &st) != 0)
            continue;
        guint64 v[2] = { (guint64)st.st_mtime, (guint64)st.st_size };
        const unsigned char *b = (const unsigned char *)v;
        for (size_t k = 0; k < sizeof(v); k++)
            h = (h ^ b[k]) * 1099511628211ULL;
    }
    snprintf(signature, sigsz, "%d:%u:%016llx", days, names->len, (unsigned long long)h);
    return names;
}

/* Splits a log line in place into its 8 tab-separated fields, unescaping
 * \t \n \\ (same format as kistory's ks_log.c). */
static int split_line(char *line, char **f)
{
    int n = 0;
    char *out = line, *start = line;
    for (char *p = line;; p++) {
        if (*p == '\\' && p[1]) {
            p++;
            *out++ = *p == 't' ? '\t' : *p == 'n' ? ' ' : *p;
            continue;
        }
        if (*p == '\t' || *p == '\n' || *p == '\0') {
            char c = *p;
            *out++ = '\0';
            if (n < 8)
                f[n++] = start;
            if (c != '\t')
                break;
            start = out;
            continue;
        }
        *out++ = *p;
    }
    for (int i = n; i < 8; i++)
        f[i] = "";
    return n;
}

static time_t parse_ts(const char *s)
{
    struct tm tm = { 0 };
    if (!strptime(s, "%Y-%m-%dT%H:%M:%S", &tm))
        return 0;
    tm.tm_isdst = -1;
    return mktime(&tm);
}

static void add_hit(GHashTable *seen, int kind, const char *text, const char *app, const char *exe, time_t ts)
{
    if (!text[0])
        return;
    char *key = g_strdup_printf("%d\t%s\t%s", kind, app, text);
    Hit *h = g_hash_table_lookup(seen, key);
    if (h) {
        if (ts > h->ts)
            h->ts = ts;
        g_free(key);
        return;
    }
    h = g_new0(Hit, 1);
    h->kind = kind;
    h->text = g_strdup(text);
    h->text_cf = g_utf8_casefold(text, -1);
    h->app = g_strdup(app);
    h->exe = g_strdup(exe);
    h->ts = ts;
    g_hash_table_insert(seen, key, h);
}

static gint newest_first(gconstpointer a, gconstpointer b)
{
    const Hit *x = *(Hit *const *)a, *y = *(Hit *const *)b;
    return x->ts < y->ts ? 1 : x->ts > y->ts ? -1 : 0;
}

/* ---- sliced parse -------------------------------------------------------
 * One job at a time. g_hits (the published list) is never touched while
 * a job runs; the job builds its own hash and swaps it in at the end. */

typedef struct {
    GPtrArray *files;     /* day-file paths, oldest first */
    guint next_file;
    FILE *fp;             /* file being read, or NULL between files */
    char *line;
    size_t line_cap;
    GHashTable *seen;     /* dedup hash; values move into g_hits at publish */
    char signature[256];  /* what this parse is building from */
    guint idle_id;
} ParseJob;

static ParseJob *g_parse;

static void parse_job_free(ParseJob *job)
{
    if (job->idle_id)
        g_source_remove(job->idle_id);
    if (job->fp)
        fclose(job->fp);
    free(job->line);
    g_ptr_array_free(job->files, TRUE);
    if (job->seen) {
        /* Hits not yet published are owned by the hash. */
        GHashTableIter it;
        gpointer k, v;
        g_hash_table_iter_init(&it, job->seen);
        while (g_hash_table_iter_next(&it, &k, &v))
            hit_free(v);
        g_hash_table_destroy(job->seen);
    }
    g_free(job);
}

static void parse_publish(ParseJob *job)
{
    GPtrArray *hits = g_ptr_array_new_with_free_func(hit_free);
    GHashTableIter it;
    gpointer k, v;
    g_hash_table_iter_init(&it, job->seen);
    while (g_hash_table_iter_next(&it, &k, &v))
        g_ptr_array_add(hits, v);
    g_hash_table_destroy(job->seen);
    job->seen = NULL;   /* values moved into hits */
    g_ptr_array_sort(hits, newest_first);

    if (g_hits)
        g_ptr_array_free(g_hits, TRUE);
    g_hits = hits;
    snprintf(g_signature, sizeof(g_signature), "%s", job->signature);
    g_checked_at = time(NULL);
}

static gboolean parse_step(gpointer data)
{
    ParseJob *job = data;
    gint64 deadline = g_get_monotonic_time() + PARSE_BUDGET_US;

    for (;;) {
        if (!job->fp) {
            if (job->next_file >= job->files->len)
                break;
            job->fp = fopen(g_ptr_array_index(job->files, job->next_file++), "r");
            if (!job->fp)
                continue;
        }
        if (getline(&job->line, &job->line_cap, job->fp) <= 0) {
            fclose(job->fp);
            job->fp = NULL;
            continue;
        }
        char *f[8];
        split_line(job->line, f);
        /* ts kind app exe desktop output subject detail */
        time_t ts = parse_ts(f[0]);
        if (!strcmp(f[1], "file")) {
            add_hit(job->seen, HIT_FILE, f[6], f[2], f[3], ts);
        } else if (!strcmp(f[1], "win_open")) {
            add_hit(job->seen, HIT_WINDOW, f[6], f[2], f[3], ts);
        } else if (!strcmp(f[1], "focus")) {
            /* Every distinct title the window showed, " | "-separated. */
            char **titles = g_strsplit(f[7], " | ", -1);
            for (int t = 0; titles[t]; t++)
                add_hit(job->seen, HIT_WINDOW, titles[t], f[2], f[3], ts);
            g_strfreev(titles);
        }
        /* Checked after a line, not before: at least one line per slice
         * always runs, so a pathological line can't stall the job. */
        if (g_get_monotonic_time() >= deadline)
            return TRUE;
    }

    g_parse = NULL;
    job->idle_id = 0;
    parse_publish(job);
    parse_job_free(job);
    /* History may now match the query already on screen; without this
     * it would only appear on the next keystroke. */
    xisserve_refresh_search_results();
    return FALSE;
}

/* Starts a sliced re-parse if the day files (or search_days) changed
 * since the published list was built. Cheap when nothing changed: the
 * signature check is throttled to RELOAD_CHECK_S once a list exists,
 * except while a parse is running, where every call re-checks so a
 * config/log change mid-parse restarts it on the new signature instead
 * of publishing a stale one. */
static void reload_if_stale(void)
{
    time_t now = time(NULL);
    if (!g_parse && g_hits && now - g_checked_at < RELOAD_CHECK_S)
        return;
    g_checked_at = now;

    char sig[256];
    GPtrArray *files = day_files(sig, sizeof(sig));
    if (g_parse && !strcmp(sig, g_parse->signature)) {
        g_ptr_array_free(files, TRUE);
        return;   /* already parsing exactly this */
    }
    if (!g_parse && g_hits && !strcmp(sig, g_signature)) {
        g_ptr_array_free(files, TRUE);
        return;
    }
    if (g_parse) {
        parse_job_free(g_parse);   /* superseded mid-parse */
        g_parse = NULL;
    }

    ParseJob *job = g_new0(ParseJob, 1);
    job->files = files;
    job->seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    snprintf(job->signature, sizeof(job->signature), "%s", sig);
    g_parse = job;
    /* Below redraw/input, like the icon fill: typing and painting win,
     * slices land in the gaps. */
    job->idle_id = g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, parse_step, job, NULL);
}

/* Called when the launcher shows (xisserve.c's show_launcher), so the
 * first parse overlaps reading the favorites instead of the first
 * search. No-op when the published list is already current. */
void plugin_kistory_warm(void)
{
    reload_if_stale();
}

/* ---- activating a window hit ------------------------------------------- */

typedef struct {
    Window win;
    char *title;
    char *cls;
} OpenWin;

static void open_win_free(gpointer p)
{
    OpenWin *o = p;
    g_free(o->title);
    g_free(o->cls);
    g_free(o);
}

/* Title and WM_CLASS of every managed window, read once per search. */
static GPtrArray *open_windows(void)
{
    GPtrArray *out = g_ptr_array_new_with_free_func(open_win_free);
    Display *dpy = GDK_DISPLAY_XDISPLAY(gdk_display_get_default());
    Atom type;
    int format;
    unsigned long n = 0, after;
    unsigned char *data = NULL;
    Atom net_name = XInternAtom(dpy, "_NET_WM_NAME", False);
    gdk_error_trap_push();   /* other programs' windows can vanish mid-scan */
    if (XGetWindowProperty(dpy, DefaultRootWindow(dpy), XInternAtom(dpy, "_NET_CLIENT_LIST", False), 0, 4096,
                           False, XA_WINDOW, &type, &format, &n, &after, &data) == Success && data) {
        for (unsigned long i = 0; i < n; i++) {
            Window w = (Window)((long *)(void *)data)[i];
            /* _NET_WM_NAME, else WM_NAME (Xt/Xaw apps set only that),
             * the same order kistoryd logged the title in. */
            unsigned char *name = NULL;
            unsigned long nn = 0;
            if (XGetWindowProperty(dpy, w, net_name, 0, 1024, False, AnyPropertyType, &type, &format, &nn, &after,
                                   &name) != Success || !name || !nn) {
                if (name)
                    XFree(name);
                name = NULL;
                if (XGetWindowProperty(dpy, w, XA_WM_NAME, 0, 1024, False, AnyPropertyType, &type, &format, &nn,
                                       &after, &name) != Success || !name)
                    continue;
            }
            OpenWin *o = g_new0(OpenWin, 1);
            o->win = w;
            o->title = g_strdup((char *)name);
            XFree(name);
            XClassHint ch;
            if (XGetClassHint(dpy, w, &ch)) {
                o->cls = g_strdup(ch.res_class ? ch.res_class : "");
                if (ch.res_name) XFree(ch.res_name);
                if (ch.res_class) XFree(ch.res_class);
            } else {
                o->cls = g_strdup("");
            }
            g_ptr_array_add(out, o);
        }
    }
    if (data)
        XFree(data);
    gdk_error_trap_pop();
    return out;
}

/* An open window whose title is exactly `title` (and whose WM_CLASS is
 * `app`, when known), or None. */
static Window find_open_window(GPtrArray *wins, const char *title, const char *app)
{
    for (guint i = 0; i < wins->len; i++) {
        OpenWin *o = g_ptr_array_index(wins, i);
        if (!strcmp(o->title, title) && (!app[0] || !strcmp(o->cls, app)))
            return o->win;
    }
    return None;
}

static void activate_window(ResultEntry *e)
{
    Window w = (Window)GPOINTER_TO_SIZE(e->activate_data);
    Display *dpy = GDK_DISPLAY_XDISPLAY(gdk_display_get_default());
    XEvent ev = { 0 };
    ev.xclient.type = ClientMessage;
    ev.xclient.window = w;
    ev.xclient.message_type = XInternAtom(dpy, "_NET_ACTIVE_WINDOW", False);
    ev.xclient.format = 32;
    ev.xclient.data.l[0] = 2;   /* source: pager/tool */
    ev.xclient.data.l[1] = CurrentTime;
    gdk_error_trap_push();
    XSendEvent(dpy, DefaultRootWindow(dpy), False, SubstructureRedirectMask | SubstructureNotifyMask, &ev);
    XFlush(dpy);
    gdk_error_trap_pop();
}

/* ---- search ------------------------------------------------------------- */

static void when_string(time_t ts, char *out, size_t outsz)
{
    time_t now = time(NULL);
    struct tm a, b;
    localtime_r(&ts, &a);
    localtime_r(&now, &b);
    strftime(out, outsz, a.tm_yday == b.tm_yday && a.tm_year == b.tm_year ? _("hoje %H:%M") : "%d/%m %H:%M", &a);
}

/* Long names lose their middle, not their end: "relatorio-mensal-de-ve…ndas-2026.pdf"
 * still shows which file it is and its extension. Counted in characters
 * (UTF-8), up to `max` of them including the ellipsis; the kept tail is
 * at least the extension (if it has a short one) and about a third of
 * the room. */
static void middle_truncate(const char *in, int max, char *out, size_t outsz)
{
    glong len = g_utf8_strlen(in, -1);
    if (max < 8 || len <= max) {
        snprintf(out, outsz, "%s", in);
        return;
    }
    glong tail = max / 3;
    const char *dot = strrchr(in, '.');
    if (dot && dot != in) {
        glong ext = g_utf8_strlen(dot, -1);
        if (ext <= 10 && ext > tail) tail = ext;
    }
    glong head = max - 1 - tail;
    const char *head_end = g_utf8_offset_to_pointer(in, head);
    const char *tail_start = g_utf8_offset_to_pointer(in, len - tail);
    snprintf(out, outsz, "%.*s\xe2\x80\xa6%s", (int)(head_end - in), in, tail_start);
}

static GdkPixbuf *app_icon(const char *app, const char *exe)
{
    char *lower = g_ascii_strdown(app, -1);
    GdkPixbuf *pb = lower[0] ? xisserve_resolve_icon(lower, XISSERVE_ICON_PX) : NULL;
    g_free(lower);
    if (!pb && exe[0]) {
        char *base = g_path_get_basename(exe);
        pb = xisserve_resolve_icon(base, XISSERVE_ICON_PX);
        g_free(base);
    }
    return pb ? pb : xisserve_resolve_icon("window-new", XISSERVE_ICON_PX);
}

void plugin_kistory_search(const char *query, GPtrArray *results)
{
    int max_results = xisserve_config_get_int("KISTORY", "search_max", 6);
    int name_max = xisserve_config_get_int("KISTORY", "name_max", 48);
    if (max_results <= 0 || g_utf8_strlen(query, -1) < MIN_QUERY_CHARS)
        return;
    reload_if_stale();
    if (!g_hits)
        return;

    gchar *query_cf = g_utf8_casefold(query, -1);
    GPtrArray *wins = NULL;   /* read on the first window hit only */
    int shown = 0;
    for (guint i = 0; i < g_hits->len && shown < max_results; i++) {
        Hit *h = g_ptr_array_index(g_hits, i);
        if (!strstr(h->text_cf, query_cf))
            continue;
        char when[32];
        when_string(h->ts, when, sizeof(when));
        ResultEntry *e = g_new0(ResultEntry, 1);
        e->from_desktop = FALSE;

        if (h->kind == HIT_FILE) {
            if (h->text[0] != '/' || !g_file_test(h->text, G_FILE_TEST_EXISTS)) {
                g_free(e);
                continue;
            }
            char *base = g_path_get_basename(h->text);
            char *dir = g_path_get_dirname(h->text);
            middle_truncate(base, name_max, e->name, sizeof(e->name));
            snprintf(e->subtitle, sizeof(e->subtitle), _("Hist\xc3\xb3rico \xc2\xb7 %s \xc2\xb7 %s \xc2\xb7 %s"),
                     h->app[0] ? h->app : _("arquivo"), when, dir);
            char quoted[1200];
            shell_quote(h->text, quoted, sizeof(quoted));
            snprintf(e->exec, sizeof(e->exec), "xdg-open %s", quoted);
            e->icon = xisserve_resolve_icon(g_file_test(h->text, G_FILE_TEST_IS_DIR) ? "folder" : "document-open-recent",
                                            XISSERVE_ICON_PX);
            g_free(base);
            g_free(dir);
        } else {
            if (!wins)
                wins = open_windows();
            Window open = find_open_window(wins, h->text, h->app);
            middle_truncate(h->text, name_max, e->name, sizeof(e->name));
            snprintf(e->subtitle, sizeof(e->subtitle), _("Hist\xc3\xb3rico \xc2\xb7 %s \xc2\xb7 %s%s"),
                     h->app[0] ? h->app : _("janela"), when, open ? _(" \xc2\xb7 aberta") : "");
            if (open) {
                e->activate_fn = activate_window;
                e->activate_data = GSIZE_TO_POINTER((gsize)open);
            } else if (h->exe[0]) {
                char quoted[600];
                shell_quote(h->exe, quoted, sizeof(quoted));
                snprintf(e->exec, sizeof(e->exec), "%s", quoted);
            } else {
                g_free(e);
                continue;   /* closed and nothing to reopen it with */
            }
            e->icon = app_icon(h->app, h->exe);
        }
        g_ptr_array_add(results, e);
        shown++;
    }
    if (wins)
        g_ptr_array_free(wins, TRUE);
    g_free(query_cf);
}
