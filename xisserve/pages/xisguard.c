/*
 * xisguard.c - the --xisguard page: which programs are using what, with a
 * "Remover acesso" button per program and action (in permissive mode,
 * where a rule changes nothing, "Fechar programa": SIGTERM, then a
 * `--question` offering SIGKILL if it is still running). A plain client of
 * xisguard's control socket (xisguard-ctl.<display>.sock): LIST_ACTIVE
 * for the list (the guard keeps the last reports in memory), GET_STATUS
 * for the protection state, REVOKE_ACCESS for the button, which puts a
 * permanent DENY rule first for that program and action (removable in
 * kiconf's Permissoes tab). Programs stay listed however long ago they
 * last reported; those in the guard's ignore.conf are dimmed, listed last
 * and only behind "Mostrar mais". Opened by xispanel's `xisguard` widget.
 */
#include "../xisserve.h"

#include <ctype.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define XG_POLL_MS 2000
#define XG_MAX_ROWS 64
#define XG_NOW_SECS 5 /* a report this recent still counts as "agora" */

typedef struct {
    char exe[PATH_MAX];
    char action[24];
    long ts;
    int pid;
    gboolean ignored, denied;
} ActiveRow;

static GtkWidget *g_root;
static GtkWidget *g_box;
static guint g_poll_id;
static gboolean g_show_past; /* "Mostrar mais": also list what happened before "agora" */

/* ---- control socket ----------------------------------------------------- */

static void ctl_sockpath(char *out, size_t outsz)
{
    const char *rundir = getenv("XDG_RUNTIME_DIR");
    const char *d = getenv("DISPLAY");
    const char *colon = d ? strrchr(d, ':') : NULL;
    snprintf(out, outsz, "%s/xisguard-ctl.%d.sock", rundir && *rundir ? rundir : "/tmp",
             colon ? atoi(colon + 1) : 0);
}

/* One round trip; malloc'd reply or NULL when xisguard isn't there. */
static char *ctl_request(const char *req)
{
    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    ctl_sockpath(addr.sun_path, sizeof(addr.sun_path));
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return NULL;
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || write(fd, req, strlen(req)) < 0 ||
        write(fd, "\n", 1) < 0) {
        close(fd);
        return NULL;
    }
    size_t len = 0, cap = 65536;
    char *buf = g_malloc(cap);
    ssize_t n;
    while ((n = read(fd, buf + len, cap - len - 1)) > 0) {
        len += (size_t)n;
        if (len + 1 == cap)
            buf = g_realloc(buf, cap *= 2);
    }
    close(fd);
    buf[len] = '\0';
    return buf;
}

static const char *json_find(const char *msg, const char *key)
{
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\":", key);
    const char *p = strstr(msg, pat);
    if (!p)
        return NULL;
    p += strlen(pat);
    while (*p == ' ')
        p++;
    return p;
}

static gboolean json_str(const char *msg, const char *key, char *out, size_t cap)
{
    const char *p = json_find(msg, key);
    out[0] = '\0';
    if (!p || *p != '"')
        return FALSE;
    size_t o = 0;
    for (p++; *p && *p != '"' && o + 1 < cap; p++) {
        if (*p == '\\' && p[1])
            p++;
        out[o++] = *p;
    }
    out[o] = '\0';
    return TRUE;
}

static long json_long(const char *msg, const char *key, long fallback)
{
    const char *p = json_find(msg, key);
    return p && (*p == '-' || (*p >= '0' && *p <= '9')) ? strtol(p, NULL, 10) : fallback;
}

static gboolean json_bool(const char *msg, const char *key)
{
    const char *p = json_find(msg, key);
    return p && strncmp(p, "true", 4) == 0;
}

static void json_escape(char *out, size_t cap, const char *in)
{
    size_t o = 0;
    for (; *in && o + 3 < cap; in++) {
        if (*in == '"' || *in == '\\')
            out[o++] = '\\';
        out[o++] = *in;
    }
    out[o] = '\0';
}

