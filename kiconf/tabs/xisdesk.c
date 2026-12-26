/* kiconf - desktop-icons frame inside the Wallpaper tab.
 *
 * The icons over the wallpaper are xisdesk's, not xisback's, but they
 * belong on this tab for the user: same screen, next frame down.
 * Unlike the rest of the tab (which talks to xisback's socket and
 * applies instantly) this frame edits ~/.config/xisdesk.conf and has
 * its own Salvar, like the click-actions frame above it; xisdesk
 * watches its config and applies the save live, so nothing here
 * signals or restarts it.
 *
 * The file is merged, never rewritten whole (tabs/xisdesk_conf.h):
 * comments, unknown keys and sections of unplugged monitors survive,
 * and only keys the user actually changed are written -- an absent
 * key stays absent instead of freezing today's default into the
 * file. Per-output overrides get a "Personalizar" checkbox for the
 * same reason: unchecked means the key is not in the section at all
 * and the global value (or xisdesk's default) rules. */
#include "../common.h"
#include "../tabs.h"
#include "xisdesk_conf.h"
#include "../../shared/xis_outputs.h"
#include "../../shared/xis_safefile.h"

#include <gdk/gdkx.h>

#include <dirent.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

/* xisdesk's defaults (xisdesk/xisdesk.c), shown when keys are absent. */
#define XD_DEF_ICON_SIZE 48
#define XD_DEF_SPACING_X 2
#define XD_DEF_SPACING_Y 4
#define XD_DEF_MARGIN 6

typedef struct {
    int outputs_mode; /* 0 = primary, 1 = all, 2 = hand-written list */
    char outputs_list[512];
    int icon_size, spacing_x, spacing_y, margin;
    int spacing_key; /* a spacing= shortcut is in the file */
    char desktop_dir[PATH_MAX];
    char icon_theme[128];
    int has_font;
    char font[128];
} XdGlobal;

typedef struct {
    char id[256];
    int enabled; /* -1 = unset (follow outputs=), 0, 1 */
    char desktop_dir[PATH_MAX];
    int has_icon_size, icon_size;
    int has_spacing_x, spacing_x;
    int has_spacing_y, spacing_y;
    int spacing_key;
    int has_margin, margin;
    int has_font;
    char font[128];
} XdOutput;

/* Outputs the user has looked at this session: edits stash here when
 * the monitor selector moves, so browsing monitors never loses an
 * unsaved change (Salvar writes every visited output that differs
 * from what was loaded). */
#define XD_MAX_STASH 16
typedef struct {
    XdOutput loaded, cur;
} XdStash;

static GtkWidget *g_frame, *g_status;
static GtkWidget *g_outputs_combo, *g_icon_spin, *g_sx_spin, *g_sy_spin,
    *g_margin_spin, *g_dir_entry, *g_theme_combo, *g_font_chk, *g_font_btn;
static GtkWidget *g_out_box, *g_out_combo, *g_out_enabled_combo,
    *g_out_dir_entry;
static GtkWidget *g_out_icon_chk, *g_out_icon_spin, *g_out_sx_chk,
    *g_out_sx_spin, *g_out_sy_chk, *g_out_sy_spin, *g_out_margin_chk,
    *g_out_margin_spin, *g_out_font_chk, *g_out_font_btn;

static XdGlobal g_loaded;
static XdStash g_stash[XD_MAX_STASH];
static int g_n_stash;
static int g_cur_stash = -1; /* index of the output being edited */
static int g_loading;

/* ---- reading xisdesk.conf ------------------------------------------- */

static char *read_conf_text(void)
{
    char path[PATH_MAX];
    resolve_path("xisdesk.conf", path, sizeof(path));
    char *text = xis_read_file_or_backup(path, xis_check_usable, NULL);
    return text ? text : g_strdup("");
}

static int conf_int(const char *text, const char *section, const char *key,
                    int fallback, int lo, int hi)
{
    char v[64];
    if (!xd_conf_get(text, section, key, v, sizeof(v)) || !v[0])
        return fallback;
    char *end = NULL;
    long n = strtol(v, &end, 10);
    if (end == v)
        return fallback;
    if (n < lo)
        n = lo;
    if (n > hi)
        n = hi;
    return (int)n;
}

