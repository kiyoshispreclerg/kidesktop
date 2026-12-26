/* kiconf - pure parse/merge helpers for xisdesk.conf, used by the
 * desktop-icons frame (tabs/xisdesk.c). No GTK in here on purpose:
 * this is the part that can eat a hand-edited config, so it is kept
 * compilable on its own and unit-tested with a plain C harness.
 *
 * xisdesk.conf is key=value lines, '#' comments, and per-output
 * sections "[output:<id>]". The merge rule is the windows tab's
 * (tabs/windows.c) taken one step further: an edit names a section
 * (NULL = the global keys before any header) and a key; only lines
 * an edit actually claims are replaced or dropped. Everything else
 * -- comments, blank lines, unknown keys, sections of monitors that
 * are not plugged in, foreign [sections] -- is carried over
 * verbatim, in place. An edit with write=0 claims nothing, which is
 * how the frame leaves keys the user did not touch exactly as they
 * were (absent stays absent: no defaults frozen into the file).
 *
 * Values are single-line and carry no '#': xisdesk's own parser
 * treats '#' as comment start anywhere on the line, so a value
 * containing one could not round-trip anyway. */
#ifndef KICONF_XISDESK_CONF_H
#define KICONF_XISDESK_CONF_H

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const char *section; /* output id, or NULL for the global keys */
    const char *key;
    const char *value;   /* NULL = remove the key */
    int write;           /* 0 = leave this key exactly as it is */
} XdConfEdit;

/* ---- small dynamic string ------------------------------------------- */

typedef struct {
    char *buf;
    size_t len, cap;
} XdStr;

static int xd_str_addn(XdStr *s, const char *p, size_t n)
{
    if (s->len + n + 1 > s->cap) {
        size_t cap = s->cap ? s->cap : 256;
        while (s->len + n + 1 > cap)
            cap *= 2;
        char *nb = realloc(s->buf, cap);
        if (!nb)
            return 0;
        s->buf = nb;
        s->cap = cap;
    }
    memcpy(s->buf + s->len, p, n);
    s->len += n;
    s->buf[s->len] = '\0';
    return 1;
}

static int xd_str_add(XdStr *s, const char *p)
{
    return xd_str_addn(s, p, strlen(p));
}

/* ---- line classification -------------------------------------------- */

/* Trims spaces/tabs/CR/LF off both ends of a span, in place by
 * adjusting the span. */
static void xd_span_trim(const char **p, size_t *n)
{
    while (*n && (**p == ' ' || **p == '\t' || **p == '\r' || **p == '\n')) {
        (*p)++;
        (*n)--;
    }
    while (*n && ((*p)[*n - 1] == ' ' || (*p)[*n - 1] == '\t' ||
                  (*p)[*n - 1] == '\r' || (*p)[*n - 1] == '\n'))
        (*n)--;
}

static int xd_span_eq(const char *p, size_t n, const char *word)
{
    return strlen(word) == n && memcmp(p, word, n) == 0;
}

/* What one line is. For XD_LINE_SECTION, id/id_len is the output id
 * (id NULL = a foreign section xisdesk does not read: its lines are
 * never claimed). For XD_LINE_KEY, key/key_len and val/val_len. */
enum { XD_LINE_OTHER, XD_LINE_SECTION, XD_LINE_KEY };
typedef struct {
    int kind;
    const char *id;
    size_t id_len;
    const char *key;
    size_t key_len;
    const char *val;
    size_t val_len;
} XdLine;

