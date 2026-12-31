/* xis_thumbs_conf.c - see xis_thumbs_conf.h. */
#define _POSIX_C_SOURCE 200809L
#include "xis_thumbs_conf.h"
#include "xis_safefile.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#define CONF_NAME "ki-thumbnails.conf"

char *xis_thumbs_conf_path(void)
{
    const char *xdg = getenv("XDG_CONFIG_HOME");
    const char *home = getenv("HOME");
    const char *base = NULL, *mid = "";
    if (xdg && *xdg)
        base = xdg;
    else if (home && *home) {
        base = home;
        mid = "/.config";
    }
    if (!base)
        return NULL;
    size_t len = strlen(base) + strlen(mid) + strlen(CONF_NAME) + 2;
    char *path = malloc(len);
    if (path)
        snprintf(path, len, "%s%s/%s", base, mid, CONF_NAME);
    return path;
}

void xis_thumbs_conf_defaults(XisThumbsConf *c)
{
    memset(c, 0, sizeof(*c));
    c->images = c->videos = c->documents = c->other = 1;
}

static void free_list(char **list)
{
    if (!list)
        return;
    for (int i = 0; list[i]; i++)
        free(list[i]);
    free(list);
}

void xis_thumbs_conf_free(XisThumbsConf *c)
{
    free_list(c->allow_mime);
    free_list(c->deny_mime);
    c->allow_mime = c->deny_mime = NULL;
}

static char *trim(char *s)
{
    while (*s && isspace((unsigned char)*s))
        s++;
    char *end = s + strlen(s);
    while (end > s && isspace((unsigned char)end[-1]))
        *--end = '\0';
    return s;
}

/* 1/0 for a recognised boolean, -1 for anything else. */
static int truth(const char *v)
{
    if (!strcmp(v, "1") || !strcasecmp(v, "true") || !strcasecmp(v, "yes") ||
        !strcasecmp(v, "on"))
        return 1;
    if (!strcmp(v, "0") || !strcasecmp(v, "false") || !strcasecmp(v, "no") ||
        !strcasecmp(v, "off"))
        return 0;
    return -1;
}

static void list_add(char ***list, const char *mime)
{
    int n = 0;
    if (*list)
        while ((*list)[n])
            n++;
    char **grown = realloc(*list, sizeof(char *) * (size_t)(n + 2));
    if (!grown)
        return;
    *list = grown;
    (*list)[n] = strdup(mime);
    (*list)[n + 1] = NULL;
}

/* "a/b, c/d e/f" -- commas and whitespace both separate. */
static void list_add_all(char ***list, char *value)
{
    char *save = NULL;
    for (char *tok = strtok_r(value, ", \t", &save); tok;
         tok = strtok_r(NULL, ", \t", &save))
        list_add(list, tok);
}

static void parse_line(XisThumbsConf *c, char *line)
{
    char *s = trim(line);
    if (!*s || *s == '#')
        return;
    char *eq = strchr(s, '=');
    if (!eq)
        return;
    *eq = '\0';
    char *key = trim(s);
    char *value = trim(eq + 1);
    int *slot = NULL;
    if (!strcmp(key, "images"))
        slot = &c->images;
    else if (!strcmp(key, "videos"))
        slot = &c->videos;
    else if (!strcmp(key, "documents"))
        slot = &c->documents;
    else if (!strcmp(key, "other"))
        slot = &c->other;
    else if (!strcmp(key, "allow_mime"))
        list_add_all(&c->allow_mime, value);
    else if (!strcmp(key, "deny_mime"))
        list_add_all(&c->deny_mime, value);
    if (slot) {
        int v = truth(value);
        if (v >= 0)
            *slot = v;
    }
}

void xis_thumbs_conf_load(XisThumbsConf *c, const char *path)
{
    xis_thumbs_conf_defaults(c);
    char *owned = NULL;
    if (!path)
        path = owned = xis_thumbs_conf_path();
    if (!path)
        return;
    char *text = xis_read_file_or_backup(path, xis_check_usable, NULL);
    free(owned);
    if (!text)
        return;
    char *save = NULL;
    for (char *line = strtok_r(text, "\n", &save); line;
         line = strtok_r(NULL, "\n", &save))
        parse_line(c, line);
    free(text);
}