static void parse_global(const char *text, XdGlobal *g)
{
    memset(g, 0, sizeof(*g));
    char v[512];
    g->outputs_mode = 0;
    if (xd_conf_get(text, NULL, "outputs", v, sizeof(v)) && v[0]) {
        if (!strcasecmp(v, "all"))
            g->outputs_mode = 1;
        else if (strcasecmp(v, "primary") != 0) {
            g->outputs_mode = 2;
            snprintf(g->outputs_list, sizeof(g->outputs_list), "%s", v);
        }
    }
    g->icon_size = conf_int(text, NULL, "icon_size", XD_DEF_ICON_SIZE, 16, 128);
    char probe[64];
    g->spacing_key = xd_conf_get(text, NULL, "spacing", probe, sizeof(probe));
    int spacing = conf_int(text, NULL, "spacing", -1, 0, 128);
    g->spacing_x = conf_int(text, NULL, "spacing_x",
                            spacing >= 0 ? spacing : XD_DEF_SPACING_X, 0, 128);
    g->spacing_y = conf_int(text, NULL, "spacing_y",
                            spacing >= 0 ? spacing : XD_DEF_SPACING_Y, 0, 128);
    g->margin = conf_int(text, NULL, "margin", XD_DEF_MARGIN, 0, 256);
    xd_conf_get(text, NULL, "desktop_dir", g->desktop_dir,
                sizeof(g->desktop_dir));
    xd_conf_get(text, NULL, "icon_theme", g->icon_theme,
                sizeof(g->icon_theme));
    g->has_font = xd_conf_get(text, NULL, "font", g->font, sizeof(g->font)) &&
                  g->font[0];
}

static void parse_output(const char *text, const char *id, XdOutput *o)
{
    memset(o, 0, sizeof(*o));
    snprintf(o->id, sizeof(o->id), "%s", id);
    o->enabled = -1;
    char v[64];
    if (xd_conf_get(text, id, "enabled", v, sizeof(v)) && v[0])
        o->enabled = atoi(v) != 0 || !strcasecmp(v, "true") ||
                     !strcasecmp(v, "yes") || !strcasecmp(v, "on");
    xd_conf_get(text, id, "desktop_dir", o->desktop_dir,
                sizeof(o->desktop_dir));
    o->has_icon_size =
        xd_conf_get(text, id, "icon_size", v, sizeof(v)) && v[0];
    o->icon_size = conf_int(text, id, "icon_size", g_loaded.icon_size, 16, 128);
    o->spacing_key = xd_conf_get(text, id, "spacing", v, sizeof(v));
    int spacing = conf_int(text, id, "spacing", -1, 0, 128);
    o->has_spacing_x =
        xd_conf_get(text, id, "spacing_x", v, sizeof(v)) && v[0];
    o->spacing_x = conf_int(text, id, "spacing_x",
                            spacing >= 0 ? spacing : g_loaded.spacing_x, 0, 128);
    o->has_spacing_y =
        xd_conf_get(text, id, "spacing_y", v, sizeof(v)) && v[0];
    o->spacing_y = conf_int(text, id, "spacing_y",
                            spacing >= 0 ? spacing : g_loaded.spacing_y, 0, 128);
    o->has_margin = xd_conf_get(text, id, "margin", v, sizeof(v)) && v[0];
    o->margin = conf_int(text, id, "margin", g_loaded.margin, 0, 256);
    o->has_font = xd_conf_get(text, id, "font", o->font, sizeof(o->font)) &&
                  o->font[0];
}

/* ---- icon themes ----------------------------------------------------- */

/* Lean duplicate of appearance.c's scan_icon_themes(), which is
 * static there and only looks in /usr/share/icons + ~/.icons;
 * xisdesk's resolver also searches ~/.local/share/icons, so this
 * scan covers that too instead of moving appearance's helpers to
 * common.c for one more caller. */
#define XD_MAX_THEMES 256
static int cmp_str(const void *a, const void *b)
{
    return strcmp((const char *)a, (const char *)b);
}

