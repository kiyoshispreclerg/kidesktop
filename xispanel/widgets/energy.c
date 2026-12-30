/*
 * energy widget - single icon opening xisserve's --energy page (battery/
 * AC status, other UPower devices' batteries, brightness, night light --
 * see xisserve/PROTOCOL.md's `--energy` entry).
 *
 * The icon itself reads straight from /sys/class/power_supply -- cheap
 * enough for a once-a-second tick with no subprocess, same "read sysfs
 * directly" call monitor.c already makes for CPU/GPU stats, rather than
 * shelling out to `upower` the way xisserve's own --energy page does
 * (that page needs upower's richer per-device parsing for peripherals;
 * this widget only ever needs one number and one status word for the
 * system's main battery).
 *
 * On a system with no battery at all (a desktop, most VMs) there's
 * nothing meaningful to show as "charge level", so the icon falls back
 * to a brightness glyph instead -- the page behind the click still has
 * something useful on a battery-less machine (brightness slider, night
 * light), the icon just can't represent "charge" for something that
 * doesn't have one.
 *
 * Also fires a low-battery toast (toast_show_osd(), in-process -- no
 * socket needed, this widget already lives inside xispanel itself)
 * whenever the charge crosses 20/10/5% while discharging, each threshold
 * at most once per discharge cycle (see g_low_notified/on_tick()'s low-
 * battery block). This reuses the same sysfs read the icon already does
 * on every tick, so it costs nothing extra to poll for -- the interval=
 * config key controls both.
 */
#include "../xispanel.h"

#include <X11/Xlib.h>

#include <dirent.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum {
    ENERGY_UNKNOWN,
    ENERGY_DISCHARGING,
    ENERGY_CHARGING,
    ENERGY_FULL,
} EnergyState;

#define ENERGY_DEFAULT_INTERVAL_MS 10000
#define ENERGY_MIN_INTERVAL_MS 1000

typedef struct {
    char cmd[192]; /* xisserve binary opened on left click */
    int interval_ms;

    int have_battery;
    int pct;
    EnergyState state;

    /* 100 = nothing warned about yet this discharge cycle, else the
     * lowest threshold (20/10/5) already notified for -- see the
     * low-battery block in energy_on_tick(). Reset to 100 the moment the
     * battery stops discharging (charging, full, or gone), so unplugging
     * again re-arms every threshold rather than staying silent forever
     * after the first warning. */
    int low_notified_threshold;

    /* Peripheral batteries (scope=Device: wireless mouse/keyboard
     * behind a receiver), tracked for the same low-battery toast.
     * Keyed by sysfs entry name; label is model_name when the driver
     * publishes one. Bluetooth devices don't appear in
     * /sys/class/power_supply -- those would need UPower, left for
     * later. */
#define ENERGY_MAX_DEVICES 8
    struct {
        char key[64];
        char label[64];
        int low_notified_threshold;
        int present;
        int pct_now;
        EnergyState state_now;
    } devices[ENERGY_MAX_DEVICES];
    int n_devices;
} EnergyPriv;

static size_t read_file(const char *path, char *buf, size_t bufsz)
{
    FILE *f = fopen(path, "r");
    if (!f) {
        return 0;
    }
    size_t n = fread(buf, 1, bufsz - 1, f);
    fclose(f);
    buf[n] = 0;
    return n;
}

static void rstrip(char *s)
{
    size_t l = strlen(s);
    while (l > 0 && (s[l - 1] == '\n' || s[l - 1] == '\r' || s[l - 1] == ' ')) {
        s[--l] = 0;
    }
}

/* First entry under /sys/class/power_supply whose `type` is "Battery" and
 * whose `scope` isn't "Device" -- the ordinary case is exactly one
 * (BAT0). The scope check matters on any machine with a wireless mouse/
 * keyboard behind a Logitech Unifying-style receiver: the kernel's hidpp
 * driver publishes those as power_supply devices of type "Battery" too
 * (verified live: a receiver with nothing else attached shows up as
 * "hidpp_battery_0"/"_1", `scope` = "Device"), and without this check
 * this widget would show a mouse's charge level as if it were the
 * laptop's -- or claim a battery-less desktop has one. A real system
 * battery either has no `scope` file at all or reports "System"; only
 * device-scoped entries need excluding. A machine with more than one
 * real battery would need summing to be fully correct; not worth it for
 * a panel icon when xisserve's --energy page (upower's own DisplayDevice
 * aggregate, which already makes the same distinction) is one click away
 * for the real breakdown. */
