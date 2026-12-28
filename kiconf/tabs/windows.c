/* kiconf - Gerenciamento de janelas tab: kiwm.conf.
 * See kiconf.c's top doc comment for the overall design.
 *
 * kiwm has no control socket and no config-reload signal (SIGHUP means
 * "shut down", see kiwm/main.c) -- so unlike most other tabs here, this
 * one can't detect/diff live state and can't hot-reload after "Aplicar".
 * It's a plain kiwm.conf editor (same spirit as Atalhos/Paineis) plus a
 * "Reiniciar kiwm agora" button that starts a new `kiwm --replace`: the
 * running instance answers losing the ICCCM manager selection by exiting
 * on its own, so that one command is the entire restart story.
 *
 * kiwm.conf also carries key_* keybinding lines (keybind.c's own
 * generated section) that this tab knows nothing about -- "Aplicar"
 * merges its own managed keys into the file rather than rewriting it
 * whole, so those lines (and anything else this tab doesn't manage)
 * survive untouched. See MANAGED_KEYS/is_managed_key() below. */
#include "../common.h"
#include "../tabs.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../shared/xis_safefile.h"

#define KIWM_CONF "kiwm.conf"

/* Every key this tab writes -- kept in one place so load, save and the
 * merge-with-foreign-lines pass in save_janelas_cb() can't drift apart. */
static const char *const MANAGED_KEYS[] = {
    "deco_bg", "deco_fg", "hide_deco_on_maximize",
    "num_desktops", "desktop_columns", "desktop_rows",
    "mod_key", "border_thickness", "border_color",
    "snap_threshold", "side_zones", "vertical_snap_by",
    "snap_mod", "side_zones_mod", "vertical_snap_by_mod",
    "live_snap_resize", "outline_width", "outline_alpha",
    "resize_grip", "live_resize", "magnet_threshold", "link_resize_neighbors", "window_gap", "gap_off_when_maximized",
    "auto_switch_argb", "focus_follows_mouse", "focus_fallback_global", "shade_peek", "shade_peek_delay", "appmenu_command",
    "focus_stealing_prevention", "force_unflip",
    "osd_enabled", "osd_live_preview_windows", "osd_live_preview_desktops",
    "osd_cover_switch", "osd_other_desktops", "osd_order",
    "osd_desktop_windows", "osd_output_follows_pointer",
    "new_window_output", "theme", "titlebar_layout",
    NULL,
};

static int is_managed_key(const char *key)
{
    for (int i = 0; MANAGED_KEYS[i]; i++) {
        if (!strcmp(key, MANAGED_KEYS[i])) {
            return 1;
        }
    }
    return 0;
}

typedef struct {
    char deco_bg[16], deco_fg[16];
    int hide_deco_on_maximize;
    int num_desktops, desktop_columns, desktop_rows;
    char mod_key[8];
    int border_thickness;
    char border_color[16];
    int snap_threshold, live_snap_resize;
    int side_zones, vertical_snap_by;
    char snap_mod[8];
    int side_zones_mod, vertical_snap_by_mod;
    int outline_width;
    double outline_alpha;
    int resize_grip, live_resize;
    int magnet_threshold, link_resize_neighbors, window_gap, gap_off_when_maximized;
    int auto_switch_argb, focus_follows_mouse, focus_fallback_global;
    int shade_peek, shade_peek_delay;
    char appmenu_command[256];
    char focus_stealing_prevention[16];
    char force_unflip[8];
    int osd_enabled, osd_live_preview_windows, osd_live_preview_desktops;
    int osd_cover_switch, osd_other_desktops;
    char osd_order[8];
    int osd_desktop_windows, osd_output_follows_pointer;
    char new_window_output[16];
    char theme[NAME_LEN];
    char titlebar_layout[256];
} KiwmConfig;

/* Mirrors kiwm/config.c's apply_builtin_defaults() exactly, so a kiwm.conf
 * that doesn't exist yet shows what kiwm itself would actually start
 * with, not just zeroed widgets. */
static void kiwm_defaults(KiwmConfig *c)
{
    memset(c, 0, sizeof(*c));
    c->deco_bg[0] = c->deco_fg[0] = '\0'; /* unset: central theme / built-in */
    c->num_desktops = 4;
    c->desktop_columns = 0;
    c->desktop_rows = 1;
    snprintf(c->mod_key, sizeof(c->mod_key), "meta");
    c->border_thickness = 0;
    c->border_color[0] = '\0';
    c->snap_threshold = 20;
    c->side_zones = 1;
    c->vertical_snap_by = 2;
    snprintf(c->snap_mod, sizeof(c->snap_mod), "none");
    c->side_zones_mod = 1;
    c->vertical_snap_by_mod = 2;
    c->outline_width = 16;
    c->outline_alpha = 0.3;
    c->resize_grip = 12;
    c->live_resize = 1;
    c->magnet_threshold = 10;
    c->window_gap = 0;
    c->shade_peek = 0;
    c->shade_peek_delay = 400;
    c->gap_off_when_maximized = 0;
    c->auto_switch_argb = 1;
    c->focus_fallback_global = 1;
    snprintf(c->focus_stealing_prevention, sizeof(c->focus_stealing_prevention), "none");
    snprintf(c->force_unflip, sizeof(c->force_unflip), "auto");
    c->osd_enabled = 1;
    c->osd_cover_switch = 1;
    c->osd_other_desktops = 1;
    snprintf(c->osd_order, sizeof(c->osd_order), "list");
    c->osd_desktop_windows = 1;
    snprintf(c->new_window_output, sizeof(c->new_window_output), "pointer");
    c->theme[0] = '\0';
    snprintf(c->titlebar_layout, sizeof(c->titlebar_layout), "icon,title,shade,minimize,maximize,close");
}

