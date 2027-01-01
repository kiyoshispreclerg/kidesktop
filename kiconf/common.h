/* kiconf - shared helpers used by 2+ tabs.
 *
 * See kiconf.c's top doc comment for the overall design. This header
 * only declares the genuinely cross-tab bits (subprocess runners, the
 * JSON-line-over-Unix-socket client transport, config path resolution,
 * daemon signalling, and the two generic GTK table-layout helpers);
 * anything used by exactly one tab lives static in that tab's own
 * tabs/ C file instead.
 */
#ifndef KICONF_COMMON_H
#define KICONF_COMMON_H

#include <gtk/gtk.h>
#include <stddef.h>
#include <stdio.h>

#include "../shared/xis_i18n.h"
#include "track.h"

#define NAME_LEN 128
#define JSON_BUF_LEN 65536

/* ---- generic subprocess helpers (xrandr/xinput/xset/xprop/wmctrl) ---- */

int run_fire(char *const argv[]);
int run_capture(char *const argv[], char *out, size_t outsz);

/* ---- generic JSON-line-over-Unix-socket client (xisguard-ctl/xispanel-ctl) */

int json_line_send(const char *sockpath, const char *req, char *resp, size_t respsz);

/* Sends xispanel-ctl a RELOAD, same as Paineis' own "Salvar" -- for
 * anything that edits xispanel.conf directly (Paineis, and Atalhos'
 * xispanel widget hotkeys) and wants it picked up live, since xispanel
 * (unlike kiwm/kicomp) does have a control socket for this. */
void xispanel_reload(void);

/* ---- xispanel.conf line tokenizing (PANEL/WIDGET/THEME records) ------- */

char *skip_ws(char *p);
/* Splits off the next whitespace-run-separated field from *cursor,
 * NUL-terminating it in place and advancing *cursor past it -- xispanel's
 * config format ("fields separated by any run of spaces and/or tabs",
 * see xispanel/PROTOCOL.md) needs this instead of strtok since a trailing
 * key=value tail must be kept as one raw chunk, not tokenized further. */
char *next_field(char **cursor);

/* snprintf() that says whether everything fit: 1 if it did, 0 if `out`
 * holds a truncated string -- for building paths, where a cut-off one
 * must not be used. */
int fmt_fits(char *out, size_t outsz, const char *fmt, ...) __attribute__((format(printf, 3, 4)));

/* ---- config path resolution (mirrors kiconfd.c/xiskeys.c exactly) ---- */

void resolve_path(const char *filename, char *out, size_t outsz);
char *trim(char *s);

/* Runs `script` (a constant sh program, never built from user input) as
 * root through ONE pkexec prompt: `pkexec sh -c script sh args...`. Every
 * variable value travels in `args` (read as "$1", "$2"... by the script,
 * so quoting never matters) or on the script's stdin (`stdin_data`, NULL
 * = empty; for secrets, which must stay out of the process list).
 * Returns the script's exit status; 126/127 mean polkit refused or the
 * user dismissed the prompt. */
int run_privileged_script(const char *script, char *const args[], const char *stdin_data);

/* Sends SIGHUP to every process named `procname` (exact match, not -f). */
void signal_daemon(const char *procname);

/* True iff a process named exactly `procname` is running right now
 * (`pgrep -x`, never `-f` -- an -f pattern can match unrelated processes
 * by their full command line). */
int process_running(const char *procname);

/* Spawns `prog --replace` detached (fire-and-forget, no wait) -- for
 * daemons like kiwm/kicomp that have no config-reload signal at all
 * (SIGHUP means "shut down" for both): the running instance answers
 * losing its ICCCM/EWMH manager selection by exiting on its own, so
 * starting a new one with --replace is the entire "restart" story. */
void spawn_replace(const char *prog);

/* ---- generic GTK2 table-layout helpers -------------------------------- */

GtkWidget *labeled_row(GtkWidget *table, int row, const char *label_text, GtkWidget *widget);
/* Accessible name for a control with no visible text of its own (trailing
 * ':' dropped). labeled_row() and frame_with() already do this. */
