/* SPDX-License-Identifier: GPL-3.0-or-later */
/* kv_config.c - $XDG_CONFIG_HOME/kiview.conf (fallback
 * ~/.config/kiview.conf), flat key=value like the rest of KiDesktop
 * (kifiles.conf, kiterm.conf, kipaint.conf). Read once at startup.
 * Unknown keys are ignored; a bad value for a known key warns on
 * stderr and keeps the default, so a hand-edited file never stops
 * the viewer from opening. Decimals go through g_ascii_strtod():
 * GTK resets LC_NUMERIC on startup and pt_BR would otherwise read
 * "2.5" as 2. */
#include <gdk/gdk.h>
#include <stdio.h>
#include <string.h>

#include "../shared/xis_safefile.h"
#include "kv.h"

void kv_config_defaults(KvConfig *c)
{
    memset(c, 0, sizeof(*c));
    c->slideshow_interval = 5.0;
    g_strlcpy(c->background, "#1e1e1e", sizeof(c->background));
    c->checkerboard = TRUE;
    c->show_zoom = TRUE;
    c->show_position = TRUE;
    c->wheel = KV_WHEEL_AUTO;
}

static char *config_path(void)
{
    const char *xdg = g_getenv("XDG_CONFIG_HOME");
    if (xdg && *xdg)
        return g_build_filename(xdg, "kiview.conf", NULL);
    return g_build_filename(g_get_home_dir(), ".config", "kiview.conf", NULL);
}

static void warn_bad(const char *path, const char *key, const char *value)
{
    g_printerr("kiview: %s: ignoring bad %s value \"%s\"\n", path, key, value);
}

/* 1/true/yes/on and 0/false/no/off; -1 for anything else. */
static int parse_bool(const char *v)
{
    if (!g_ascii_strcasecmp(v, "1") || !g_ascii_strcasecmp(v, "true") ||
        !g_ascii_strcasecmp(v, "yes") || !g_ascii_strcasecmp(v, "on"))
        return 1;
    if (!g_ascii_strcasecmp(v, "0") || !g_ascii_strcasecmp(v, "false") ||
        !g_ascii_strcasecmp(v, "no") || !g_ascii_strcasecmp(v, "off"))
        return 0;
    return -1;
}

static void set_bool(const char *path, const char *key, const char *v, gboolean *dst)
{
    int b = parse_bool(v);
    if (b < 0)
        warn_bad(path, key, v);
    else
        *dst = b != 0;
}

void kv_config_load(KvConfig *c)
{
    kv_config_defaults(c);
    char *path = config_path();
    FILE *f = xis_fopen_read(path, xis_check_usable);
    if (!f) {
        g_free(path);
        return;
    }
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        char *s = g_strstrip(line);
        if (!*s || *s == '#')
            continue;
        char *eq = strchr(s, '=');
        if (!eq)
            continue;
        *eq = 0;
        char *k = g_strstrip(s), *v = g_strstrip(eq + 1);
        if (!strcmp(k, "slideshow_interval")) {
            char *end = NULL;
            double secs = g_ascii_strtod(v, &end);
            if (end == v || *end || secs < 0.5 || secs > 3600.0)
                warn_bad(path, k, v);
            else
                c->slideshow_interval = secs;
        } else if (!strcmp(k, "background")) {
            GdkColor color;
            if (!gdk_color_parse(v, &color))
                warn_bad(path, k, v);
            else
                g_snprintf(c->background, sizeof(c->background), "#%02x%02x%02x",
                           color.red >> 8, color.green >> 8, color.blue >> 8);
        } else if (!strcmp(k, "checkerboard")) {
            set_bool(path, k, v, &c->checkerboard);
        } else if (!strcmp(k, "show_zoom")) {
            set_bool(path, k, v, &c->show_zoom);
        } else if (!strcmp(k, "show_position")) {
            set_bool(path, k, v, &c->show_position);
        } else if (!strcmp(k, "wheel")) {
            if (!g_ascii_strcasecmp(v, "auto"))
                c->wheel = KV_WHEEL_AUTO;
            else if (!g_ascii_strcasecmp(v, "navigate"))
                c->wheel = KV_WHEEL_NAVIGATE;
            else if (!g_ascii_strcasecmp(v, "scroll"))
                c->wheel = KV_WHEEL_SCROLL;
            else
                warn_bad(path, k, v);
        }
        /* unknown keys are ignored: a newer file still opens here */
    }
    fclose(f);
    g_free(path);
}