static void load_kiwm_config(KiwmConfig *c)
{
    kiwm_defaults(c);

    char path[PATH_MAX];
    resolve_path(KIWM_CONF, path, sizeof(path));
    FILE *f = xis_fopen_read(path, xis_check_usable);
    if (!f) {
        return;
    }
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        char *l = trim(line);
        if (!*l || *l == '#') {
            continue;
        }
        char *eq = strchr(l, '=');
        if (!eq) {
            continue;
        }
        *eq = '\0';
        char *key = trim(l);
        char *val = trim(eq + 1);

#define SETS(field) snprintf(c->field, sizeof(c->field), "%s", val)
        if (!strcmp(key, "deco_bg")) SETS(deco_bg);
        else if (!strcmp(key, "deco_fg")) SETS(deco_fg);
        else if (!strcmp(key, "hide_deco_on_maximize")) c->hide_deco_on_maximize = atoi(val) != 0;
        else if (!strcmp(key, "num_desktops")) c->num_desktops = atoi(val);
        else if (!strcmp(key, "desktop_columns")) c->desktop_columns = atoi(val);
        else if (!strcmp(key, "desktop_rows")) c->desktop_rows = atoi(val);
        else if (!strcmp(key, "mod_key")) SETS(mod_key);
        else if (!strcmp(key, "border_thickness")) c->border_thickness = atoi(val);
        else if (!strcmp(key, "border_color")) SETS(border_color);
        else if (!strcmp(key, "snap_threshold")) c->snap_threshold = atoi(val);
        else if (!strcmp(key, "side_zones")) c->side_zones = atoi(val);
        else if (!strcmp(key, "vertical_snap_by")) c->vertical_snap_by = atoi(val);
        /* Empty means "disabled" in kiwm.conf, but the combo needs an
         * actual option string to land on -- see SNAP_MOD_OPTS below. */
        else if (!strcmp(key, "snap_mod")) snprintf(c->snap_mod, sizeof(c->snap_mod), "%s", *val ? val : "none");
        else if (!strcmp(key, "side_zones_mod")) c->side_zones_mod = atoi(val);
        else if (!strcmp(key, "vertical_snap_by_mod")) c->vertical_snap_by_mod = atoi(val);
        else if (!strcmp(key, "live_snap_resize")) c->live_snap_resize = atoi(val) != 0;
        else if (!strcmp(key, "outline_width")) c->outline_width = atoi(val);
        else if (!strcmp(key, "outline_alpha")) c->outline_alpha = g_ascii_strtod(val, NULL);
        else if (!strcmp(key, "resize_grip")) c->resize_grip = atoi(val);
        else if (!strcmp(key, "live_resize")) c->live_resize = atoi(val) != 0;
        else if (!strcmp(key, "magnet_threshold")) c->magnet_threshold = atoi(val);
        else if (!strcmp(key, "link_resize_neighbors")) c->link_resize_neighbors = atoi(val) != 0;
        else if (!strcmp(key, "window_gap")) c->window_gap = atoi(val);
        else if (!strcmp(key, "gap_off_when_maximized")) c->gap_off_when_maximized = atoi(val) != 0;
        else if (!strcmp(key, "auto_switch_argb")) c->auto_switch_argb = atoi(val) != 0;
        else if (!strcmp(key, "focus_follows_mouse")) c->focus_follows_mouse = atoi(val) != 0;
        else if (!strcmp(key, "focus_fallback_global")) c->focus_fallback_global = atoi(val) != 0;
        else if (!strcmp(key, "shade_peek")) c->shade_peek = atoi(val) != 0;
        else if (!strcmp(key, "shade_peek_delay")) c->shade_peek_delay = atoi(val);
        else if (!strcmp(key, "appmenu_command")) SETS(appmenu_command);
        else if (!strcmp(key, "focus_stealing_prevention")) SETS(focus_stealing_prevention);
        else if (!strcmp(key, "force_unflip")) SETS(force_unflip);
        else if (!strcmp(key, "osd_enabled")) c->osd_enabled = atoi(val) != 0;
        else if (!strcmp(key, "osd_live_preview_windows")) c->osd_live_preview_windows = atoi(val) != 0;
        else if (!strcmp(key, "osd_live_preview_desktops")) c->osd_live_preview_desktops = atoi(val) != 0;
        else if (!strcmp(key, "osd_cover_switch")) c->osd_cover_switch = atoi(val) != 0;
        else if (!strcmp(key, "osd_other_desktops")) c->osd_other_desktops = atoi(val) != 0;
        else if (!strcmp(key, "osd_order")) SETS(osd_order);
        else if (!strcmp(key, "osd_desktop_windows")) c->osd_desktop_windows = atoi(val) != 0;
        else if (!strcmp(key, "osd_output_follows_pointer")) c->osd_output_follows_pointer = atoi(val) != 0;
        else if (!strcmp(key, "new_window_output")) SETS(new_window_output);
        else if (!strcmp(key, "theme")) SETS(theme);
        else if (!strcmp(key, "titlebar_layout")) SETS(titlebar_layout);
#undef SETS
    }
    fclose(f);
}