/* Documents: what a document thumbnailer (evince and friends) is
 * installed for. Prefixes, so the office families are one entry each. */
static const char *const doc_prefixes[] = {
    "application/pdf",
    "application/epub+zip",
    "application/msword",
    "application/rtf",
    "application/vnd.ms-",
    "application/vnd.openxmlformats-officedocument.",
    "application/vnd.oasis.opendocument.",
    "application/x-abiword",
    "application/x-fictionbook+xml",
    "text/rtf",
    NULL
};

XisThumbCategory xis_thumbs_category(const char *ctype)
{
    if (!ctype)
        return XIS_THUMB_OTHER;
    if (!strncmp(ctype, "image/", 6))
        return XIS_THUMB_IMAGES;
    if (!strncmp(ctype, "video/", 6))
        return XIS_THUMB_VIDEOS;
    for (int i = 0; doc_prefixes[i]; i++)
        if (!strncmp(ctype, doc_prefixes[i], strlen(doc_prefixes[i])))
            return XIS_THUMB_DOCUMENTS;
    return XIS_THUMB_OTHER;
}

static int list_has(char *const *list, const char *ctype)
{
    if (!list)
        return 0;
    for (int i = 0; list[i]; i++)
        if (!strcasecmp(list[i], ctype))
            return 1;
    return 0;
}

int xis_thumbs_conf_category_on(const XisThumbsConf *c, const char *ctype)
{
    switch (xis_thumbs_category(ctype)) {
    case XIS_THUMB_IMAGES: return c->images;
    case XIS_THUMB_VIDEOS: return c->videos;
    case XIS_THUMB_DOCUMENTS: return c->documents;
    case XIS_THUMB_OTHER: return c->other;
    }
    return c->other;
}

int xis_thumbs_conf_mime_state(const XisThumbsConf *c, const char *ctype)
{
    if (!ctype || !*ctype)
        return -1;
    if (list_has(c->deny_mime, ctype))
        return 0;
    if (list_has(c->allow_mime, ctype))
        return 1;
    return -1;
}

int xis_thumbs_conf_allows(const XisThumbsConf *c, const char *ctype)
{
    if (!ctype || !*ctype)
        return 0;
    int state = xis_thumbs_conf_mime_state(c, ctype);
    if (state >= 0)
        return state;
    return xis_thumbs_conf_category_on(c, ctype);
}

static void list_remove(char ***list, const char *mime)
{
    if (!*list)
        return;
    int w = 0;
    for (int r = 0; (*list)[r]; r++) {
        if (!strcasecmp((*list)[r], mime))
            free((*list)[r]);
        else
            (*list)[w++] = (*list)[r];
    }
    (*list)[w] = NULL;
    if (!w) {
        free(*list);
        *list = NULL;
    }
}

void xis_thumbs_conf_set_mime(XisThumbsConf *c, const char *ctype, int state)
{
    if (!ctype || !*ctype)
        return;
    list_remove(&c->allow_mime, ctype);
    list_remove(&c->deny_mime, ctype);
    if (state == 1)
        list_add(&c->allow_mime, ctype);
    else if (state == 0)
        list_add(&c->deny_mime, ctype);
}

/* ---- saving, merged into whatever is already there ----------------------- */

static const char *const known_keys[] = {
    "images", "videos", "documents", "other", "allow_mime", "deny_mime", NULL
};

static int key_index(const char *line)
{
    while (*line && isspace((unsigned char)*line))
        line++;
    if (!*line || *line == '#')
        return -1;
    const char *eq = strchr(line, '=');
    if (!eq)
        return -1;
    size_t len = (size_t)(eq - line);
    while (len && isspace((unsigned char)line[len - 1]))
        len--;
    for (int i = 0; known_keys[i]; i++)
        if (strlen(known_keys[i]) == len && !strncmp(line, known_keys[i], len))
            return i;
    return -1;
}