static EnergyState read_state(const char *dir)
{
    char path[320], buf[64];
    snprintf(path, sizeof(path), "/sys/class/power_supply/%s/status", dir);
    if (read_file(path, buf, sizeof(buf))) {
        rstrip(buf);
        if (!strcmp(buf, "Charging")) {
            return ENERGY_CHARGING;
        }
        if (!strcmp(buf, "Discharging")) {
            return ENERGY_DISCHARGING;
        }
        if (!strcmp(buf, "Full")) {
            return ENERGY_FULL;
        }
    }
    return ENERGY_UNKNOWN;
}

/* One pass over /sys/class/power_supply per tick: the system battery
 * for the icon (first Battery whose scope isn't "Device", as before)
 * plus every device-scoped battery for low-battery toasts. Same
 * readdir the icon already paid for -- no extra polling. */
static void scan_power_supplies(EnergyPriv *ep)
{
    ep->have_battery = 0;
    for (int i = 0; i < ep->n_devices; i++) {
        ep->devices[i].present = 0;
        ep->devices[i].pct_now = -1; /* no reading this tick */
    }
    DIR *d = opendir("/sys/class/power_supply");
    if (!d) {
        ep->n_devices = 0;
        return;
    }
    struct dirent *de;
    while ((de = readdir(d))) {
        if (de->d_name[0] == '.') {
            continue;
        }
        char path[320], buf[64];
        snprintf(path, sizeof(path), "/sys/class/power_supply/%s/type", de->d_name);
        if (!read_file(path, buf, sizeof(buf))) {
            continue;
        }
        rstrip(buf);
        if (strcmp(buf, "Battery") != 0) {
            continue;
        }
        int is_device = 0;
        snprintf(path, sizeof(path), "/sys/class/power_supply/%s/scope", de->d_name);
        if (read_file(path, buf, sizeof(buf))) {
            rstrip(buf);
            is_device = !strcmp(buf, "Device");
        }
        snprintf(path, sizeof(path), "/sys/class/power_supply/%s/capacity", de->d_name);
        int have_pct = read_file(path, buf, sizeof(buf)) != 0;
        int pct = have_pct ? atoi(buf) : -1;
        EnergyState state = read_state(de->d_name);
        if (!is_device) {
            if (!have_pct) {
                continue;
            }
            if (!ep->have_battery) {
                ep->have_battery = 1;
                ep->pct = pct;
                ep->state = state;
            }
            continue;
        }
        int slot = -1;
        for (int i = 0; i < ep->n_devices; i++) {
            if (!strcmp(ep->devices[i].key, de->d_name)) {
                slot = i;
                break;
            }
        }
        if (slot < 0) {
            if (ep->n_devices >= ENERGY_MAX_DEVICES) {
                continue;
            }
            slot = ep->n_devices++;
            snprintf(ep->devices[slot].key, sizeof(ep->devices[slot].key), "%.63s", de->d_name);
            ep->devices[slot].low_notified_threshold = 100;
            snprintf(path, sizeof(path), "/sys/class/power_supply/%s/model_name", de->d_name);
            if (read_file(path, buf, sizeof(buf)) && buf[0]) {
                rstrip(buf);
                snprintf(ep->devices[slot].label, sizeof(ep->devices[slot].label), "%s", buf);
            } else {
                snprintf(ep->devices[slot].label, sizeof(ep->devices[slot].label), "%.63s", de->d_name);
            }
        }
        ep->devices[slot].present = 1;
        /* Asleep peripheral (no capacity this tick): keep its
         * tracking and thresholds, just no reading to judge. */
        ep->devices[slot].pct_now = pct;
        ep->devices[slot].state_now = state;
    }
    closedir(d);
    /* Prune devices that vanished (receiver unplugged). */
    for (int i = ep->n_devices - 1; i >= 0; i--) {
        if (!ep->devices[i].present) {
            ep->devices[i] = ep->devices[--ep->n_devices];
        }
    }
}

