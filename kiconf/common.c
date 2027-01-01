/* kiconf - shared helpers used by 2+ tabs. See kiconf.c's top doc
 * comment for the overall design and common.h for what lives here. */
#include "common.h"

#include <gdk/gdkx.h>

#include "../shared/xis_outputs.h"

#include <dirent.h>
#include <stdarg.h>
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../shared/xis_safefile.h"
#include "../shared/xis_rootexec.h"

/* ---- config path resolution (mirrors kiconfd.c/xiskeys.c exactly) ---- */

void resolve_path(const char *filename, char *out, size_t outsz)
{
    const char *xdg_config = getenv("XDG_CONFIG_HOME");
    if (xdg_config && *xdg_config) {
        snprintf(out, outsz, "%s/%s", xdg_config, filename);
        return;
    }
    const char *home = getenv("HOME");
    if (!home || !*home) {
        home = "/tmp";
    }
    snprintf(out, outsz, "%s/.config/%s", home, filename);
}

char *trim(char *s)
{
    while (*s == ' ' || *s == '\t') {
        s++;
    }
    char *end = s + strlen(s);
    while (end > s && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\n' || end[-1] == '\r')) {
        *--end = '\0';
    }
    return s;
}

/* Sends SIGHUP to every process named `procname` (exact match, not -f --
 * safe against accidentally hitting unrelated processes). Fire-and-forget,
 * same spirit as run_action() elsewhere in this repo's daemons. */
int fmt_fits(char *out, size_t outsz, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(out, outsz, fmt, ap);
    va_end(ap);
    return n >= 0 && (size_t)n < outsz;
}

void signal_daemon(const char *procname)
{
    pid_t pid = fork();
    if (pid < 0) {
        return;
    }
    if (pid == 0) {
        execlp("pkill", "pkill", "-HUP", "-x", procname, (char *)NULL);
        _exit(127);
    }
    int status;
    waitpid(pid, &status, 0);
}

void spawn_replace(const char *prog)
{
    pid_t pid = fork();
    if (pid < 0) {
        return;
    }
    if (pid == 0) {
        setsid();
        execlp(prog, prog, "--replace", (char *)NULL);
        _exit(127);
    }
    /* No waitpid: prog is meant to outlive kiconf by the rest of the
     * session, so there is nothing to usefully wait for. */
}

int process_running(const char *procname)
{
    char *argv[] = {"pgrep", "-x", (char *)procname, NULL};
    char out[64];
    return run_capture(argv, out, sizeof(out)) && out[0];
}

/* ---- generic subprocess helpers (xrandr/xinput/xset/xprop/wmctrl) ---- */

/* Runs argv (NULL-terminated), waits for it, and returns its exit code
 * (-1 if it couldn't even be started). Used for "apply" commands where
 * kiconf doesn't need the output, just whether it worked. */
int run_fire(char *const argv[])
{
    pid_t pid = fork();
    if (pid < 0) {
        return -1;
    }
    if (pid == 0) {
        execvp(argv[0], argv);
        _exit(127);
    }
    int status;
    waitpid(pid, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

/* Runs argv and captures its stdout into `out` (truncated to outsz-1).
 * Returns 1 on success (process ran and exited 0), 0 otherwise -- `out`
 * is always NUL-terminated either way (possibly empty). */
int run_capture(char *const argv[], char *out, size_t outsz)
{
    out[0] = '\0';
    int pipefd[2];
    if (pipe(pipefd) != 0) {
        return 0;
    }
    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return 0;
    }
    if (pid == 0) {
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        close(pipefd[1]);
        execvp(argv[0], argv);
        _exit(127);
    }
    close(pipefd[1]);
    size_t total = 0;
    ssize_t n;
    while (total + 1 < outsz && (n = read(pipefd[0], out + total, outsz - 1 - total)) > 0) {
        total += (size_t)n;
    }
    out[total] = '\0';
    close(pipefd[0]);
    int status;
    waitpid(pid, &status, 0);
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

/* ---- generic JSON-line-over-Unix-socket client (xisguard-ctl/xispanel-ctl) */

int json_line_send(const char *sockpath, const char *req, char *resp, size_t respsz)
{
    resp[0] = '\0';
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        return 0;
    }
    struct sockaddr_un addr = {0};
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sockpath);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return 0;
    }
    char line[1024];
    snprintf(line, sizeof(line), "%s\n", req);
    if (write(fd, line, strlen(line)) < 0) {
        close(fd);
        return 0;
    }
    shutdown(fd, SHUT_WR);
    size_t total = 0;
    ssize_t n;
    while (total + 1 < respsz && (n = read(fd, resp + total, respsz - 1 - total)) > 0) {
        total += (size_t)n;
    }
    resp[total] = '\0';
    close(fd);
    return total > 0;
}

