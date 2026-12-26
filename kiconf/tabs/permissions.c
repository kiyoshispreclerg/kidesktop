/* kiconf - Permissoes tab: xisguard control socket.
 * See kiconf.c's top doc comment for the overall design. */
#include "../common.h"
#include "../tabs.h"
#include "permissions_rules.h"
#include "../../shared/xis_namespace.h"
#include "../../shared/xis_namespace_conf.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

/* ---- Pattern columns: show the installed app behind a binary ----------
 * A rule pattern that is exactly the executable some installed .desktop
 * launches is shown as that app's icon + name; everything else (arguments,
 * wildcards, unknown programs) stays as the raw string. Only the display
 * changes: the models keep the raw pattern, which is what is edited,
 * removed and written back. */
typedef struct {
    char name[NAME_LEN];
    GdkPixbuf *icon; /* may be NULL */
} XgAppLook;

static GHashTable *g_xg_app_by_bin; /* resolved binary path -> XgAppLook* */

static void xg_exec_binary(const char *exec, char *out, size_t outsz)
{
    out[0] = '\0';
    char **argv = NULL;
    int argc = 0;
    if (!g_shell_parse_argv(exec, &argc, &argv, NULL)) {
        return;
    }
    int i = 0;
    /* "env VAR=x /bin/app": the program is what follows the prefix. */
    while (i < argc - 1) {
        const char *eq = strchr(argv[i], '=');
        if (!strcmp(argv[i], "env") || (eq && !memchr(argv[i], '/', eq - argv[i]))) {
            i++;
        } else {
            break;
        }
    }
    if (i < argc) {
        if (strchr(argv[i], '/')) {
            g_strlcpy(out, argv[i], outsz);
        } else {
            char *full = g_find_program_in_path(argv[i]);
            if (full) {
                g_strlcpy(out, full, outsz);
                g_free(full);
            }
        }
    }
    g_strfreev(argv);
}

static GdkPixbuf *xg_load_icon(const char *icon)
{
    if (!icon[0]) {
        return NULL;
    }
    if (icon[0] == '/') {
        return gdk_pixbuf_new_from_file_at_size(icon, 16, 16, NULL);
    }
    return gtk_icon_theme_load_icon(gtk_icon_theme_get_default(), icon, 16, 0, NULL);
}

static void xg_app_map_build(void)
{
    g_xg_app_by_bin = g_hash_table_new(g_str_hash, g_str_equal);
    DesktopApp *apps = g_malloc(sizeof(DesktopApp) * MAX_DESKTOP_APPS);
    int n = scan_all_apps(apps, MAX_DESKTOP_APPS);
    for (int pass = 0; pass < 2; pass++) { /* visible apps win over NoDisplay ones */
        for (int i = 0; i < n; i++) {
            if (apps[i].nodisplay != pass) {
                continue;
            }
            char bin[512];
            xg_exec_binary(apps[i].exec, bin, sizeof(bin));
            if (!bin[0] || g_hash_table_lookup(g_xg_app_by_bin, bin)) {
                continue;
            }
            XgAppLook *l = g_new0(XgAppLook, 1);
            g_strlcpy(l->name, apps[i].name, sizeof(l->name));
            l->icon = xg_load_icon(apps[i].icon);
            g_hash_table_insert(g_xg_app_by_bin, g_strdup(bin), l);
        }
    }
    g_free(apps);
}

static void xg_pattern_cell_data(GtkTreeViewColumn *col, GtkCellRenderer *cell, GtkTreeModel *model,
                                 GtkTreeIter *iter, gpointer data)
{
    (void)col;
    char *pattern = NULL;
    gtk_tree_model_get(model, iter, GPOINTER_TO_INT(data), &pattern, -1);
    const XgAppLook *l = NULL;
    if (pattern) {
        if (!g_xg_app_by_bin) {
            xg_app_map_build();
        }
        l = g_hash_table_lookup(g_xg_app_by_bin, pattern);
    }
    if (GTK_IS_CELL_RENDERER_PIXBUF(cell)) {
        g_object_set(cell, "pixbuf", l ? l->icon : NULL, "visible", l && l->icon, NULL);
    } else {
        if (l) {
            char *n = g_markup_escape_text(l->name, -1);
            char *r = g_markup_escape_text(pattern, -1);
            char *m = g_strdup_printf("%s  <span size=\"small\" foreground=\"#8a8a8a\">%s</span>", n, r);
            g_object_set(cell, "markup", m, NULL);
            g_free(n);
            g_free(r);
            g_free(m);
        } else {
            g_object_set(cell, "markup", NULL, "text", pattern ? pattern : "", NULL);
        }
    }
    g_free(pattern);
}

static GtkTreeViewColumn *xg_pattern_column(const char *title, int model_col)
{
    GtkTreeViewColumn *tvcol = gtk_tree_view_column_new();
    gtk_tree_view_column_set_title(tvcol, title);
    GtkCellRenderer *pix = gtk_cell_renderer_pixbuf_new();
    GtkCellRenderer *txt = gtk_cell_renderer_text_new();
    gtk_tree_view_column_pack_start(tvcol, pix, FALSE);
    gtk_tree_view_column_pack_start(tvcol, txt, TRUE);
    gtk_tree_view_column_set_cell_data_func(tvcol, pix, xg_pattern_cell_data, GINT_TO_POINTER(model_col), NULL);
    gtk_tree_view_column_set_cell_data_func(tvcol, txt, xg_pattern_cell_data, GINT_TO_POINTER(model_col), NULL);
    return tvcol;
}

/* Permissoes tab widgets + baseline */
static GtkWidget *g_xg_status_label;
static GtkWidget *g_xg_no_pause_chk, *g_xg_quiet_chk, *g_xg_always_kill_chk, *g_xg_log_level_spin;
static GtkWidget *g_xg_secure_mode_chk, *g_xg_permissive_chk;
/* "Avisos": one check per action (XNOTIFY_ACTIONS[1..]) */
static GtkWidget *g_xg_notify_chk[32];
static int g_xg_n_notify_chk;
static GtkWidget *g_xg_rules_view;
static GtkListStore *g_xg_rules_store;
static GtkWidget *g_xg_action_combo, *g_xg_type_combo, *g_xg_pattern_entry;
/* System rules (SYSCONFDIR's xnotify.conf.d directory, *.conf files) --
 * edited through permissions_rules.c. */
static GtkWidget *g_xg_sys_rules_view;
static GtkListStore *g_xg_sys_rules_store;
static GtkWidget *g_xg_sys_rules_status_label;
/* edit row of the system rules page (selecting a rule fills it) */
static GtkWidget *g_xs_type_combo, *g_xs_action_combo, *g_xs_pattern_entry, *g_xs_name_entry, *g_xs_prio_spin;
static char g_xg_sys_dir[512];
/* ignore.conf: programs whose REPORTs are not shown (LIST/ADD/REMOVE_IGNORED) */
static GtkWidget *g_xg_ignored_view, *g_xg_ignored_entry;
static GtkListStore *g_xg_ignored_store;

typedef struct {
    int online;
    int no_pause, quiet, always_kill, log_level, secure_mode;
    int permissive;
    char notify[512]; /* comma list of the actions to tell the user about ("" = none) */
} XgStatus;
static XgStatus g_xg_baseline;

enum { COL_XG_ORDER = 0, COL_XG_TYPE, COL_XG_ACTION, COL_XG_PATTERN, N_XG_COLS };
/* the system rules list: apply order, rule, file it was read from, line there */
enum { COL_XS_ORDER = 0, COL_XS_TYPE, COL_XS_ACTION, COL_XS_PATTERN, COL_XS_FILE, COL_XS_LINE, N_XG_SYS_COLS };

/* XNOTIFY_ACTIONS[i][0] is the protocol token (goes into perms.conf
 * verbatim, never translated); [i][1] is only ever read into a label
 * below, so it's N_()-marked here for extraction and _()-looked-up at
 * the read site instead, same pattern as shortcuts.c's FixedShortcut. */
static const char *const XNOTIFY_ACTIONS[][2] = {
    {"ALL", N_("Todas as acoes")},
    {"ATTACH", N_("Usar memoria compartilhada")},
    {"SELECTION", N_("Acessar area de transferencia")},
    {"COMPOSITE", N_("Acessar outras janelas")},
    {"SCREEN", N_("Capturar e desenhar na tela")},
    {"RECORD", N_("Gravar eventos - como teclas")},
    {"CURSOR", N_("Acessar imagem/posicao do cursor")},
    {"INPUT_GRAB", N_("Capturar mouse ou teclado")},
    {"INPUT_INJECT", N_("Inserir eventos de teclado")},
    {"HOTKEY", N_("Registrar atalhos globais")},
    {"INPUT", N_("Capturar entrada mesmo sem foco")},
    {"MANAGE", N_("Listar/ler propriedades de outras janelas")},
    {"GRAB_OVERRIDE", N_("Permitir roubar um grab (telas de bloqueio)")},
    {"WARP", N_("Mover o cursor do mouse")},
    {"FOCUS", N_("Roubar o foco de entrada")},
    {"RANDR", N_("Mudar configuracao de tela")},
    {"OVERLAY", N_("Criar janela overlay (transparente)")},
    {NULL, NULL},
};

/* Ad hoc scanning for the small flat JSON objects these two control
 * sockets speak -- no library linked for it, see the file doc comment. */