static int energy_init(PanelWidget *w)
{
    EnergyPriv *ep = w->priv;
    if (!kv_get(w->config_kv, "cmd", ep->cmd, sizeof(ep->cmd)) || !ep->cmd[0]) {
        snprintf(ep->cmd, sizeof(ep->cmd), "xisserve");
    }
    ep->interval_ms = kv_get_int(w->config_kv, "interval", ENERGY_DEFAULT_INTERVAL_MS);
    if (ep->interval_ms < ENERGY_MIN_INTERVAL_MS) {
        ep->interval_ms = ENERGY_MIN_INTERVAL_MS;
    }
    ep->low_notified_threshold = 100;
    w->next_tick_ms = now_ms();
    return 0;
}

/* 100 = "cleared", else the lowest of these already warned about -- see
 * EnergyPriv's own doc comment. Ordered lowest-to-highest deliberately:
 * energy_on_tick()'s loop below stops at the first (threshold, pct)
 * pair that qualifies, and checking the most urgent threshold first is
 * what makes that the *deepest* one crossed since the last notification
 * rather than the shallowest. Matters most right after a reset (plugged
 * in, then unplugged again already at 8%, say) -- highest-to-lowest
 * would fire the now-redundant 20% notice; this fires 10% instead, the
 * one that's actually still true. A slow gradual drain (30 -> 25 -> 20
 * -> ... -> 4) still notifies 20, then 10, then 5 in that order either
 * way, since each is only ever satisfied on its own tick. */
static const int ENERGY_LOW_THRESHOLDS[] = {5, 10, 20};
#define N_ENERGY_LOW_THRESHOLDS ((int)(sizeof(ENERGY_LOW_THRESHOLDS) / sizeof(ENERGY_LOW_THRESHOLDS[0])))

static void notify_low_battery(PanelWidget *w, int pct, int threshold, const char *label)
{
    Panel *p = w->panel;
    const char *icon_name = threshold <= 5 ? "battery-empty" : threshold <= 10 ? "battery-caution" : "battery-low";
    ToastUrgency urgency = threshold <= 10 ? TOAST_URGENCY_CRITICAL : TOAST_URGENCY_NORMAL;
    cairo_surface_t *icon = panel_theme_icon(p, icon_name, 40);
    char summary[128];
    if (label) {
        snprintf(summary, sizeof(summary), _("Bateria fraca: %s, %d%%"), label, pct);
    } else {
        snprintf(summary, sizeof(summary), _("Bateria fraca: %d%%"), pct);
    }
    /* Longer than an ordinary OSD's default (toast.c's TOAST_OSD_DEFAULT_MS)
     * -- this matters more than confirming a scroll/hotkey just landed. */
    toast_show_osd(icon, summary, NULL, pct, urgency, 6000, "battery-low");
}

static int energy_on_tick(PanelWidget *w, uint64_t now)
{
    EnergyPriv *ep = w->priv;
    w->next_tick_ms = now + ep->interval_ms;
    int o_have = ep->have_battery, o_pct = ep->pct;
    EnergyState o_state = ep->state;
    scan_power_supplies(ep);

    if (!ep->have_battery || ep->state != ENERGY_DISCHARGING) {
        ep->low_notified_threshold = 100;
    } else {
        for (int i = 0; i < N_ENERGY_LOW_THRESHOLDS; i++) {
            int threshold = ENERGY_LOW_THRESHOLDS[i];
            if (ep->pct <= threshold && ep->low_notified_threshold > threshold) {
                notify_low_battery(w, ep->pct, threshold, NULL);
                ep->low_notified_threshold = threshold;
                break;
            }
        }
    }
    for (int d = 0; d < ep->n_devices; d++) {
        if (ep->devices[d].pct_now < 0) {
            continue;
        }
        if (ep->devices[d].state_now != ENERGY_DISCHARGING) {
            ep->devices[d].low_notified_threshold = 100;
            continue;
        }
        for (int i = 0; i < N_ENERGY_LOW_THRESHOLDS; i++) {
            int threshold = ENERGY_LOW_THRESHOLDS[i];
            if (ep->devices[d].pct_now <= threshold &&
                ep->devices[d].low_notified_threshold > threshold) {
                notify_low_battery(w, ep->devices[d].pct_now, threshold, ep->devices[d].label);
                ep->devices[d].low_notified_threshold = threshold;
                break;
            }
        }
    }

    return o_have != ep->have_battery || o_pct != ep->pct || o_state != ep->state;
}

