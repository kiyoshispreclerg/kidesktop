/* xis_namespace_conf - see xis_namespace_conf.h. */
#include "xis_namespace_conf.h"
#include "xis_namespace.h"
#include "xis_safefile.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const struct {
    const char *name;
    uint32_t cap;
} cap_names[] = {
    { "mouse-motion", XIS_NS_CAP_MOUSE_MOTION },
    { "shape",        XIS_NS_CAP_SHAPE },
    { "transparency", XIS_NS_CAP_TRANSPARENCY },
    { "xinput",       XIS_NS_CAP_INPUT },
    { "xkeyboard",    XIS_NS_CAP_KEYBOARD },
    { "admin",        XIS_NS_CAP_ADMIN },
    { "superpower",   XIS_NS_CAP_ADMIN }, /* alias; never written back */
};

int xis_ns_capability_parse(const char *name, uint32_t *cap_out)
{
    for (size_t i = 0; i < sizeof(cap_names) / sizeof(cap_names[0]); i++) {
        if (!strcmp(name, cap_names[i].name)) {
            if (cap_out)
                *cap_out = cap_names[i].cap;
            return 0;
        }
    }
    return -1;
}

const char *xis_ns_capability_name(uint32_t cap)
{
    for (size_t i = 0; i < sizeof(cap_names) / sizeof(cap_names[0]); i++) {
        if (cap_names[i].cap == cap)
            return cap_names[i].name;
    }
    return NULL;
}

void xis_ns_conf_path(char *out, size_t outsz)
{
    const char *xdg = getenv("XDG_CONFIG_HOME");
    if (xdg && *xdg) {
        snprintf(out, outsz, "%s/namespace-types.conf", xdg);
        return;
    }
    const char *home = getenv("HOME");
    snprintf(out, outsz, "%s/.config/namespace-types.conf",
             home && *home ? home : "/tmp");
}

/* Offered when the file is missing or holds no usable type. Neither
 * carries admin: a container that can manage namespaces can walk
 * out of its own isolation, so that bit is only ever granted by an
 * explicit line in the file, never by a default. */
static const XisNsType default_types[] = {
    { "Restricted", 0 },
    { "Complete", XIS_NS_CAP_ALL & ~XIS_NS_CAP_ADMIN },
};

static char *trim(char *s)
{
    while (*s && isspace((unsigned char)*s))
        s++;
    char *end = s + strlen(s);
    while (end > s && isspace((unsigned char)end[-1]))
        *--end = '\0';
    return s;
}

/* Parses one "name = cap cap" line into `type`. Returns 1 when the
 * line defines a type, 0 for blank/comment/malformed lines. */
static int parse_line(char *line, XisNsType *type)
{
    char *hash = strchr(line, '#');
    if (hash)
        *hash = '\0';
    char *eq = strchr(line, '=');
    if (!eq)
        return 0;
    *eq = '\0';
    char *name = trim(line);
    if (!*name || strlen(name) >= sizeof(type->name))
        return 0;

    uint32_t caps = 0;
    char *save = NULL;
    for (char *tok = strtok_r(eq + 1, " \t\r\n,", &save); tok;
         tok = strtok_r(NULL, " \t\r\n,", &save)) {
        uint32_t cap;
        if (xis_ns_capability_parse(tok, &cap) != 0)
            return 0; /* unknown permission: skip the type whole */
        caps |= cap;
    }

    memcpy(type->name, name, strlen(name) + 1); /* length checked above */
    type->capabilities = caps;
    return 1;
}

int xis_ns_types_load(XisNsType *out, int max)
{
    if (!out || max <= 0)
        return 0;

    int n = 0;
    char path[4096];
    xis_ns_conf_path(path, sizeof(path));
    FILE *f = xis_fopen_read(path, xis_check_usable);
    if (f) {
        char line[512];
        while (n < max && fgets(line, sizeof(line), f)) {
            XisNsType type;
            if (!parse_line(line, &type))
                continue;
            int duplicate = 0;
            for (int i = 0; i < n; i++) {
                if (!strcmp(out[i].name, type.name))
                    duplicate = 1;
            }
            if (!duplicate)
                out[n++] = type;
        }
        fclose(f);
    }

    if (n == 0) {
        int defaults = (int)(sizeof(default_types) / sizeof(default_types[0]));
        if (defaults > max)
            defaults = max;
        memcpy(out, default_types, (size_t)defaults * sizeof(*out));
        n = defaults;
    }
    return n;
}

int xis_ns_types_save(const XisNsType *types, int n)
{
    if (n < 0 || (n > 0 && !types))
        return -1;

    /* Worst line: name + " = " + six capability names + spaces. */
    size_t cap = 256 + (size_t)n * 256;
    char *buf = malloc(cap);
    if (!buf)
        return -1;
    size_t len = 0;
    len += (size_t)snprintf(buf + len, cap - len,
                            "# Container types for \"open in container\" menus.\n"
                            "# One per line: Name = capability capability ...\n");
    for (int i = 0; i < n; i++) {
        len += (size_t)snprintf(buf + len, cap - len, "%s =", types[i].name);
        for (size_t c = 0; c < sizeof(cap_names) / sizeof(cap_names[0]); c++) {
            /* The superpower alias shares admin's bit; write it once,
             * under its canonical name. */
            if (cap_names[c].cap == XIS_NS_CAP_ADMIN &&
                strcmp(cap_names[c].name, "admin") != 0)
                continue;
            if (types[i].capabilities & cap_names[c].cap)
                len += (size_t)snprintf(buf + len, cap - len, " %s", cap_names[c].name);
        }
        len += (size_t)snprintf(buf + len, cap - len, "\n");
    }

    char path[4096];
    xis_ns_conf_path(path, sizeof(path));
    int rc = xis_write_file(path, buf, len, NULL);
    free(buf);
    return rc;
}
