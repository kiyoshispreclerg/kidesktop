/* kiconf - Entrada tab: pointer/touchpad, key repeat/bell, XiS kbd flags.
 * See kiconf.c's top doc comment for the overall design. */
#include "../common.h"
#include "../tabs.h"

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
#include "../../shared/xis_safefile.h"

/* Entrada (pointer/keyboard) tab widgets + baselines */
static GtkWidget *g_pointer_combo;
static GtkWidget *g_pointer_accel_spin;
static GtkWidget *g_pointer_natural_chk, *g_pointer_lefth_chk, *g_pointer_tap_chk;
static GtkWidget *g_pointer_middle_chk;
static GtkWidget *g_double_click_spin;
static GtkWidget *g_kbd_repeat_chk, *g_kbd_delay_spin, *g_kbd_rate_spin;
static GtkWidget *g_bell_percent_spin, *g_bell_pitch_spin, *g_bell_dur_spin;
static GtkWidget *g_disable_primsel_chk;
static int g_disable_primsel_baseline;
static GtkWidget *g_toggle_mods_chk, *g_kick_hotkeys_chk, *g_numlock_start_chk;
static GtkWidget *g_xkb_manage_chk, *g_xkb_model_combo, *g_xkb_layout_combo;
static GtkWidget *g_xkb_variant_combo, *g_xkb_options_entry;

typedef struct {
    double accel_speed;
    int has_accel;
    int natural_scroll, has_natural;
    int left_handed, has_lefth;
    int tapping, has_tap;
} PointerProps;
static PointerProps g_pointer_baseline;
static char g_pointer_baseline_device[NAME_LEN];
static char g_master_kbd[NAME_LEN];

typedef struct {
    int repeat_enabled, repeat_delay, repeat_rate;
    int bell_percent, bell_pitch, bell_duration;
} KbdState;
static KbdState g_kbd_baseline;
static int g_toggle_mods_baseline, g_kick_hotkeys_baseline;

/* ---- kiconfd-input.conf: what kiconfd replays at the start of each
 * session -------------------------------------------------------------
 *
 * Unlike the rest of this tab (which reads/applies live xinput/xset
 * state on the spot), NumLock-on-start has no live equivalent to detect
 * at tab-open -- it's purely a "what should happen at the next login"
 * preference. ToggleModifiersOnPress/KickHotkeysOnRelease *do* have live
 * state (detect_special_kbd() above), and Aplicar still sets them live
 * the same as always; this file is only how kiconfd, which isn't around
 * to see that xinput call, finds out to redo it at the next session's
 * start. Same separate-file pattern as kiconfd-screens.conf/kiconfd-
 * nightlight.conf, rather than a kiconfd.conf key -- that file is
 * rewritten whole by the Aparencia tab on every Aplicar, which would
 * silently drop these. */
typedef struct {
    int numlock_on_start;
    int toggle_mods_on_press;
    int kick_hotkeys_on_release;
    int middle_click_emulation;
    int tap_to_click;
    int double_click_ms; /* 0 = unset, desktop default (400) */
    /* Keyboard layout (XKB); empty layout = unmanaged (system's). */
    char xkb_model[64];
    char xkb_layout[128];
    char xkb_variant[128];
    char xkb_options[256];
} InputSessionConfig;

static void input_config_defaults(InputSessionConfig *c)
{
    c->numlock_on_start = 0;
    c->toggle_mods_on_press = 0;
    c->kick_hotkeys_on_release = 0;
    c->middle_click_emulation = 0;
    c->tap_to_click = 0;
    c->double_click_ms = 0;
    c->xkb_model[0] = c->xkb_layout[0] = c->xkb_variant[0] = c->xkb_options[0] = '\0';
}

static void input_config_load(InputSessionConfig *c)
{
    input_config_defaults(c);
    char path[PATH_MAX];
    resolve_path("kiconfd-input.conf", path, sizeof(path));
    FILE *f = xis_fopen_read(path, xis_check_usable);
    if (!f) {
        return;
    }
    char line[128];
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
        if (!strcmp(key, "numlock_on_start")) {
            c->numlock_on_start = atoi(val) != 0;
        } else if (!strcmp(key, "toggle_mods_on_press")) {
            c->toggle_mods_on_press = atoi(val) != 0;
        } else if (!strcmp(key, "kick_hotkeys_on_release")) {
            c->kick_hotkeys_on_release = atoi(val) != 0;
        } else if (!strcmp(key, "middle_click_emulation")) {
            c->middle_click_emulation = atoi(val) != 0;
        } else if (!strcmp(key, "tap_to_click")) {
            c->tap_to_click = atoi(val) != 0;
        } else if (!strcmp(key, "double_click_ms")) {
            c->double_click_ms = atoi(val);
        } else if (!strcmp(key, "xkb_model")) {
            snprintf(c->xkb_model, sizeof(c->xkb_model), "%.63s", val);
        } else if (!strcmp(key, "xkb_layout")) {
            snprintf(c->xkb_layout, sizeof(c->xkb_layout), "%.127s", val);
        } else if (!strcmp(key, "xkb_variant")) {
            snprintf(c->xkb_variant, sizeof(c->xkb_variant), "%.127s", val);
        } else if (!strcmp(key, "xkb_options")) {
            snprintf(c->xkb_options, sizeof(c->xkb_options), "%.255s", val);
        }
    }
    fclose(f);
}