/* ---- data ----------------------------------------------------------------- */

/* Entries of "active":[{...},{...}] (each object is flat, no nested braces). */
static int parse_active(const char *resp, ActiveRow *rows, int max)
{
    const char *p = strstr(resp, "\"active\"");
    p = p ? strchr(p, '[') : NULL;
    int n = 0;
    while (p && n < max) {
        const char *s = strchr(p, '{');
        const char *e = s ? strchr(s, '}') : NULL;
        if (!e)
            break;
        char *obj = g_strndup(s, (gsize)(e - s) + 1);
        ActiveRow *r = &rows[n++];
        memset(r, 0, sizeof(*r));
        json_str(obj, "exe", r->exe, sizeof(r->exe));
        json_str(obj, "action", r->action, sizeof(r->action));
        r->ts = json_long(obj, "ts", 0);
        r->pid = (int)json_long(obj, "pid", 0);
        r->ignored = json_bool(obj, "ignored");
        r->denied = json_bool(obj, "denied");
        g_free(obj);
        p = e + 1;
    }
    return n;
}

static const char *action_text(const char *action)
{
    static const struct {
        const char *name;
        const char *text;
    } map[] = {
        { "ATTACH", N_("usa mem\xc3\xb3ria compartilhada") },
        { "SELECTION", N_("acessa a \xc3\xa1rea de transfer\xc3\xaancia") },
        { "COMPOSITE", N_("acessa outras janelas") },
        { "SCREEN", N_("captura a tela") },
        { "RECORD", N_("grava eventos (teclas)") },
        { "CURSOR", N_("l\xc3\xaa o cursor do mouse") },
        { "INPUT_GRAB", N_("captura mouse/teclado") },
        { "INPUT_INJECT", N_("insere teclas") },
        { "HOTKEY", N_("registra atalhos globais") },
        { "INPUT", N_("captura entrada sem foco") },
        { "MANAGE", N_("lista outras janelas") },
        { "GRAB_OVERRIDE", N_("toma o controle de entrada") },
        { "WARP", N_("move o cursor do mouse") },
        { "FOCUS", N_("rouba o foco") },
        { "RANDR", N_("altera a configura\xc3\xa7\xc3\xa3o das telas") },
        { "OVERLAY", N_("cria janela sobreposta") },
    };
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++)
        if (strcmp(map[i].name, action) == 0)
            return _(map[i].text);
    return action;
}

/* ---- installed-app lookup --------------------------------------------------- */

/* The launcher's own .desktop scan (name + Icon= per installed app),
 * refreshed when the page is shown and reused across its 2s polls --
 * xisserve_scan_apps() itself is backed by the on-disk apps cache, but
 * even that is too much to redo twice a second. */
static GPtrArray *g_apps;

static void apps_refresh(void)
{
    if (g_apps) {
        for (guint i = 0; i < g_apps->len; i++)
            result_entry_free(g_ptr_array_index(g_apps, i));
        g_ptr_array_free(g_apps, TRUE);
    }
    g_apps = xisserve_scan_apps();
}

static gboolean str_ieq(const char *a, const char *b)
{
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b))
            return FALSE;
        a++;
        b++;
    }
    return *a == *b;
}

/* The program an Exec= line actually runs, as a basename: the first
 * token that is not a leading `env`, one of env's options, or a
 * VAR=value assignment. Quotes around the program are stripped. */
static void exec_program(const char *exec, char *out, size_t outsz)
{
    out[0] = '\0';
    const char *p = exec;
    gboolean seen_env = FALSE;
    for (;;) {
        while (*p == ' ' || *p == '\t')
            p++;
        char tok[PATH_MAX];
        size_t o = 0;
        if (*p == '"' || *p == '\'') {
            char q = *p++;
            while (*p && *p != q && o + 1 < sizeof(tok))
                tok[o++] = *p++;
            if (*p == q)
                p++;
        } else {
            while (*p && *p != ' ' && *p != '\t' && o + 1 < sizeof(tok))
                tok[o++] = *p++;
        }
        tok[o] = '\0';
        if (!tok[0])
            return;
        const char *base = strrchr(tok, '/');
        base = base ? base + 1 : tok;
        if (!seen_env && strcmp(base, "env") == 0) {
            seen_env = TRUE;
            continue;
        }
        if (seen_env && (tok[0] == '-' || (strchr(tok, '=') && !strchr(tok, '/'))))
            continue;
        g_strlcpy(out, base, outsz);
        return;
    }
}