void a11y_name(GtkWidget *widget, const char *text);
GtkWidget *frame_with(const char *title, GtkWidget *child);

/* A tab page: `content` scrolls, `footer` (the Aplicar row; may be NULL)
 * stays visible below it whatever the window height. */
GtkWidget *scrolled_with_footer(GtkWidget *content, GtkWidget *footer);

/* A one-line warning with an alert icon, for a tab's "this isn't
 * available" notice (hidden by default: show it only when needed). */
GtkWidget *warning_row(const char *text);

/* Answer buttons for a gtk_message_dialog_new(..., GTK_BUTTONS_NONE, ...):
 * `which` is the GTK_BUTTONS_* set it stands in for. GTK's own stock
 * labels ("Yes", "Cancel") are translated by GTK's catalog, which isn't
 * installed everywhere; these use kiconf's. Also titles an untitled
 * dialog, which the window manager would otherwise call "Untitled". */
void dialog_add_answers(GtkWidget *dlg, GtkButtonsType which);

/* "#rrggbb"/"#rrggbbaa" <-> GtkColorButton -- used by every tab that edits
 * a flat color setting (Aparencia, Gerenciamento de janelas, Efeitos do
 * compositor's shadow color). Alpha is accepted on the way in (falls back
 * to black on a parse failure) but never round-tripped back out: GTK2's
 * plain color button has no alpha channel of its own, and every config
 * format this writes into treats a bare #rrggbb as fully opaque anyway. */
GtkWidget *make_color_button(const char *hex);
void color_button_hex(GtkWidget *btn, char *out, size_t outsz);

/* A GtkComboBox over a fixed, NULL-terminated array of plain option
 * strings (mod_key=alt/meta, focus_stealing_prevention=none/low/..., a
 * renderer name, etc.) -- used wherever a config key's value is one of a
 * short closed set, as opposed to make_theme_combo()'s scanned-from-disk
 * lists (which stay local to the Aparencia tab, the only one that scans
 * anything). combo_text() reads back whichever option is selected. */
GtkWidget *make_options_combo(const char *const *options, const char *current);
const char *combo_text(GtkWidget *combo, const char *const *options);

/* ---- output picker: which monitor, scanned live + EDID-identified ---- */

/* See common.c for the full doc comment. `current` may be "*", an
 * "edid:..." id (shared/xis_outputs.h), a literal connector name, or
 * empty/NULL (meaning "*"). */
GtkWidget *make_output_combo(int include_wildcard, const char *current);
void output_combo_select(GtkWidget *combo, const char *current);
void output_combo_value(GtkWidget *combo, char *out, size_t outsz);

/* Writes "key=value\n" to `f` with `val` formatted to `digits` decimals
 * and always a '.' separator, regardless of LC_NUMERIC -- plain
 * fprintf("%f") prints "0,45" under a comma-decimal locale (pt_BR and
 * others), which every config file these tabs write into parses with a
 * plain C-locale atof/strtod and would silently misread. */
void fprintf_double(FILE *f, const char *key, double val, int digits);

/* ---- .desktop files (freedesktop Desktop Entry spec, the subset used
 * for XDG autostart and for finding installed apps by category) -------- */

/* Reads one key from a .desktop file's [Desktop Entry] group only (a
 * "[Desktop Action ...]" group must not answer for it), matching the
 * unlocalized key exactly -- a "Name[pt_BR]" never satisfies "Name".
 * Mirrors kisession.c's own desktop_get(): what it reads is what
 * kisession itself will see. Returns 1 and fills `out` if found. */
int desktop_entry_get(const char *path, const char *key, char *out, size_t outsz);

/* One key to collect with desktop_entry_get_many(): `out`/`outsz` as in
 * desktop_entry_get(), `found` set to 1 when the key was present. */
typedef struct {
    const char *key;
    char *out;
    size_t outsz;
    int found;
} DesktopEntryKey;