static void input_config_save(const InputSessionConfig *c)
{
    char path[PATH_MAX];
    resolve_path("kiconfd-input.conf", path, sizeof(path));
    char tmp[PATH_MAX + 8]; /* path + ".tmp" */
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = xis_write_open(tmp, path);
    if (!f) {
        g_warning("kiconf: could not write '%s': %s", tmp, strerror(errno));
        return;
    }
    fprintf(f, "# kiconfd input settings -- generated by kiconf's Entrada tab,\n");
    fprintf(f, "# applied by kiconfd at the start of each session.\n");
    fprintf(f, "numlock_on_start = %d\n", c->numlock_on_start ? 1 : 0);
    fprintf(f, "toggle_mods_on_press = %d\n", c->toggle_mods_on_press ? 1 : 0);
    fprintf(f, "kick_hotkeys_on_release = %d\n", c->kick_hotkeys_on_release ? 1 : 0);
    fprintf(f, "middle_click_emulation = %d\n", c->middle_click_emulation ? 1 : 0);
    fprintf(f, "tap_to_click = %d\n", c->tap_to_click ? 1 : 0);
    fprintf(f, "double_click_ms = %d\n", c->double_click_ms);
    fprintf(f, "xkb_model = %s\n", c->xkb_model);
    fprintf(f, "xkb_layout = %s\n", c->xkb_layout);
    fprintf(f, "xkb_variant = %s\n", c->xkb_variant);
    fprintf(f, "xkb_options = %s\n", c->xkb_options);
    if (xis_write_commit(f, tmp, path, xis_check_lines) != 0) {
        g_warning("kiconf: could not save '%s': %s", path, strerror(errno));
    }
}

/* ---- Entrada tab: pointer/touchpad + key repeat/bell + XiS kbd flags -- */

/* Scans `xinput list-props` output for a line containing `propname` and
 * returns whatever follows the last ':' on that line, trimmed -- matches
 * xinput's "<Prop Name> (id):\t<value>" format without needing to know
 * the numeric prop id. */
static int xinput_get_prop_line(const char *output, const char *propname, char *out, size_t outsz)
{
    out[0] = '\0';
    size_t plen = strlen(propname);
    const char *p = strstr(output, propname);
    if (!p) {
        return 0;
    }
    const char *line_end = strchr(p, '\n');
    if (!line_end) {
        line_end = p + strlen(p);
    }
    const char *colon = NULL;
    for (const char *q = p + plen; q < line_end; q++) {
        if (*q == ':') {
            colon = q;
        }
    }
    if (!colon) {
        return 0;
    }
    const char *v = colon + 1;
    while (*v == ' ' || *v == '\t') {
        v++;
    }
    size_t len = (size_t)(line_end - v);
    if (len >= outsz) {
        len = outsz - 1;
    }
    memcpy(out, v, len);
    out[len] = '\0';
    while (len > 0 && (out[len - 1] == ' ' || out[len - 1] == '\t' || out[len - 1] == '\r')) {
        out[--len] = '\0';
    }
    return 1;
}

/* Strips xinput's tree-drawing glyphs (multi-byte UTF-8 box/arrow chars
 * before the name, e.g. "⎣ "/"↳ ") and the trailing "id=N	[...]" tail
 * (already cut off by the caller), leaving just the device name. Must NOT
 * stop at the first non-ASCII byte -- that's exactly the glyph bytes that
 * need skipping, not a reason to keep them. */
static void clean_xinput_name(char *s)
{
    char *t = trim(s);
    while (*t && !isalnum((unsigned char)*t)) {
        t++;
    }
    if (t != s) {
        memmove(s, t, strlen(t) + 1);
    }
}

static int list_pointer_devices(char names[][NAME_LEN], int max)
{
    char *argv[] = {"xinput", "list", "--short", NULL};
    char out[8192];
    if (!run_capture(argv, out, sizeof(out))) {
        return 0;
    }
    int n = 0;
    char *save = NULL;
    char *line = strtok_r(out, "\n", &save);
    while (line && n < max) {
        if (strstr(line, "slave") && strstr(line, "pointer") &&
            !strstr(line, "XTEST") && !strstr(line, "Virtual core")) {
            char *idpos = strstr(line, "id=");
            if (idpos) {
                char name[NAME_LEN];
                size_t len = (size_t)(idpos - line);
                if (len >= sizeof(name)) {
                    len = sizeof(name) - 1;
                }
                memcpy(name, line, len);
                name[len] = '\0';
                clean_xinput_name(name);
                if (name[0]) {
                    snprintf(names[n], NAME_LEN, "%s", name);
                    n++;
                }
            }
        }
        line = strtok_r(NULL, "\n", &save);
    }
    return n;
}

static void master_keyboard_name(char *out, size_t outsz)
{
    snprintf(out, outsz, "Virtual core keyboard");
    char *argv[] = {"xinput", "list", NULL};
    char buf[8192];
    if (!run_capture(argv, buf, sizeof(buf))) {
        return;
    }
    char *save = NULL;
    char *line = strtok_r(buf, "\n", &save);
    while (line) {
        if (strstr(line, "master keyboard")) {
            char *idpos = strstr(line, "id=");
            if (idpos) {
                char name[NAME_LEN];
                size_t len = (size_t)(idpos - line);
                if (len >= sizeof(name)) {
                    len = sizeof(name) - 1;
                }
                memcpy(name, line, len);
                name[len] = '\0';
                clean_xinput_name(name);
                if (name[0]) {
                    snprintf(out, outsz, "%s", name);
                    return;
                }
            }
        }
        line = strtok_r(NULL, "\n", &save);
    }
}