/* The installed app whose .desktop entry runs `exe_path`, or NULL.
 * Matches the executable's basename against each entry's Exec program
 * and its .desktop id stem ("firefox" for firefox.desktop), case-
 * insensitively -- the same loose matching the tasklist applies to a
 * WM_CLASS, adapted to the only identity xisguard reports: the path. */
static ResultEntry *app_for_exe(const char *exe_path)
{
    if (!g_apps)
        return NULL;
    const char *base = strrchr(exe_path, '/');
    base = base ? base + 1 : exe_path;
    if (!base[0])
        return NULL;
    for (guint i = 0; i < g_apps->len; i++) {
        ResultEntry *e = g_ptr_array_index(g_apps, i);
        char prog[PATH_MAX];
        exec_program(e->exec, prog, sizeof(prog));
        if (prog[0] && str_ieq(prog, base))
            return e;
        char stem[160];
        g_strlcpy(stem, e->id, sizeof(stem));
        char *dot = strrchr(stem, '.');
        if (dot && strcmp(dot, ".desktop") == 0)
            *dot = '\0';
        if (stem[0] && str_ieq(stem, base))
            return e;
    }
    return NULL;
}

/* ---- widgets ------------------------------------------------------------------ */

static void rebuild(void);

static void style_fg(GtkWidget *w, double alpha)
{
    double r, g, b, a;
    xisserve_get_fg_rgba(&r, &g, &b, &a);
    /* dimmed = blended towards the page background */
    double br, bg, bb, ba;
    xisserve_get_bg_rgba(&br, &bg, &bb, &ba);
    GdkColor c = {0, (guint16)((r * alpha + br * (1 - alpha)) * 65535), (guint16)((g * alpha + bg * (1 - alpha)) * 65535),
                  (guint16)((b * alpha + bb * (1 - alpha)) * 65535)};
    static const GtkStateType states[] = {GTK_STATE_NORMAL, GTK_STATE_ACTIVE, GTK_STATE_PRELIGHT, GTK_STATE_SELECTED};
    for (size_t i = 0; i < sizeof(states) / sizeof(states[0]); i++) {
        gtk_widget_modify_fg(w, states[i], &c);
        gtk_widget_modify_text(w, states[i], &c);
    }
}

static GtkWidget *add_label(const char *markup, double alpha, gboolean wrap)
{
    GtkWidget *l = gtk_label_new(NULL);
    gtk_label_set_markup(GTK_LABEL(l), markup);
    gtk_misc_set_alignment(GTK_MISC(l), 0.0f, 0.5f);
    gtk_label_set_ellipsize(GTK_LABEL(l), PANGO_ELLIPSIZE_END);
    gtk_label_set_line_wrap(GTK_LABEL(l), wrap);
    style_fg(l, alpha);
    gtk_box_pack_start(GTK_BOX(g_box), l, FALSE, FALSE, 0);
    return l;
}

static void age_text(long ts, long now, char *out, size_t outsz)
{
    long d = now - ts;
    if (d < 0)
        d = 0;
    if (d <= XG_NOW_SECS)
        snprintf(out, outsz, "%s", _("agora"));
    else if (d < 60)
        snprintf(out, outsz, _("%ld segundos atr\xc3\xa1s"), d);
    else if (d < 3600)
        snprintf(out, outsz, d < 120 ? _("%ld minuto atr\xc3\xa1s") : _("%ld minutos atr\xc3\xa1s"), d / 60);
    else
        snprintf(out, outsz, d < 7200 ? _("%ld hora atr\xc3\xa1s") : _("%ld horas atr\xc3\xa1s"), d / 3600);
}

