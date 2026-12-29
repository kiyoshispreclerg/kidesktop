/* SPDX-License-Identifier: GPL-3.0-or-later */
/* kv_config.c - $XDG_CONFIG_HOME/kiview.conf (fallback
 * ~/.config/kiview.conf), flat key=value like the rest of KiDesktop
 * (kifiles.conf, kiterm.conf, kipaint.conf). Read at startup and again
 * when the preferences dialog opens; the dialog saves it back itself
 * (no kiconf page). Unknown keys are ignored on read and preserved on
 * save; a bad value for a known key warns on stderr and keeps the
 * value already in hand, so a hand-edited file never stops the viewer
 * from opening. Decimals go through g_ascii_strtod()/g_ascii_dtostr():
 * GTK resets LC_NUMERIC on startup and pt_BR would otherwise read
 * "2.5" as 2. */
#include <errno.h>
#include <gdk/gdk.h>
#include <stdio.h>
#include <stdlib.h>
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

/* The file's keys over whatever *c already holds. */
static void config_parse(KvConfig *c, const char *path)
{
    FILE *f = xis_fopen_read(path, xis_check_usable);
    if (!f)
        return;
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
}

void kv_config_load(KvConfig *c)
{
    kv_config_defaults(c);
    char *path = config_path();
    config_parse(c, path);
    g_free(path);
}

void kv_config_reload(KvConfig *c)
{
    char *path = config_path();
    config_parse(c, path);
    g_free(path);
}

/* ---- saving: merge into the file that is there ---- */

static const char *const wheel_names[] = { "auto", "navigate", "scroll" };

/* The known keys, in the order missing ones are appended, each with
 * its value formatted as the file spells it. */
static int config_entries(const KvConfig *c, const char *keys[6], char *vals[6])
{
    char num[G_ASCII_DTOSTR_BUF_SIZE];
    keys[0] = "slideshow_interval";
    vals[0] = g_strdup(g_ascii_dtostr(num, sizeof(num), c->slideshow_interval));
    keys[1] = "background";
    vals[1] = g_strdup(c->background);
    keys[2] = "checkerboard";
    vals[2] = g_strdup(c->checkerboard ? "1" : "0");
    keys[3] = "show_zoom";
    vals[3] = g_strdup(c->show_zoom ? "1" : "0");
    keys[4] = "show_position";
    vals[4] = g_strdup(c->show_position ? "1" : "0");
    keys[5] = "wheel";
    vals[5] = g_strdup(wheel_names[CLAMP(c->wheel, KV_WHEEL_AUTO, KV_WHEEL_SCROLL)]);
    return 6;
}

/* Which known key a line sets, or -1: comments, blanks, unknown keys
 * and lines without '=' set nothing and survive a save verbatim. */
static int line_key(const char *line, const char *keys[6], int n)
{
    char *copy = g_strdup(line);
    char *s = g_strstrip(copy);
    int found = -1;
    if (*s && *s != '#') {
        char *eq = strchr(s, '=');
        if (eq) {
            *eq = 0;
            char *k = g_strstrip(s);
            for (int i = 0; i < n && found < 0; i++)
                if (!strcmp(k, keys[i]))
                    found = i;
        }
    }
    g_free(copy);
    return found;
}

gboolean kv_config_save(const KvConfig *c, char **error)
{
    char *path = config_path();
    char *dir = g_path_get_dirname(path);
    if (g_mkdir_with_parents(dir, 0755) < 0 && errno != EEXIST) {
        *error = g_strdup_printf("%s: %s", dir, g_strerror(errno));
        g_free(dir);
        g_free(path);
        return FALSE;
    }
    g_free(dir);

    size_t old_len = 0;
    errno = 0;
    char *old = xis_read_file_or_backup(path, xis_check_usable, &old_len);
    if (!old && errno != ENOENT) {
        /* merging blind would throw away whatever is in there */
        *error = g_strdup_printf("%s: %s", path, g_strerror(errno));
        g_free(path);
        return FALSE;
    }
    if (old && old_len > 0 && !xis_check_usable(old, old_len)) {
        *error = g_strdup_printf("%s: %s", path, "not a usable text file");
        free(old);
        g_free(path);
        return FALSE;
    }

    const char *keys[6];
    char *vals[6];
    int n = config_entries(c, keys, vals);
    gboolean written[6] = { FALSE, FALSE, FALSE, FALSE, FALSE, FALSE };
    GString *out = g_string_new(NULL);
    if (!old || old_len == 0)
        g_string_append(out, "# kiview settings (written by the preferences dialog; "
                             "hand edits,\n# comments and unknown keys are kept on the "
                             "next save)\n");
    if (old && old_len > 0) {
        char **lines = g_strsplit(old, "\n", -1);
        for (int i = 0; lines[i]; i++) {
            /* the split leaves one empty tail after a final newline */
            if (!lines[i + 1] && !*lines[i])
                break;
            int k = line_key(lines[i], keys, n);
            if (k >= 0 && written[k])
                continue; /* a duplicate of a known key: the first, rewritten, rules */
            if (k >= 0) {
                g_string_append_printf(out, "%s=%s\n", keys[k], vals[k]);
                written[k] = TRUE;
            } else {
                g_string_append(out, lines[i]);
                g_string_append_c(out, '\n');
            }
        }
        g_strfreev(lines);
    }
    for (int i = 0; i < n; i++)
        if (!written[i])
            g_string_append_printf(out, "%s=%s\n", keys[i], vals[i]);
    for (int i = 0; i < n; i++)
        g_free(vals[i]);
    free(old);

    gboolean ok = xis_write_file(path, out->str, out->len, xis_check_conf_clean) == 0;
    if (!ok)
        *error = g_strdup_printf("%s: %s", path, g_strerror(errno));
    g_string_free(out, TRUE);
    g_free(path);
    return ok;
}