static void detect_pointer_props(const char *device, PointerProps *pp)
{
    memset(pp, 0, sizeof(*pp));
    char *argv[] = {"xinput", "list-props", (char *)device, NULL};
    char out[8192];
    if (!run_capture(argv, out, sizeof(out))) {
        return;
    }
    char val[64];
    if (xinput_get_prop_line(out, "libinput Accel Speed", val, sizeof(val))) {
        pp->accel_speed = g_ascii_strtod(val, NULL);
        pp->has_accel = 1;
    }
    if (xinput_get_prop_line(out, "libinput Natural Scrolling Enabled", val, sizeof(val))) {
        pp->natural_scroll = atoi(val) != 0;
        pp->has_natural = 1;
    }
    if (xinput_get_prop_line(out, "libinput Left Handed Enabled", val, sizeof(val))) {
        pp->left_handed = atoi(val) != 0;
        pp->has_lefth = 1;
    }
    if (xinput_get_prop_line(out, "libinput Tapping Enabled", val, sizeof(val))) {
        pp->tapping = atoi(val) != 0;
        pp->has_tap = 1;
    }
}

static char g_toggle_prop[64] = "Toggle Lock Modifiers On Press";
static char g_kick_prop[64] = "Kick Hotkeys On Release";

/* The XiS keyboard flags exist under either the plain name or, depending
 * on the X server build, with a "(global) " prefix. xinput_get_prop_line()
 * matches substrings, so the prefixed name must be tried first. Writes the
 * name actually present into `dst` and returns 1, or returns 0 (dst set to
 * the plain name) when neither exists. */
static int pick_xis_prop(const char *list_props_out, const char *base, char *dst, size_t dstsz)
{
    snprintf(dst, dstsz, "(global) %s", base);
    if (strstr(list_props_out, dst)) {
        return 1;
    }
    snprintf(dst, dstsz, "%s", base);
    return strstr(list_props_out, base) != NULL;
}

static void detect_special_kbd(const char *kbd, int *toggle_mods, int *kick_hotkeys)
{
    *toggle_mods = 0;
    *kick_hotkeys = 0;
    char *argv[] = {"xinput", "list-props", (char *)kbd, NULL};
    char out[8192];
    if (!run_capture(argv, out, sizeof(out))) {
        return;
    }
    char val[64];
    if (pick_xis_prop(out, "Toggle Lock Modifiers On Press", g_toggle_prop, sizeof(g_toggle_prop)) &&
        xinput_get_prop_line(out, g_toggle_prop, val, sizeof(val))) {
        *toggle_mods = atoi(val) != 0;
    }
    if (pick_xis_prop(out, "Kick Hotkeys On Release", g_kick_prop, sizeof(g_kick_prop)) &&
        xinput_get_prop_line(out, g_kick_prop, val, sizeof(val))) {
        *kick_hotkeys = atoi(val) != 0;
    }
}

static void detect_kbd_xset(KbdState *k)
{
    k->repeat_enabled = 1;
    k->repeat_delay = 660;
    k->repeat_rate = 25;
    k->bell_percent = 50;
    k->bell_pitch = 400;
    k->bell_duration = 100;
    char *argv[] = {"xset", "q", NULL};
    char out[8192];
    if (!run_capture(argv, out, sizeof(out))) {
        return;
    }
    char *p;
    if ((p = strstr(out, "auto repeat:"))) {
        p += strlen("auto repeat:");
        while (*p == ' ') {
            p++;
        }
        k->repeat_enabled = strncmp(p, "on", 2) == 0;
    }
    if ((p = strstr(out, "auto repeat delay:"))) {
        int d = 0, r = 0;
        if (sscanf(p, "auto repeat delay:%d repeat rate:%d", &d, &r) == 2) {
            k->repeat_delay = d;
            k->repeat_rate = r;
        }
    }
    if ((p = strstr(out, "bell percent:"))) {
        int pc = 0, pi = 0, du = 0;
        if (sscanf(p, "bell percent:%d bell pitch:%d bell duration:%d", &pc, &pi, &du) == 3) {
            k->bell_percent = pc;
            k->bell_pitch = pi;
            k->bell_duration = du;
        }
    }
}

static void apply_kbd_diff(const KbdState *cur, const KbdState *base)
{
    if (cur->repeat_enabled != base->repeat_enabled) {
        char *argv[] = {"xset", "r", cur->repeat_enabled ? "on" : "off", NULL};
        run_fire(argv);
    }
    if (cur->repeat_delay != base->repeat_delay || cur->repeat_rate != base->repeat_rate) {
        char delaybuf[16], ratebuf[16];
        snprintf(delaybuf, sizeof(delaybuf), "%d", cur->repeat_delay);
        snprintf(ratebuf, sizeof(ratebuf), "%d", cur->repeat_rate);
        char *argv[] = {"xset", "r", "rate", delaybuf, ratebuf, NULL};
        run_fire(argv);
    }
    if (cur->bell_percent != base->bell_percent || cur->bell_pitch != base->bell_pitch ||
        cur->bell_duration != base->bell_duration) {
        char pbuf[16], pitbuf[16], dbuf[16];
        snprintf(pbuf, sizeof(pbuf), "%d", cur->bell_percent);
        snprintf(pitbuf, sizeof(pitbuf), "%d", cur->bell_pitch);
        snprintf(dbuf, sizeof(dbuf), "%d", cur->bell_duration);
        char *argv[] = {"xset", "b", pbuf, pitbuf, dbuf, NULL};
        run_fire(argv);
    }
}