/* Programs that are not ignored stay listed however long ago they last
 * reported; the ignored ones are behind "Mostrar mais", whatever their age. */
static gboolean row_visible(const ActiveRow *r)
{
    return !r->ignored || g_show_past;
}

typedef struct {
    char exe[PATH_MAX];
    char action[24];
} RevokeCtx;

static void on_revoke(GtkWidget *btn, gpointer data)
{
    RevokeCtx *c = data;
    /* The rule is for the program, not for one set of arguments. */
    char path[PATH_MAX];
    g_strlcpy(path, c->exe, sizeof(path));
    char *bar = strchr(path, '|');
    if (bar)
        *bar = '\0';
    char pe[PATH_MAX * 2], req[PATH_MAX * 2 + 128];
    json_escape(pe, sizeof(pe), path);
    snprintf(req, sizeof(req), "{\"cmd\":\"REVOKE_ACCESS\",\"action\":\"%s\",\"pattern\":\"%s\"}", c->action, pe);
    char *resp = ctl_request(req);
    gboolean ok = resp && strstr(resp, "\"ok\":true");
    g_free(resp);
    if (ok) {
        gtk_button_set_label(GTK_BUTTON(btn), _("Acesso removido"));
        gtk_widget_set_sensitive(btn, FALSE);
    }
}

/* ---- "Fechar programa" (permissive mode) ---------------------------------- */

#define XG_CLOSE_GRACE_MS 3000

typedef struct {
    int pid;
    char exe[PATH_MAX];
} CloseCtx;

/* The pid was reported a while ago: only touch it if it still runs that program. */
static gboolean pid_is_program(int pid, const char *exe)
{
    char link[64], target[PATH_MAX];
    snprintf(link, sizeof(link), "/proc/%d/exe", pid);
    ssize_t n = readlink(link, target, sizeof(target) - 1);
    if (n <= 0)
        return FALSE;
    target[n] = '\0';
    size_t len = strcspn(exe, "|");
    return strncmp(target, exe, len) == 0 && (target[len] == '\0' || target[len] == ' ');
}

static gboolean pid_alive(int pid)
{
    char path[64], buf[256];
    snprintf(path, sizeof(path), "/proc/%d/stat", pid);
    FILE *f = fopen(path, "r");
    if (!f)
        return FALSE;
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    const char *p = strrchr(buf, ')');
    return p && p[1] == ' ' && p[2] != 'Z' && p[2] != 'X';
}

static void on_force_answer(GPid child, gint status, gpointer data)
{
    CloseCtx *c = data;
    g_spawn_close_pid(child);
    /* the answer is the exit status: 1 = kill, anything else (also a dismissed dialog) = leave it */
    if (WIFEXITED(status) && WEXITSTATUS(status) == 1 && pid_is_program(c->pid, c->exe))
        kill(c->pid, SIGKILL);
    g_free(c);
}