/* Widgets */
static GtkWidget *g_status_label;
static GtkWidget *g_deco_bg_btn, *g_deco_fg_btn, *g_hide_deco_chk;
static GtkWidget *g_deco_bg_chk, *g_deco_fg_chk, *g_border_color_chk;
static GtkWidget *g_theme_entry, *g_titlebar_entry;
static GtkWidget *g_border_thick_spin, *g_border_color_btn, *g_grip_spin, *g_live_resize_chk;
static GtkWidget *g_snap_spin, *g_live_snap_chk, *g_outline_w_spin, *g_outline_a_spin;
static GtkWidget *g_side_zones_spin, *g_vsb_spin;
static GtkWidget *g_snap_mod_combo, *g_side_zones_mod_spin, *g_vsb_mod_spin;
static GtkWidget *g_magnet_spin, *g_link_resize_chk, *g_gap_spin, *g_gap_off_chk;
static GtkWidget *g_peek_chk, *g_peek_spin;
static GtkWidget *g_modkey_combo, *g_ffm_chk, *g_focus_global_chk, *g_fsp_combo, *g_force_unflip_combo;
static GtkWidget *g_auto_argb_chk, *g_new_win_combo, *g_appmenu_entry;
static GtkWidget *g_ndesk_spin, *g_dcols_spin, *g_drows_spin;
static GtkWidget *g_osd_enabled_chk, *g_osd_live_win_chk, *g_osd_live_desk_chk;
static GtkWidget *g_osd_pointer_chk, *g_osd_order_combo, *g_osd_deskwin_chk;
static GtkWidget *g_osd_cover_chk, *g_osd_other_chk;

static void refresh_status(void)
{
    if (process_running("kiwm")) {
        gtk_widget_hide(g_status_label);
    } else {
        gtk_widget_show_all(g_status_label);
    }
}

static const char *const MOD_KEY_OPTS[] = {"meta", "alt", NULL};
static const char *const SNAP_MOD_OPTS[] = {"none", "meta", "alt", NULL};
static const char *const FSP_OPTS[] = {"none", "low", "normal", "high", "extreme", NULL};
static const char *const FORCE_UNFLIP_OPTS[] = {"auto", "always", "never", NULL};
static const char *const NEW_WIN_OPTS[] = {"pointer", "largest", NULL};
static const char *const OSD_ORDER_OPTS[] = {"list", "mru", NULL};