static int json_get_bool(const char *json, const char *key, int deflt)
{
    char pat[80];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) {
        return deflt;
    }
    p += strlen(pat);
    while (*p == ' ' || *p == ':') {
        p++;
    }
    return strncmp(p, "true", 4) == 0;
}

static int json_get_int(const char *json, const char *key, int deflt)
{
    char pat[80];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) {
        return deflt;
    }
    p += strlen(pat);
    while (*p == ' ' || *p == ':') {
        p++;
    }
    return atoi(p);
}

static void json_get_str(const char *json, const char *key, char *out, size_t outsz)
{
    char pat[80];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    out[0] = '\0';
    const char *p = strstr(json, pat);
    if (!p) {
        return;
    }
    p += strlen(pat);
    while (*p == ' ' || *p == ':') {
        p++;
    }
    if (*p != '"') {
        return;
    }
    p++;
    size_t i = 0;
    while (*p && *p != '"' && i + 1 < outsz) {
        out[i++] = *p++;
    }
    out[i] = '\0';
}

static int json_ok(const char *json)
{
    return json_get_bool(json, "ok", 0);
}

/* Escapes '"' and '\\' for embedding `s` as a JSON string value -- the
 * only characters that appear in practice here (exe patterns, action
 * names) that would otherwise break the wire format. */
static void json_escape(const char *s, char *out, size_t outsz)
{
    size_t i = 0;
    for (; *s && i + 2 < outsz; s++) {
        if (*s == '"' || *s == '\\') {
            out[i++] = '\\';
        }
        out[i++] = *s;
    }
    out[i] = '\0';
}

/* ---- Permissoes tab: xisguard control socket -------------------------- */

static void xisguard_ctl_path(char *out, size_t outsz)
{
    const char *rundir = getenv("XDG_RUNTIME_DIR");
    if (!rundir || !*rundir) {
        rundir = "/tmp";
    }
    const char *disp = getenv("DISPLAY");
    int dispnum = 0;
    if (disp && disp[0] == ':') {
        dispnum = atoi(disp + 1);
    }
    snprintf(out, outsz, "%s/xisguard-ctl.%d.sock", rundir, dispnum);
}

static void xisguard_get_status(XgStatus *st)
{
    memset(st, 0, sizeof(*st));
    char path[PATH_MAX];
    xisguard_ctl_path(path, sizeof(path));
    char resp[JSON_BUF_LEN];
    /* no_pause/quiet/always_kill/secure_mode come back as JSON integers
     * (0/1, see xisguard.c's GET_STATUS handler), not the literal
     * true/false json_get_bool() looks for -- using that here always
     * read back 0 regardless of the daemon's real state, which is why
     * every checkbox opened unchecked no matter what xisguard was
     * actually running with. */
    if (json_line_send(path, "{\"cmd\":\"GET_STATUS\"}", resp, sizeof(resp)) && json_ok(resp)) {
        st->online = 1;
        st->no_pause = json_get_int(resp, "no_pause", 0) != 0;
        st->quiet = json_get_int(resp, "quiet", 0) != 0;
        st->always_kill = json_get_int(resp, "always_kill", 0) != 0;
        st->log_level = json_get_int(resp, "log_level", 0);
        st->secure_mode = json_get_int(resp, "secure_mode", 0) != 0;
        st->permissive = json_get_int(resp, "permissive", 0) != 0;
        json_get_str(resp, "notify_actions", st->notify, sizeof(st->notify));
    }
}

/* The table used to stop at 256 rules, hiding the rest of a large
 * perms.conf. The real ceiling now is the 64 KB control-socket reply
 * (JSON_BUF_LEN on both sides), roughly 700+ rules with typical paths. */
#define MAX_XG_RULES 1024
typedef struct {
    char type[16], action[32], pattern[192];
    int order;
} XgRule;

static int xisguard_list_rules(XgRule *rules, int max)
{
    char path[PATH_MAX];
    xisguard_ctl_path(path, sizeof(path));
    char resp[JSON_BUF_LEN];
    if (!json_line_send(path, "{\"cmd\":\"LIST_RULES\"}", resp, sizeof(resp)) || !json_ok(resp)) {
        return 0;
    }
    const char *arr = strstr(resp, "\"rules\"");
    if (!arr) {
        return 0;
    }
    arr = strchr(arr, '[');
    if (!arr) {
        return 0;
    }
    int n = 0;
    const char *p = arr + 1;
    while (n < max) {
        const char *obj_start = strchr(p, '{');
        const char *obj_end = obj_start ? strchr(obj_start, '}') : NULL;
        if (!obj_start || !obj_end) {
            break;
        }
        size_t len = (size_t)(obj_end - obj_start) + 1;
        char obj[512];
        if (len >= sizeof(obj)) {
            len = sizeof(obj) - 1;
        }
        memcpy(obj, obj_start, len);
        obj[len] = '\0';
        rules[n].order = json_get_int(obj, "order", n + 1);
        json_get_str(obj, "type", rules[n].type, sizeof(rules[n].type));
        json_get_str(obj, "action", rules[n].action, sizeof(rules[n].action));
        json_get_str(obj, "pattern", rules[n].pattern, sizeof(rules[n].pattern));
        n++;
        p = obj_end + 1;
        if (*p == ']' || !*p) {
            break;
        }
    }
    return n;
}

/* Asks xisguard where the X server's system-wide rules live (see
 * XISGUARD.md's GET_SYSTEM_RULES_PATH) -- SYSCONFDIR is a compile-time
 * constant of the server, not of kiconf, so this can't just be guessed;
 * xisguard itself learns it the same way (wait_for_secure_conf_dir() in
 * xisguard.c, used to write secure-mode rules via polkit). The server reads
 * two things: the xnotify.conf.d directory (*.conf) and the single
 * xnotify.conf next to it. Returns 1 and fills `dir` (and `file`, which is
 * derived from `dir` if an older xisguard does not report it). */
static int xisguard_get_system_rules_paths(char *dir, size_t dirsz, char *file, size_t filesz)
{
    char path[PATH_MAX];
    xisguard_ctl_path(path, sizeof(path));
    char resp[JSON_BUF_LEN];
    if (!json_line_send(path, "{\"cmd\":\"GET_SYSTEM_RULES_PATH\"}", resp, sizeof(resp)) || !json_ok(resp)) {
        return 0;
    }
    json_get_str(resp, "dir", dir, dirsz);
    if (file) {
        json_get_str(resp, "file", file, filesz);
        size_t n = strlen(dir);
        if (!file[0] && n > 2 && !strcmp(dir + n - 2, ".d")) {
            snprintf(file, filesz, "%.*s", (int)(n - 2), dir);
        }
    }
    return dir[0] != '\0';
}

/* The system rules as last read: kept (with each rule's file, line and
 * order) so a later edit can save every rule back where it came from. */
static XgRuleSet g_xg_sysset;

/* ---- ignore.conf (programs whose REPORTs are hidden) ---- */

static int xisguard_list_ignored(char (*out)[192], int max)
{
    char path[PATH_MAX];
    xisguard_ctl_path(path, sizeof(path));
    char resp[JSON_BUF_LEN];
    if (!json_line_send(path, "{\"cmd\":\"LIST_IGNORED\"}", resp, sizeof(resp)) || !json_ok(resp)) {
        return 0;
    }
    const char *p = strstr(resp, "\"ignored\"");
    p = p ? strchr(p, '[') : NULL;
    int n = 0;
    while (p && n < max) {
        p = strchr(p, '"');
        if (!p) {
            break;
        }
        p++;
        size_t i = 0;
        while (*p && *p != '"' && i + 1 < sizeof(out[0])) {
            if (*p == '\\' && p[1]) {
                p++;
            }
            out[n][i++] = *p++;
        }
        out[n][i] = '\0';
        while (*p && *p != '"') { /* skip the rest of an over-long entry */
            if (*p == '\\' && p[1]) {
                p++;
            }
            p++;
        }
        if (*p == '"') {
            p++;
        }
        n++;
    }
    return n;
}

static int xisguard_send_ignored_cmd(const char *cmd, const char *pattern)
{
    char path[PATH_MAX];
    xisguard_ctl_path(path, sizeof(path));
    char esc[512];
    json_escape(pattern, esc, sizeof(esc));
    char req[640], resp[JSON_BUF_LEN];
    snprintf(req, sizeof(req), "{\"cmd\":\"%s\",\"pattern\":\"%s\"}", cmd, esc);
    return json_line_send(path, req, resp, sizeof(resp)) && json_ok(resp);
}

static int xisguard_send_rule_cmd(const char *cmd, const char *action, const char *pattern, const char *type)
{
    char eaction[64], epattern[256], etype[32];
    json_escape(action, eaction, sizeof(eaction));
    json_escape(pattern, epattern, sizeof(epattern));
    json_escape(type, etype, sizeof(etype));
    char req[512];
    snprintf(req, sizeof(req), "{\"cmd\":\"%s\",\"action\":\"%s\",\"pattern\":\"%s\",\"type\":\"%s\"}",
              cmd, eaction, epattern, etype);
    char path[PATH_MAX];
    xisguard_ctl_path(path, sizeof(path));
    char resp[JSON_BUF_LEN];
    return json_line_send(path, req, resp, sizeof(resp)) && json_ok(resp);
}

static int xisguard_reload(void)
{
    char path[PATH_MAX];
    xisguard_ctl_path(path, sizeof(path));
    char resp[JSON_BUF_LEN];
    return json_line_send(path, "{\"cmd\":\"RELOAD\"}", resp, sizeof(resp)) && json_ok(resp);
}