static void ask_force_kill(CloseCtx *c)
{
    const char *base = strrchr(c->exe, '/');
    char name[PATH_MAX];
    g_strlcpy(name, base ? base + 1 : c->exe, sizeof(name));
    char *bar = strchr(name, '|');
    if (bar)
        *bar = '\0';
    char *text = g_strdup_printf(_("%s não fechou. Deseja encerrá-lo à força? Dados não salvos serão perdidos."), name);
    char *t_arg = g_strdup_printf("--text=%s", text);
    char *kill_arg = g_strdup_printf("--button=%s:1", _("Encerrar à força"));
    char *keep_arg = g_strdup_printf("--button=%s:0", _("Cancelar"));
    char self[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
    self[n > 0 ? n : 0] = '\0';
    char *argv[] = { n > 0 ? self : "xisserve", "--question", t_arg, kill_arg, keep_arg, NULL };
    GPid child = 0;
    if (g_spawn_async(NULL, argv, NULL, G_SPAWN_DO_NOT_REAP_CHILD | G_SPAWN_STDOUT_TO_DEV_NULL, NULL, NULL, &child, NULL))
        g_child_watch_add(child, on_force_answer, c);
    else
        g_free(c);
    g_free(text);
    g_free(t_arg);
    g_free(kill_arg);
    g_free(keep_arg);
}

static gboolean close_grace_expired(gpointer data)
{
    CloseCtx *c = data;
    if (pid_alive(c->pid) && pid_is_program(c->pid, c->exe))
        ask_force_kill(c); /* takes over c */
    else
        g_free(c);
    return FALSE;
}

static void on_close_program(GtkWidget *btn, gpointer data)
{
    const CloseCtx *src = data;
    if (!pid_is_program(src->pid, src->exe))
        return;
    CloseCtx *c = g_new0(CloseCtx, 1);
    *c = *src;
    kill(c->pid, SIGTERM);
    gtk_widget_set_sensitive(btn, FALSE);
    g_timeout_add(XG_CLOSE_GRACE_MS, close_grace_expired, c);
}

static GtkWidget *build_action_row(const ActiveRow *r, long now, gboolean dim, gboolean permissive)
{
    GtkWidget *hbox = gtk_hbox_new(FALSE, 6);
    char age[24], text[256];
    age_text(r->ts, now, age, sizeof(age));
    snprintf(text, sizeof(text), "%s \xc2\xb7 %s", action_text(r->action), age);
    GtkWidget *l = gtk_label_new(text);
    gtk_misc_set_alignment(GTK_MISC(l), 0.0f, 0.5f);
    gtk_label_set_ellipsize(GTK_LABEL(l), PANGO_ELLIPSIZE_END);
    style_fg(l, dim ? 0.55 : 0.9);
    gtk_box_pack_start(GTK_BOX(hbox), l, TRUE, TRUE, 12);

    /* Permissive mode allows everything, so a DENY rule would change nothing
     * until it ends: the way to take the access away now is to close the program. */
    GtkWidget *btn;
    if (permissive) {
        btn = gtk_button_new_with_label(_("Fechar programa"));
        gtk_widget_set_sensitive(btn, r->pid > 0);
        if (r->pid > 0) {
            CloseCtx *c = g_new0(CloseCtx, 1);
            c->pid = r->pid;
            g_strlcpy(c->exe, r->exe, sizeof(c->exe));
            g_object_set_data_full(G_OBJECT(btn), "ctx", c, g_free);
            g_signal_connect(btn, "clicked", G_CALLBACK(on_close_program), c);
        }
    } else {
        btn = gtk_button_new_with_label(r->denied ? _("Acesso removido") : _("Remover acesso"));
        gtk_widget_set_sensitive(btn, !r->denied);
    }
    if (!permissive && !r->denied) {
        RevokeCtx *c = g_new0(RevokeCtx, 1);
        g_strlcpy(c->exe, r->exe, sizeof(c->exe));
        g_strlcpy(c->action, r->action, sizeof(c->action));
        /* freed with the button, which rebuild() destroys every poll */
        g_object_set_data_full(G_OBJECT(btn), "ctx", c, g_free);
        g_signal_connect(btn, "clicked", G_CALLBACK(on_revoke), c);
    }
    char name[300];
    snprintf(name, sizeof(name), "%s: %s", r->exe, action_text(r->action));
    xisserve_a11y(btn, NULL, name);
    gtk_box_pack_start(GTK_BOX(hbox), btn, FALSE, FALSE, 0);
    return hbox;
}

/* Rows come newest first; a program's rows are listed together under it, in
 * the order of its newest report. */
static void add_group(const ActiveRow *rows, int n, gboolean ignored, long now, gboolean permissive)
{
    gboolean done[XG_MAX_ROWS] = { FALSE };
    gboolean any = FALSE;
    for (int i = 0; i < n; i++) {
        if (done[i] || rows[i].ignored != ignored || !row_visible(&rows[i]))
            continue;
        if (!any && ignored) {
            gtk_box_pack_start(GTK_BOX(g_box), gtk_hseparator_new(), FALSE, FALSE, 4);
            add_label(_("<small>Ignorados (ignore.conf)</small>"), 0.55, FALSE);
        } else if (any) {
            gtk_box_pack_start(GTK_BOX(g_box), gtk_hseparator_new(), FALSE, FALSE, 2);
        }
        any = TRUE;
        const char *base = strrchr(rows[i].exe, '/');
        char path[PATH_MAX];
        g_strlcpy(path, rows[i].exe, sizeof(path));
        char *bar = strchr(path, '|');
        if (bar)
            *bar = '\0';
        /* Pretty name + icon from the installed .desktop entry when one
         * matches; the executable path stays as the small line either
         * way, since that is the identity the guard's rules act on. */
        ResultEntry *app = app_for_exe(path);
        const char *shown = app && app->name[0] ? app->name : (base ? base + 1 : rows[i].exe);
        char *name_esc = g_markup_escape_text(shown, -1);
        char *path_esc = g_markup_escape_text(path, -1);
        char *markup = g_strdup_printf("<b>%s</b>\n<small>%s</small>", name_esc, path_esc);
        GtkWidget *head = gtk_hbox_new(FALSE, 6);
        GdkPixbuf *icon = app && app->icon_spec[0] ? xisserve_resolve_icon(app->icon_spec, XISSERVE_ICON_PX) : NULL;
        if (icon) {
            GtkWidget *img = gtk_image_new_from_pixbuf(icon);
            g_object_unref(icon);
            gtk_misc_set_alignment(GTK_MISC(img), 0.5f, 0.0f);
            gtk_box_pack_start(GTK_BOX(head), img, FALSE, FALSE, 0);
        }
        GtkWidget *l = gtk_label_new(NULL);
        gtk_label_set_markup(GTK_LABEL(l), markup);
        gtk_misc_set_alignment(GTK_MISC(l), 0.0f, 0.5f);
        gtk_label_set_ellipsize(GTK_LABEL(l), PANGO_ELLIPSIZE_END);
        style_fg(l, ignored ? 0.55 : 1.0);
        gtk_box_pack_start(GTK_BOX(head), l, TRUE, TRUE, 0);
        gtk_box_pack_start(GTK_BOX(g_box), head, FALSE, FALSE, 0);
        g_free(markup);
        g_free(name_esc);
        g_free(path_esc);
        for (int j = i; j < n; j++) {
            if (!done[j] && rows[j].ignored == ignored && strcmp(rows[j].exe, rows[i].exe) == 0) {
                done[j] = TRUE;
                if (!row_visible(&rows[j]))
                    continue;
                gtk_box_pack_start(GTK_BOX(g_box), build_action_row(&rows[j], now, ignored, permissive), FALSE, FALSE, 1);
            }
        }
    }
}

static void clear_rows(void)
{
    GList *children = gtk_container_get_children(GTK_CONTAINER(g_box));
    for (GList *l = children; l; l = l->next)
        gtk_widget_destroy(GTK_WIDGET(l->data));
    g_list_free(children);
}

static void on_permissive_toggled(GtkToggleButton *btn, gpointer data)
{
    (void)data;
    /* The page refreshes on its next poll; rebuilding here would destroy the
     * button inside its own signal. */
    char *resp = ctl_request(gtk_toggle_button_get_active(btn) ? "{\"cmd\":\"SET_PERMISSIVE\",\"enabled\":1}"
                                                              : "{\"cmd\":\"SET_PERMISSIVE\",\"enabled\":0}");
    g_free(resp);
}

static void on_more_clicked(GtkButton *btn, gpointer data)
{
    (void)btn;
    (void)data;
    g_show_past = !g_show_past;
    rebuild();
}

static void rebuild(void)
{
    clear_rows();
    add_label(_("<b>XisGuard</b>"), 1.0, FALSE);

    char *status = ctl_request("{\"cmd\":\"GET_STATUS\"}");
    if (!status || !strstr(status, "\"ok\":true")) {
        g_free(status);
        add_label(_("O XisGuard n\xc3\xa3o est\xc3\xa1 em execu\xc3\xa7\xc3\xa3o."), 0.9, TRUE);
        gtk_widget_show_all(g_box);
        return;
    }
    gboolean enabled = json_long(status, "xnotify_enabled", 1) != 0;
    gboolean permissive = json_long(status, "permissive", 0) != 0;
    g_free(status);
    add_label(enabled ? _("Prote\xc3\xa7\xc3\xa3o ativa") : _("<b>Prote\xc3\xa7\xc3\xa3o DESLIGADA</b>"), 0.9, FALSE);
    GtkWidget *perm = gtk_check_button_new_with_label(_("Modo permissivo (libera tudo, mas continua registrando)"));
    xisserve_style_check(perm);
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(perm), permissive);
    g_signal_connect(perm, "toggled", G_CALLBACK(on_permissive_toggled), NULL);
    gtk_box_pack_start(GTK_BOX(g_box), perm, FALSE, FALSE, 2);
    gtk_box_pack_start(GTK_BOX(g_box), gtk_hseparator_new(), FALSE, FALSE, 2);

    ActiveRow rows[XG_MAX_ROWS];
    char *resp = ctl_request("{\"cmd\":\"LIST_ACTIVE\"}");
    int n = resp ? parse_active(resp, rows, XG_MAX_ROWS) : 0;
    long now = resp ? json_long(resp, "now", (long)time(NULL)) : (long)time(NULL);
    g_free(resp);

    if (n == 0) {
        add_label(_("Nenhum programa usou recursos protegidos desde que o XisGuard iniciou."), 0.9, TRUE);
    } else {
        int n_ignored = 0;
        for (int i = 0; i < n; i++)
            n_ignored += rows[i].ignored;
        add_group(rows, n, FALSE, now, permissive);
        add_group(rows, n, TRUE, now, permissive);
        if (n_ignored) {
            GtkWidget *more = gtk_button_new_with_label(g_show_past ? _("Mostrar menos") : _("Mostrar mais"));
            g_signal_connect(more, "clicked", G_CALLBACK(on_more_clicked), NULL);
            GtkWidget *hb = gtk_hbox_new(FALSE, 0);
            gtk_box_pack_start(GTK_BOX(hb), more, FALSE, FALSE, 0);
            gtk_box_pack_start(GTK_BOX(g_box), hb, FALSE, FALSE, 4);
        }
    }
    gtk_widget_show_all(g_box);
}

