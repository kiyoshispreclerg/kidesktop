/* xis_thumb_types - which MIME types have a thumbnail generator.
 *
 * The one enumeration both sides share: kifiles generates thumbnails
 * for exactly these types, and kiconf's Miniaturas tab lists them for
 * the per-type switches in ki-thumbnails.conf (xis_thumbs_conf.h).
 * Keeping the scan in one place is what stops the tab from offering
 * a type kifiles cannot thumbnail, or hiding one it can.
 *
 * Two generator families, the same kifiles has always tried:
 *   1. gdk-pixbuf, for every image format it has a loader for;
 *   2. external thumbnailers: *.thumbnailer files from
 *      $XDG_DATA_HOME/thumbnailers and $XDG_DATA_DIRS/thumbnailers
 *      (the files GNOME and Thunar's tumbler read). Earlier
 *      directories win, so the user's own thumbnailer overrides a
 *      system one claiming the same type.
 *
 * Unlike xis_thumbs_conf this needs GLib/GdkPixbuf, so it is its own
 * file: xisdesk will compile the config reader in without this one
 * until it grows thumbnails of its own.
 */
#ifndef XIS_THUMB_TYPES_H
#define XIS_THUMB_TYPES_H

enum {
    XIS_THUMB_GEN_GDK = 1,      /* gdk-pixbuf can read it */
    XIS_THUMB_GEN_EXTERNAL = 2  /* a .thumbnailer claims it */
};

typedef struct {
    char *mime;         /* "image/png" */
    char *exec;         /* external thumbnailer template, or NULL */
    int generators;     /* XIS_THUMB_GEN_* bits */
} XisThumbType;

/* Every type with a generator, sorted by MIME type, one entry per
 * type (a type both families claim appears once, with both bits and
 * the external template kept). Returns the count; *out is a malloc'd
 * array to release with xis_thumb_types_free(). 0 with *out NULL
 * when nothing is found. */
int xis_thumb_types_list(XisThumbType **out);
void xis_thumb_types_free(XisThumbType *types, int n);

#endif