/* SET_STATUS accepts each field independently -- only the ones that
 * actually changed since the last GET_STATUS/apply are sent, same "diff
 * against baseline" rule as every other tab. */
static void refresh_xg_rules(void);

static void apply_xg_status_diff(int no_pause, int quiet, int always_kill, int log_level, int secure_mode,
                                 const char *notify)
{
    if (!g_xg_baseline.online) {
        return;
    }
    char req[768];
    int pos = snprintf(req, sizeof(req), "{\"cmd\":\"SET_STATUS\"");
    int changed = 0;
    if (no_pause != g_xg_baseline.no_pause) {
        pos += snprintf(req + pos, sizeof(req) - (size_t)pos, ",\"no_pause\":%d", no_pause);
        changed = 1;
    }
    if (quiet != g_xg_baseline.quiet) {
        pos += snprintf(req + pos, sizeof(req) - (size_t)pos, ",\"quiet\":%d", quiet);
        changed = 1;
    }
    if (always_kill != g_xg_baseline.always_kill) {
        pos += snprintf(req + pos, sizeof(req) - (size_t)pos, ",\"always_kill\":%d", always_kill);
        changed = 1;
    }
    if (log_level != g_xg_baseline.log_level) {
        pos += snprintf(req + pos, sizeof(req) - (size_t)pos, ",\"log_level\":%d", log_level);
        changed = 1;
    }
    if (secure_mode != g_xg_baseline.secure_mode) {
        pos += snprintf(req + pos, sizeof(req) - (size_t)pos, ",\"secure_mode\":%d", secure_mode);
        changed = 1;
    }
    if (strcmp(notify, g_xg_baseline.notify) != 0) {
        pos += snprintf(req + pos, sizeof(req) - (size_t)pos, ",\"notify_actions\":\"%s\"", notify[0] ? notify : "NONE");
        changed = 1;
    }
    snprintf(req + pos, sizeof(req) - (size_t)pos, "}");
    if (!changed) {
        return;
    }
    int secure_mode_changed = secure_mode != g_xg_baseline.secure_mode;
    char path[PATH_MAX];
    xisguard_ctl_path(path, sizeof(path));
    char resp[JSON_BUF_LEN];
    json_line_send(path, req, resp, sizeof(resp));
    g_xg_baseline.no_pause = no_pause;
    g_xg_baseline.quiet = quiet;
    g_xg_baseline.always_kill = always_kill;
    g_xg_baseline.log_level = log_level;
    g_xg_baseline.secure_mode = secure_mode;
    snprintf(g_xg_baseline.notify, sizeof(g_xg_baseline.notify), "%s", notify);
    /* Secure mode toggling changes which set of user rules is actually
     * live (see xisguard.c's SET_STATUS handler) -- refresh so the user
     * rules list reflects that instead of showing stale entries. */
    if (secure_mode_changed) {
        refresh_xg_rules();
    }
}

static void refresh_xg_rules(void)
{
    gtk_list_store_clear(g_xg_rules_store);
    XgRule rules[MAX_XG_RULES];
    int n = g_xg_baseline.online ? xisguard_list_rules(rules, MAX_XG_RULES) : 0;
    for (int i = 0; i < n; i++) {
        GtkTreeIter it;
        char order[16];
        snprintf(order, sizeof(order), "%d", rules[i].order);
        gtk_list_store_append(g_xg_rules_store, &it);
        gtk_list_store_set(g_xg_rules_store, &it,
                            COL_XG_ORDER, order, COL_XG_TYPE, rules[i].type, COL_XG_ACTION, rules[i].action,
                            COL_XG_PATTERN, rules[i].pattern, -1);
    }
}

static void refresh_xg_sys_rules(void)
{
    gtk_list_store_clear(g_xg_sys_rules_store);
    char dir[512] = "", file[512] = "";
    int have_dir = g_xg_baseline.online && xisguard_get_system_rules_paths(dir, sizeof(dir), file, sizeof(file));
    int n = have_dir ? xg_ruleset_load(&g_xg_sysset, dir, file) : (xg_ruleset_clear(&g_xg_sysset), 0);
    snprintf(g_xg_sys_dir, sizeof(g_xg_sys_dir), "%s", have_dir ? dir : "");
    for (int i = 0; i < n; i++) {
        const XgFileRule *r = &g_xg_sysset.rules[i];
        char order[16], line[16];
        snprintf(order, sizeof(order), "%d", r->order + 1);
        snprintf(line, sizeof(line), "%d", r->line + 1);
        GtkTreeIter it;
        gtk_list_store_append(g_xg_sys_rules_store, &it);
        gtk_list_store_set(g_xg_sys_rules_store, &it,
                            COL_XS_ORDER, order, COL_XS_TYPE, r->type, COL_XS_ACTION, r->action,
                            COL_XS_PATTERN, r->pattern, COL_XS_FILE, g_xg_sysset.files[r->file].name,
                            COL_XS_LINE, line, -1);
    }
    if (g_xg_sys_rules_status_label) {
        char status[600];
        if (!g_xg_baseline.online) {
            snprintf(status, sizeof(status), _("xisguard inacessivel."));
        } else if (!have_dir) {
            snprintf(status, sizeof(status), _("Nao foi possivel descobrir o diretorio de regras de sistema (timeout do X server)."));
        } else {
            snprintf(status, sizeof(status), _("%d regra(s) carregada(s) de %d arquivo(s)."), n, g_xg_sysset.n_files);
        }
        gtk_label_set_text(GTK_LABEL(g_xg_sys_rules_status_label), status);
    }
}

static void refresh_xg_ignored(void)
{
    gtk_list_store_clear(g_xg_ignored_store);
    static char items[MAX_XG_RULES][192];
    int n = g_xg_baseline.online ? xisguard_list_ignored(items, MAX_XG_RULES) : 0;
    for (int i = 0; i < n; i++) {
        GtkTreeIter it;
        gtk_list_store_append(g_xg_ignored_store, &it);
        gtk_list_store_set(g_xg_ignored_store, &it, 0, items[i], -1);
    }
}

static void on_xg_add_ignored(GtkWidget *widget, gpointer data)
{
    (void)widget;
    (void)data;
    const gchar *pattern = gtk_entry_get_text(GTK_ENTRY(g_xg_ignored_entry));
    if (!g_xg_baseline.online || !pattern[0]) {
        return;
    }
    if (xisguard_send_ignored_cmd("ADD_IGNORED", pattern)) {
        gtk_entry_set_text(GTK_ENTRY(g_xg_ignored_entry), "");
        refresh_xg_ignored();
    }
}

static void on_xg_remove_ignored(GtkWidget *widget, gpointer data)
{
    (void)widget;
    (void)data;
    GtkTreeIter it;
    if (!gtk_tree_selection_get_selected(gtk_tree_view_get_selection(GTK_TREE_VIEW(g_xg_ignored_view)), NULL, &it)) {
        return;
    }
    gchar *pattern;
    gtk_tree_model_get(GTK_TREE_MODEL(g_xg_ignored_store), &it, 0, &pattern, -1);
    if (xisguard_send_ignored_cmd("REMOVE_IGNORED", pattern)) {
        refresh_xg_ignored();
    }
    g_free(pattern);
}

/* Changing which rules are live makes the guard drop everything it granted
 * the server and send the rules again, so programs without a rule lose
 * access and may be closed. Returns 1 if the user accepts. */
static int confirm_authorizations_reset(void)
{
    GtkWidget *dlg = gtk_message_dialog_new(NULL, GTK_DIALOG_MODAL, GTK_MESSAGE_WARNING, GTK_BUTTONS_NONE,
                                            "%s", _("Esta alteracao zera as autorizacoes ja concedidas: o xisguard "
                                                    "recarrega as regras no servidor, e programas abertos que "
                                                    "dependiam delas perdem o acesso e podem ser fechados."));
    dialog_add_answers(dlg, GTK_BUTTONS_OK_CANCEL);
    int ok = gtk_dialog_run(GTK_DIALOG(dlg)) == GTK_RESPONSE_OK;
    gtk_widget_destroy(dlg);
    return ok;
}

static void apply_xg_status_cb(GtkWidget *widget, gpointer data)
{
    (void)widget;
    (void)data;
    int no_pause = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_xg_no_pause_chk));
    int quiet = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_xg_quiet_chk));
    int always_kill = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_xg_always_kill_chk));
    int log_level = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(g_xg_log_level_spin));
    int secure_mode = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_xg_secure_mode_chk));
    char notify[512] = "";
    for (int i = 0; i < g_xg_n_notify_chk; i++) {
        if (gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_xg_notify_chk[i]))) {
            size_t o = strlen(notify);
            snprintf(notify + o, sizeof(notify) - o, "%s%s", o ? "," : "", XNOTIFY_ACTIONS[i + 1][0]);
        }
    }
    if (g_xg_baseline.online && secure_mode != g_xg_baseline.secure_mode && !confirm_authorizations_reset()) {
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g_xg_secure_mode_chk), g_xg_baseline.secure_mode);
        return;
    }
    apply_xg_status_diff(no_pause, quiet, always_kill, log_level, secure_mode, notify);

    int permissive = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_xg_permissive_chk));
    if (g_xg_baseline.online && permissive != g_xg_baseline.permissive) {
        char path[PATH_MAX];
        xisguard_ctl_path(path, sizeof(path));
        char resp[JSON_BUF_LEN];
        json_line_send(path, permissive ? "{\"cmd\":\"SET_PERMISSIVE\",\"enabled\":1,\"persist\":1}"
                                        : "{\"cmd\":\"SET_PERMISSIVE\",\"enabled\":0,\"persist\":1}",
                       resp, sizeof(resp));
        g_xg_baseline.permissive = permissive;
    }
    kiconf_track_rebase(GTK_WIDGET(data));
}