static GtkWidget *make_icon_theme_combo(const char *current)
{
    static char names[XD_MAX_THEMES][256];
    int n = 0;
    const char *home = getenv("HOME");
    char home_local[PATH_MAX], home_icons[PATH_MAX];
    snprintf(home_local, sizeof(home_local), "%s/.local/share/icons",
             home ? home : "");
    snprintf(home_icons, sizeof(home_icons), "%s/.icons", home ? home : "");
    const char *bases[] = {"/usr/share/icons", home_local, home_icons, NULL};
    for (int b = 0; bases[b]; b++) {
        DIR *d = opendir(bases[b]);
        if (!d)
            continue;
        struct dirent *e;
        while ((e = readdir(d)) && n < XD_MAX_THEMES) {
            if (e->d_name[0] == '.')
                continue;
            char check[PATH_MAX];
            snprintf(check, sizeof(check), "%s/%s/index.theme", bases[b],
                     e->d_name);
            struct stat st;
            if (stat(check, &st) != 0)
                continue;
            int dup = 0;
            for (int i = 0; i < n; i++)
                if (!strcmp(names[i], e->d_name))
                    dup = 1;
            if (!dup)
                snprintf(names[n++], sizeof(names[0]), "%s", e->d_name);
        }
        closedir(d);
    }
    qsort(names, (size_t)n, sizeof(names[0]), cmp_str);

    GtkWidget *combo = gtk_combo_box_new_text();
    gtk_combo_box_append_text(GTK_COMBO_BOX(combo), _("(tema da sessao)"));
    int idx = 0;
    for (int i = 0; i < n; i++) {
        gtk_combo_box_append_text(GTK_COMBO_BOX(combo), names[i]);
        if (current[0] && !strcmp(names[i], current))
            idx = i + 1;
    }
    if (current[0] && idx == 0) {
        gtk_combo_box_append_text(GTK_COMBO_BOX(combo), current);
        idx = n + 1;
    }
    gtk_combo_box_set_active(GTK_COMBO_BOX(combo), idx);
    return combo;
}

static void icon_theme_value(GtkWidget *combo, char *out, size_t outsz)
{
    gchar *t = gtk_combo_box_get_active_text(GTK_COMBO_BOX(combo));
    if (!t || !strcmp(t, _("(tema da sessao)")))
        snprintf(out, outsz, "%s", "");
    else
        snprintf(out, outsz, "%s", t);
    g_free(t);
}

/* ---- widget <-> state ------------------------------------------------- */

static void read_global_widgets(XdGlobal *g)
{
    *g = g_loaded; /* outputs_list/spacing_key ride along */
    int mode = gtk_combo_box_get_active(GTK_COMBO_BOX(g_outputs_combo));
    g->outputs_mode = mode >= 0 ? mode : 0;
    g->icon_size = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(g_icon_spin));
    g->spacing_x = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(g_sx_spin));
    g->spacing_y = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(g_sy_spin));
    g->margin = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(g_margin_spin));
    snprintf(g->desktop_dir, sizeof(g->desktop_dir), "%s",
             gtk_entry_get_text(GTK_ENTRY(g_dir_entry)));
    icon_theme_value(g_theme_combo, g->icon_theme, sizeof(g->icon_theme));
    g->has_font = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_font_chk));
    const gchar *fn = gtk_font_button_get_font_name(GTK_FONT_BUTTON(g_font_btn));
    snprintf(g->font, sizeof(g->font), "%s", fn ? fn : "");
}

static void sync_output_widgets(void)
{
    if (g_cur_stash < 0)
        return;
    XdOutput *o = &g_stash[g_cur_stash].cur;
    int en = gtk_combo_box_get_active(GTK_COMBO_BOX(g_out_enabled_combo));
    o->enabled = en == 1 ? 1 : en == 2 ? 0 : -1;
    snprintf(o->desktop_dir, sizeof(o->desktop_dir), "%s",
             gtk_entry_get_text(GTK_ENTRY(g_out_dir_entry)));
    o->has_icon_size = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_out_icon_chk));
    o->icon_size = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(g_out_icon_spin));
    o->has_spacing_x = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_out_sx_chk));
    o->spacing_x = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(g_out_sx_spin));
    o->has_spacing_y = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_out_sy_chk));
    o->spacing_y = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(g_out_sy_spin));
    o->has_margin = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_out_margin_chk));
    o->margin = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(g_out_margin_spin));
    o->has_font = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_out_font_chk));
    const gchar *fn = gtk_font_button_get_font_name(GTK_FONT_BUTTON(g_out_font_btn));
    snprintf(o->font, sizeof(o->font), "%s", fn ? fn : "");
}