void xispanel_reload(void)
{
    const char *rundir = getenv("XDG_RUNTIME_DIR");
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/xispanel-ctl.sock", (rundir && *rundir) ? rundir : "/tmp");
    char resp[JSON_BUF_LEN];
    json_line_send(path, "{\"cmd\":\"RELOAD\"}", resp, sizeof(resp));
}

char *skip_ws(char *p)
{
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    return p;
}

char *next_field(char **cursor)
{
    char *p = skip_ws(*cursor);
    if (!*p) {
        *cursor = p;
        return NULL;
    }
    char *start = p;
    while (*p && *p != ' ' && *p != '\t') {
        p++;
    }
    if (*p) {
        *p = '\0';
        p++;
    }
    *cursor = p;
    return start;
}

/* The control a row's label describes: the widget itself, or -- when a
 * row packs a box (spin + button, entry + "Escolher...") -- the first
 * thing inside it that takes focus. */
static GtkWidget *a11y_target(GtkWidget *w)
{
    if (GTK_IS_COMBO_BOX(w) || GTK_IS_BUTTON(w) || gtk_widget_get_can_focus(w) || !GTK_IS_CONTAINER(w)) {
        return w;
    }
    GtkWidget *found = NULL;
    GList *children = gtk_container_get_children(GTK_CONTAINER(w));
    for (GList *l = children; l && !found; l = l->next) {
        GtkWidget *c = a11y_target(GTK_WIDGET(l->data));
        if (GTK_IS_COMBO_BOX(c) || GTK_IS_BUTTON(c) || gtk_widget_get_can_focus(c)) {
            found = c;
        }
    }
    g_list_free(children);
    return found ? found : w;
}

void a11y_name(GtkWidget *widget, const char *text)
{
    char name[256];
    snprintf(name, sizeof(name), "%s", text);
    size_t n = strlen(name);
    while (n > 0 && (name[n - 1] == ':' || name[n - 1] == ' ')) {
        name[--n] = '\0';
    }
    atk_object_set_name(gtk_widget_get_accessible(widget), name);
}

/* GAIL only names a control from its own text (a button's label, a
 * combo's current item), never from a label beside it in a table -- so
 * every spin button, entry and bare check box built through here read
 * as unnamed. The mnemonic link gives the screen reader the
 * labelled-by relation as well. */
static void label_for(GtkWidget *label, const char *label_text, GtkWidget *widget)
{
    GtkWidget *target = a11y_target(widget);
    gtk_label_set_mnemonic_widget(GTK_LABEL(label), target);
    const char *cur = atk_object_get_name(gtk_widget_get_accessible(target));
    if (GTK_IS_COMBO_BOX(target) || !cur || !*cur) {
        a11y_name(target, label_text);
    }
}

GtkWidget *labeled_row(GtkWidget *table, int row, const char *label_text, GtkWidget *widget)
{
    GtkWidget *label = gtk_label_new(label_text);
    label_for(label, label_text, widget);
    gtk_misc_set_alignment(GTK_MISC(label), 0.0, 0.5);
    gtk_table_attach(GTK_TABLE(table), label, 0, 1, row, row + 1, GTK_FILL, GTK_FILL, 4, 3);
    gtk_table_attach(GTK_TABLE(table), widget, 1, 2, row, row + 1, GTK_EXPAND | GTK_FILL, GTK_FILL, 4, 3);
    return widget;
}

/* A list or canvas alone in a frame is described by the frame's title. */
static void name_unnamed_views(GtkWidget *w, const char *title)
{
    if (GTK_IS_TREE_VIEW(w) || GTK_IS_DRAWING_AREA(w) || GTK_IS_ICON_VIEW(w)) {
        const char *cur = atk_object_get_name(gtk_widget_get_accessible(w));
        if (!cur || !*cur) {
            a11y_name(w, title);
        }
        return;
    }
    if (!GTK_IS_CONTAINER(w)) {
        return;
    }
    GList *children = gtk_container_get_children(GTK_CONTAINER(w));
    for (GList *l = children; l; l = l->next) {
        name_unnamed_views(GTK_WIDGET(l->data), title);
    }
    g_list_free(children);
}