static void on_xg_add_rule(GtkWidget *widget, gpointer data)
{
    (void)widget;
    (void)data;
    if (!g_xg_baseline.online) {
        return;
    }
    gchar *action_disp = gtk_combo_box_get_active_text(GTK_COMBO_BOX(g_xg_action_combo));
    gchar *type = gtk_combo_box_get_active_text(GTK_COMBO_BOX(g_xg_type_combo));
    const gchar *pattern = gtk_entry_get_text(GTK_ENTRY(g_xg_pattern_entry));
    if (!action_disp || !type || !pattern[0]) {
        g_free(action_disp);
        g_free(type);
        return;
    }
    /* action_disp is "NAME -- description"; only NAME goes over the wire */
    char action[32];
    char *sep = strstr(action_disp, " -- ");
    size_t len = sep ? (size_t)(sep - action_disp) : strlen(action_disp);
    if (len >= sizeof(action)) {
        len = sizeof(action) - 1;
    }
    memcpy(action, action_disp, len);
    action[len] = '\0';

    if (xisguard_send_rule_cmd("ADD_RULE", action, pattern, type)) {
        refresh_xg_rules();
        gtk_entry_set_text(GTK_ENTRY(g_xg_pattern_entry), "");
    }
    g_free(action_disp);
    g_free(type);
}

/* Duplicate rule lines still sitting in perms.conf, as counted by the
 * guard's last load (LIST_RULES "duplicates"); the table itself never
 * shows them, the guard skips them on load. -1 when the guard does not
 * answer or is too old to report the count. */
static int xisguard_duplicate_count(void)
{
    char path[PATH_MAX];
    xisguard_ctl_path(path, sizeof(path));
    char resp[JSON_BUF_LEN];
    if (!json_line_send(path, "{\"cmd\":\"LIST_RULES\"}", resp, sizeof(resp)) || !json_ok(resp)) {
        return -1;
    }
    return json_get_int(resp, "duplicates", -1);
}

/* Asks the guard to rewrite perms.conf without the duplicate lines.
 * Returns how many lines it removed, or -1 on failure. */
static int xisguard_remove_duplicates(void)
{
    char path[PATH_MAX];
    xisguard_ctl_path(path, sizeof(path));
    char resp[JSON_BUF_LEN];
    if (!json_line_send(path, "{\"cmd\":\"REMOVE_DUPLICATES\"}", resp, sizeof(resp)) || !json_ok(resp)) {
        return -1;
    }
    return json_get_int(resp, "removed", -1);
}

static void xg_message(GtkMessageType type, const char *text)
{
    GtkWidget *dlg = gtk_message_dialog_new(NULL, GTK_DIALOG_MODAL, type, GTK_BUTTONS_NONE, "%s", text);
    dialog_add_answers(dlg, GTK_BUTTONS_CLOSE);
    gtk_dialog_run(GTK_DIALOG(dlg));
    gtk_widget_destroy(dlg);
}

static void on_xg_remove_duplicates(GtkWidget *widget, gpointer data)
{
    (void)widget;
    (void)data;
    if (!g_xg_baseline.online) {
        return;
    }
    int duplicates = xisguard_duplicate_count();
    if (duplicates < 0) {
        xg_message(GTK_MESSAGE_ERROR,
                   _("O xisguard nao informou as regras duplicadas. Ele esta rodando e atualizado?"));
        return;
    }
    if (duplicates == 0) {
        xg_message(GTK_MESSAGE_INFO, _("Nao ha regras duplicadas no perms.conf."));
        return;
    }
    char text[512];
    snprintf(text, sizeof(text),
             _("Remover %d linha(s) duplicada(s) do perms.conf?\n\n"
               "A primeira ocorrencia de cada regra fica, e comentarios e as demais linhas nao mudam. "
               "As regras em vigor nao mudam."),
             duplicates);
    GtkWidget *dlg = gtk_message_dialog_new(NULL, GTK_DIALOG_MODAL, GTK_MESSAGE_QUESTION, GTK_BUTTONS_NONE,
                                            "%s", text);
    dialog_add_answers(dlg, GTK_BUTTONS_OK_CANCEL);
    int ok = gtk_dialog_run(GTK_DIALOG(dlg)) == GTK_RESPONSE_OK;
    gtk_widget_destroy(dlg);
    if (!ok) {
        return;
    }
    if (xisguard_remove_duplicates() < 0) {
        xg_message(GTK_MESSAGE_ERROR, _("O xisguard nao conseguiu remover as duplicadas do perms.conf."));
        return;
    }
    refresh_xg_rules();
}

static void on_xg_remove_rule(GtkWidget *widget, gpointer data)
{
    (void)widget;
    GtkTreeView *view = GTK_TREE_VIEW(data);
    GtkTreeSelection *sel = gtk_tree_view_get_selection(view);
    GtkTreeIter it;
    if (!gtk_tree_selection_get_selected(sel, NULL, &it)) {
        return;
    }
    gchar *type, *action, *pattern;
    gtk_tree_model_get(GTK_TREE_MODEL(g_xg_rules_store), &it,
                        COL_XG_TYPE, &type, COL_XG_ACTION, &action, COL_XG_PATTERN, &pattern, -1);
    if (confirm_authorizations_reset() && xisguard_send_rule_cmd("REMOVE_RULE", action, pattern, type)) {
        refresh_xg_rules();
    }
    g_free(type);
    g_free(action);
    g_free(pattern);
}

/* ---- editing the system rules: every change is written back to the file it
 * came from (see permissions_rules.c) through polkit, then the guard asks the
 * X server to RELOAD. On any failure the list is re-read from disk. ---- */

static int selected_sys_rule(void)
{
    GtkTreeIter it;
    GtkTreeModel *model;
    if (!gtk_tree_selection_get_selected(gtk_tree_view_get_selection(GTK_TREE_VIEW(g_xg_sys_rules_view)), &model, &it)) {
        return -1;
    }
    GtkTreePath *path = gtk_tree_model_get_path(model, &it);
    int idx = gtk_tree_path_get_indices(path)[0];
    gtk_tree_path_free(path);
    return idx;
}

static void on_xs_selection_changed(GtkTreeSelection *sel, gpointer data)
{
    (void)sel;
    (void)data;
    int idx = selected_sys_rule();
    if (idx < 0 || idx >= g_xg_sysset.n_rules) {
        return;
    }
    const XgFileRule *r = &g_xg_sysset.rules[idx];
    gtk_combo_box_set_active(GTK_COMBO_BOX(g_xs_type_combo), strcmp(r->type, "DENY") ? 0 : 1);
    gtk_entry_set_text(GTK_ENTRY(GTK_BIN(g_xs_action_combo)->child), r->action);
    gtk_entry_set_text(GTK_ENTRY(g_xs_pattern_entry), r->pattern);
}

/* Saves the edited model; the guard then makes the server RELOAD. */
static void finish_sys_change(int saved, const char *err)
{
    if (saved) {
        if (!xisguard_reload()) {
            err = _("Salvo, mas o xisguard nao respondeu ao RELOAD.");
            saved = 0;
        }
    }
    if (!saved && err) {
        GtkWidget *dlg = gtk_message_dialog_new(NULL, GTK_DIALOG_MODAL, GTK_MESSAGE_ERROR, GTK_BUTTONS_NONE,
                                                "%s", err);
        dialog_add_answers(dlg, GTK_BUTTONS_CLOSE);
        gtk_dialog_run(GTK_DIALOG(dlg));
        gtk_widget_destroy(dlg);
    }
    refresh_xg_rules();
    refresh_xg_sys_rules();
}

static int read_sys_form(char *type, size_t type_sz, char *action, size_t action_sz, const char **pattern)
{
    char *t = gtk_combo_box_get_active_text(GTK_COMBO_BOX(g_xs_type_combo));
    snprintf(type, type_sz, "%s", t ? t : "");
    g_free(t);
    snprintf(action, action_sz, "%s", gtk_entry_get_text(GTK_ENTRY(GTK_BIN(g_xs_action_combo)->child)));
    *pattern = gtk_entry_get_text(GTK_ENTRY(g_xs_pattern_entry));
    return 1;
}

static void on_xs_apply(GtkWidget *widget, gpointer data)
{
    (void)widget;
    (void)data;
    int idx = selected_sys_rule();
    if (idx < 0) {
        return;
    }
    char type[16], action[32], err[256] = "";
    const char *pattern;
    read_sys_form(type, sizeof(type), action, sizeof(action), &pattern);
    if (!xg_ruleset_edit(&g_xg_sysset, idx, type, action, pattern, err, sizeof(err))) {
        finish_sys_change(0, err);
        return;
    }
    finish_sys_change(xg_ruleset_save(&g_xg_sysset, err, sizeof(err)), err);
}

static void on_xs_remove(GtkWidget *widget, gpointer data)
{
    (void)widget;
    (void)data;
    int idx = selected_sys_rule();
    if (idx < 0 || !xg_ruleset_remove(&g_xg_sysset, idx)) {
        return;
    }
    char err[256] = "";
    finish_sys_change(xg_ruleset_save(&g_xg_sysset, err, sizeof(err)), err);
}