static void energy_measure(PanelWidget *w, int cross_axis, int *out_len, int *out_min_len)
{
    (void)w;
    *out_len = cross_axis;
    *out_min_len = cross_axis;
}

/* Battery outline + a fill proportional to `pct`, or a plain sun glyph
 * when there's no battery at all -- same drawing weight/style as
 * volume.c's draw_speaker() (plain cairo strokes, no icon theme
 * dependency). A small lightning bolt overlays the battery while
 * charging. */
static void draw_battery(cairo_t *cr, double cx, double cy, double size, int pct, int charging, double fg_r,
                          double fg_g, double fg_b)
{
    cairo_save(cr);
    cairo_set_source_rgba(cr, fg_r, fg_g, fg_b, 0.9);
    cairo_set_line_width(cr, 1.4);

    double bw = size * 0.6, bh = size * 0.85;
    double bx = cx - bw / 2, by = cy - bh / 2;
    double capw = bw * 0.3, caph = bh * 0.12;

    cairo_rectangle(cr, cx - capw / 2, by - caph, capw, caph);
    cairo_fill(cr);

    cairo_rectangle(cr, bx, by, bw, bh);
    cairo_stroke(cr);

    if (pct < 0) {
        pct = 0;
    }
    if (pct > 100) {
        pct = 100;
    }
    double inset = 1.6;
    double fillh = (bh - inset * 2) * (pct / 100.0);
    cairo_rectangle(cr, bx + inset, by + bh - inset - fillh, bw - inset * 2, fillh);
    cairo_fill(cr);

    if (charging) {
        cairo_set_source_rgba(cr, fg_r, fg_g, fg_b, 1.0);
        cairo_move_to(cr, cx + bw * 0.08, by + bh * 0.15);
        cairo_line_to(cr, cx - bw * 0.18, by + bh * 0.55);
        cairo_line_to(cr, cx, by + bh * 0.55);
        cairo_line_to(cr, cx - bw * 0.08, by + bh * 0.9);
        cairo_line_to(cr, cx + bw * 0.22, by + bh * 0.42);
        cairo_line_to(cr, cx, by + bh * 0.42);
        cairo_close_path(cr);
        cairo_fill(cr);
    }
    cairo_restore(cr);
}

static void draw_sun(cairo_t *cr, double cx, double cy, double size, double fg_r, double fg_g, double fg_b)
{
    cairo_save(cr);
    cairo_set_source_rgba(cr, fg_r, fg_g, fg_b, 0.9);
    cairo_set_line_width(cr, 1.4);
    double r = size * 0.22;
    cairo_arc(cr, cx, cy, r, 0, 2 * M_PI);
    cairo_fill(cr);
    for (int i = 0; i < 8; i++) {
        double a = i * (M_PI / 4.0);
        double x0 = cx + cos(a) * r * 1.5, y0 = cy + sin(a) * r * 1.5;
        double x1 = cx + cos(a) * size * 0.45, y1 = cy + sin(a) * size * 0.45;
        cairo_move_to(cr, x0, y0);
        cairo_line_to(cr, x1, y1);
        cairo_stroke(cr);
    }
    cairo_restore(cr);
}