GtkWidget *frame_with(const char *title, GtkWidget *child)
{
    GtkWidget *frame = gtk_frame_new(title);
    /* Not every child is a container (e.g. Telas' drawing-area canvas) --
     * set_border_width would assert on those, so only apply it when it's
     * actually meaningful. */
    if (GTK_IS_CONTAINER(child)) {
        gtk_container_set_border_width(GTK_CONTAINER(child), 8);
    }
    gtk_container_add(GTK_CONTAINER(frame), child);
    name_unnamed_views(child, title);
    return frame;
}

GtkWidget *scrolled_with_footer(GtkWidget *content, GtkWidget *footer)
{
    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_add_with_viewport(GTK_SCROLLED_WINDOW(scroll), content);
    GtkWidget *page = gtk_vbox_new(FALSE, 0);
    gtk_box_pack_start(GTK_BOX(page), scroll, TRUE, TRUE, 0);
    if (footer) {
        gtk_container_set_border_width(GTK_CONTAINER(footer), 8);
        gtk_box_pack_start(GTK_BOX(page), gtk_hseparator_new(), FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(page), footer, FALSE, FALSE, 0);
    }
    return page;
}

GtkWidget *warning_row(const char *text)
{
    GtkWidget *row = gtk_hbox_new(FALSE, 6);
    gtk_box_pack_start(GTK_BOX(row), gtk_image_new_from_stock(GTK_STOCK_DIALOG_WARNING, GTK_ICON_SIZE_BUTTON),
                       FALSE, FALSE, 0);
    GtkWidget *l = gtk_label_new(text);
    gtk_label_set_line_wrap(GTK_LABEL(l), TRUE);
    gtk_misc_set_alignment(GTK_MISC(l), 0, 0.5);
    gtk_box_pack_start(GTK_BOX(row), l, TRUE, TRUE, 0);
    return row;
}

void dialog_add_answers(GtkWidget *dlg, GtkButtonsType which)
{
    GtkDialog *d = GTK_DIALOG(dlg);
    switch (which) {
    case GTK_BUTTONS_OK:
        gtk_dialog_add_button(d, _("_OK"), GTK_RESPONSE_OK);
        break;
    case GTK_BUTTONS_CLOSE:
        gtk_dialog_add_button(d, _("_Fechar"), GTK_RESPONSE_CLOSE);
        break;
    case GTK_BUTTONS_OK_CANCEL:
        gtk_dialog_add_buttons(d, _("_Cancelar"), GTK_RESPONSE_CANCEL, _("_OK"), GTK_RESPONSE_OK, NULL);
        break;
    case GTK_BUTTONS_YES_NO:
        gtk_dialog_add_buttons(d, _("_Nao"), GTK_RESPONSE_NO, _("_Sim"), GTK_RESPONSE_YES, NULL);
        break;
    default:
        break;
    }
    if (!gtk_window_get_title(GTK_WINDOW(dlg))) {
        gtk_window_set_title(GTK_WINDOW(dlg), "kiconf");
    }
}

GtkWidget *make_color_button(const char *hex)
{
    GdkColor c;
    if (!gdk_color_parse(hex, &c)) {
        gdk_color_parse("#000000", &c);
    }
    return gtk_color_button_new_with_color(&c);
}

void color_button_hex(GtkWidget *btn, char *out, size_t outsz)
{
    GdkColor c;
    gtk_color_button_get_color(GTK_COLOR_BUTTON(btn), &c);
    snprintf(out, outsz, "#%02x%02x%02x", c.red >> 8, c.green >> 8, c.blue >> 8);
}

static int combo_option_index(const char *const *options, const char *val)
{
    for (int i = 0; options[i]; i++) {
        if (!strcmp(options[i], val)) {
            return i;
        }
    }
    return 0;
}

GtkWidget *make_options_combo(const char *const *options, const char *current)
{
    GtkWidget *combo = gtk_combo_box_new_text();
    for (int i = 0; options[i]; i++) {
        gtk_combo_box_append_text(GTK_COMBO_BOX(combo), options[i]);
    }
    gtk_combo_box_set_active(GTK_COMBO_BOX(combo), combo_option_index(options, current));
    return combo;
}

const char *combo_text(GtkWidget *combo, const char *const *options)
{
    int idx = gtk_combo_box_get_active(GTK_COMBO_BOX(combo));
    return idx >= 0 && options[idx] ? options[idx] : options[0];
}