static void on_xs_add(GtkWidget *widget, gpointer data)
{
    (void)widget;
    (void)data;
    char type[16], action[32], err[256] = "";
    const char *pattern;
    read_sys_form(type, sizeof(type), action, sizeof(action), &pattern);
    if (!g_xg_sys_dir[0] ||
        !xg_ruleset_add(&g_xg_sysset, g_xg_sys_dir, gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(g_xs_prio_spin)),
                        gtk_entry_get_text(GTK_ENTRY(g_xs_name_entry)), type, action, pattern, err, sizeof(err))) {
        finish_sys_change(0, err[0] ? err : _("Diretorio de regras de sistema desconhecido."));
        return;
    }
    finish_sys_change(xg_ruleset_save(&g_xg_sysset, err, sizeof(err)), err);
}

static void on_xg_reload(GtkWidget *widget, gpointer data)
{
    (void)widget;
    (void)data;
    xisguard_reload();
    refresh_xg_rules();
    refresh_xg_sys_rules();
    refresh_xg_ignored();
}


/* ---- Namespace types + live namespaces ----------------------------------
 *
 * Upper half of the tab. Left: the container types from
 * namespace-types.conf (shared/xis_namespace_conf.h) -- name plus the
 * capability checkboxes, written back with Aplicar. Right: the
 * namespaces the server has right now, read-only, queried when this
 * tab is built (kiconf builds a tab on first visit and rebuilds it on
 * every return, so building is showing) and on Atualizar.
 *
 * The tab is torn down and rebuilt on every switch, so all of this
 * state is re-read from disk/server in build_namespace_section() and
 * unapplied edits are discarded, same as the rest of kiconf. */

static const struct {
    uint32_t cap;
    const char *label;
    const char *tooltip;
} kNsCaps[] = {
    { XIS_NS_CAP_MOUSE_MOTION, N_("Movimento do mouse"), "mouse-motion" },
    { XIS_NS_CAP_SHAPE, N_("Forma da janela (shape)"), "shape" },
    { XIS_NS_CAP_TRANSPARENCY, N_("Transparencia"), "transparency" },
    { XIS_NS_CAP_INPUT, N_("Entrada (xinput)"), "xinput" },
    { XIS_NS_CAP_KEYBOARD, N_("Teclado (xkeyboard)"), "xkeyboard" },
    { XIS_NS_CAP_ADMIN, N_("Admin (gerenciar namespaces)"),
      N_("Um container com admin pode gerenciar namespaces e sair do proprio isolamento.") },
};

static XisNsType g_ns_types[XIS_NS_TYPES_MAX];
static int g_ns_n_types;
static int g_ns_selected; /* index into g_ns_types, -1 = none */
static GtkListStore *g_ns_types_store;
static GtkWidget *g_ns_name_entry;
static GtkWidget *g_ns_cap_chk[6];
static GtkWidget *g_ns_status_label;
static GtkListStore *g_ns_live_store;
static GtkWidget *g_ns_live_status;
static gboolean g_ns_loading; /* suppress edit signals while filling widgets */

static void ns_caps_text(uint32_t caps, char *out, size_t outsz)
{
    out[0] = '\0';
    for (size_t i = 0; i < sizeof(kNsCaps) / sizeof(kNsCaps[0]); i++) {
        if (!(caps & kNsCaps[i].cap))
            continue;
        const char *name = xis_ns_capability_name(kNsCaps[i].cap);
        size_t len = strlen(out);
        snprintf(out + len, outsz - len, "%s%s", len ? " " : "", name);
    }
    if (!out[0])
        snprintf(out, outsz, "%s", _("(nenhuma)"));
}

static void ns_refresh_types_list(void)
{
    gtk_list_store_clear(g_ns_types_store);
    for (int i = 0; i < g_ns_n_types; i++) {
        char caps[256];
        ns_caps_text(g_ns_types[i].capabilities, caps, sizeof(caps));
        GtkTreeIter iter;
        gtk_list_store_append(g_ns_types_store, &iter);
        gtk_list_store_set(g_ns_types_store, &iter, 0, g_ns_types[i].name, 1, caps, -1);
    }
}

static void ns_load_editor(void)
{
    g_ns_loading = TRUE;
    gboolean have = g_ns_selected >= 0 && g_ns_selected < g_ns_n_types;
    gtk_entry_set_text(GTK_ENTRY(g_ns_name_entry),
                       have ? g_ns_types[g_ns_selected].name : "");
    gtk_widget_set_sensitive(g_ns_name_entry, have);
    for (size_t i = 0; i < sizeof(kNsCaps) / sizeof(kNsCaps[0]); i++) {
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g_ns_cap_chk[i]),
                                     have && (g_ns_types[g_ns_selected].capabilities &
                                              kNsCaps[i].cap));
        gtk_widget_set_sensitive(g_ns_cap_chk[i], have);
    }
    g_ns_loading = FALSE;
}

static void on_ns_type_selected(GtkTreeSelection *sel, gpointer data)
{
    (void)data;
    GtkTreeModel *model;
    GtkTreeIter iter;
    if (gtk_tree_selection_get_selected(sel, &model, &iter)) {
        GtkTreePath *path = gtk_tree_model_get_path(model, &iter);
        g_ns_selected = gtk_tree_path_get_indices(path)[0];
        gtk_tree_path_free(path);
    } else {
        g_ns_selected = -1;
    }
    ns_load_editor();
}

static void on_ns_name_changed(GtkEditable *editable, gpointer data)
{
    (void)data;
    if (g_ns_loading || g_ns_selected < 0)
        return;
    const char *text = gtk_entry_get_text(GTK_ENTRY(editable));
    g_strlcpy(g_ns_types[g_ns_selected].name, text,
              sizeof(g_ns_types[g_ns_selected].name));
    GtkTreeIter iter;
    if (gtk_tree_model_iter_nth_child(GTK_TREE_MODEL(g_ns_types_store), &iter,
                                      NULL, g_ns_selected))
        gtk_list_store_set(g_ns_types_store, &iter, 0,
                           g_ns_types[g_ns_selected].name, -1);
}

static void on_ns_cap_toggled(GtkToggleButton *chk, gpointer data)
{
    if (g_ns_loading || g_ns_selected < 0)
        return;
    uint32_t cap = GPOINTER_TO_UINT(data);
    if (gtk_toggle_button_get_active(chk))
        g_ns_types[g_ns_selected].capabilities |= cap;
    else
        g_ns_types[g_ns_selected].capabilities &= ~cap;
    char caps[256];
    ns_caps_text(g_ns_types[g_ns_selected].capabilities, caps, sizeof(caps));
    GtkTreeIter iter;
    if (gtk_tree_model_iter_nth_child(GTK_TREE_MODEL(g_ns_types_store), &iter,
                                      NULL, g_ns_selected))
        gtk_list_store_set(g_ns_types_store, &iter, 1, caps, -1);
}

static void on_ns_new_type(GtkWidget *widget, gpointer data)
{
    (void)widget;
    (void)data;
    if (g_ns_n_types >= XIS_NS_TYPES_MAX)
        return;
    XisNsType *t = &g_ns_types[g_ns_n_types];
    snprintf(t->name, sizeof(t->name), "%s", _("Novo tipo"));
    t->capabilities = 0;
    g_ns_selected = g_ns_n_types++;
    ns_refresh_types_list();
    ns_load_editor();
    gtk_widget_grab_focus(g_ns_name_entry);
    gtk_editable_select_region(GTK_EDITABLE(g_ns_name_entry), 0, -1);
}

static void on_ns_remove_type(GtkWidget *widget, gpointer data)
{
    (void)widget;
    (void)data;
    if (g_ns_selected < 0)
        return;
    memmove(&g_ns_types[g_ns_selected], &g_ns_types[g_ns_selected + 1],
            (size_t)(g_ns_n_types - g_ns_selected - 1) * sizeof(XisNsType));
    g_ns_n_types--;
    if (g_ns_selected >= g_ns_n_types)
        g_ns_selected = g_ns_n_types - 1;
    ns_refresh_types_list();
    ns_load_editor();
}

static void on_ns_apply(GtkWidget *widget, gpointer data)
{
    (void)widget;
    (void)data;
    /* The config directory may not exist on a fresh account. */
    char path[4096];
    xis_ns_conf_path(path, sizeof(path));
    char *dir = g_path_get_dirname(path);
    g_mkdir_with_parents(dir, 0755);
    g_free(dir);

    if (xis_ns_types_save(g_ns_types, g_ns_n_types) == 0)
        gtk_label_set_text(GTK_LABEL(g_ns_status_label), _("Tipos salvos."));
    else
        gtk_label_set_text(GTK_LABEL(g_ns_status_label),
                           _("Nao foi possivel salvar os tipos."));
}

static void ns_refresh_live(GtkWidget *widget, gpointer data)
{
    (void)widget;
    (void)data;
    gtk_list_store_clear(g_ns_live_store);
    XisNs *ns = xis_ns_connect(NULL, NULL);
    if (!ns) {
        gtk_label_set_text(GTK_LABEL(g_ns_live_status),
                           _("Servidor sem X-NAMESPACE (ou kiconf fora do root)."));
        return;
    }
    XisNsInfo infos[64];
    int count = 0;
    if (xis_ns_list(ns, infos, 64, &count) != 0) {
        gtk_label_set_text(GTK_LABEL(g_ns_live_status),
                           _("Nao foi possivel listar os namespaces."));
        xis_ns_close(ns);
        return;
    }
    int listed = count < 64 ? count : 64;
    for (int i = 0; i < listed; i++) {
        char caps[256];
        ns_caps_text(infos[i].capabilities, caps, sizeof(caps));
        GtkTreeIter iter;
        gtk_list_store_append(g_ns_live_store, &iter);
        gtk_list_store_set(g_ns_live_store, &iter, 0, infos[i].name,
                           1, (int)infos[i].refcnt, 2, caps, -1);
    }
    xis_ns_close(ns);
    char *text = g_strdup_printf(_("%d namespace(s) no servidor."), count);
    gtk_label_set_text(GTK_LABEL(g_ns_live_status), text);
    g_free(text);
}