static void xd_classify(const char *line, size_t len, XdLine *out)
{
    memset(out, 0, sizeof(*out));
    out->kind = XD_LINE_OTHER;
    const char *p = line;
    size_t n = len;
    xd_span_trim(&p, &n);
    if (!n || *p == '#')
        return;
    if (*p == '[' && p[n - 1] == ']') {
        out->kind = XD_LINE_SECTION;
        const char *in = p + 1;
        size_t in_len = n - 2;
        xd_span_trim(&in, &in_len);
        if (in_len > 7 && memcmp(in, "output:", 7) == 0) {
            out->id = in + 7;
            out->id_len = in_len - 7;
            xd_span_trim(&out->id, &out->id_len);
            if (!out->id_len)
                out->id = NULL;
        }
        return;
    }
    const char *eq = memchr(p, '=', n);
    if (!eq)
        return;
    out->kind = XD_LINE_KEY;
    out->key = p;
    out->key_len = (size_t)(eq - p);
    xd_span_trim(&out->key, &out->key_len);
    if (!out->key_len) {
        out->kind = XD_LINE_OTHER;
        return;
    }
    out->val = eq + 1;
    out->val_len = n - (size_t)(eq - p) - 1;
    /* xisdesk strips '#' comments anywhere on the line. */
    const char *hash = memchr(out->val, '#', out->val_len);
    if (hash)
        out->val_len = (size_t)(hash - out->val);
    xd_span_trim(&out->val, &out->val_len);
}

/* Section identity while scanning: NULL id + foreign=0 is the global
 * area, foreign=1 is a section that is not [output:...]. */
typedef struct {
    char id[256];
    int foreign;
    int seen; /* a header for the current section was emitted */
} XdSection;

static int xd_section_matches(const XdSection *cur, const char *section)
{
    if (cur->foreign)
        return 0;
    if (!section)
        return cur->id[0] == '\0';
    return strcmp(cur->id, section) == 0;
}

/* ---- read ------------------------------------------------------------ */

/* Last occurrence wins, like xisdesk's parser. Returns 1 and copies
 * the value (comment stripped, trimmed) when the key is present in
 * the section (NULL = global). */
static int xd_conf_get(const char *text, const char *section,
                       const char *key, char *out, size_t outsz)
{
    if (outsz)
        out[0] = '\0';
    if (!text)
        return 0;
    XdSection cur;
    memset(&cur, 0, sizeof(cur));
    int found = 0;
    const char *p = text;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        XdLine ln;
        xd_classify(p, len, &ln);
        if (ln.kind == XD_LINE_SECTION) {
            cur.foreign = ln.id == NULL;
            if (ln.id) {
                size_t c = ln.id_len < sizeof(cur.id) - 1
                               ? ln.id_len : sizeof(cur.id) - 1;
                memcpy(cur.id, ln.id, c);
                cur.id[c] = '\0';
            } else
                cur.id[0] = '\0';
        } else if (ln.kind == XD_LINE_KEY &&
                   xd_section_matches(&cur, section) &&
                   xd_span_eq(ln.key, ln.key_len, key)) {
            size_t c = ln.val_len < outsz - 1 ? ln.val_len : outsz - 1;
            if (outsz) {
                memcpy(out, ln.val, c);
                out[c] = '\0';
            }
            found = 1;
        }
        if (!nl)
            break;
        p = nl + 1;
    }
    return found;
}

/* ---- merge ----------------------------------------------------------- */

static const XdConfEdit *xd_find_edit(const XdConfEdit *edits, int n,
                                      const XdSection *cur,
                                      const char *key, size_t key_len)
{
    for (int i = 0; i < n; i++) {
        if (!edits[i].write)
            continue;
        if (xd_section_matches(cur, edits[i].section) &&
            xd_span_eq(key, key_len, edits[i].key))
            return &edits[i];
    }
    return NULL;
}

/* Emits "key=value\n" for every not-yet-placed edit belonging to the
 * section that just ended. placed[] is indexed like edits[]. */
static int xd_flush_inserts(XdStr *out, const XdConfEdit *edits, int n,
                            int *placed, const XdSection *ended)
{
    for (int i = 0; i < n; i++) {
        if (!edits[i].write || placed[i] || !edits[i].value)
            continue;
        if (!xd_section_matches(ended, edits[i].section))
            continue;
        if (!xd_str_add(out, edits[i].key) || !xd_str_add(out, "=") ||
            !xd_str_add(out, edits[i].value) || !xd_str_add(out, "\n"))
            return 0;
        placed[i] = 1;
    }
    return 1;
}

