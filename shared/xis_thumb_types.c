/* xis_thumb_types.c - see xis_thumb_types.h. */
#include "xis_thumb_types.h"

#include <gdk-pixbuf/gdk-pixbuf.h>
#include <glib.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    XisThumbType *v;
    int n, cap;
} Vec;

static XisThumbType *vec_find(Vec *vec, const char *mime)
{
    for (int i = 0; i < vec->n; i++)
        if (!strcmp(vec->v[i].mime, mime))
            return &vec->v[i];
    return NULL;
}

static XisThumbType *vec_add(Vec *vec, const char *mime)
{
    XisThumbType *t = vec_find(vec, mime);
    if (t)
        return t;
    if (vec->n == vec->cap) {
        int cap = vec->cap ? vec->cap * 2 : 64;
        XisThumbType *grown = realloc(vec->v, sizeof(*grown) * (size_t)cap);
        if (!grown)
            return NULL;
        vec->v = grown;
        vec->cap = cap;
    }
    t = &vec->v[vec->n++];
    t->mime = g_strdup(mime);
    t->exec = NULL;
    t->generators = 0;
    return t;
}

static void scan_gdk(Vec *vec)
{
    GSList *fmts = gdk_pixbuf_get_formats();
    for (GSList *l = fmts; l; l = l->next) {
        char **mimes = gdk_pixbuf_format_get_mime_types(l->data);
        for (char **m = mimes; m && *m; m++) {
            XisThumbType *t = vec_add(vec, *m);
            if (t)
                t->generators |= XIS_THUMB_GEN_GDK;
        }
        g_strfreev(mimes);
    }
    g_slist_free(fmts);
}

static void scan_thumbnailers(Vec *vec)
{
    GPtrArray *dirs = g_ptr_array_new_with_free_func(g_free);
    g_ptr_array_add(dirs, g_build_filename(g_get_user_data_dir(), "thumbnailers", NULL));
    for (const char *const *d = g_get_system_data_dirs(); *d; d++)
        g_ptr_array_add(dirs, g_build_filename(*d, "thumbnailers", NULL));
    for (guint i = 0; i < dirs->len; i++) {
        GDir *dir = g_dir_open(g_ptr_array_index(dirs, i), 0, NULL);
        if (!dir)
            continue;
        const char *name;
        while ((name = g_dir_read_name(dir))) {
            if (!g_str_has_suffix(name, ".thumbnailer"))
                continue;
            char *path = g_build_filename(g_ptr_array_index(dirs, i), name, NULL);
            GKeyFile *kf = g_key_file_new();
            if (g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, NULL)) {
                char *exec = g_key_file_get_string(kf, "Thumbnailer Entry", "Exec", NULL);
                gsize n = 0;
                char **mimes = g_key_file_get_string_list(kf, "Thumbnailer Entry", "MimeType", &n, NULL);
                if (exec && mimes) {
                    for (gsize k = 0; k < n; k++) {
                        XisThumbType *t = vec_add(vec, mimes[k]);
                        if (!t)
                            continue;
                        t->generators |= XIS_THUMB_GEN_EXTERNAL;
                        /* Earlier directories (the user's own) win. */
                        if (!t->exec)
                            t->exec = g_strdup(exec);
                    }
                }
                g_free(exec);
                g_strfreev(mimes);
            }
            g_key_file_free(kf);
            g_free(path);
        }
        g_dir_close(dir);
    }
    g_ptr_array_free(dirs, TRUE);
}

static int by_mime(const void *a, const void *b)
{
    return strcmp(((const XisThumbType *)a)->mime, ((const XisThumbType *)b)->mime);
}

int xis_thumb_types_list(XisThumbType **out)
{
    Vec vec = {NULL, 0, 0};
    scan_gdk(&vec);
    scan_thumbnailers(&vec);
    if (vec.n > 1)
        qsort(vec.v, (size_t)vec.n, sizeof(*vec.v), by_mime);
    *out = vec.v;
    return vec.n;
}

void xis_thumb_types_free(XisThumbType *types, int n)
{
    if (!types)
        return;
    for (int i = 0; i < n; i++) {
        g_free(types[i].mime);
        g_free(types[i].exec);
    }
    free(types);
}