static GtkWidget *ns_tree(GtkListStore *store, const char **titles, int n_cols)
{
    GtkWidget *view = gtk_tree_view_new_with_model(GTK_TREE_MODEL(store));
    for (int col = 0; col < n_cols; col++) {
        GtkCellRenderer *renderer = gtk_cell_renderer_text_new();
        GtkTreeViewColumn *tvcol =
            gtk_tree_view_column_new_with_attributes(titles[col], renderer,
                                                     "text", col, NULL);
        gtk_tree_view_column_set_expand(tvcol, col == n_cols - 1);
        gtk_tree_view_append_column(GTK_TREE_VIEW(view), tvcol);
    }
    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll),
                                   GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_size_request(scroll, -1, 110);
    gtk_container_add(GTK_CONTAINER(scroll), view);
    /* The view rides along so callers can reach its selection. */
    g_object_set_data(G_OBJECT(scroll), "view", view);
    return scroll;
}

static GtkWidget *build_namespace_section(void)
{
    g_ns_n_types = xis_ns_types_load(g_ns_types, XIS_NS_TYPES_MAX);
    g_ns_selected = g_ns_n_types > 0 ? 0 : -1;

    GtkWidget *row = gtk_hbox_new(FALSE, 6);

    /* Left: type editor. */
    GtkWidget *editor = gtk_vbox_new(FALSE, 4);
    g_ns_types_store = gtk_list_store_new(2, G_TYPE_STRING, G_TYPE_STRING);
    const char *type_titles[] = { _("Tipo"), _("Capacidades") };
    GtkWidget *types_scroll = ns_tree(g_ns_types_store, type_titles, 2);
    GtkWidget *types_view = g_object_get_data(G_OBJECT(types_scroll), "view");
    g_signal_connect(gtk_tree_view_get_selection(GTK_TREE_VIEW(types_view)),
                     "changed", G_CALLBACK(on_ns_type_selected), NULL);
    gtk_box_pack_start(GTK_BOX(editor), types_scroll, TRUE, TRUE, 0);

    GtkWidget *name_row = gtk_hbox_new(FALSE, 4);
    gtk_box_pack_start(GTK_BOX(name_row), gtk_label_new(_("Nome:")), FALSE, FALSE, 0);
    g_ns_name_entry = gtk_entry_new();
    gtk_entry_set_max_length(GTK_ENTRY(g_ns_name_entry), XIS_NS_TYPE_NAME_MAX - 1);
    g_signal_connect(g_ns_name_entry, "changed", G_CALLBACK(on_ns_name_changed), NULL);
    gtk_box_pack_start(GTK_BOX(name_row), g_ns_name_entry, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(editor), name_row, FALSE, FALSE, 0);

    GtkWidget *caps_table = gtk_table_new(3, 2, FALSE);
    for (size_t i = 0; i < sizeof(kNsCaps) / sizeof(kNsCaps[0]); i++) {
        GtkWidget *chk = gtk_check_button_new_with_label(_(kNsCaps[i].label));
        gtk_widget_set_tooltip_text(chk, _(kNsCaps[i].tooltip));
        g_signal_connect(chk, "toggled", G_CALLBACK(on_ns_cap_toggled),
                         GUINT_TO_POINTER(kNsCaps[i].cap));
        g_ns_cap_chk[i] = chk;
        gtk_table_attach(GTK_TABLE(caps_table), chk, (int)(i % 2), (int)(i % 2) + 1,
                         (int)(i / 2), (int)(i / 2) + 1, GTK_FILL, GTK_FILL, 4, 1);
    }
    gtk_box_pack_start(GTK_BOX(editor), caps_table, FALSE, FALSE, 0);

    GtkWidget *btn_row = gtk_hbox_new(FALSE, 4);
    GtkWidget *new_btn = gtk_button_new_with_label(_("Novo"));
    g_signal_connect(new_btn, "clicked", G_CALLBACK(on_ns_new_type), NULL);
    GtkWidget *remove_btn = gtk_button_new_with_label(_("Remover"));
    g_signal_connect(remove_btn, "clicked", G_CALLBACK(on_ns_remove_type), NULL);
    GtkWidget *apply_btn = gtk_button_new_with_label(_("Aplicar"));
    g_signal_connect(apply_btn, "clicked", G_CALLBACK(on_ns_apply), NULL);
    gtk_box_pack_start(GTK_BOX(btn_row), new_btn, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(btn_row), remove_btn, FALSE, FALSE, 0);
    gtk_box_pack_end(GTK_BOX(btn_row), apply_btn, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(editor), btn_row, FALSE, FALSE, 0);
    g_ns_status_label = gtk_label_new("");
    gtk_misc_set_alignment(GTK_MISC(g_ns_status_label), 0, 0.5);
    gtk_box_pack_start(GTK_BOX(editor), g_ns_status_label, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(row), frame_with(_("Tipos de namespace"), editor),
                       TRUE, TRUE, 0);

    /* Right: live namespaces, read-only. */
    GtkWidget *live = gtk_vbox_new(FALSE, 4);
    g_ns_live_store = gtk_list_store_new(3, G_TYPE_STRING, G_TYPE_INT, G_TYPE_STRING);
    const char *live_titles[] = { _("Namespace"), _("Clientes"), _("Capacidades") };
    gtk_box_pack_start(GTK_BOX(live), ns_tree(g_ns_live_store, live_titles, 3),
                       TRUE, TRUE, 0);
    GtkWidget *live_btn_row = gtk_hbox_new(FALSE, 4);
    g_ns_live_status = gtk_label_new("");
    gtk_misc_set_alignment(GTK_MISC(g_ns_live_status), 0, 0.5);
    gtk_box_pack_start(GTK_BOX(live_btn_row), g_ns_live_status, TRUE, TRUE, 0);
    GtkWidget *refresh_btn = gtk_button_new_with_label(_("Atualizar"));
    g_signal_connect(refresh_btn, "clicked", G_CALLBACK(ns_refresh_live), NULL);
    gtk_box_pack_end(GTK_BOX(live_btn_row), refresh_btn, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(live), live_btn_row, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(row), frame_with(_("Namespaces existentes"), live),
                       TRUE, TRUE, 0);

    ns_refresh_types_list();
    if (g_ns_selected >= 0) {
        GtkTreePath *path = gtk_tree_path_new_from_indices(g_ns_selected, -1);
        gtk_tree_selection_select_path(
            gtk_tree_view_get_selection(GTK_TREE_VIEW(types_view)), path);
        gtk_tree_path_free(path);
    }
    ns_load_editor();
    ns_refresh_live(NULL, NULL);
    return row;
}