/* ---- output picker: scans live outputs (shared/xis_outputs.h) so the
 * Wallpaper/Telas tabs' "which monitor" fields are a combobox like every
 * other "pick something that exists" field in this program (theme/icon/
 * cursor -- see kiconf.c's own top doc comment), instead of a free-text
 * field the user would otherwise have to fill with a hand-typed
 * "edid:VVV:PPPP:SSSSSSSS" id. The combo's *value* per row (what
 * output_combo_value() returns) is that id when the output has one, or
 * its bare connector name when it doesn't -- never the display label,
 * which also shows the connector name for a human to recognize the
 * monitor by. */

#define OUTPUT_COMBO_IDS_KEY "xis-output-ids"
#define OUTPUT_COMBO_N_KEY "xis-output-n"

static void output_combo_ids_append(GtkWidget *combo, const char *value)
{
    int n = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(combo), OUTPUT_COMBO_N_KEY));
    char *ids = g_object_get_data(G_OBJECT(combo), OUTPUT_COMBO_IDS_KEY);
    ids = g_realloc(ids, (size_t)(n + 1) * XIS_OUTPUT_STR_LEN);
    snprintf(ids + (size_t)n * XIS_OUTPUT_STR_LEN, XIS_OUTPUT_STR_LEN, "%s", value);
    /* g_object_set_data_full() would free the old block on replace, but
     * that old block is exactly what we just g_realloc()'d from (already
     * freed/moved by g_realloc itself) -- steal the slot back with plain
     * set_data first so it doesn't get double-freed. */
    g_object_steal_data(G_OBJECT(combo), OUTPUT_COMBO_IDS_KEY);
    g_object_set_data_full(G_OBJECT(combo), OUTPUT_COMBO_IDS_KEY, ids, g_free);
    g_object_set_data(G_OBJECT(combo), OUTPUT_COMBO_N_KEY, GINT_TO_POINTER(n + 1));
}

/* Selects `current` in `combo` (built by make_output_combo()), appending
 * one more row for it first if it's not among the currently live
 * outputs -- a saved id for a monitor that's unplugged right now, or a
 * plain literal name from a config predating "edid:..." ids, must stay
 * visible/selected rather than silently jumping to something else. */
void output_combo_select(GtkWidget *combo, const char *current)
{
    if (!current || !current[0]) {
        current = "*";
    }
    int n = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(combo), OUTPUT_COMBO_N_KEY));
    char *ids = g_object_get_data(G_OBJECT(combo), OUTPUT_COMBO_IDS_KEY);
    for (int i = 0; i < n; i++) {
        if (strcmp(ids + (size_t)i * XIS_OUTPUT_STR_LEN, current) == 0) {
            gtk_combo_box_set_active(GTK_COMBO_BOX(combo), i);
            return;
        }
    }
    char label[96];
    snprintf(label, sizeof(label), _("%s (nao conectado agora)"), current);
    gtk_combo_box_append_text(GTK_COMBO_BOX(combo), label);
    output_combo_ids_append(combo, current);
    gtk_combo_box_set_active(GTK_COMBO_BOX(combo), n);
}

/* `include_wildcard`: whether row 0 is "*" (every output) -- the
 * Wallpaper tab wants it (a layer can span every screen), the Telas tab
 * never does (a saved screen-layout entry is always one specific
 * output). `current` is pre-selected the same way output_combo_select()
 * does it (and may be "*", an "edid:..." id, a literal connector name,
 * or empty/NULL to mean "*"). */
GtkWidget *make_output_combo(int include_wildcard, const char *current)
{
    GtkWidget *combo = gtk_combo_box_new_text();
    g_object_set_data(G_OBJECT(combo), OUTPUT_COMBO_N_KEY, GINT_TO_POINTER(0));

    if (include_wildcard) {
        gtk_combo_box_append_text(GTK_COMBO_BOX(combo), _("* (todas as telas)"));
        output_combo_ids_append(combo, "*");
    }

    Display *dpy = GDK_DISPLAY_XDISPLAY(gdk_display_get_default());
    XisOutput outs[XIS_MAX_OUTPUTS];
    /* forced=1: an interactive, one-off UI action (opening this combo),
     * not a hot path -- see xis_list_outputs()'s own doc comment on why
     * a cached read can carry a stale EDID indefinitely. */
    int n = xis_list_outputs(dpy, outs, XIS_MAX_OUTPUTS, 1);
    for (int i = 0; i < n; i++) {
        const char *value = outs[i].id[0] ? outs[i].id : outs[i].name;
        char label[96];
        if (outs[i].id[0]) {
            /* outs[i].id is "edid:VVV:PPPP:SSSSSSSS" -- skip the
             * "edid:" prefix in the label, it's implementation detail a
             * user picking a monitor from a list doesn't need to see. */
            snprintf(label, sizeof(label), _("%s (%s)"), outs[i].name, outs[i].id + 5);
        } else {
            snprintf(label, sizeof(label), _("%s (sem EDID)"), outs[i].name);
        }
        gtk_combo_box_append_text(GTK_COMBO_BOX(combo), label);
        output_combo_ids_append(combo, value);
    }

    output_combo_select(combo, current);
    return combo;
}