static void show_output_widgets(const XdOutput *o)
{
    g_loading++;
    gtk_combo_box_set_active(GTK_COMBO_BOX(g_out_enabled_combo),
                             o->enabled == 1 ? 1 : o->enabled == 0 ? 2 : 0);
    gtk_entry_set_text(GTK_ENTRY(g_out_dir_entry), o->desktop_dir);
    struct {
        GtkWidget *chk, *spin;
        int has, val;
    } rows[] = {
        {g_out_icon_chk, g_out_icon_spin, o->has_icon_size, o->icon_size},
        {g_out_sx_chk, g_out_sx_spin, o->has_spacing_x, o->spacing_x},
        {g_out_sy_chk, g_out_sy_spin, o->has_spacing_y, o->spacing_y},
        {g_out_margin_chk, g_out_margin_spin, o->has_margin, o->margin},
    };
    for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(rows[i].chk), rows[i].has);
        gtk_spin_button_set_value(GTK_SPIN_BUTTON(rows[i].spin), rows[i].val);
        gtk_widget_set_sensitive(rows[i].spin, rows[i].has);
    }
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g_out_font_chk), o->has_font);
    if (o->has_font && o->font[0])
        gtk_font_button_set_font_name(GTK_FONT_BUTTON(g_out_font_btn), o->font);
    gtk_widget_set_sensitive(g_out_font_btn, o->has_font);
    g_loading--;
}

static int stash_for(const char *id)
{
    for (int i = 0; i < g_n_stash; i++)
        if (!strcmp(g_stash[i].cur.id, id))
            return i;
    if (g_n_stash >= XD_MAX_STASH)
        return -1;
    char *text = read_conf_text();
    int i = g_n_stash++;
    parse_output(text, id, &g_stash[i].loaded);
    g_stash[i].cur = g_stash[i].loaded;
    free(text);
    return i;
}

static void on_output_changed(GtkWidget *widget, gpointer data)
{
    (void)data;
    if (g_loading)
        return;
    sync_output_widgets(); /* stash the one we are leaving */
    char id[256];
    output_combo_value(widget, id, sizeof(id));
    g_cur_stash = stash_for(id);
    if (g_cur_stash >= 0)
        show_output_widgets(&g_stash[g_cur_stash].cur);
    /* The selector itself is track-ignored; the per-output form was
     * just reloaded from the stash, so it is the new baseline. Any
     * stashed unsaved edit still counts via the frame's state fn. */
    kiconf_track_rebase(g_out_box);
}

static void on_personalize_toggled(GtkWidget *widget, gpointer data)
{
    GtkWidget *spin = GTK_WIDGET(data);
    gtk_widget_set_sensitive(spin,
                             gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(widget)));
}

static void pick_folder_into(GtkWidget *entry)
{
    GtkWidget *dlg = gtk_file_chooser_dialog_new(
        _("Escolher pasta"), NULL, GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER,
        _("_Cancelar"), GTK_RESPONSE_CANCEL, _("_Abrir"), GTK_RESPONSE_ACCEPT,
        NULL);
    const char *cur = gtk_entry_get_text(GTK_ENTRY(entry));
    if (cur && cur[0] == '/')
        gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(dlg), cur);
    if (gtk_dialog_run(GTK_DIALOG(dlg)) == GTK_RESPONSE_ACCEPT) {
        char *picked = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dlg));
        if (picked) {
            gtk_entry_set_text(GTK_ENTRY(entry), picked);
            g_free(picked);
        }
    }
    gtk_widget_destroy(dlg);
}

static void on_pick_folder(GtkWidget *widget, gpointer data)
{
    (void)widget;
    pick_folder_into(GTK_WIDGET(data));
}

static void on_clear_entry(GtkWidget *widget, gpointer data)
{
    (void)widget;
    gtk_entry_set_text(GTK_ENTRY(data), "");
}

/* ---- dirty checks (shared by Salvar and the track state fn) ---------- */

static int global_dirty(const XdGlobal *cur)
{
    return cur->outputs_mode != g_loaded.outputs_mode ||
           cur->icon_size != g_loaded.icon_size ||
           cur->spacing_x != g_loaded.spacing_x ||
           cur->spacing_y != g_loaded.spacing_y ||
           cur->margin != g_loaded.margin ||
           strcmp(cur->desktop_dir, g_loaded.desktop_dir) != 0 ||
           strcmp(cur->icon_theme, g_loaded.icon_theme) != 0 ||
           cur->has_font != g_loaded.has_font ||
           (cur->has_font && strcmp(cur->font, g_loaded.font) != 0);
}

