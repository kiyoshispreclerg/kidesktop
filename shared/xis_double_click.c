#include "xis_double_click.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

static int g_ms = XIS_DOUBLE_CLICK_DEFAULT_MS;
static time_t g_checked = 0;
static time_t g_mtime = 0;

static void config_path(char *out, size_t outsz)
{
    const char *xdg = getenv("XDG_CONFIG_HOME");
    if (xdg && *xdg) {
        snprintf(out, outsz, "%s/kiconfd-input.conf", xdg);
        return;
    }
    const char *home = getenv("HOME");
    if (!home || !*home)
        home = "/tmp";
    snprintf(out, outsz, "%s/.config/kiconfd-input.conf", home);
}

int xis_double_click_ms(void)
{
    time_t now = time(NULL);
    if (g_checked && now - g_checked < 1)
        return g_ms;
    g_checked = now;

    char path[PATH_MAX];
    config_path(path, sizeof(path));
    struct stat sb;
    time_t mtime = stat(path, &sb) == 0 ? sb.st_mtime : 0;
    if (mtime == g_mtime)
        return g_ms;
    g_mtime = mtime;
    g_ms = XIS_DOUBLE_CLICK_DEFAULT_MS;
    if (!mtime)
        return g_ms;

    FILE *f = fopen(path, "r");
    if (!f)
        return g_ms;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        char *eq = strchr(line, '=');
        if (!eq)
            continue;
        *eq = '\0';
        /* trim key */
        char *key = line;
        while (*key == ' ' || *key == '\t')
            key++;
        char *end = key + strlen(key);
        while (end > key && (end[-1] == ' ' || end[-1] == '\t'))
            *--end = '\0';
        if (strcmp(key, "double_click_ms") != 0)
            continue;
        int v = atoi(eq + 1);
        if (v >= XIS_DOUBLE_CLICK_MIN_MS && v <= XIS_DOUBLE_CLICK_MAX_MS)
            g_ms = v;
        break;
    }
    fclose(f);
    return g_ms;
}