/* The stored value (an "edid:..." id, a literal connector name, or "*")
 * behind whichever row of `combo` is currently selected -- never the
 * display label. */
void output_combo_value(GtkWidget *combo, char *out, size_t outsz)
{
    int active = gtk_combo_box_get_active(GTK_COMBO_BOX(combo));
    int n = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(combo), OUTPUT_COMBO_N_KEY));
    char *ids = g_object_get_data(G_OBJECT(combo), OUTPUT_COMBO_IDS_KEY);
    if (active >= 0 && active < n && ids) {
        snprintf(out, outsz, "%s", ids + (size_t)active * XIS_OUTPUT_STR_LEN);
    } else {
        snprintf(out, outsz, "*");
    }
}

void fprintf_double(FILE *f, const char *key, double val, int digits)
{
    char fmt[8];
    snprintf(fmt, sizeof(fmt), "%%.%df", digits);
    char buf[64];
    g_ascii_formatd(buf, sizeof(buf), fmt, val);
    fprintf(f, "%s=%s\n", key, buf);
}

/* ---- .desktop files ---------------------------------------------------- */

int desktop_entry_get_many(const char *path, DesktopEntryKey *keys, int nkeys)
{
    for (int i = 0; i < nkeys; i++) {
        keys[i].found = 0;
    }
    FILE *f = fopen(path, "r");
    if (!f) {
        return 0;
    }
    int in_entry = 0;
    int remaining = nkeys;
    char line[1024];
    while (remaining > 0 && fgets(line, sizeof(line), f)) {
        char *l = trim(line);
        if (l[0] == '[') {
            in_entry = !strcmp(l, "[Desktop Entry]");
            continue;
        }
        if (!in_entry || l[0] == '#' || !*l) {
            continue;
        }
        char *eq = strchr(l, '=');
        if (!eq) {
            continue;
        }
        *eq = '\0';
        char *k = trim(l);
        size_t klen = strlen(k);
        for (int i = 0; i < nkeys; i++) {
            if (!keys[i].found && strlen(keys[i].key) == klen && !strcmp(k, keys[i].key)) {
                snprintf(keys[i].out, keys[i].outsz, "%s", trim(eq + 1));
                keys[i].found = 1;
                remaining--;
            }
        }
    }
    fclose(f);
    return nkeys - remaining;
}

int desktop_entry_get(const char *path, const char *key, char *out, size_t outsz)
{
    DesktopEntryKey k = {key, out, outsz, 0};
    return desktop_entry_get_many(path, &k, 1);
}