GtkWidget *build_permissions_tab(void)
{
    xisguard_get_status(&g_xg_baseline);

    GtkWidget *outer = gtk_vbox_new(FALSE, 4);
    gtk_container_set_border_width(GTK_CONTAINER(outer), 8);

    /* Upper half: namespace type management (the namespace-types.conf
     * editor) lives here; the xisguard controls that used to sit here
     * moved into the first page of the notebook below. */
    gtk_box_pack_start(GTK_BOX(outer), build_namespace_section(), FALSE, FALSE, 0);

    /* First notebook page: what used to be the upper half -- execution
     * mode, warnings and their Aplicar button. */
    GtkWidget *status_page = gtk_vbox_new(FALSE, 4);
    gtk_container_set_border_width(GTK_CONTAINER(status_page), 4);
    if (!g_xg_baseline.online) {
        g_xg_status_label = warning_row(_("xisguard inacessivel (daemon parado, ou socket de controle ainda nao existe)."));
        gtk_box_pack_start(GTK_BOX(status_page), g_xg_status_label, FALSE, FALSE, 0);
    }

    GtkWidget *status_table = gtk_table_new(6, 2, FALSE);
    g_xg_no_pause_chk = gtk_check_button_new_with_label(_("Nao pausar programas"));
    gtk_widget_set_tooltip_text(g_xg_no_pause_chk, "no_pause");
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g_xg_no_pause_chk), g_xg_baseline.no_pause);
    gtk_table_attach(GTK_TABLE(status_table), g_xg_no_pause_chk, 0, 2, 0, 1, GTK_FILL, GTK_FILL, 4, 1);
    g_xg_quiet_chk = gtk_check_button_new_with_label(_("Sem notificacoes"));
    gtk_widget_set_tooltip_text(g_xg_quiet_chk, "quiet");
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g_xg_quiet_chk), g_xg_baseline.quiet);
    gtk_table_attach(GTK_TABLE(status_table), g_xg_quiet_chk, 0, 2, 1, 2, GTK_FILL, GTK_FILL, 4, 1);
    g_xg_always_kill_chk = gtk_check_button_new_with_label(_("Sempre encerrar o programa ao negar"));
    gtk_widget_set_tooltip_text(g_xg_always_kill_chk, "always_kill");
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g_xg_always_kill_chk), g_xg_baseline.always_kill);
    gtk_table_attach(GTK_TABLE(status_table), g_xg_always_kill_chk, 0, 2, 2, 3, GTK_FILL, GTK_FILL, 4, 1);
    g_xg_secure_mode_chk = gtk_check_button_new_with_label(_("Modo seguro"));
    gtk_widget_set_tooltip_text(g_xg_secure_mode_chk, _("Regras de usuario desligadas; novas regras permanentes pedem senha root"));
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g_xg_secure_mode_chk), g_xg_baseline.secure_mode);
    gtk_table_attach(GTK_TABLE(status_table), g_xg_secure_mode_chk, 0, 2, 3, 4, GTK_FILL, GTK_FILL, 4, 1);
    g_xg_log_level_spin = gtk_spin_button_new_with_range(0, 5, 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(g_xg_log_level_spin), g_xg_baseline.log_level);
    labeled_row(status_table, 4, _("Nivel de log:"), g_xg_log_level_spin);
    g_xg_permissive_chk = gtk_check_button_new_with_label(_("Modo permissivo (libera tudo, so registra)"));
    gtk_widget_set_tooltip_text(g_xg_permissive_chk,
        _("O XisGuard libera todas as acoes mas os programas continuam sendo registrados. "
          "Fica salvo e vale tambem nas proximas sessoes (padrao em instalacoes novas). "
          "Programas que ja ganharam acesso so o perdem ao reconectar."));
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g_xg_permissive_chk), g_xg_baseline.permissive);
    gtk_table_attach(GTK_TABLE(status_table), g_xg_permissive_chk, 0, 2, 5, 6, GTK_FILL, GTK_FILL, 4, 1);
    gtk_widget_set_sensitive(status_table, g_xg_baseline.online);

    /* "Avisos": which actions are worth a toast / a line on the xisserve
     * page. Default (set by the guard): screen and window capture. */
    GtkWidget *notify_table = gtk_table_new(8, 2, FALSE);
    g_xg_n_notify_chk = 0;
    for (int i = 1; XNOTIFY_ACTIONS[i][0] && g_xg_n_notify_chk < 32; i++) {
        char *want = g_strdup_printf(",%s,", XNOTIFY_ACTIONS[i][0]);
        char *have = g_strdup_printf(",%s,", g_xg_baseline.notify);
        GtkWidget *chk = gtk_check_button_new_with_label(_(XNOTIFY_ACTIONS[i][1]));
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(chk), strstr(have, want) != NULL);
        gtk_widget_set_tooltip_text(chk, XNOTIFY_ACTIONS[i][0]);
        int idx = g_xg_n_notify_chk++;
        g_xg_notify_chk[idx] = chk;
        gtk_table_attach(GTK_TABLE(notify_table), chk, idx / 8, idx / 8 + 1, idx % 8, idx % 8 + 1, GTK_FILL, GTK_FILL, 4, 1);
        g_free(want);
        g_free(have);
    }
    gtk_widget_set_sensitive(notify_table, g_xg_baseline.online);
    GtkWidget *modes_row = gtk_hbox_new(FALSE, 6);
    gtk_box_pack_start(GTK_BOX(modes_row), frame_with(_("Modo de execucao"), status_table), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(modes_row), frame_with(_("Avisos"), notify_table), TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(status_page), modes_row, FALSE, FALSE, 0);

    GtkWidget *status_apply_btn = gtk_button_new_with_label(_("Aplicar"));
    g_signal_connect(status_apply_btn, "clicked", G_CALLBACK(apply_xg_status_cb), modes_row);
    gtk_widget_set_sensitive(status_apply_btn, g_xg_baseline.online);
    GtkWidget *status_btnbox = gtk_hbox_new(FALSE, 0);
    gtk_box_pack_end(GTK_BOX(status_btnbox), status_apply_btn, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(status_page), status_btnbox, FALSE, FALSE, 0);

    GtkWidget *rules_notebook = gtk_notebook_new();
    gtk_notebook_append_page(GTK_NOTEBOOK(rules_notebook), status_page,
                             gtk_label_new(_("Modo de execucao")));

    /* ---- "Regras de usuario" page: perms.conf, via LIST_RULES/ADD_RULE/
     * REMOVE_RULE -- everything the tab already did before the system
     * rules page below existed. */
    g_xg_rules_store = gtk_list_store_new(N_XG_COLS, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING);
    g_xg_rules_view = gtk_tree_view_new_with_model(GTK_TREE_MODEL(g_xg_rules_store));
    const char *xg_titles[N_XG_COLS] = {"#", _("Tipo"), _("Acao"), _("Padrao")};
    for (int col = 0; col < N_XG_COLS; col++) {
        GtkCellRenderer *renderer = gtk_cell_renderer_text_new();
        GtkTreeViewColumn *tvcol = col == COL_XG_PATTERN
                                       ? xg_pattern_column(xg_titles[col], col)
                                       : gtk_tree_view_column_new_with_attributes(xg_titles[col], renderer, "text", col, NULL);
        gtk_tree_view_column_set_expand(tvcol, col != COL_XG_ORDER);
        gtk_tree_view_append_column(GTK_TREE_VIEW(g_xg_rules_view), tvcol);
    }
    GtkWidget *rules_scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(rules_scroll), GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_size_request(rules_scroll, -1, 50);
    gtk_container_add(GTK_CONTAINER(rules_scroll), g_xg_rules_view);

    GtkWidget *rules_box = gtk_vbox_new(FALSE, 2);
    gtk_container_set_border_width(GTK_CONTAINER(rules_box), 2);
    gtk_box_pack_start(GTK_BOX(rules_box), rules_scroll, TRUE, TRUE, 0);

    GtkWidget *add_row = gtk_hbox_new(FALSE, 4);
    g_xg_action_combo = gtk_combo_box_new_text();
    for (int i = 0; XNOTIFY_ACTIONS[i][0]; i++) {
        char label[96];
        snprintf(label, sizeof(label), "%s -- %s", XNOTIFY_ACTIONS[i][0], _(XNOTIFY_ACTIONS[i][1]));
        gtk_combo_box_append_text(GTK_COMBO_BOX(g_xg_action_combo), label);
    }
    gtk_combo_box_set_active(GTK_COMBO_BOX(g_xg_action_combo), 0);
    /* Capped instead of sizing to its longest entry ("CURSOR -- Acessar
     * imagem/posicao do cursor" and friends) -- the full text still shows
     * once the dropdown is open, this only bounds the closed button. */
    gtk_widget_set_size_request(g_xg_action_combo, 170, -1);
    gtk_box_pack_start(GTK_BOX(add_row), g_xg_action_combo, TRUE, TRUE, 0);
    g_xg_type_combo = gtk_combo_box_new_text();
    gtk_combo_box_append_text(GTK_COMBO_BOX(g_xg_type_combo), "ALLOW");
    gtk_combo_box_append_text(GTK_COMBO_BOX(g_xg_type_combo), "DENY");
    gtk_combo_box_set_active(GTK_COMBO_BOX(g_xg_type_combo), 0);
    gtk_box_pack_start(GTK_BOX(add_row), g_xg_type_combo, FALSE, FALSE, 0);
    g_xg_pattern_entry = gtk_entry_new();
    gtk_entry_set_text(GTK_ENTRY(g_xg_pattern_entry), "*");
    a11y_name(g_xg_pattern_entry, _("Padrao"));
    gtk_box_pack_start(GTK_BOX(add_row), g_xg_pattern_entry, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(rules_box), add_row, FALSE, FALSE, 0);

    GtkWidget *rules_btnbox = gtk_hbox_new(FALSE, 6);
    GtkWidget *add_btn = gtk_button_new_with_label(_("Adicionar regra"));
    GtkWidget *remove_btn = gtk_button_new_with_label(_("Remover selecionada"));
    GtkWidget *reload_btn = gtk_button_new_with_label(_("Recarregar (RELOAD)"));
    GtkWidget *dedupe_btn = gtk_button_new_with_label(_("Remover duplicados"));
    g_signal_connect(add_btn, "clicked", G_CALLBACK(on_xg_add_rule), NULL);
    g_signal_connect(remove_btn, "clicked", G_CALLBACK(on_xg_remove_rule), g_xg_rules_view);
    g_signal_connect(reload_btn, "clicked", G_CALLBACK(on_xg_reload), NULL);
    g_signal_connect(dedupe_btn, "clicked", G_CALLBACK(on_xg_remove_duplicates), NULL);
    gtk_box_pack_start(GTK_BOX(rules_btnbox), add_btn, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(rules_btnbox), remove_btn, FALSE, FALSE, 0);
    gtk_box_pack_end(GTK_BOX(rules_btnbox), reload_btn, FALSE, FALSE, 0);
    gtk_box_pack_end(GTK_BOX(rules_btnbox), dedupe_btn, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(rules_box), rules_btnbox, FALSE, FALSE, 0);

    gtk_widget_set_sensitive(rules_box, g_xg_baseline.online);
    gtk_notebook_append_page(GTK_NOTEBOOK(rules_notebook), rules_box, gtk_label_new(_("Regras de usuario")));

    /* ---- "Regras de sistema" page: SYSCONFDIR's xnotify.conf.d directory
     * (*.conf files) plus the xnotify.conf next to it, read directly by kiconf once xisguard tells it where that is (see
     * xisguard_get_system_rules_paths()) -- read-only for now, a future
     * pass can make double-click editable the same way the user rules
     * list could, gated behind a polkit prompt to save (same mechanism
     * secure_save_rule() in xisguard.c already uses). */
    g_xg_sys_rules_store = gtk_list_store_new(N_XG_SYS_COLS, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING,
                                              G_TYPE_STRING, G_TYPE_STRING);
    g_xg_sys_rules_view = gtk_tree_view_new_with_model(GTK_TREE_MODEL(g_xg_sys_rules_store));
    const char *xg_sys_titles[N_XG_SYS_COLS] = {"#", _("Tipo"), _("Acao"), _("Padrao"), _("Arquivo"), _("Linha")};
    for (int col = 0; col < N_XG_SYS_COLS; col++) {
        GtkCellRenderer *renderer = gtk_cell_renderer_text_new();
        GtkTreeViewColumn *tvcol = col == COL_XS_PATTERN
                                       ? xg_pattern_column(xg_sys_titles[col], col)
                                       : gtk_tree_view_column_new_with_attributes(xg_sys_titles[col], renderer, "text", col, NULL);
        gtk_tree_view_column_set_expand(tvcol, col != COL_XS_ORDER && col != COL_XS_LINE);
        gtk_tree_view_append_column(GTK_TREE_VIEW(g_xg_sys_rules_view), tvcol);
    }
    GtkWidget *sys_rules_scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(sys_rules_scroll), GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_size_request(sys_rules_scroll, -1, 50);
    gtk_container_add(GTK_CONTAINER(sys_rules_scroll), g_xg_sys_rules_view);

    GtkWidget *sys_rules_box = gtk_vbox_new(FALSE, 2);
    gtk_container_set_border_width(GTK_CONTAINER(sys_rules_box), 2);
    gtk_box_pack_start(GTK_BOX(sys_rules_box), sys_rules_scroll, TRUE, TRUE, 0);

    g_xg_sys_rules_status_label = gtk_label_new(_("-"));
    gtk_misc_set_alignment(GTK_MISC(g_xg_sys_rules_status_label), 0.0, 0.5);
    gtk_label_set_line_wrap(GTK_LABEL(g_xg_sys_rules_status_label), TRUE);
    gtk_box_pack_start(GTK_BOX(sys_rules_box), g_xg_sys_rules_status_label, FALSE, FALSE, 0);

    /* edit row: type, action (free text so any server action fits), pattern */
    GtkWidget *sys_edit_row = gtk_hbox_new(FALSE, 4);
    g_xs_type_combo = gtk_combo_box_new_text();
    gtk_combo_box_append_text(GTK_COMBO_BOX(g_xs_type_combo), "ALLOW");
    gtk_combo_box_append_text(GTK_COMBO_BOX(g_xs_type_combo), "DENY");
    gtk_combo_box_set_active(GTK_COMBO_BOX(g_xs_type_combo), 0);
    g_xs_action_combo = gtk_combo_box_entry_new_text();
    for (int i = 0; XNOTIFY_ACTIONS[i][0]; i++) {
        gtk_combo_box_append_text(GTK_COMBO_BOX(g_xs_action_combo), XNOTIFY_ACTIONS[i][0]);
    }
    gtk_entry_set_text(GTK_ENTRY(GTK_BIN(g_xs_action_combo)->child), "ALL");
    gtk_widget_set_size_request(g_xs_action_combo, 130, -1);
    a11y_name(g_xs_action_combo, _("Acao"));
    g_xs_pattern_entry = gtk_entry_new();
    gtk_entry_set_text(GTK_ENTRY(g_xs_pattern_entry), "*");
    a11y_name(g_xs_pattern_entry, _("Padrao"));
    gtk_box_pack_start(GTK_BOX(sys_edit_row), g_xs_type_combo, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(sys_edit_row), g_xs_action_combo, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(sys_edit_row), g_xs_pattern_entry, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(sys_rules_box), sys_edit_row, FALSE, FALSE, 0);

    /* new rules go to a file of their own: priority = the number the server
     * sorts the drop-ins by, so it decides where the rule falls in the order */
    GtkWidget *sys_new_row = gtk_hbox_new(FALSE, 4);
    g_xs_prio_spin = gtk_spin_button_new_with_range(0, 99, 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(g_xs_prio_spin), 60);
    a11y_name(g_xs_prio_spin, _("Prioridade"));
    g_xs_name_entry = gtk_entry_new();
    gtk_entry_set_text(GTK_ENTRY(g_xs_name_entry), "kiconf");
    a11y_name(g_xs_name_entry, _("Nome do arquivo"));
    gtk_box_pack_start(GTK_BOX(sys_new_row), gtk_label_new(_("Nova regra em:")), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(sys_new_row), g_xs_prio_spin, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(sys_new_row), gtk_label_new("-"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(sys_new_row), g_xs_name_entry, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(sys_new_row), gtk_label_new(_(".conf")), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(sys_rules_box), sys_new_row, FALSE, FALSE, 0);
    g_signal_connect(gtk_tree_view_get_selection(GTK_TREE_VIEW(g_xg_sys_rules_view)), "changed",
                     G_CALLBACK(on_xs_selection_changed), NULL);

    GtkWidget *sys_add_btn = gtk_button_new_with_label(_("Adicionar"));
    GtkWidget *sys_apply_btn = gtk_button_new_with_label(_("Alterar selecionada"));
    GtkWidget *sys_remove_btn = gtk_button_new_with_label(_("Remover selecionada"));
    g_signal_connect(sys_add_btn, "clicked", G_CALLBACK(on_xs_add), NULL);
    g_signal_connect(sys_apply_btn, "clicked", G_CALLBACK(on_xs_apply), NULL);
    g_signal_connect(sys_remove_btn, "clicked", G_CALLBACK(on_xs_remove), NULL);
    GtkWidget *sys_reload_btn = gtk_button_new_with_label(_("Recarregar"));
    g_signal_connect(sys_reload_btn, "clicked", G_CALLBACK(on_xg_reload), NULL);
    GtkWidget *sys_rules_btnbox = gtk_hbox_new(FALSE, 0);
    gtk_box_pack_start(GTK_BOX(sys_rules_btnbox), sys_add_btn, FALSE, FALSE, 4);
    gtk_box_pack_start(GTK_BOX(sys_rules_btnbox), sys_apply_btn, FALSE, FALSE, 4);
    gtk_box_pack_start(GTK_BOX(sys_rules_btnbox), sys_remove_btn, FALSE, FALSE, 4);
    gtk_box_pack_end(GTK_BOX(sys_rules_btnbox), sys_reload_btn, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(sys_rules_box), sys_rules_btnbox, FALSE, FALSE, 0);

    gtk_widget_set_sensitive(sys_rules_box, g_xg_baseline.online);
    gtk_notebook_append_page(GTK_NOTEBOOK(rules_notebook), sys_rules_box, gtk_label_new(_("Regras de sistema")));

    /* ---- "Ignorados" page: ignore.conf, programs whose REPORTs are not
     * shown (by the guard's own log, nor by the panel's xisguard widget). */
    g_xg_ignored_store = gtk_list_store_new(1, G_TYPE_STRING);
    g_xg_ignored_view = gtk_tree_view_new_with_model(GTK_TREE_MODEL(g_xg_ignored_store));
    gtk_tree_view_append_column(GTK_TREE_VIEW(g_xg_ignored_view),
                                xg_pattern_column(_("Programa (caminho ou padrao)"), 0));
    GtkWidget *ign_scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(ign_scroll), GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_size_request(ign_scroll, -1, 50);
    gtk_container_add(GTK_CONTAINER(ign_scroll), g_xg_ignored_view);
    GtkWidget *ign_box = gtk_vbox_new(FALSE, 2);
    gtk_container_set_border_width(GTK_CONTAINER(ign_box), 2);
    gtk_box_pack_start(GTK_BOX(ign_box), ign_scroll, TRUE, TRUE, 0);
    GtkWidget *ign_row = gtk_hbox_new(FALSE, 4);
    g_xg_ignored_entry = gtk_entry_new();
    a11y_name(g_xg_ignored_entry, _("Programa ignorado"));
    g_signal_connect(g_xg_ignored_entry, "activate", G_CALLBACK(on_xg_add_ignored), NULL);
    GtkWidget *ign_add_btn = gtk_button_new_with_label(_("Adicionar"));
    GtkWidget *ign_remove_btn = gtk_button_new_with_label(_("Remover selecionado"));
    g_signal_connect(ign_add_btn, "clicked", G_CALLBACK(on_xg_add_ignored), NULL);
    g_signal_connect(ign_remove_btn, "clicked", G_CALLBACK(on_xg_remove_ignored), NULL);
    gtk_box_pack_start(GTK_BOX(ign_row), g_xg_ignored_entry, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(ign_row), ign_add_btn, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(ign_row), ign_remove_btn, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(ign_box), ign_row, FALSE, FALSE, 0);
    gtk_widget_set_sensitive(ign_box, g_xg_baseline.online);
    gtk_notebook_append_page(GTK_NOTEBOOK(rules_notebook), ign_box, gtk_label_new(_("Ignorados")));

    gtk_box_pack_start(GTK_BOX(outer), frame_with(_("Regras XNOTIFY"), rules_notebook), TRUE, TRUE, 0);
    /* Rules and ignored programs are sent to xisguard as soon as they are
     * added or removed; the fields there only fill in the next one. */
    kiconf_track_ignore(rules_notebook);

    refresh_xg_rules();
    refresh_xg_sys_rules();
    refresh_xg_ignored();
    return outer;
}