static void on_pointer_device_changed(GtkComboBox *combo, gpointer data)
{
    (void)data;
    gchar *dev = gtk_combo_box_get_active_text(combo);
    if (!dev) {
        return;
    }
    snprintf(g_pointer_baseline_device, sizeof(g_pointer_baseline_device), "%s", dev);
    detect_pointer_props(dev, &g_pointer_baseline);
    g_free(dev);

    gtk_spin_button_set_value(GTK_SPIN_BUTTON(g_pointer_accel_spin), g_pointer_baseline.has_accel ? g_pointer_baseline.accel_speed : 0.0);
    gtk_widget_set_sensitive(g_pointer_accel_spin, g_pointer_baseline.has_accel);
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g_pointer_natural_chk), g_pointer_baseline.natural_scroll);
    gtk_widget_set_sensitive(g_pointer_natural_chk, g_pointer_baseline.has_natural);
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g_pointer_lefth_chk), g_pointer_baseline.left_handed);
    gtk_widget_set_sensitive(g_pointer_lefth_chk, g_pointer_baseline.has_lefth);
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g_pointer_tap_chk), g_pointer_baseline.tapping);
    gtk_widget_set_sensitive(g_pointer_tap_chk, g_pointer_baseline.has_tap);
    /* That device's own current values: nothing edited yet. */
    kiconf_track_rebase(g_pointer_accel_spin);
    kiconf_track_rebase(g_pointer_natural_chk);
    kiconf_track_rebase(g_pointer_lefth_chk);
    kiconf_track_rebase(g_pointer_tap_chk);
}

static int detect_disable_primsel(void)
{
    char *argv[] = {"xprop", "-root", "_DisablePrimarySelection", NULL};
    char out[256];
    if (!run_capture(argv, out, sizeof(out))) {
        return 0;
    }
    char *eq = strchr(out, '=');
    return eq ? atoi(eq + 1) != 0 : 0;
}

static void set_disable_primsel(int enable)
{
    char *argv[] = {"xprop", "-root", "-f", "_DisablePrimarySelection", "8i",
                     "-set", "_DisablePrimarySelection", enable ? "1" : "0", NULL};
    run_fire(argv);
}

/* Sets a boolean libinput property on every slave pointer that has it.
 * Uses the "pointer:" prefix because some devices (e.g. Logitech
 * receivers) also exist as a keyboard of the same name, which makes a
 * bare name ambiguous. kiconfd replays the saved value at session start
 * and on SIGHUP, but it is not resident in every session, so Aplicar
 * applies live too. */
static void set_prop_all_pointers(const char *prop, int value)
{
    char names[32][NAME_LEN];
    int n = list_pointer_devices(names, 32);
    for (int i = 0; i < n; i++) {
        char dev[sizeof(names[0]) + 16];
        snprintf(dev, sizeof(dev), "pointer:%.127s", names[i]);
        char *pargv[] = {"xinput", "list-props", dev, NULL};
        char pout[8192];
        if (!run_capture(pargv, pout, sizeof(pout)) || !strstr(pout, prop)) {
            continue;
        }
        char *set[] = {"xinput", "set-prop", dev, (char *)prop, value ? "1" : "0", NULL};
        run_fire(set);
    }
}

/* ---- Keyboard layout (XKB) ---------------------------------------- */

/* Fills a combo-entry from one section of evdev.lst ("model", "layout"
 * or "variant") as "code - description". Variant lines are
 * "code layout: description" and only those for `layout_filter` (the
 * first layout of a comma list) are kept. The combo stays editable, so
 * comma lists ("br,us") and codes the .lst doesn't know still work. */
static void xkb_lst_fill(GtkWidget *combo, const char *section, const char *layout_filter)
{
    GtkTreeModel *model = gtk_combo_box_get_model(GTK_COMBO_BOX(combo));
    if (model)
        gtk_list_store_clear(GTK_LIST_STORE(model));
    FILE *f = fopen("/usr/share/X11/xkb/rules/evdev.lst", "r");
    if (!f)
        return;
    char line[512], want[32];
    snprintf(want, sizeof(want), "! %s", section);
    int in_section = 0;
    while (fgets(line, sizeof(line), f)) {
        char *l = trim(line);
        if (l[0] == '!') {
            in_section = strcmp(l, want) == 0;
            continue;
        }
        if (!in_section || !*l)
            continue;
        char code[64], rest[448];
        if (sscanf(l, "%63s %447[^\n]", code, rest) != 2)
            continue;
        if (!strcmp(section, "variant")) {
            char lay[64];
            if (sscanf(rest, "%63[^:]:", lay) != 1)
                continue;
            if (layout_filter && strcmp(lay, layout_filter) != 0)
                continue;
            char *desc = strchr(rest, ':');
            snprintf(rest, sizeof(rest), "%s", desc ? trim(desc + 1) : "");
        }
        char item[512];
        snprintf(item, sizeof(item), "%s - %.440s", code, rest);
        gtk_combo_box_append_text(GTK_COMBO_BOX(combo), item);
    }
    fclose(f);
}