void desktop_entry_set_key(const char *path, const char *key, const char *value)
{
    FILE *in = fopen(path, "r");
    if (!in) {
        /* New file: the minimal thing kisession.c's own desktop_get()
         * (and desktop_entry_get() above) needs to see this key. */
        if (!value) {
            return; /* nothing to remove from a file that isn't there */
        }
        /* .desktop files get the atomic write but no .backup next to
         * them (autostart and applications dirs are scanned). */
        char dtmp[PATH_MAX + 8];
        xis_write_tmpname(path, dtmp, sizeof(dtmp));
        FILE *f = xis_write_open(dtmp, path);
        if (!f) {
            g_warning("kiconf: could not write '%s': %s", path, strerror(errno));
            return;
        }
        fprintf(f, "[Desktop Entry]\n%s=%s\n", key, value);
        xis_write_commit(f, dtmp, path, NULL);
        return;
    }

    char tmp[PATH_MAX + 8]; /* path + ".tmp" */
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *out = xis_write_open(tmp, path);
    if (!out) {
        g_warning("kiconf: could not write '%s': %s", tmp, strerror(errno));
        fclose(in);
        return;
    }

    int in_entry = 0;
    int written = 0;
    size_t keylen = strlen(key);
    char line[1024];
    while (fgets(line, sizeof(line), in)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = '\0';
        }
        char buf[1024];
        snprintf(buf, sizeof(buf), "%s", line);
        char *l = trim(buf);

        if (l[0] == '[') {
            if (in_entry && !written && value) {
                fprintf(out, "%s=%s\n", key, value);
                written = 1;
            }
            in_entry = !strcmp(l, "[Desktop Entry]");
            fprintf(out, "%s\n", line);
            continue;
        }

        if (in_entry && *l && *l != '#') {
            char *eq = strchr(l, '=');
            if (eq) {
                *eq = '\0';
                if (strlen(trim(l)) == keylen && !strcmp(trim(l), key)) {
                    if (value) {
                        fprintf(out, "%s=%s\n", key, value);
                        written = 1;
                    } /* else: drop the line -- key removed */
                    continue;
                }
            }
        }
        fprintf(out, "%s\n", line);
    }
    if (in_entry && !written && value) {
        fprintf(out, "%s=%s\n", key, value);
        written = 1;
    }
    if (!written && value) {
        /* No [Desktop Entry] group existed at all (a near-empty or
         * malformed file) -- add one rather than silently doing nothing. */
        fprintf(out, "[Desktop Entry]\n%s=%s\n", key, value);
    }

    fclose(in);
    xis_write_commit(out, tmp, path, NULL); /* .desktop: no .backup */
}

/* ---- installed .desktop apps (Associacoes de arquivos / Menu de
 * programas) ---------------------------------------------------------- */

const char *mime_query_default(const char *mimetype, char *out, size_t outsz)
{
    char *argv[] = {"xdg-mime", "query", "default", (char *)mimetype, NULL};
    if (!run_capture(argv, out, outsz)) {
        out[0] = '\0';
    }
    size_t len = strlen(out);
    while (len > 0 && (out[len - 1] == '\n' || out[len - 1] == '\r')) {
        out[--len] = '\0';
    }
    return out;
}

/* Accepted apps fill out[0..*n); ids of skipped entries (Hidden or
 * not Type=Application) are parked from the end, out[max-*nshadow..
 * max), only their id field used. A skipped higher-priority copy
 * still wins its id (XDG precedence): a Hidden=true copy in the user
 * dir hides the system app instead of letting it back in. */
static void scan_all_apps_dir(const char *dir, int is_user_dir, DesktopApp *out, int *n, int *nshadow, int max)
{
    DIR *d = opendir(dir);
    if (!d) {
        return;
    }
    struct dirent *ent;
    while (*n + *nshadow < max && (ent = readdir(d))) {
        size_t len = strlen(ent->d_name);
        if (len < 9 || strcmp(ent->d_name + len - 8, ".desktop")) {
            continue;
        }
        for (int i = 0; i < *n; i++) {
            if (!strcmp(out[i].id, ent->d_name)) {
                goto next; /* a higher-priority dir already provided this id */
            }
        }
        for (int i = 0; i < *nshadow; i++) {
            if (!strcmp(out[max - 1 - i].id, ent->d_name)) {
                goto next; /* ... or hid it */
            }
        }
        {
            char path[512];
            snprintf(path, sizeof(path), "%s/%s", dir, ent->d_name);

            DesktopApp *a = &out[*n];
            memset(a, 0, sizeof(*a));
            char type[16], hidden[16], nodisplay[16], terminal[16];
            DesktopEntryKey keys[] = {
                {"Type", type, sizeof(type), 0},
                {"Hidden", hidden, sizeof(hidden), 0},
                {"Name", a->name, sizeof(a->name), 0},
                {"Comment", a->comment, sizeof(a->comment), 0},
                {"Icon", a->icon, sizeof(a->icon), 0},
                {"Exec", a->exec, sizeof(a->exec), 0},
                {"Categories", a->categories, sizeof(a->categories), 0},
                {"MimeType", a->mimetypes, sizeof(a->mimetypes), 0},
                {"NoDisplay", nodisplay, sizeof(nodisplay), 0},
                {"Terminal", terminal, sizeof(terminal), 0},
            };
            desktop_entry_get_many(path, keys, (int)(sizeof(keys) / sizeof(keys[0])));
            if ((keys[0].found && strcmp(type, "Application")) ||
                (keys[1].found && !strcmp(hidden, "true"))) {
                snprintf(out[max - 1 - *nshadow].id, sizeof(out[0].id), "%s", ent->d_name);
                (*nshadow)++;
                continue;
            }

            snprintf(a->path, sizeof(a->path), "%s", path);
            snprintf(a->id, sizeof(a->id), "%s", ent->d_name);
            if (!keys[2].found) {
                snprintf(a->name, sizeof(a->name), "%s", ent->d_name);
            }
            a->nodisplay = keys[8].found && !strcmp(nodisplay, "true");
            a->terminal = keys[9].found && !strcmp(terminal, "true");
            a->is_user = is_user_dir;
            (*n)++;
        }
    next:;
    }
    closedir(d);
}