static int output_dirty(const XdStash *s)
{
    const XdOutput *a = &s->loaded, *b = &s->cur;
    return a->enabled != b->enabled ||
           strcmp(a->desktop_dir, b->desktop_dir) != 0 ||
           a->has_icon_size != b->has_icon_size ||
           (b->has_icon_size && a->icon_size != b->icon_size) ||
           a->has_spacing_x != b->has_spacing_x ||
           (b->has_spacing_x && a->spacing_x != b->spacing_x) ||
           a->has_spacing_y != b->has_spacing_y ||
           (b->has_spacing_y && a->spacing_y != b->spacing_y) ||
           a->has_margin != b->has_margin ||
           (b->has_margin && a->margin != b->margin) ||
           a->has_font != b->has_font ||
           (b->has_font && strcmp(a->font, b->font) != 0);
}

/* Pending-changes state for track.c: the widgets alone cannot see
 * edits stashed for a monitor that is not selected right now. */
static char *pending_state(gpointer data)
{
    (void)data;
    sync_output_widgets();
    XdGlobal cur;
    read_global_widgets(&cur);
    char buf[1024];
    int len = snprintf(buf, sizeof(buf), "g%d", global_dirty(&cur));
    for (int i = 0; i < g_n_stash && len < (int)sizeof(buf) - 300; i++)
        len += snprintf(buf + len, sizeof(buf) - (size_t)len, "|%s:%d",
                        g_stash[i].cur.id, output_dirty(&g_stash[i]));
    return g_strdup(buf);
}

/* ---- Salvar ------------------------------------------------------------ */

#define XD_MAX_EDITS 256
typedef struct {
    XdConfEdit edits[XD_MAX_EDITS];
    char values[XD_MAX_EDITS][PATH_MAX];
    int n;
} EditList;

static void add_edit(EditList *el, const char *section, const char *key,
                     const char *value)
{
    if (el->n >= XD_MAX_EDITS)
        return;
    int i = el->n++;
    el->edits[i].section = section;
    el->edits[i].key = key;
    el->edits[i].write = 1;
    if (value) {
        snprintf(el->values[i], PATH_MAX, "%s", value);
        el->edits[i].value = el->values[i];
    } else
        el->edits[i].value = NULL;
}

static void add_int_edit(EditList *el, const char *section, const char *key,
                         int value)
{
    char v[32];
    snprintf(v, sizeof(v), "%d", value);
    add_edit(el, section, key, v);
}