/* The code part of a combo-entry's text ("br - Portuguese..." -> "br";
 * a hand-typed "br,us" passes through whole). */
static void xkb_combo_code(GtkWidget *combo, char *out, size_t outsz)
{
    const char *text = gtk_entry_get_text(GTK_ENTRY(gtk_bin_get_child(GTK_BIN(combo))));
    snprintf(out, outsz, "%s", text ? text : "");
    char *sp = strchr(out, ' ');
    if (sp)
        *sp = '\0';
}

static void xkb_combo_set(GtkWidget *combo, const char *code)
{
    gtk_entry_set_text(GTK_ENTRY(gtk_bin_get_child(GTK_BIN(combo))), code);
}

static int xkb_value_ok(const char *v)
{
    for (; *v; v++) {
        if (!isalnum((unsigned char)*v) && !strchr("_,:+-", *v))
            return 0;
    }
    return 1;
}

/* Same setxkbmap call kiconfd replays at session start. */
static void xkb_apply_live(const InputSessionConfig *c)
{
    char options[sizeof(c->xkb_options)];
    snprintf(options, sizeof(options), "%s", c->xkb_options);
    char *argv[32];
    int ac = 0;
    argv[ac++] = "setxkbmap";
    if (c->xkb_model[0]) {
        argv[ac++] = "-model";
        argv[ac++] = (char *)c->xkb_model;
    }
    argv[ac++] = "-layout";
    argv[ac++] = (char *)c->xkb_layout;
    argv[ac++] = "-variant";
    argv[ac++] = (char *)c->xkb_variant;
    argv[ac++] = "-option";
    argv[ac++] = "";
    char *save = NULL;
    for (char *tok = strtok_r(options, ",", &save); tok && ac < 30;
         tok = strtok_r(NULL, ",", &save)) {
        argv[ac++] = "-option";
        argv[ac++] = tok;
    }
    argv[ac] = NULL;
    run_fire(argv);
}

static void on_xkb_manage_toggled(GtkWidget *widget, gpointer data)
{
    (void)data;
    int on = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(widget));
    gtk_widget_set_sensitive(g_xkb_model_combo, on);
    gtk_widget_set_sensitive(g_xkb_layout_combo, on);
    gtk_widget_set_sensitive(g_xkb_variant_combo, on);
    gtk_widget_set_sensitive(g_xkb_options_entry, on);
}

static void on_xkb_layout_changed(GtkWidget *widget, gpointer data)
{
    (void)widget; /* the entry; data is its combo */
    char layout[128], first[64], variant[128];
    xkb_combo_code(GTK_WIDGET(data), layout, sizeof(layout));
    snprintf(first, sizeof(first), "%.63s", layout);
    char *comma = strchr(first, ',');
    if (comma)
        *comma = '\0';
    xkb_combo_code(g_xkb_variant_combo, variant, sizeof(variant));
    xkb_lst_fill(g_xkb_variant_combo, "variant", first);
    xkb_combo_set(g_xkb_variant_combo, variant);
}

/* What the server is using right now, to prefill the fields when
 * nothing is saved yet. */