static void energy_paint(PanelWidget *w, cairo_t *cr)
{
    EnergyPriv *ep = w->priv;
    Panel *p = w->panel;
    int ox, oy, owidth, oheight;
    widget_get_rect(w, &ox, &oy, &owidth, &oheight);
    (void)owidth;
    (void)oheight;
    widget_paint_hover_bg(w, cr);

    double cx = ox + w->thickness / 2.0;
    double cy = oy + w->thickness / 2.0;
    int icon_px = w->thickness > 6 ? w->thickness - 6 : 16;

    if (!ep->have_battery) {
        cairo_surface_t *themed = panel_theme_icon(p, "brightness", icon_px);
        if (themed) {
            xis_icon_draw_scaled(cr, themed, ox + (w->thickness - icon_px) / 2, oy + (w->thickness - icon_px) / 2,
                              icon_px);
            return;
        }
        draw_sun(cr, cx, cy, w->thickness * 0.8, p->fg_r, p->fg_g, p->fg_b);
        return;
    }

    int charging = ep->state == ENERGY_CHARGING;
    /* freedesktop's own bucketing (battery-full/good/low/caution/empty),
     * same breakpoints a theme's own icon set expects a widget to pick
     * from -- a theme with only some of these names still degrades
     * gracefully since each lookup falls back to the vector battery on
     * its own. */
    const char *level = ep->pct >= 90 || ep->state == ENERGY_FULL ? "full"
                        : ep->pct >= 40                            ? "good"
                        : ep->pct >= 20                            ? "low"
                        : ep->pct >= 10                             ? "caution"
                                                                     : "empty";
    char icon_name[40];
    snprintf(icon_name, sizeof(icon_name), "battery-%s%s", level, charging ? "-charging" : "");
    cairo_surface_t *themed = panel_theme_icon(p, icon_name, icon_px);
    if (themed) {
        xis_icon_draw_scaled(cr, themed, ox + (w->thickness - icon_px) / 2, oy + (w->thickness - icon_px) / 2, icon_px);
        return;
    }
    draw_battery(cr, cx, cy, w->thickness * 0.8, ep->pct, charging, p->fg_r, p->fg_g, p->fg_b);
}

static const char *energy_state_label(EnergyState s)
{
    switch (s) {
    case ENERGY_CHARGING: return _("carregando");
    case ENERGY_DISCHARGING: return _("descarregando");
    case ENERGY_FULL: return _("completa");
    default: return "";
    }
}

static int energy_get_tooltip(PanelWidget *w, int local_x, char *buf, size_t bufsz, int *anchor_x, int *anchor_w,
                               int *out_closable, void **out_ctx)
{
    (void)local_x;
    (void)out_closable;
    (void)out_ctx;
    EnergyPriv *ep = w->priv;
    if (ep->have_battery) {
        const char *st = energy_state_label(ep->state);
        if (st[0]) {
            snprintf(buf, bufsz, _("Bateria: %d%% (%s)"), ep->pct, st);
        } else {
            snprintf(buf, bufsz, _("Bateria: %d%%"), ep->pct);
        }
    } else {
        snprintf(buf, bufsz, _("Brilho e luz noturna"));
    }
    *anchor_x = 0;
    *anchor_w = w->len;
    return 1;
}

static int energy_on_button(PanelWidget *w, int button, int local_x, int local_y, int root_x, int root_y)
{
    (void)local_x;
    (void)local_y;
    (void)root_x;
    (void)root_y;
    EnergyPriv *ep = w->priv;
    if (button != Button1) {
        return 0;
    }
    xisserve_spawn_for_widget(w, ep->cmd, "--energy");
    return 1;
}

/* Low battery, by the same first threshold the low-battery toast fires
 * at -- and only while actually discharging, so a low but charging
 * battery doesn't count. Peripherals count too: a dying mouse is as
 * much a reason to surface the widget (inline=urgent) as the laptop. */
static int energy_is_urgent(PanelWidget *w)
{
    EnergyPriv *ep = w->priv;
    int first = ENERGY_LOW_THRESHOLDS[N_ENERGY_LOW_THRESHOLDS - 1];
    if (ep->have_battery && ep->state == ENERGY_DISCHARGING && ep->pct <= first) {
        return 1;
    }
    for (int i = 0; i < ep->n_devices; i++) {
        if (ep->devices[i].pct_now >= 0 && ep->devices[i].state_now == ENERGY_DISCHARGING &&
            ep->devices[i].pct_now <= first) {
            return 1;
        }
    }
    return 0;
}

const PanelWidgetOps energy_ops = {
    .type_name = "energy",
    .handles_rotation = 1,
    .embeddable = 1,
    .priv_size = sizeof(EnergyPriv),
    .init = energy_init,
    .measure = energy_measure,
    .paint = energy_paint,
    .on_button = energy_on_button,
    .on_tick = energy_on_tick,
    .get_tooltip = energy_get_tooltip,
    .is_urgent = energy_is_urgent,
};