static gboolean on_poll(gpointer data)
{
    (void)data;
    rebuild();
    return TRUE;
}

/* ---- page interface ---------------------------------------------------------- */

GtkWidget *page_xisguard_build(void)
{
    g_box = gtk_vbox_new(FALSE, 4);
    gtk_container_set_border_width(GTK_CONTAINER(g_box), 6);

    g_root = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(g_root), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_add_with_viewport(GTK_SCROLLED_WINDOW(g_root), g_box);

    GtkWidget *viewport = gtk_bin_get_child(GTK_BIN(g_root));
    gtk_viewport_set_shadow_type(GTK_VIEWPORT(viewport), GTK_SHADOW_NONE);
    double r, g, b, a;
    xisserve_get_bg_rgba(&r, &g, &b, &a);
    GdkColor bg = {0, (guint16)(r * 65535), (guint16)(g * 65535), (guint16)(b * 65535)};
    gtk_widget_modify_bg(viewport, GTK_STATE_NORMAL, &bg);

    return g_root;
}

void page_xisguard_on_show(void)
{
    apps_refresh();
    rebuild();
    if (!g_poll_id)
        g_poll_id = g_timeout_add(XG_POLL_MS, on_poll, NULL);
}

void page_xisguard_on_hide(void)
{
    if (g_poll_id) {
        g_source_remove(g_poll_id);
        g_poll_id = 0;
    }
}