static void save_janelas_cb(GtkWidget *widget, gpointer data)
{
    (void)widget;
    (void)data;

    KiwmConfig c;
    memset(&c, 0, sizeof(c));
    if (gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_deco_bg_chk)))
        color_button_hex(g_deco_bg_btn, c.deco_bg, sizeof(c.deco_bg));
    if (gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_deco_fg_chk)))
        color_button_hex(g_deco_fg_btn, c.deco_fg, sizeof(c.deco_fg));
    c.hide_deco_on_maximize = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_hide_deco_chk));
    snprintf(c.theme, sizeof(c.theme), "%s", gtk_entry_get_text(GTK_ENTRY(g_theme_entry)));
    snprintf(c.titlebar_layout, sizeof(c.titlebar_layout), "%s", gtk_entry_get_text(GTK_ENTRY(g_titlebar_entry)));

    c.border_thickness = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(g_border_thick_spin));
    if (gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_border_color_chk)))
        color_button_hex(g_border_color_btn, c.border_color, sizeof(c.border_color));
    c.resize_grip = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(g_grip_spin));
    c.live_resize = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_live_resize_chk));

    c.snap_threshold = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(g_snap_spin));
    c.side_zones = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(g_side_zones_spin));
    c.vertical_snap_by = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(g_vsb_spin));
    /* "none" is a display-only option -- kiwm.conf itself wants an empty
     * value to mean "disabled" (see load_kiwm_config() above). */
    {
        const char *snap_mod_val = combo_text(g_snap_mod_combo, SNAP_MOD_OPTS);
        snprintf(c.snap_mod, sizeof(c.snap_mod), "%s", strcmp(snap_mod_val, "none") == 0 ? "" : snap_mod_val);
    }
    c.side_zones_mod = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(g_side_zones_mod_spin));
    c.vertical_snap_by_mod = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(g_vsb_mod_spin));
    c.live_snap_resize = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_live_snap_chk));
    c.outline_width = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(g_outline_w_spin));
    c.outline_alpha = gtk_spin_button_get_value(GTK_SPIN_BUTTON(g_outline_a_spin));
    c.magnet_threshold = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(g_magnet_spin));
    c.link_resize_neighbors = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_link_resize_chk));
    c.window_gap = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(g_gap_spin));
    c.gap_off_when_maximized = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_gap_off_chk));

    snprintf(c.mod_key, sizeof(c.mod_key), "%s", combo_text(g_modkey_combo, MOD_KEY_OPTS));
    c.focus_follows_mouse = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_ffm_chk));
    c.focus_fallback_global = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_focus_global_chk));
    c.shade_peek = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_peek_chk));
    c.shade_peek_delay = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(g_peek_spin));
    snprintf(c.focus_stealing_prevention, sizeof(c.focus_stealing_prevention), "%s", combo_text(g_fsp_combo, FSP_OPTS));
    snprintf(c.force_unflip, sizeof(c.force_unflip), "%s", combo_text(g_force_unflip_combo, FORCE_UNFLIP_OPTS));
    c.auto_switch_argb = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_auto_argb_chk));
    snprintf(c.new_window_output, sizeof(c.new_window_output), "%s", combo_text(g_new_win_combo, NEW_WIN_OPTS));
    snprintf(c.appmenu_command, sizeof(c.appmenu_command), "%s", gtk_entry_get_text(GTK_ENTRY(g_appmenu_entry)));

    c.num_desktops = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(g_ndesk_spin));
    c.desktop_columns = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(g_dcols_spin));
    c.desktop_rows = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(g_drows_spin));

    c.osd_enabled = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_osd_enabled_chk));
    c.osd_live_preview_windows = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_osd_live_win_chk));
    c.osd_live_preview_desktops = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_osd_live_desk_chk));
    c.osd_output_follows_pointer = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_osd_pointer_chk));
    snprintf(c.osd_order, sizeof(c.osd_order), "%s", combo_text(g_osd_order_combo, OSD_ORDER_OPTS));
    c.osd_desktop_windows = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_osd_deskwin_chk));
    c.osd_cover_switch = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_osd_cover_chk));
    c.osd_other_desktops = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_osd_other_chk));

    char path[PATH_MAX];
    resolve_path(KIWM_CONF, path, sizeof(path));
    char tmp[PATH_MAX + 8]; /* path + ".tmp" */
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *out = xis_write_open(tmp, path);
    if (!out) {
        g_warning("kiconf: could not write '%s': %s", tmp, strerror(errno));
        return;
    }

    fprintf(out, "# kiwm configuration -- window/border/behavior settings written by kiconf.\n");
    fprintf(out, "# Any key not managed here (key_* shortcuts included) is kept as-is below.\n");
    fprintf(out, "# See kiwm/config.c for the full key=value reference.\n\n");
    fprintf(out, "deco_bg=%s\n", c.deco_bg);
    fprintf(out, "deco_fg=%s\n", c.deco_fg);
    fprintf(out, "hide_deco_on_maximize=%d\n", c.hide_deco_on_maximize);
    fprintf(out, "num_desktops=%d\n", c.num_desktops);
    fprintf(out, "desktop_columns=%d\n", c.desktop_columns);
    fprintf(out, "desktop_rows=%d\n", c.desktop_rows);
    fprintf(out, "mod_key=%s\n", c.mod_key);
    fprintf(out, "border_thickness=%d\n", c.border_thickness);
    fprintf(out, "border_color=%s\n", c.border_color);
    fprintf(out, "snap_threshold=%d\n", c.snap_threshold);
    fprintf(out, "side_zones=%d\n", c.side_zones);
    fprintf(out, "vertical_snap_by=%d\n", c.vertical_snap_by);
    fprintf(out, "snap_mod=%s\n", c.snap_mod);
    fprintf(out, "side_zones_mod=%d\n", c.side_zones_mod);
    fprintf(out, "vertical_snap_by_mod=%d\n", c.vertical_snap_by_mod);
    fprintf(out, "live_snap_resize=%d\n", c.live_snap_resize);
    fprintf(out, "outline_width=%d\n", c.outline_width);
    fprintf_double(out, "outline_alpha", c.outline_alpha, 2);
    fprintf(out, "resize_grip=%d\n", c.resize_grip);
    fprintf(out, "live_resize=%d\n", c.live_resize);
    fprintf(out, "magnet_threshold=%d\n", c.magnet_threshold);
    fprintf(out, "link_resize_neighbors=%d\n", c.link_resize_neighbors);
    fprintf(out, "window_gap=%d\n", c.window_gap);
    fprintf(out, "gap_off_when_maximized=%d\n", c.gap_off_when_maximized);
    fprintf(out, "auto_switch_argb=%d\n", c.auto_switch_argb);
    fprintf(out, "focus_follows_mouse=%d\n", c.focus_follows_mouse);
    fprintf(out, "focus_fallback_global=%d\n", c.focus_fallback_global);
    fprintf(out, "shade_peek=%d\n", c.shade_peek);
    fprintf(out, "shade_peek_delay=%d\n", c.shade_peek_delay);
    fprintf(out, "appmenu_command=%s\n", c.appmenu_command);
    fprintf(out, "focus_stealing_prevention=%s\n", c.focus_stealing_prevention);
    fprintf(out, "force_unflip=%s\n", c.force_unflip);
    fprintf(out, "osd_enabled=%d\n", c.osd_enabled);
    fprintf(out, "osd_live_preview_windows=%d\n", c.osd_live_preview_windows);
    fprintf(out, "osd_live_preview_desktops=%d\n", c.osd_live_preview_desktops);
    fprintf(out, "osd_cover_switch=%d\n", c.osd_cover_switch);
    fprintf(out, "osd_other_desktops=%d\n", c.osd_other_desktops);
    fprintf(out, "osd_order=%s\n", c.osd_order);
    fprintf(out, "osd_desktop_windows=%d\n", c.osd_desktop_windows);
    fprintf(out, "osd_output_follows_pointer=%d\n", c.osd_output_follows_pointer);
    fprintf(out, "new_window_output=%s\n", c.new_window_output);
    fprintf(out, "theme=%s\n", c.theme);
    fprintf(out, "titlebar_layout=%s\n", c.titlebar_layout);

    /* Carry over every line this tab doesn't manage -- key_* shortcuts
     * above all -- from whatever kiwm.conf already had. */
    FILE *in = xis_fopen_read(path, xis_check_usable);
    if (in) {
        fprintf(out, "\n");
        char line[512];
        while (fgets(line, sizeof(line), in)) {
            size_t len = strlen(line);
            while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
                line[--len] = '\0';
            }
            char buf[512];
            snprintf(buf, sizeof(buf), "%s", line);
            char *l = trim(buf);
            if (!*l || *l == '#') {
                continue;
            }
            char *eq = strchr(l, '=');
            if (!eq) {
                continue;
            }
            *eq = '\0';
            if (is_managed_key(trim(l))) {
                continue;
            }
            fprintf(out, "%s\n", line);
        }
        fclose(in);
    }

    if (xis_write_commit(out, tmp, path, xis_check_lines) == 0) {
        kiconf_track_applied(widget);
    }

    refresh_status();
}