static void xkb_current(InputSessionConfig *c)
{
    char *argv[] = {"setxkbmap", "-query", NULL};
    char out[2048];
    if (!run_capture(argv, out, sizeof(out)))
        return;
    char *save = NULL;
    for (char *line = strtok_r(out, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char *colon = strchr(line, ':');
        if (!colon)
            continue;
        *colon = '\0';
        char *key = trim(line), *val = trim(colon + 1);
        if (!strcmp(key, "model"))
            snprintf(c->xkb_model, sizeof(c->xkb_model), "%.63s", val);
        else if (!strcmp(key, "layout"))
            snprintf(c->xkb_layout, sizeof(c->xkb_layout), "%.127s", val);
        else if (!strcmp(key, "variant"))
            snprintf(c->xkb_variant, sizeof(c->xkb_variant), "%.127s", val);
        else if (!strcmp(key, "options"))
            snprintf(c->xkb_options, sizeof(c->xkb_options), "%.255s", val);
    }
}

static void apply_entrada_cb(GtkWidget *widget, gpointer data)
{
    (void)widget;
    (void)data;

    if (g_pointer_baseline_device[0]) {
        double accel = gtk_spin_button_get_value(GTK_SPIN_BUTTON(g_pointer_accel_spin));
        int natural = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_pointer_natural_chk));
        int lefth = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_pointer_lefth_chk));
        int tap = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_pointer_tap_chk));

        if (g_pointer_baseline.has_accel && accel != g_pointer_baseline.accel_speed) {
            char val[32];
            snprintf(val, sizeof(val), "%.6f", accel);
            char *argv[] = {"xinput", "set-prop", g_pointer_baseline_device, "libinput Accel Speed", val, NULL};
            run_fire(argv);
        }
        if (g_pointer_baseline.has_natural && natural != g_pointer_baseline.natural_scroll) {
            char *argv[] = {"xinput", "set-prop", g_pointer_baseline_device,
                             "libinput Natural Scrolling Enabled", natural ? "1" : "0", NULL};
            run_fire(argv);
        }
        if (g_pointer_baseline.has_lefth && lefth != g_pointer_baseline.left_handed) {
            char *argv[] = {"xinput", "set-prop", g_pointer_baseline_device,
                             "libinput Left Handed Enabled", lefth ? "1" : "0", NULL};
            run_fire(argv);
        }
        if (g_pointer_baseline.has_tap && tap != g_pointer_baseline.tapping) {
            char *argv[] = {"xinput", "set-prop", g_pointer_baseline_device,
                             "libinput Tapping Enabled", tap ? "1" : "0", NULL};
            run_fire(argv);
        }
        detect_pointer_props(g_pointer_baseline_device, &g_pointer_baseline);
    }

    KbdState kcur;
    kcur.repeat_enabled = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_kbd_repeat_chk));
    kcur.repeat_delay = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(g_kbd_delay_spin));
    kcur.repeat_rate = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(g_kbd_rate_spin));
    kcur.bell_percent = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(g_bell_percent_spin));
    kcur.bell_pitch = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(g_bell_pitch_spin));
    kcur.bell_duration = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(g_bell_dur_spin));
    apply_kbd_diff(&kcur, &g_kbd_baseline);
    g_kbd_baseline = kcur;

    int toggle_mods = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_toggle_mods_chk));
    int kick_hotkeys = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_kick_hotkeys_chk));
    if (g_master_kbd[0]) {
        if (toggle_mods != g_toggle_mods_baseline) {
            char *argv[] = {"xinput", "set-prop", g_master_kbd, g_toggle_prop,
                             toggle_mods ? "1" : "0", NULL};
            run_fire(argv);
        }
        if (kick_hotkeys != g_kick_hotkeys_baseline) {
            char *argv[] = {"xinput", "set-prop", g_master_kbd, g_kick_prop,
                             kick_hotkeys ? "1" : "0", NULL};
            run_fire(argv);
        }
    }
    g_toggle_mods_baseline = toggle_mods;
    g_kick_hotkeys_baseline = kick_hotkeys;

    int primsel = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_disable_primsel_chk));
    if (primsel != g_disable_primsel_baseline) {
        set_disable_primsel(primsel);
        g_disable_primsel_baseline = primsel;
    }

    InputSessionConfig ic;
    input_config_load(&ic);
    ic.numlock_on_start = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_numlock_start_chk));
    ic.toggle_mods_on_press = toggle_mods;
    ic.kick_hotkeys_on_release = kick_hotkeys;
    ic.middle_click_emulation = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_pointer_middle_chk));
    ic.double_click_ms = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(g_double_click_spin));
    /* The tap checkbox mirrors the selected device and is insensitive when
     * it has no tapping, so only then keep what was saved before. */
    if (gtk_widget_get_sensitive(g_pointer_tap_chk)) {
        ic.tap_to_click = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_pointer_tap_chk));
    }
    if (gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g_xkb_manage_chk))) {
        xkb_combo_code(g_xkb_model_combo, ic.xkb_model, sizeof(ic.xkb_model));
        xkb_combo_code(g_xkb_layout_combo, ic.xkb_layout, sizeof(ic.xkb_layout));
        xkb_combo_code(g_xkb_variant_combo, ic.xkb_variant, sizeof(ic.xkb_variant));
        snprintf(ic.xkb_options, sizeof(ic.xkb_options), "%.255s",
                 gtk_entry_get_text(GTK_ENTRY(g_xkb_options_entry)));
        if (!ic.xkb_layout[0] || !xkb_value_ok(ic.xkb_model) || !xkb_value_ok(ic.xkb_layout) ||
            !xkb_value_ok(ic.xkb_variant) || !xkb_value_ok(ic.xkb_options)) {
            g_warning("kiconf: invalid keyboard layout, not saving it");
            ic.xkb_model[0] = ic.xkb_layout[0] = ic.xkb_variant[0] = ic.xkb_options[0] = '\0';
        } else {
            xkb_apply_live(&ic);
        }
    } else {
        /* Back to unmanaged: the system layout returns next session;
         * the live one is left as-is rather than guessed at. */
        ic.xkb_model[0] = ic.xkb_layout[0] = ic.xkb_variant[0] = ic.xkb_options[0] = '\0';
    }
    input_config_save(&ic);

    /* Middle-click emulation is applied live on every pointer that has it,
     * not just the one selected in the combo. */
    set_prop_all_pointers("libinput Middle Emulation Enabled", ic.middle_click_emulation);
    signal_daemon("kiconfd");
    kiconf_track_applied(widget);
}