static void on_save(GtkWidget *widget, gpointer data)
{
    (void)widget;
    (void)data;
    sync_output_widgets();
    XdGlobal cur;
    read_global_widgets(&cur);

    EditList *el = calloc(1, sizeof(*el));
    if (!el)
        return;
    if (cur.outputs_mode != g_loaded.outputs_mode)
        add_edit(el, NULL, "outputs", cur.outputs_mode == 1 ? "all" : "primary");
    if (cur.icon_size != g_loaded.icon_size)
        add_int_edit(el, NULL, "icon_size", cur.icon_size);
    if (cur.spacing_x != g_loaded.spacing_x ||
        cur.spacing_y != g_loaded.spacing_y) {
        /* The axis keys take over from a spacing= shortcut: write
         * both axes at their effective values, drop the shortcut. */
        add_int_edit(el, NULL, "spacing_x", cur.spacing_x);
        add_int_edit(el, NULL, "spacing_y", cur.spacing_y);
        if (g_loaded.spacing_key)
            add_edit(el, NULL, "spacing", NULL);
    }
    if (cur.margin != g_loaded.margin)
        add_int_edit(el, NULL, "margin", cur.margin);
    if (strcmp(cur.desktop_dir, g_loaded.desktop_dir) != 0)
        add_edit(el, NULL, "desktop_dir",
                 cur.desktop_dir[0] ? cur.desktop_dir : NULL);
    if (strcmp(cur.icon_theme, g_loaded.icon_theme) != 0)
        add_edit(el, NULL, "icon_theme",
                 cur.icon_theme[0] ? cur.icon_theme : NULL);
    if (cur.has_font != g_loaded.has_font ||
        (cur.has_font && strcmp(cur.font, g_loaded.font) != 0))
        add_edit(el, NULL, "font", cur.has_font ? cur.font : NULL);

    for (int i = 0; i < g_n_stash; i++) {
        const XdOutput *a = &g_stash[i].loaded, *b = &g_stash[i].cur;
        if (!output_dirty(&g_stash[i]) || !strcmp(b->id, "*"))
            continue;
        if (a->enabled != b->enabled)
            add_edit(el, b->id, "enabled",
                     b->enabled < 0 ? NULL : b->enabled ? "1" : "0");
        if (strcmp(a->desktop_dir, b->desktop_dir) != 0)
            add_edit(el, b->id, "desktop_dir",
                     b->desktop_dir[0] ? b->desktop_dir : NULL);
        if (a->has_icon_size != b->has_icon_size ||
            (b->has_icon_size && a->icon_size != b->icon_size)) {
            if (b->has_icon_size)
                add_int_edit(el, b->id, "icon_size", b->icon_size);
            else
                add_edit(el, b->id, "icon_size", NULL);
        }
        if (a->has_spacing_x != b->has_spacing_x ||
            (b->has_spacing_x && a->spacing_x != b->spacing_x)) {
            if (b->has_spacing_x)
                add_int_edit(el, b->id, "spacing_x", b->spacing_x);
            else
                add_edit(el, b->id, "spacing_x", NULL);
        }
        if (a->has_spacing_y != b->has_spacing_y ||
            (b->has_spacing_y && a->spacing_y != b->spacing_y)) {
            if (b->has_spacing_y)
                add_int_edit(el, b->id, "spacing_y", b->spacing_y);
            else
                add_edit(el, b->id, "spacing_y", NULL);
        }
        /* Both axes personalized: a spacing= shortcut in the section
         * no longer supplies either, so it goes. With only one axis
         * personalized it stays -- it still supplies the other. */
        if (b->has_spacing_x && b->has_spacing_y && a->spacing_key)
            add_edit(el, b->id, "spacing", NULL);
        if (a->has_margin != b->has_margin ||
            (b->has_margin && a->margin != b->margin)) {
            if (b->has_margin)
                add_int_edit(el, b->id, "margin", b->margin);
            else
                add_edit(el, b->id, "margin", NULL);
        }
        if (a->has_font != b->has_font ||
            (b->has_font && strcmp(a->font, b->font) != 0))
            add_edit(el, b->id, "font", b->has_font ? b->font : NULL);
    }

    if (el->n == 0) {
        gtk_label_set_text(GTK_LABEL(g_status), _("Nada mudou."));
        free(el);
        return;
    }
    char path[PATH_MAX];
    resolve_path("xisdesk.conf", path, sizeof(path));
    char *old = read_conf_text();
    char *merged = xd_conf_merge(old, el->edits, el->n);
    free(old);
    int rc = merged ? xis_write_file(path, merged, strlen(merged),
                                     xis_check_lines)
                    : -1;
    free(el);
    if (rc != 0) {
        g_warning("kiconf: could not write '%s'", path);
        gtk_label_set_text(GTK_LABEL(g_status),
                           _("Nao foi possivel gravar xisdesk.conf."));
        free(merged);
        return;
    }
    /* Re-baseline from what is actually in the file now. */
    parse_global(merged, &g_loaded);
    for (int i = 0; i < g_n_stash; i++) {
        parse_output(merged, g_stash[i].cur.id, &g_stash[i].loaded);
        g_stash[i].cur = g_stash[i].loaded;
    }
    free(merged);
    if (g_cur_stash >= 0)
        show_output_widgets(&g_stash[g_cur_stash].cur);
    gtk_label_set_text(GTK_LABEL(g_status),
                       _("Salvo -- o xisdesk ja aplicou."));
    kiconf_track_rebase(g_frame);
}

/* ---- build ------------------------------------------------------------- */

static GtkWidget *spin_row(GtkWidget *table, int row, const char *label,
                           int lo, int hi, int value)
{
    GtkWidget *spin = gtk_spin_button_new_with_range(lo, hi, 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(spin), value);
    return labeled_row(table, row, label, spin);
}

/* Entry + "Pasta..." + "Limpar"; empty entry is a real value here
 * (XDG Desktop globally, inherit per output), hence the clear. */
static GtkWidget *folder_row(GtkWidget *table, int row, const char *label,
                             const char *value, const char *tooltip)
{
    GtkWidget *box = gtk_hbox_new(FALSE, 4);
    GtkWidget *entry = gtk_entry_new();
    gtk_entry_set_text(GTK_ENTRY(entry), value);
    gtk_widget_set_tooltip_text(entry, tooltip);
    GtkWidget *pick = gtk_button_new_with_label(_("Pasta..."));
    GtkWidget *clear = gtk_button_new_with_label(_("Limpar"));
    g_signal_connect(pick, "clicked", G_CALLBACK(on_pick_folder), entry);
    g_signal_connect(clear, "clicked", G_CALLBACK(on_clear_entry), entry);
    gtk_box_pack_start(GTK_BOX(box), entry, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(box), pick, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), clear, FALSE, FALSE, 0);
    labeled_row(table, row, label, box);
    return entry;
}

