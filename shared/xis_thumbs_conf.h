/* xis_thumbs_conf - which file types get thumbnails, shared config.
 *
 * One flat key=value file, $XDG_CONFIG_HOME/ki-thumbnails.conf (fallback
 * ~/.config/ki-thumbnails.conf), in the same place and shape as
 * ki-fileactions.conf. It is deliberately not kifiles' own config:
 * kiconf edits it, kifiles applies it to its listings today, and
 * xisdesk will read the very same file when its icons learn
 * thumbnails. Plain C on purpose (no GLib), so xisdesk can compile
 * this in without growing a toolkit dependency.
 *
 *   images=1        image/... (gdk-pixbuf loaders, image thumbnailers)
 *   videos=1        video/...
 *   documents=1     PDF and office documents (see xis_thumbs_conf.c)
 *   other=1         everything else an external thumbnailer claims
 *   allow_mime=     comma/space separated MIME types, always allowed
 *   deny_mime=      comma/space separated MIME types, never allowed
 *
 * A missing file, a missing key or an unparsable value means "on":
 * no config at all is exactly the old behaviour. deny_mime wins over
 * allow_mime, which wins over the category switch. Turning a type
 * off only hides its thumbnails behind the theme icon again; the
 * freedesktop thumbnail cache is left alone, so turning it back on
 * is instant.
 */
#ifndef XIS_THUMBS_CONF_H
#define XIS_THUMBS_CONF_H

typedef enum {
    XIS_THUMB_IMAGES,
    XIS_THUMB_VIDEOS,
    XIS_THUMB_DOCUMENTS,
    XIS_THUMB_OTHER
} XisThumbCategory;

typedef struct {
    int images;
    int videos;
    int documents;
    int other;
    char **allow_mime;  /* NULL-terminated, or NULL */
    char **deny_mime;   /* NULL-terminated, or NULL */
} XisThumbsConf;

/* malloc'd path of the shared config file. */
char *xis_thumbs_conf_path(void);

void xis_thumbs_conf_defaults(XisThumbsConf *c);
/* Defaults, then whatever the file at `path` (or the shared path when
 * NULL) says. A missing/unreadable file leaves the defaults. */
void xis_thumbs_conf_load(XisThumbsConf *c, const char *path);
void xis_thumbs_conf_free(XisThumbsConf *c);

/* Which category a content type falls in. */
XisThumbCategory xis_thumbs_category(const char *ctype);

/* 1 when thumbnails are wanted for this content type. This says
 * nothing about whether a generator exists for it; that stays the
 * caller's business. */
int xis_thumbs_conf_allows(const XisThumbsConf *c, const char *ctype);

/* The category switch alone, ignoring the fine lists: what a type
 * with no allow_mime/deny_mime entry follows. */
int xis_thumbs_conf_category_on(const XisThumbsConf *c, const char *ctype);

/* 1 when ctype is in allow_mime, 0 when in deny_mime, -1 when in
 * neither (it follows its category). deny wins when hand edits put
 * it in both, same as xis_thumbs_conf_allows(). */
int xis_thumbs_conf_mime_state(const XisThumbsConf *c, const char *ctype);

/* Set the fine state of one type, minimally: state 1 puts it in
 * allow_mime, 0 in deny_mime, -1 removes it from both so it follows
 * its category again. Other entries are left exactly as they are. */
void xis_thumbs_conf_set_mime(XisThumbsConf *c, const char *ctype, int state);

/* Writes the switches (and the MIME lists, when non-empty) back to
 * `path` (or the shared path when NULL), merging into the existing
 * file: comments, unknown keys and hand edits survive, only the
 * known keys are replaced. Atomic with a .backup, like every other
 * config here (xis_safefile). 0 on success, -1 on failure. */
int xis_thumbs_conf_save(const XisThumbsConf *c, const char *path);

#endif