void session_apps_dir(char *out, size_t outsz)
{
    const char *xdg = getenv("XDG_DATA_HOME");
    if (xdg && *xdg) {
        snprintf(out, outsz, "%s/kidesktop/applications", xdg);
    } else {
        snprintf(out, outsz, "%s/.local/share/kidesktop/applications", getenv("HOME") ? getenv("HOME") : "/tmp");
    }
}

int scan_all_apps(DesktopApp *out, int max)
{
    int n = 0;
    int nshadow = 0;
    char userdir[512];
    const char *xdg_data = getenv("XDG_DATA_HOME");
    if (xdg_data && *xdg_data) {
        snprintf(userdir, sizeof(userdir), "%s/applications", xdg_data);
    } else {
        snprintf(userdir, sizeof(userdir), "%s/.local/share/applications", getenv("HOME") ? getenv("HOME") : "/tmp");
    }
    scan_all_apps_dir(userdir, 1, out, &n, &nshadow, max);

    char dirs[2048];
    const char *xdg_dirs = getenv("XDG_DATA_DIRS");
    snprintf(dirs, sizeof(dirs), "%s", (xdg_dirs && *xdg_dirs) ? xdg_dirs : "/usr/local/share:/usr/share");
    char sessdir[512];
    session_apps_dir(sessdir, sizeof(sessdir));
    char *save = NULL;
    for (char *tok = strtok_r(dirs, ":", &save); tok; tok = strtok_r(NULL, ":", &save)) {
        char path[512];
        snprintf(path, sizeof(path), "%s/applications", tok);
        if (!strcmp(path, sessdir)) {
            continue;
        }
        scan_all_apps_dir(path, 0, out, &n, &nshadow, max);
    }
    return n;
}

/* ---- kisession.conf ----------------------------------------------------- */

const KisessionServiceDef KISESSION_SERVICES[] = {
    {"dbus", N_("Barramento de sessao (D-Bus) + ambiente de ativacao (vale a partir do proximo login)"), 1},
    {"a11y", N_("Acessibilidade (barramento AT-SPI; vale a partir do proximo login)"), 0},
    {"xisguard", N_("Permissoes XNOTIFY"), 1},
    {"kiconfd", N_("Daemon de tema/cursor/configuracoes"), 1},
    {"xismenu", N_("Registrador do menu de aplicativos (menu global)"), 1},
    {"xisback", N_("Papel de parede"), 1},
    {"xispanel", N_("Painel/barra de tarefas"), 1},
    {"xisdesk", N_("Icones da area de trabalho"), 1},
    {"xiskeys", N_("Atalhos globais de teclado"), 1},
    {"kimemoryd", N_("Historico da area de transferencia"), 1},
    {"kistoryd", N_("Historico de atividade da area de trabalho"), 0},
    {"kimountd", N_("Montagem automatica dos discos marcados na aba Discos"), 1},
    {"audio", N_("pipewire/pulseaudio (so se nada mais ja tiver iniciado um)"), 1},
    {"locker", N_("Bloqueio de tela (xss-lock + i3lock)"), 1},
    {"polkit", N_("Agente de autenticacao polkit"), 1},
    {"wm", N_("Gerenciador de janelas"), 1},
    {"kicomp", N_("Compositor (opcional)"), 1},
    {"screenreader", N_("Leitor de tela orca (precisa de Acessibilidade)"), 0},
    {"autostart", N_("Entradas de inicio automatico XDG (aplicativos instalados)"), 1},
};
_Static_assert(sizeof(KISESSION_SERVICES) / sizeof(KISESSION_SERVICES[0]) == N_KISESSION_SERVICES,
               "N_KISESSION_SERVICES must match KISESSION_SERVICES");