/* Returns the merged file text (malloc'd, caller frees), or NULL on
 * allocation failure. text may be NULL/empty (no file yet). */
static char *xd_conf_merge(const char *text, const XdConfEdit *edits, int n)
{
    if (!text)
        text = "";
    int *placed = calloc((size_t)(n > 0 ? n : 1), sizeof(int));
    if (!placed)
        return NULL;
    XdStr out = {0};
    XdSection cur;
    memset(&cur, 0, sizeof(cur));
    cur.seen = 1; /* the global area needs no header */
    int ok = 1;

    const char *p = text;
    while (ok && *p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) + 1 : strlen(p);
        XdLine ln;
        xd_classify(p, len, &ln);
        if (ln.kind == XD_LINE_SECTION) {
            /* Inserts for the section that just ended go before this
             * header, still inside their own section. */
            ok = xd_flush_inserts(&out, edits, n, placed, &cur);
            if (ok)
                ok = xd_str_addn(&out, p, len);
            cur.foreign = ln.id == NULL;
            cur.seen = 1;
            if (ln.id) {
                size_t c = ln.id_len < sizeof(cur.id) - 1
                               ? ln.id_len : sizeof(cur.id) - 1;
                memcpy(cur.id, ln.id, c);
                cur.id[c] = '\0';
            } else
                cur.id[0] = '\0';
        } else if (ln.kind == XD_LINE_KEY) {
            const XdConfEdit *e =
                xd_find_edit(edits, n, &cur, ln.key, ln.key_len);
            if (!e) {
                ok = xd_str_addn(&out, p, len);
            } else if (e->value && !placed[e - edits]) {
                /* First claimed occurrence is rewritten in place;
                 * duplicates (xisdesk would read the last) drop. */
                ok = xd_str_add(&out, e->key) && xd_str_add(&out, "=") &&
                     xd_str_add(&out, e->value) && xd_str_add(&out, "\n");
                placed[e - edits] = 1;
            }
            /* e->value NULL (removal) or a duplicate: line drops. */
            if (e && !e->value)
                placed[e - edits] = 1;
        } else {
            ok = xd_str_addn(&out, p, len);
        }
        p += len;
    }
    if (ok && out.len && out.buf[out.len - 1] != '\n')
        ok = xd_str_add(&out, "\n");
    if (ok)
        ok = xd_flush_inserts(&out, edits, n, placed, &cur);
    /* Sections the file never had: append header + their keys,
     * grouped in edit order. */
    for (int i = 0; ok && i < n; i++) {
        if (!edits[i].write || placed[i] || !edits[i].value ||
            !edits[i].section)
            continue;
        if (out.len && out.buf[out.len - 1] != '\n')
            ok = xd_str_add(&out, "\n");
        if (ok && out.len)
            ok = xd_str_add(&out, "\n");
        if (ok)
            ok = xd_str_add(&out, "[output:") &&
                 xd_str_add(&out, edits[i].section) &&
                 xd_str_add(&out, "]\n");
        XdSection want;
        memset(&want, 0, sizeof(want));
        size_t c = strlen(edits[i].section);
        if (c >= sizeof(want.id))
            c = sizeof(want.id) - 1;
        memcpy(want.id, edits[i].section, c);
        if (ok)
            ok = xd_flush_inserts(&out, edits, n, placed, &want);
    }
    free(placed);
    if (!ok) {
        free(out.buf);
        return NULL;
    }
    if (!out.buf) {
        out.buf = malloc(1);
        if (out.buf)
            out.buf[0] = '\0';
    }
    return out.buf;
}

#endif /* KICONF_XISDESK_CONF_H */
