/* xis_tray_conf - see xis_tray_conf.h. */
#include "xis_tray_conf.h"
#include "xis_safefile.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void xis_tray_conf_path(char *out, size_t outsz)
{
    const char *xdg = getenv("XDG_CONFIG_HOME");
    if (xdg && *xdg) {
        snprintf(out, outsz, "%s/xispanel-tray.conf", xdg);
        return;
    }
    const char *home = getenv("HOME");
    snprintf(out, outsz, "%s/.config/xispanel-tray.conf",
             home && *home ? home : "/tmp");
}

int xis_tray_conf_find(const XisTrayEntry *entries, int n, const char *key)
{
    if (!entries || !key)
        return -1;
    for (int i = 0; i < n; i++) {
        if (!strcmp(entries[i].key, key))
            return i;
    }
    return -1;
}

/* Parses one "<0|1> <key>" line into `entry`. Returns 1 when the
 * line defines an entry, 0 for blank/comment/malformed lines. The
 * key is the rest of the line, trimmed: Titles contain spaces, and
 * a '#' inside one is part of the key, so only a leading '#' (after
 * blanks) starts a comment. */
static int parse_line(char *line, XisTrayEntry *entry)
{
    char *p = line;
    while (*p && isspace((unsigned char)*p))
        p++;
    if (!*p || *p == '#')
        return 0;
    if ((*p != '0' && *p != '1') || !isspace((unsigned char)p[1]))
        return 0;
    entry->visible = (*p == '1');
    p += 2;
    while (*p && isspace((unsigned char)*p))
        p++;
    char *end = p + strlen(p);
    while (end > p && isspace((unsigned char)end[-1]))
        *--end = '\0';
    if (!*p || strlen(p) >= sizeof(entry->key))
        return 0;
    memcpy(entry->key, p, strlen(p) + 1); /* length checked above */
    return 1;
}

int xis_tray_conf_load(XisTrayEntry *out, int max)
{
    if (!out || max <= 0)
        return 0;

    int n = 0;
    char path[4096];
    xis_tray_conf_path(path, sizeof(path));
    FILE *f = xis_fopen_read(path, xis_check_usable);
    if (!f)
        return 0;
    char line[512];
    while (n < max && fgets(line, sizeof(line), f)) {
        XisTrayEntry entry;
        if (!parse_line(line, &entry))
            continue;
        if (xis_tray_conf_find(out, n, entry.key) < 0)
            out[n++] = entry;
    }
    fclose(f);
    return n;
}

int xis_tray_conf_save(const XisTrayEntry *entries, int n)
{
    if (n < 0 || (n > 0 && !entries))
        return -1;

    size_t cap = 256 + (size_t)n * (XIS_TRAY_KEY_MAX + 4);
    char *buf = malloc(cap);
    if (!buf)
        return -1;
    size_t len = 0;
    len += (size_t)snprintf(buf + len, cap - len,
                            "# Tray icon order and visibility (kiconf, Paineis tab).\n"
                            "# One per line, in display order: 1 = shown, 0 = hidden,\n"
                            "# then the icon's StatusNotifierItem Id (or Title).\n");
    for (int i = 0; i < n; i++) {
        len += (size_t)snprintf(buf + len, cap - len, "%d %s\n",
                                entries[i].visible ? 1 : 0, entries[i].key);
    }

    char path[4096];
    xis_tray_conf_path(path, sizeof(path));
    int rc = xis_write_file(path, buf, len, NULL);
    free(buf);
    return rc;
}