static int kisession_service_index(const char *name)
{
    for (int i = 0; i < N_KISESSION_SERVICES; i++) {
        if (!strcmp(KISESSION_SERVICES[i].name, name)) {
            return i;
        }
    }
    return -1;
}

void kisession_load(KisessionConfig *c)
{
    c->wm[0] = '\0';
    for (int i = 0; i < N_KISESSION_SERVICES; i++) {
        c->enabled[i] = KISESSION_SERVICES[i].default_enabled;
    }

    char path[PATH_MAX];
    resolve_path("kisession.conf", path, sizeof(path));
    FILE *f = xis_fopen_read(path, xis_check_usable);
    if (!f) {
        return;
    }
    char line[1024];
    while (fgets(line, sizeof(line), f)) {
        char *hash = strchr(line, '#');
        if (hash) {
            *hash = '\0';
        }
        char *l = trim(line);
        if (!*l) {
            continue;
        }
        if (!strncmp(l, "SERVICE", 7) && (l[7] == ' ' || l[7] == '\t')) {
            char *p = trim(l + 7);
            char *sp = p;
            while (*sp && *sp != ' ' && *sp != '\t') {
                sp++;
            }
            if (*sp) {
                *sp++ = '\0';
            }
            char *val = trim(sp);
            int idx = kisession_service_index(p);
            if (idx >= 0) {
                c->enabled[idx] = (val[0] == '0') ? 0 : 1;
            }
            continue;
        }
        if (!strncmp(l, "wm", 2)) {
            char *eq = strchr(l, '=');
            if (eq) {
                snprintf(c->wm, sizeof(c->wm), "%s", trim(eq + 1));
            }
        }
    }
    fclose(f);
}

/* SIGHUP to the running kisession, by the pidfile it writes for exactly
 * this (xisserve's "Sair" finds it the same way), verifying /proc/<pid>/comm
 * so a stale pidfile can never signal a recycled pid. Falls back to the
 * pkill-by-name path when there is no usable pidfile. */
static void signal_kisession(void)
{
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    char path[PATH_MAX];
    if (runtime && *runtime && fmt_fits(path, sizeof(path), "%s/kisession.pid", runtime)) {
        FILE *f = fopen(path, "r");
        int pid = 0;
        if (f) {
            if (fscanf(f, "%d", &pid) != 1) {
                pid = 0;
            }
            fclose(f);
        }
        if (pid > 1 && fmt_fits(path, sizeof(path), "/proc/%d/comm", pid)) {
            f = fopen(path, "r");
            char comm[64] = "";
            if (f) {
                if (!fgets(comm, sizeof(comm), f)) {
                    comm[0] = '\0';
                }
                fclose(f);
            }
            comm[strcspn(comm, "\n")] = '\0';
            if (strcmp(comm, "kisession") == 0) {
                if (kill(pid, SIGHUP) == 0) {
                    return;
                }
                g_warning("kiconf: kill(%d, SIGHUP) failed: %s", pid, strerror(errno));
            } else {
                g_warning("kiconf: kisession.pid says %d but /proc/%d/comm is '%s'",
                          pid, pid, comm);
            }
        }
    }
    g_warning("kiconf: no usable kisession pidfile (XDG_RUNTIME_DIR=%s), "
              "falling back to pkill", runtime ? runtime : "(unset)");
    signal_daemon("kisession");
}

void kisession_save(const KisessionConfig *c)
{
    char path[PATH_MAX];
    resolve_path("kisession.conf", path, sizeof(path));
    char tmp[PATH_MAX + 8]; /* path + ".tmp" */
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = xis_write_open(tmp, path);
    if (!f) {
        g_warning("kiconf: could not write '%s': %s", tmp, strerror(errno));
        return;
    }
    fprintf(f, "# kisession config (written by kiconf's Programas padrao / "
                "Iniciar automaticamente tabs)\n");
    fprintf(f, "# See kisession/kisession.c for the full reference.\n\n");
    fprintf(f, "wm = %s\n\n", c->wm);
    for (int i = 0; i < N_KISESSION_SERVICES; i++) {
        fprintf(f, "SERVICE\t%s\t%d\t# %s\n", KISESSION_SERVICES[i].name,
                c->enabled[i], KISESSION_SERVICES[i].doc);
    }
    xis_write_commit(f, tmp, path, xis_check_lines);
    signal_kisession();
}


int run_privileged_script(const char *script, char *const args[], const char *stdin_data)
{
    return xis_rootexec_script(script, args, stdin_data);
}