/* "Personalizar" checkbox + spin, for a per-output override. */
static void override_row(GtkWidget *table, int row, const char *label,
                         int lo, int hi, GtkWidget **chk_out,
                         GtkWidget **spin_out)
{
    GtkWidget *box = gtk_hbox_new(FALSE, 4);
    GtkWidget *chk = gtk_check_button_new_with_label(_("Personalizar"));
    GtkWidget *spin = gtk_spin_button_new_with_range(lo, hi, 1);
    g_signal_connect(chk, "toggled", G_CALLBACK(on_personalize_toggled), spin);
    gtk_box_pack_start(GTK_BOX(box), chk, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), spin, FALSE, FALSE, 0);
    labeled_row(table, row, label, box);
    *chk_out = chk;
    *spin_out = spin;
}

GtkWidget *xisdesk_build(void)
{
    char *text = read_conf_text();
    parse_global(text, &g_loaded);
    free(text);
    g_n_stash = 0;
    g_cur_stash = -1;

    GtkWidget *box = gtk_vbox_new(FALSE, 4);
    GtkWidget *hint = gtk_label_new(
        _("Icones sobre o papel de parede (xisdesk). Salvar grava "
          "xisdesk.conf e o xisdesk aplica na hora, sem reiniciar."));
    gtk_label_set_line_wrap(GTK_LABEL(hint), TRUE);
    gtk_misc_set_alignment(GTK_MISC(hint), 0.0, 0.5);
    gtk_box_pack_start(GTK_BOX(box), hint, FALSE, FALSE, 0);

    GtkWidget *table = gtk_table_new(9, 2, FALSE);
    g_outputs_combo = gtk_combo_box_new_text();
    gtk_combo_box_append_text(GTK_COMBO_BOX(g_outputs_combo),
                              _("Somente o monitor principal"));
    gtk_combo_box_append_text(GTK_COMBO_BOX(g_outputs_combo),
                              _("Todos os monitores"));
    if (g_loaded.outputs_mode == 2) {
        /* A hand-written outputs=HDMI-1,DP-1 list has no combo
         * equivalent; show it as its own entry so Salvar leaves it
         * alone unless the user picks primary/all instead. */
        char label[600];
        snprintf(label, sizeof(label), _("Lista personalizada: %s"),
                 g_loaded.outputs_list);
        gtk_combo_box_append_text(GTK_COMBO_BOX(g_outputs_combo), label);
    }
    gtk_combo_box_set_active(GTK_COMBO_BOX(g_outputs_combo),
                             g_loaded.outputs_mode);
    labeled_row(table, 0, _("Monitores:"), g_outputs_combo);
    g_icon_spin = spin_row(table, 1, _("Tamanho dos icones:"), 16, 128,
                           g_loaded.icon_size);
    g_sx_spin = spin_row(table, 2, _("Espacamento horizontal:"), 0, 128,
                         g_loaded.spacing_x);
    g_sy_spin = spin_row(table, 3, _("Espacamento vertical:"), 0, 128,
                         g_loaded.spacing_y);
    g_margin_spin = spin_row(table, 4, _("Margem:"), 0, 256, g_loaded.margin);
    g_dir_entry = folder_row(table, 5, _("Pasta:"), g_loaded.desktop_dir,
                             _("Vazio = pasta da area de trabalho do sistema"));
    g_theme_combo = make_icon_theme_combo(g_loaded.icon_theme);
    labeled_row(table, 6, _("Tema de icones:"), g_theme_combo);

    GtkWidget *font_box = gtk_hbox_new(FALSE, 4);
    g_font_chk = gtk_check_button_new_with_label(_("Personalizar"));
    g_font_btn = gtk_font_button_new_with_font(
        g_loaded.has_font ? g_loaded.font : "Sans 10");
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g_font_chk),
                                 g_loaded.has_font);
    gtk_widget_set_sensitive(g_font_btn, g_loaded.has_font);
    g_signal_connect(g_font_chk, "toggled",
                     G_CALLBACK(on_personalize_toggled), g_font_btn);
    gtk_box_pack_start(GTK_BOX(font_box), g_font_chk, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(font_box), g_font_btn, FALSE, FALSE, 0);
    labeled_row(table, 7, _("Fonte:"), font_box);
    gtk_box_pack_start(GTK_BOX(box), table, FALSE, FALSE, 0);

    /* Per-output subsection. */
    g_out_box = gtk_vbox_new(FALSE, 4);
    GtkWidget *otable = gtk_table_new(8, 2, FALSE);
    Display *dpy = GDK_DISPLAY_XDISPLAY(gdk_display_get_default());
    XisOutput outs[XIS_MAX_OUTPUTS];
    int n_outs = dpy ? xis_list_outputs(dpy, outs, XIS_MAX_OUTPUTS, 1) : 0;
    const char *first_id = n_outs > 0
                               ? (outs[0].id[0] ? outs[0].id : outs[0].name)
                               : "*";
    g_out_combo = make_output_combo(0, first_id);
    labeled_row(otable, 0, _("Monitor:"), g_out_combo);
    g_out_enabled_combo = gtk_combo_box_new_text();
    gtk_combo_box_append_text(GTK_COMBO_BOX(g_out_enabled_combo),
                              _("Padrao (segue Monitores)"));
    gtk_combo_box_append_text(GTK_COMBO_BOX(g_out_enabled_combo), _("Ligado"));
    gtk_combo_box_append_text(GTK_COMBO_BOX(g_out_enabled_combo),
                              _("Desligado"));
    labeled_row(otable, 1, _("Mostrar icones:"), g_out_enabled_combo);
    g_out_dir_entry = folder_row(otable, 2, _("Pasta:"), "",
                                 _("Vazio = mesma pasta dos outros monitores"));
    override_row(otable, 3, _("Tamanho dos icones:"), 16, 128,
                 &g_out_icon_chk, &g_out_icon_spin);
    override_row(otable, 4, _("Espacamento horizontal:"), 0, 128,
                 &g_out_sx_chk, &g_out_sx_spin);
    override_row(otable, 5, _("Espacamento vertical:"), 0, 128,
                 &g_out_sy_chk, &g_out_sy_spin);
    override_row(otable, 6, _("Margem:"), 0, 256, &g_out_margin_chk,
                 &g_out_margin_spin);
    GtkWidget *ofont_box = gtk_hbox_new(FALSE, 4);
    g_out_font_chk = gtk_check_button_new_with_label(_("Personalizar"));
    g_out_font_btn = gtk_font_button_new_with_font("Sans 10");
    g_signal_connect(g_out_font_chk, "toggled",
                     G_CALLBACK(on_personalize_toggled), g_out_font_btn);
    gtk_box_pack_start(GTK_BOX(ofont_box), g_out_font_chk, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(ofont_box), g_out_font_btn, FALSE, FALSE, 0);
    labeled_row(otable, 7, _("Fonte:"), ofont_box);
    gtk_box_pack_start(GTK_BOX(g_out_box), otable, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), frame_with(_("Por monitor"), g_out_box),
                       FALSE, FALSE, 0);
    if (n_outs == 0)
        gtk_widget_set_sensitive(g_out_box, FALSE);

    char first[256];
    output_combo_value(g_out_combo, first, sizeof(first));
    g_cur_stash = stash_for(first);
    if (g_cur_stash >= 0)
        show_output_widgets(&g_stash[g_cur_stash].cur);
    g_signal_connect(g_out_combo, "changed", G_CALLBACK(on_output_changed),
                     NULL);
    kiconf_track_ignore(g_out_combo); /* a selector, not a setting */

    GtkWidget *save_row = gtk_hbox_new(FALSE, 6);
    GtkWidget *save_btn =
        gtk_button_new_with_label(_("Salvar icones da area de trabalho"));
    g_signal_connect(save_btn, "clicked", G_CALLBACK(on_save), NULL);
    g_status = gtk_label_new("");
    gtk_misc_set_alignment(GTK_MISC(g_status), 0.0, 0.5);
    gtk_box_pack_start(GTK_BOX(save_row), save_btn, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(save_row), g_status, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), save_row, FALSE, FALSE, 0);

    g_frame = frame_with(_("Icones da area de trabalho"), box);
    kiconf_track_state(g_frame, pending_state, NULL);
    return g_frame;
}