/* desktop_entry_get() for several keys in a single pass over the file:
 * same semantics per key (only [Desktop Entry], exact unlocalized key,
 * first occurrence wins, same truncation), but the file is opened once
 * instead of once per key -- scan_all_apps() collects ten keys per app
 * and runs on every visit to the tabs that list apps. Returns how many
 * of the `nkeys` keys were found. */
int desktop_entry_get_many(const char *path, DesktopEntryKey *keys, int nkeys);

/* Sets (value non-NULL) or removes (value NULL) one key inside a
 * .desktop file's [Desktop Entry] group, touching nothing else in the
 * file -- other keys, other groups (a "[Desktop Action ...]" the user
 * hand-wrote, say), comments. Creates a minimal file (just
 * "[Desktop Entry]" and that one key) if `path` doesn't exist yet. */
void desktop_entry_set_key(const char *path, const char *key, const char *value);

/* One installed application (Type=Application, not Hidden=true), full
 * metadata -- used by the Associacoes de arquivos and Menu de programas
 * tabs (a superset of what tabs/programs.c's own category-filtered scan
 * collects). NoDisplay=true entries ARE included (Menu de programas needs
 * to list them, to let a hidden one be re-shown). */
#define MAX_DESKTOP_APPS 768
typedef struct {
    char path[512];      /* the file that actually won XDG precedence */
    char id[NAME_LEN];   /* .desktop basename, e.g. "firefox.desktop" */
    char name[NAME_LEN];
    char comment[256];
    char icon[NAME_LEN];
    char exec[512];
    char categories[512]; /* Categories=, raw ';'-separated */
    char mimetypes[1024]; /* MimeType=, raw ';'-separated */
    int nodisplay;
    int terminal;
    int is_user; /* path is under $XDG_DATA_HOME/applications */
} DesktopApp;

/* Scans every installed .desktop app the same way tabs/programs.c's
 * scan_apps_by_category() does ($XDG_DATA_HOME/applications first, then
 * each $XDG_DATA_DIRS/applications, first id found wins), but unfiltered
 * by category and collecting every field above. Returns the count
 * written to `out` (capped at `max`). */
int scan_all_apps(DesktopApp *out, int max);

/* $XDG_DATA_HOME/kidesktop/applications (fallback ~/.local/share/...):
 * the session-only layer kisession prepends to XDG_DATA_DIRS, where Menu
 * de programas writes per-app extra env vars/args. scan_all_apps() skips
 * it, so it always reports the entry those copies are generated from. */
void session_apps_dir(char *out, size_t outsz);

/* Current default app id for `mimetype` ("" if none/unknown), via
 * `xdg-mime query default`. Shared by Programas padrao and Associacoes
 * de arquivos. */
const char *mime_query_default(const char *mimetype, char *out, size_t outsz);

/* ---- kisession.conf: wm=/SERVICE lines, shared by the Programas padrao
 * (wm=) and Iniciar automaticamente (SERVICE list) tabs ---------------- */

/* Mirrors kisession.c's own SERVICES[] table (name, one-line doc,
 * built-in default_enabled) -- kept here by hand for the same reason as
 * tabs/shortcuts.c's kiwm/kicomp catalogs: kisession has no
 * machine-readable listing of its own services to read this from.
 * Update it in the same commit that adds/removes a kisession service. */
typedef struct {
    const char *name;
    const char *doc;
    int default_enabled;
} KisessionServiceDef;

extern const KisessionServiceDef KISESSION_SERVICES[];
#define N_KISESSION_SERVICES 19

typedef struct {
    char wm[NAME_LEN];
    int enabled[N_KISESSION_SERVICES]; /* parallel to KISESSION_SERVICES */
} KisessionConfig;

/* kisession.conf's whole schema is these two things (see kisession.c's
 * own doc comment) -- nothing else to preserve, so unlike kiwm.conf this
 * loads/saves the file whole rather than merging around foreign lines. */
void kisession_load(KisessionConfig *c);
void kisession_save(const KisessionConfig *c);

#endif /* KICONF_COMMON_H */