GtkWidget *build_input_tab(void)
{
    snprintf(g_pointer_baseline_device, sizeof(g_pointer_baseline_device), "%s", "");
    master_keyboard_name(g_master_kbd, sizeof(g_master_kbd));
    detect_special_kbd(g_master_kbd, &g_toggle_mods_baseline, &g_kick_hotkeys_baseline);
    detect_kbd_xset(&g_kbd_baseline);
    g_disable_primsel_baseline = detect_disable_primsel();
    InputSessionConfig ic;
    input_config_load(&ic);

    GtkWidget *outer = gtk_vbox_new(FALSE, 8);
    gtk_container_set_border_width(GTK_CONTAINER(outer), 12);

    GtkWidget *ptr_table = gtk_table_new(7, 2, FALSE);
    g_pointer_combo = gtk_combo_box_new_text();
    char devnames[32][NAME_LEN];
    int ndev = list_pointer_devices(devnames, 32);
    for (int i = 0; i < ndev; i++) {
        gtk_combo_box_append_text(GTK_COMBO_BOX(g_pointer_combo), devnames[i]);
    }
    labeled_row(ptr_table, 0, _("Dispositivo:"), g_pointer_combo);
    g_pointer_accel_spin = gtk_spin_button_new_with_range(-1.0, 1.0, 0.1);
    gtk_spin_button_set_digits(GTK_SPIN_BUTTON(g_pointer_accel_spin), 2);
    labeled_row(ptr_table, 1, _("Velocidade (Accel Speed):"), g_pointer_accel_spin);
    g_pointer_natural_chk = gtk_check_button_new_with_label(_("Rolagem natural"));
    gtk_table_attach(GTK_TABLE(ptr_table), g_pointer_natural_chk, 0, 2, 2, 3, GTK_FILL, GTK_FILL, 4, 2);
    g_pointer_lefth_chk = gtk_check_button_new_with_label(_("Canhoto (inverter botoes)"));
    gtk_table_attach(GTK_TABLE(ptr_table), g_pointer_lefth_chk, 0, 2, 3, 4, GTK_FILL, GTK_FILL, 4, 2);
    g_pointer_tap_chk = gtk_check_button_new_with_label(_("Tocar para clicar (touchpad)"));
    gtk_table_attach(GTK_TABLE(ptr_table), g_pointer_tap_chk, 0, 2, 4, 5, GTK_FILL, GTK_FILL, 4, 2);
    g_pointer_middle_chk = gtk_check_button_new_with_label(
        _("Emular clique do meio com clique direito e esquerdo simultaneos"));
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g_pointer_middle_chk), ic.middle_click_emulation);
    gtk_table_attach(GTK_TABLE(ptr_table), g_pointer_middle_chk, 0, 2, 5, 6, GTK_FILL, GTK_FILL, 4, 2);
    g_double_click_spin = gtk_spin_button_new_with_range(100, 2000, 10);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(g_double_click_spin),
                              ic.double_click_ms ? ic.double_click_ms : 400);
    gtk_widget_set_tooltip_text(g_double_click_spin,
        _("Tempo maximo entre dois cliques para contar como duplo clique, "
          "para todo o KiDesktop e aplicativos GTK."));
    labeled_row(ptr_table, 6, _("Tempo do duplo clique (ms):"), g_double_click_spin);
    gtk_box_pack_start(GTK_BOX(outer), frame_with(_("Ponteiro/touchpad"), ptr_table), FALSE, FALSE, 0);
    g_signal_connect(g_pointer_combo, "changed", G_CALLBACK(on_pointer_device_changed), NULL);
    kiconf_track_ignore(g_pointer_combo);
    if (ndev > 0) {
        gtk_combo_box_set_active(GTK_COMBO_BOX(g_pointer_combo), 0);
    } else {
        gtk_widget_set_sensitive(g_pointer_accel_spin, FALSE);
        gtk_widget_set_sensitive(g_pointer_natural_chk, FALSE);
        gtk_widget_set_sensitive(g_pointer_lefth_chk, FALSE);
        gtk_widget_set_sensitive(g_pointer_tap_chk, FALSE);
    }

    GtkWidget *kbd_table = gtk_table_new(3, 2, FALSE);
    g_kbd_repeat_chk = gtk_check_button_new_with_label(_("Repeticao automatica"));
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g_kbd_repeat_chk), g_kbd_baseline.repeat_enabled);
    gtk_table_attach(GTK_TABLE(kbd_table), g_kbd_repeat_chk, 0, 2, 0, 1, GTK_FILL, GTK_FILL, 4, 2);
    g_kbd_delay_spin = gtk_spin_button_new_with_range(100, 3000, 10);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(g_kbd_delay_spin), g_kbd_baseline.repeat_delay);
    labeled_row(kbd_table, 1, _("Atraso inicial (ms):"), g_kbd_delay_spin);
    g_kbd_rate_spin = gtk_spin_button_new_with_range(1, 100, 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(g_kbd_rate_spin), g_kbd_baseline.repeat_rate);
    labeled_row(kbd_table, 2, _("Taxa (rep/s):"), g_kbd_rate_spin);
    gtk_box_pack_start(GTK_BOX(outer), frame_with(_("Repeticao de tecla"), kbd_table), FALSE, FALSE, 0);

    GtkWidget *bell_table = gtk_table_new(3, 2, FALSE);
    g_bell_percent_spin = gtk_spin_button_new_with_range(0, 100, 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(g_bell_percent_spin), g_kbd_baseline.bell_percent);
    labeled_row(bell_table, 0, _("Volume (%):"), g_bell_percent_spin);
    g_bell_pitch_spin = gtk_spin_button_new_with_range(1, 5000, 10);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(g_bell_pitch_spin), g_kbd_baseline.bell_pitch);
    labeled_row(bell_table, 1, _("Tom (Hz):"), g_bell_pitch_spin);
    g_bell_dur_spin = gtk_spin_button_new_with_range(0, 5000, 10);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(g_bell_dur_spin), g_kbd_baseline.bell_duration);
    labeled_row(bell_table, 2, _("Duracao (ms):"), g_bell_dur_spin);
    gtk_box_pack_start(GTK_BOX(outer), frame_with(_("Campainha"), bell_table), FALSE, FALSE, 0);

    GtkWidget *special_box = gtk_vbox_new(FALSE, 2);
    g_toggle_mods_chk = gtk_check_button_new_with_label(
        _("Alternar a trava de modificador ao pressionar"));
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g_toggle_mods_chk), g_toggle_mods_baseline);
    gtk_widget_set_tooltip_text(g_toggle_mods_chk, "ToggleModifiersOnPress");
    gtk_box_pack_start(GTK_BOX(special_box), g_toggle_mods_chk, FALSE, FALSE, 0);
    g_kick_hotkeys_chk = gtk_check_button_new_with_label(
        _("Ativar atalhos de varias teclas ao soltar"));
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g_kick_hotkeys_chk), g_kick_hotkeys_baseline);
    gtk_widget_set_tooltip_text(g_kick_hotkeys_chk, "KickHotkeysOnRelease");
    gtk_box_pack_start(GTK_BOX(special_box), g_kick_hotkeys_chk, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(outer), frame_with(_("Opcoes especiais de teclado"), special_box), FALSE, FALSE, 0);

    GtkWidget *primsel_box = gtk_vbox_new(FALSE, 2);
    g_disable_primsel_chk = gtk_check_button_new_with_label(
        _("Desativar colar com o botao do meio"));
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g_disable_primsel_chk), g_disable_primsel_baseline);
    gtk_widget_set_tooltip_text(g_disable_primsel_chk, "DisablePrimarySelection");
    gtk_box_pack_start(GTK_BOX(primsel_box), g_disable_primsel_chk, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(outer), frame_with(_("Selecao primaria"), primsel_box), FALSE, FALSE, 0);

    GtkWidget *xkb_box = gtk_vbox_new(FALSE, 2);
    int xkb_managed = ic.xkb_layout[0] != '\0';
    if (!xkb_managed)
        xkb_current(&ic); /* prefill with the server's current layout */
    g_xkb_manage_chk = gtk_check_button_new_with_label(
        _("Gerenciar o layout de teclado (sobrescreve o do sistema)"));
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g_xkb_manage_chk), xkb_managed);
    gtk_widget_set_tooltip_text(g_xkb_manage_chk,
        _("Desmarcado: vale o layout com que o servidor X iniciou. "
          "Marcado: o kiconfd reaplica este layout no inicio de cada sessao."));
    gtk_box_pack_start(GTK_BOX(xkb_box), g_xkb_manage_chk, FALSE, FALSE, 0);
    GtkWidget *xkb_table = gtk_table_new(4, 2, FALSE);
    g_xkb_model_combo = gtk_combo_box_entry_new_text();
    xkb_lst_fill(g_xkb_model_combo, "model", NULL);
    xkb_combo_set(g_xkb_model_combo, ic.xkb_model);
    labeled_row(xkb_table, 0, _("Modelo:"), g_xkb_model_combo);
    g_xkb_layout_combo = gtk_combo_box_entry_new_text();
    xkb_lst_fill(g_xkb_layout_combo, "layout", NULL);
    xkb_combo_set(g_xkb_layout_combo, ic.xkb_layout);
    labeled_row(xkb_table, 1, _("Layout:"), g_xkb_layout_combo);
    g_xkb_variant_combo = gtk_combo_box_entry_new_text();
    {
        char first[64];
        snprintf(first, sizeof(first), "%.63s", ic.xkb_layout);
        char *comma = strchr(first, ',');
        if (comma)
            *comma = '\0';
        xkb_lst_fill(g_xkb_variant_combo, "variant", first);
    }
    xkb_combo_set(g_xkb_variant_combo, ic.xkb_variant);
    labeled_row(xkb_table, 2, _("Variante:"), g_xkb_variant_combo);
    g_xkb_options_entry = gtk_entry_new();
    gtk_entry_set_text(GTK_ENTRY(g_xkb_options_entry), ic.xkb_options);
    gtk_widget_set_tooltip_text(g_xkb_options_entry,
        _("Opcoes XKB separadas por virgula, ex.: grp:alt_shift_toggle,ctrl:nocaps"));
    labeled_row(xkb_table, 3, _("Opcoes:"), g_xkb_options_entry);
    gtk_box_pack_start(GTK_BOX(xkb_box), xkb_table, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(outer), frame_with(_("Layout de teclado"), xkb_box), FALSE, FALSE, 0);
    g_signal_connect(g_xkb_manage_chk, "toggled", G_CALLBACK(on_xkb_manage_toggled), NULL);
    g_signal_connect(gtk_bin_get_child(GTK_BIN(g_xkb_layout_combo)), "changed",
                     G_CALLBACK(on_xkb_layout_changed), g_xkb_layout_combo);
    on_xkb_manage_toggled(g_xkb_manage_chk, NULL);

    GtkWidget *session_box = gtk_vbox_new(FALSE, 2);
    g_numlock_start_chk = gtk_check_button_new_with_label(_("Ativar NumLock ao iniciar a sessao"));
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g_numlock_start_chk), ic.numlock_on_start);
    gtk_box_pack_start(GTK_BOX(session_box), g_numlock_start_chk, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(outer), frame_with(_("Inicio de sessao"), session_box), FALSE, FALSE, 0);

    GtkWidget *apply_btn = gtk_button_new_with_label(_("Aplicar"));
    g_signal_connect(apply_btn, "clicked", G_CALLBACK(apply_entrada_cb), NULL);
    GtkWidget *btnbox = gtk_hbox_new(FALSE, 0);
    gtk_box_pack_end(GTK_BOX(btnbox), apply_btn, FALSE, FALSE, 0);
    return scrolled_with_footer(outer, btnbox);
}