static char *join_list(char *const *list)
{
    if (!list || !list[0])
        return NULL;
    size_t len = 0;
    for (int i = 0; list[i]; i++)
        len += strlen(list[i]) + 2;
    char *out = malloc(len + 1);
    if (!out)
        return NULL;
    out[0] = '\0';
    for (int i = 0; list[i]; i++) {
        if (i)
            strcat(out, ", ");
        strcat(out, list[i]);
    }
    return out;
}

int xis_thumbs_conf_save(const XisThumbsConf *c, const char *path)
{
    char *owned = NULL;
    if (!path)
        path = owned = xis_thumbs_conf_path();
    if (!path)
        return -1;

    char *allow = join_list(c->allow_mime);
    char *deny = join_list(c->deny_mime);
    const char *values[6];
    char num[4][2];
    const int switches[4] = {c->images, c->videos, c->documents, c->other};
    for (int i = 0; i < 4; i++) {
        num[i][0] = switches[i] ? '1' : '0';
        num[i][1] = '\0';
        values[i] = num[i];
    }
    values[4] = allow;   /* NULL: leave the key out entirely */
    values[5] = deny;

    char *old = xis_read_file_or_backup(path, xis_check_usable, NULL);
    /* Growable output, plain realloc bookkeeping. */
    size_t cap = (old ? strlen(old) : 0) + 1024, len = 0;
    char *out = malloc(cap);
    if (!out) {
        free(old);
        free(allow);
        free(deny);
        free(owned);
        return -1;
    }
    out[0] = '\0';
#define APPEND(s)                                                     \
    do {                                                              \
        size_t sl = strlen(s);                                       \
        if (len + sl + 1 > cap) {                                     \
            while (len + sl + 1 > cap)                                \
                cap *= 2;                                             \
            char *grown = realloc(out, cap);                          \
            if (!grown) {                                             \
                free(out); free(old); free(allow); free(deny);        \
                free(owned);                                          \
                return -1;                                            \
            }                                                         \
            out = grown;                                              \
        }                                                             \
        memcpy(out + len, s, sl + 1);                                 \
        len += sl;                                                    \
    } while (0)

    int written[6] = {0, 0, 0, 0, 0, 0};
    if (old) {
        char *save = NULL;
        for (char *line = strtok_r(old, "\n", &save); line;
             line = strtok_r(NULL, "\n", &save)) {
            int k = key_index(line);
            if (k >= 0) {
                if (written[k] || !values[k])
                    continue;   /* duplicate, or a list that is now empty */
                written[k] = 1;
                APPEND(known_keys[k]);
                APPEND("=");
                APPEND(values[k]);
                APPEND("\n");
            } else {
                APPEND(line);
                APPEND("\n");
            }
        }
    } else {
        APPEND("# KiDesktop thumbnails by file type (kiconf's Miniaturas tab;\n"
               "# read by kifiles, and by xisdesk when it shows thumbnails).\n"
               "# 1 shows thumbnails, 0 keeps the theme icon. The cache is\n"
               "# not touched either way. allow_mime/deny_mime take a\n"
               "# comma-separated list of MIME types and win over the\n"
               "# category switches (deny first).\n");
    }
    for (int k = 0; known_keys[k]; k++) {
        if (written[k] || !values[k])
            continue;
        APPEND(known_keys[k]);
        APPEND("=");
        APPEND(values[k]);
        APPEND("\n");
    }
#undef APPEND

    /* The config directory may not exist yet on a fresh account. */
    char *dir = strdup(path);
    char *slash = dir ? strrchr(dir, '/') : NULL;
    if (slash && slash != dir) {
        *slash = '\0';
        /* mkdir -p, one level at a time, ignoring what already exists. */
        for (char *p = dir + 1; *p; p++) {
            if (*p == '/') {
                *p = '\0';
                mkdir(dir, 0700);
                *p = '/';
            }
        }
        mkdir(dir, 0700);
    }
    free(dir);

    int rc = xis_write_file(path, out, len, xis_check_conf_clean);
    free(out);
    free(old);
    free(allow);
    free(deny);
    free(owned);
    return rc;
}