static void restart_kiwm_cb(GtkWidget *widget, gpointer data)
{
    (void)widget;
    (void)data;
    spawn_replace("kiwm");
    refresh_status();
}

GtkWidget *build_windows_tab(void)
{
    KiwmConfig c;
    load_kiwm_config(&c);

    GtkWidget *outer = gtk_vbox_new(FALSE, 8);
    gtk_container_set_border_width(GTK_CONTAINER(outer), 12);

    g_status_label = warning_row(_("kiwm nao esta em execucao -- estas configuracoes valem para a proxima vez que ele iniciar."));
    gtk_widget_set_no_show_all(g_status_label, TRUE);
    gtk_box_pack_start(GTK_BOX(outer), g_status_label, FALSE, FALSE, 0);

    GtkWidget *content = gtk_vbox_new(FALSE, 8);
    gtk_container_set_border_width(GTK_CONTAINER(content), 2);

    /* Decoracao */
    GtkWidget *deco_table = gtk_table_new(4, 2, FALSE);
    g_deco_bg_chk = gtk_check_button_new_with_label(_("Definir:"));
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g_deco_bg_chk), c.deco_bg[0] != '\0');
    g_deco_bg_btn = make_color_button(c.deco_bg[0] ? c.deco_bg : "#000000");
    {
        GtkWidget *hbox = gtk_hbox_new(FALSE, 6);
        gtk_box_pack_start(GTK_BOX(hbox), g_deco_bg_chk, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(hbox), g_deco_bg_btn, FALSE, FALSE, 0);
        labeled_row(deco_table, 0, _("Cor de fundo:"), hbox);
    }
    g_deco_fg_chk = gtk_check_button_new_with_label(_("Definir:"));
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g_deco_fg_chk), c.deco_fg[0] != '\0');
    g_deco_fg_btn = make_color_button(c.deco_fg[0] ? c.deco_fg : "#ffffff");
    {
        GtkWidget *hbox = gtk_hbox_new(FALSE, 6);
        gtk_box_pack_start(GTK_BOX(hbox), g_deco_fg_chk, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(hbox), g_deco_fg_btn, FALSE, FALSE, 0);
        labeled_row(deco_table, 1, _("Cor do texto:"), hbox);
    }
    g_hide_deco_chk = gtk_check_button_new();
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g_hide_deco_chk), c.hide_deco_on_maximize);
    labeled_row(deco_table, 2, _("Ocultar decoracao ao maximizar:"), g_hide_deco_chk);
    g_theme_entry = gtk_entry_new();
    gtk_entry_set_text(GTK_ENTRY(g_theme_entry), c.theme);
    labeled_row(deco_table, 3, _("Tema:"), g_theme_entry);
    gtk_box_pack_start(GTK_BOX(content), frame_with(_("Decoracao"), deco_table), FALSE, FALSE, 0);

    GtkWidget *titlebar_table = gtk_table_new(1, 2, FALSE);
    GtkWidget *titlebar_box = gtk_vbox_new(FALSE, 2);
    g_titlebar_entry = gtk_entry_new();
    gtk_entry_set_text(GTK_ENTRY(g_titlebar_entry), c.titlebar_layout);
    labeled_row(titlebar_table, 0, _("Elementos da barra de titulo:"), g_titlebar_entry);
    gtk_box_pack_start(GTK_BOX(titlebar_box), titlebar_table, FALSE, FALSE, 0);
    GtkWidget *titlebar_hint = gtk_label_new(NULL);
    {
        char *m = g_markup_printf_escaped("<small>%s</small>",
            _("Lista separada por virgulas: icon, title, shade, minimize, maximize, close, keep_above, "
              "keep_all_desktops, appmenu, clipboard"));
        gtk_label_set_markup(GTK_LABEL(titlebar_hint), m);
        g_free(m);
    }
    gtk_label_set_line_wrap(GTK_LABEL(titlebar_hint), TRUE);
    gtk_misc_set_alignment(GTK_MISC(titlebar_hint), 0.0, 0.5);
    gtk_box_pack_start(GTK_BOX(titlebar_box), titlebar_hint, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(content), frame_with(_("Barra de titulo"), titlebar_box), FALSE, FALSE, 0);

    /* Borda e redimensionamento */
    GtkWidget *border_table = gtk_table_new(4, 2, FALSE);
    g_border_thick_spin = gtk_spin_button_new_with_range(0, 64, 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(g_border_thick_spin), c.border_thickness);
    labeled_row(border_table, 0, _("Espessura da borda:"), g_border_thick_spin);
    g_border_color_chk = gtk_check_button_new_with_label(_("Definir:"));
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g_border_color_chk), c.border_color[0] != '\0');
    g_border_color_btn = make_color_button(c.border_color[0] ? c.border_color : "#000000");
    {
        GtkWidget *hbox = gtk_hbox_new(FALSE, 6);
        gtk_box_pack_start(GTK_BOX(hbox), g_border_color_chk, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(hbox), g_border_color_btn, FALSE, FALSE, 0);
        labeled_row(border_table, 1, _("Cor da borda:"), hbox);
    }
    g_grip_spin = gtk_spin_button_new_with_range(0, 128, 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(g_grip_spin), c.resize_grip);
    labeled_row(border_table, 2, _("Faixa de redimensionamento (px):"), g_grip_spin);
    g_live_resize_chk = gtk_check_button_new();
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g_live_resize_chk), c.live_resize);
    labeled_row(border_table, 3, _("Redimensionar ao vivo:"), g_live_resize_chk);
    gtk_box_pack_start(GTK_BOX(content), frame_with(_("Borda e redimensionamento"), border_table), FALSE, FALSE, 0);

    /* Encaixe (snap) */
    GtkWidget *snap_table = gtk_table_new(13, 2, FALSE);
    g_snap_spin = gtk_spin_button_new_with_range(0, 200, 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(g_snap_spin), c.snap_threshold);
    labeled_row(snap_table, 0, _("Distancia para encaixar na borda da tela (px):"), g_snap_spin);
    g_side_zones_spin = gtk_spin_button_new_with_range(1, 12, 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(g_side_zones_spin), c.side_zones);
    labeled_row(snap_table, 1, _("Linhas empilhadas ao encaixar nas laterais:"), g_side_zones_spin);
    g_vsb_spin = gtk_spin_button_new_with_range(1, 12, 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(g_vsb_spin), c.vertical_snap_by);
    labeled_row(snap_table, 2, _("Divisor de largura ao encaixar nas laterais (2 = metade):"), g_vsb_spin);
    g_snap_mod_combo = make_options_combo(SNAP_MOD_OPTS, c.snap_mod);
    labeled_row(snap_table, 3, _("Modificador para uma segunda grade de encaixe:"), g_snap_mod_combo);
    g_side_zones_mod_spin = gtk_spin_button_new_with_range(1, 12, 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(g_side_zones_mod_spin), c.side_zones_mod);
    labeled_row(snap_table, 4, _("Linhas empilhadas com o modificador segurado:"), g_side_zones_mod_spin);
    g_vsb_mod_spin = gtk_spin_button_new_with_range(1, 12, 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(g_vsb_mod_spin), c.vertical_snap_by_mod);
    labeled_row(snap_table, 5, _("Divisor de largura com o modificador segurado:"), g_vsb_mod_spin);
    g_live_snap_chk = gtk_check_button_new();
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g_live_snap_chk), c.live_snap_resize);
    labeled_row(snap_table, 6, _("Redimensionar ao vivo durante o encaixe:"), g_live_snap_chk);
    g_outline_w_spin = gtk_spin_button_new_with_range(1, 64, 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(g_outline_w_spin), c.outline_width);
    labeled_row(snap_table, 7, _("Espessura do contorno de pre-visualizacao (px):"), g_outline_w_spin);
    g_outline_a_spin = gtk_spin_button_new_with_range(0.0, 1.0, 0.05);
    gtk_spin_button_set_digits(GTK_SPIN_BUTTON(g_outline_a_spin), 2);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(g_outline_a_spin), c.outline_alpha);
    labeled_row(snap_table, 8, _("Opacidade do contorno (com compositor):"), g_outline_a_spin);
    g_magnet_spin = gtk_spin_button_new_with_range(0, 200, 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(g_magnet_spin), c.magnet_threshold);
    labeled_row(snap_table, 9, _("Distancia para encaixar em outra janela (px):"), g_magnet_spin);
    g_link_resize_chk = gtk_check_button_new();
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g_link_resize_chk), c.link_resize_neighbors);
    labeled_row(snap_table, 10, _("Redimensionar vizinhas junto:"), g_link_resize_chk);
    g_gap_spin = gtk_spin_button_new_with_range(0, 64, 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(g_gap_spin), c.window_gap);
    labeled_row(snap_table, 11, _("Espacamento em janelas maximizadas/lado a lado (px):"), g_gap_spin);
    g_gap_off_chk = gtk_check_button_new();
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g_gap_off_chk), c.gap_off_when_maximized);
    labeled_row(snap_table, 12, _("Desligar o espacamento com janela maximizada:"), g_gap_off_chk);
    gtk_box_pack_start(GTK_BOX(content), frame_with(_("Encaixe (snap)"), snap_table), FALSE, FALSE, 0);

    /* Comportamento */
    GtkWidget *behavior_table = gtk_table_new(10, 2, FALSE);
    g_modkey_combo = make_options_combo(MOD_KEY_OPTS, c.mod_key);
    labeled_row(behavior_table, 0, _("Modificador (mover/redimensionar):"), g_modkey_combo);
    g_ffm_chk = gtk_check_button_new();
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g_ffm_chk), c.focus_follows_mouse);
    labeled_row(behavior_table, 1, _("Foco segue o mouse:"), g_ffm_chk);
    g_focus_global_chk = gtk_check_button_new();
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g_focus_global_chk), c.focus_fallback_global);
    gtk_widget_set_tooltip_text(g_focus_global_chk, _("Ao fechar ou minimizar a janela com foco, o foco volta "
                                                      "para a janela usada antes dela, mesmo que seja em outra "
                                                      "tela. Desmarcado, o foco fica na mesma tela."));
    labeled_row(behavior_table, 2, _("Foco volta para a janela anterior, em qualquer tela:"), g_focus_global_chk);
    g_peek_chk = gtk_check_button_new();
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g_peek_chk), c.shade_peek);
    gtk_widget_set_tooltip_text(g_peek_chk, _("Uma janela enrolada desenrola enquanto o mouse esta sobre a "
                                              "barra de titulo e enrola de novo assim que o mouse sai da janela."));
    labeled_row(behavior_table, 3, _("Janela enrolada desenrola sob o mouse:"), g_peek_chk);
    g_peek_spin = gtk_spin_button_new_with_range(0, 5000, 50);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(g_peek_spin), c.shade_peek_delay);
    labeled_row(behavior_table, 4, _("Atraso para desenrolar (ms):"), g_peek_spin);
    g_fsp_combo = make_options_combo(FSP_OPTS, c.focus_stealing_prevention);
    labeled_row(behavior_table, 5, _("Prevencao de roubo de foco:"), g_fsp_combo);
    g_force_unflip_combo = make_options_combo(FORCE_UNFLIP_OPTS, c.force_unflip);
    labeled_row(behavior_table, 6, _("Repintar apos tela cheia:"), g_force_unflip_combo);
    g_auto_argb_chk = gtk_check_button_new();
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g_auto_argb_chk), c.auto_switch_argb);
    labeled_row(behavior_table, 7, _("Trocar para ARGB automaticamente com compositor:"), g_auto_argb_chk);
    g_new_win_combo = make_options_combo(NEW_WIN_OPTS, c.new_window_output);
    labeled_row(behavior_table, 8, _("Saida para novas janelas:"), g_new_win_combo);
    g_appmenu_entry = gtk_entry_new();
    gtk_entry_set_text(GTK_ENTRY(g_appmenu_entry), c.appmenu_command);
    labeled_row(behavior_table, 9, _("Comando do botao de menu (appmenu):"), g_appmenu_entry);
    gtk_box_pack_start(GTK_BOX(content), frame_with(_("Comportamento"), behavior_table), FALSE, FALSE, 0);

    /* Areas de trabalho */
    GtkWidget *desk_table = gtk_table_new(3, 2, FALSE);
    g_ndesk_spin = gtk_spin_button_new_with_range(1, 64, 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(g_ndesk_spin), c.num_desktops);
    labeled_row(desk_table, 0, _("Numero de areas de trabalho (por saida):"), g_ndesk_spin);
    g_dcols_spin = gtk_spin_button_new_with_range(0, 64, 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(g_dcols_spin), c.desktop_columns);
    labeled_row(desk_table, 1, _("Colunas na grade (0 = automatico):"), g_dcols_spin);
    g_drows_spin = gtk_spin_button_new_with_range(0, 64, 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(g_drows_spin), c.desktop_rows);
    labeled_row(desk_table, 2, _("Linhas na grade (0 = automatico):"), g_drows_spin);
    gtk_box_pack_start(GTK_BOX(content), frame_with(_("Areas de trabalho"), desk_table), FALSE, FALSE, 0);

    /* Alternador (Alt+Tab / ModKey+Tab) */
    GtkWidget *osd_table = gtk_table_new(8, 2, FALSE);
    g_osd_enabled_chk = gtk_check_button_new();
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g_osd_enabled_chk), c.osd_enabled);
    labeled_row(osd_table, 0, _("Mostrar sobreposicao ao segurar o atalho:"), g_osd_enabled_chk);
    g_osd_live_win_chk = gtk_check_button_new();
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g_osd_live_win_chk), c.osd_live_preview_windows);
    labeled_row(osd_table, 1, _("Pre-visualizar janela ao vivo:"), g_osd_live_win_chk);
    g_osd_live_desk_chk = gtk_check_button_new();
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g_osd_live_desk_chk), c.osd_live_preview_desktops);
    labeled_row(osd_table, 2, _("Pre-visualizar area de trabalho ao vivo:"), g_osd_live_desk_chk);
    g_osd_pointer_chk = gtk_check_button_new();
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g_osd_pointer_chk), c.osd_output_follows_pointer);
    labeled_row(osd_table, 3, _("Abrir sempre na saida do ponteiro:"), g_osd_pointer_chk);
    /* Plain-language labels; combo_text() still maps the row index to the
     * "list"/"mru" value kiwm.conf wants. */
    g_osd_order_combo = gtk_combo_box_new_text();
    gtk_combo_box_append_text(GTK_COMBO_BOX(g_osd_order_combo), _("Ordem de abertura das janelas"));
    gtk_combo_box_append_text(GTK_COMBO_BOX(g_osd_order_combo), _("Usadas mais recentemente primeiro"));
    gtk_combo_box_set_active(GTK_COMBO_BOX(g_osd_order_combo), strcmp(c.osd_order, "mru") == 0 ? 1 : 0);
    gtk_widget_set_tooltip_text(g_osd_order_combo, _("Com \"usadas mais recentemente primeiro\", um unico Tab "
                                                     "volta pra janela anterior"));
    labeled_row(osd_table, 4, _("Ordem da lista de janelas:"), g_osd_order_combo);
    g_osd_deskwin_chk = gtk_check_button_new();
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g_osd_deskwin_chk), c.osd_desktop_windows);
    labeled_row(osd_table, 5, _("Desenhar janelas dentro de cada area de trabalho:"), g_osd_deskwin_chk);
    g_osd_cover_chk = gtk_check_button_new();
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g_osd_cover_chk), c.osd_cover_switch);
    labeled_row(osd_table, 6, _("Usar efeito cover-switch do compositor, se houver:"), g_osd_cover_chk);
    g_osd_other_chk = gtk_check_button_new();
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g_osd_other_chk), c.osd_other_desktops);
    labeled_row(osd_table, 7, _("Listar janelas de outras areas de trabalho:"), g_osd_other_chk);
    gtk_box_pack_start(GTK_BOX(content), frame_with(_("Alternador (Alt+Tab / ModKey+Tab)"), osd_table), FALSE, FALSE, 0);

    GtkWidget *btnbox = gtk_hbox_new(FALSE, 6);
    GtkWidget *restart_btn = gtk_button_new_with_label(_("Reiniciar kiwm agora"));
    GtkWidget *apply_btn = gtk_button_new_with_label(_("Aplicar (grava kiwm.conf)"));
    g_signal_connect(restart_btn, "clicked", G_CALLBACK(restart_kiwm_cb), NULL);
    g_signal_connect(apply_btn, "clicked", G_CALLBACK(save_janelas_cb), NULL);
    gtk_box_pack_start(GTK_BOX(btnbox), restart_btn, FALSE, FALSE, 0);
    gtk_box_pack_end(GTK_BOX(btnbox), apply_btn, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(outer), scrolled_with_footer(content, btnbox), TRUE, TRUE, 0);

    refresh_status();
    return outer;
}
