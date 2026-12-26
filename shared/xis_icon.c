/* See xis_icon.h. */
#include "xis_icon.h"

#include "xis_icon_cache.h"

#include <Imlib2.h>

#include <dirent.h>
#include <dlfcn.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* Decodes `path` via Imlib2 into a premultiplied-alpha cairo ARGB32
 * surface (Imlib2's DATA32 pixels are straight, not premultiplied --same
 * conversion ewmh_get_icon_surface() does for _NET_WM_ICON). NULL on any
 * failure (missing file, unreadable, decode error) -- callers treat that
 * as "no image", not a fatal error: a THEME's path=<folder>/bg.png is
 * meant to gracefully fall back to the plain bg_r/g/b/a color whenever it
 * can't be loaded. */
static void premultiply_row(uint32_t *dst, const uint32_t *src, int n)
{
    for (int x = 0; x < n; x++) {
        uint32_t argb = src[x];
        uint8_t a = (uint8_t)((argb >> 24) & 0xff);
        uint8_t r = (uint8_t)((argb >> 16) & 0xff);
        uint8_t g = (uint8_t)((argb >> 8) & 0xff);
        uint8_t b = (uint8_t)(argb & 0xff);
        r = (uint8_t)((r * a) / 255);
        g = (uint8_t)((g * a) / 255);
        b = (uint8_t)((b * a) / 255);
        dst[x] = ((uint32_t)a << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
    }
}

cairo_surface_t *xis_icon_load_image(const char *path)
{
    Imlib_Image img = imlib_load_image(path);
    if (!img) {
        return NULL;
    }
    imlib_context_set_image(img);
    int iw = imlib_image_get_width();
    int ih = imlib_image_get_height();
    if (iw <= 0 || ih <= 0 || iw > 4096 || ih > 4096) {
        imlib_free_image();
        return NULL;
    }
    DATA32 *src = imlib_image_get_data_for_reading_only();
    if (!src) {
        imlib_free_image();
        return NULL;
    }

    cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, iw, ih);
    if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(surf);
        imlib_free_image();
        return NULL;
    }
    unsigned char *dst = cairo_image_surface_get_data(surf);
    int stride = cairo_image_surface_get_stride(surf);
    for (int y = 0; y < ih; y++) {
        premultiply_row((uint32_t *)(void *)(dst + y * stride), src + y * iw, iw);
    }
    cairo_surface_mark_dirty(surf);
    imlib_free_image();
    return surf;
}

/* xis_icon_load_image() + xis_icon_shrink() without ever holding two
 * full-size copies: a source bigger than target_size is premultiplied in
 * place inside Imlib2's own buffer and wrapped (not copied) as the cairo
 * source of the shrink, so a 1024px pixmap costs one 4 MB buffer instead
 * of two. Same cairo downscale as before, so the result is identical.
 * *shrunk (optional) tells the icon disk cache whether it saved any work. */
static cairo_surface_t *load_png_icon(const char *path, int target_size, int *shrunk)
{
    if (shrunk) {
        *shrunk = 0;
    }
    Imlib_Image img = imlib_load_image(path);
    if (!img) {
        return NULL;
    }
    imlib_context_set_image(img);
    int iw = imlib_image_get_width();
    int ih = imlib_image_get_height();
    if (iw <= 0 || ih <= 0 || iw > 4096 || ih > 4096) {
        imlib_free_image_and_decache();
        return NULL;
    }
    if (target_size <= 0 || (iw <= target_size && ih <= target_size)) {
        imlib_free_image_and_decache();
        return xis_icon_load_image(path); /* small file, a second decode is cheap */
    }
    DATA32 *data = imlib_image_get_data();
    if (!data || cairo_format_stride_for_width(CAIRO_FORMAT_ARGB32, iw) != iw * 4) {
        imlib_free_image_and_decache();
        return NULL;
    }
    for (int y = 0; y < ih; y++) {
        premultiply_row(data + y * iw, data + y * iw, iw);
    }
    cairo_surface_t *wrap =
        cairo_image_surface_create_for_data((unsigned char *)data, CAIRO_FORMAT_ARGB32, iw, ih, iw * 4);
    cairo_surface_t *surf = xis_icon_shrink(wrap, target_size);
    if (surf == wrap) {
        /* shrink failed and handed back the wrapper around Imlib2's buffer,
         * which is about to be freed below. */
        cairo_surface_destroy(wrap);
        surf = NULL;
    }
    imlib_image_put_back_data(data);
    imlib_free_image_and_decache(); /* the buffer was premultiplied in place */
    if (surf && shrunk) {
        *shrunk = 1;
    }
    return surf;
}

/* ---- librsvg, dlopen'd on first use --------------------------------
 * Only 4 symbols needed, own struct/typedefs below instead of
 * <librsvg/rsvg.h> so this builds with no new -dev package and no new
 * Makefile PKGS entry -- same "dlopen the .so, never link it" approach
 * as libdbus-1 in xispanel's sni.c/mpris.c/dbusmenu.c, just with
 * hand-written
 * declarations instead of a system header because unlike dbus-1 this one
 * isn't otherwise a build-time dependency of this project at all. The
 * struct layout below is librsvg's long-stable public ABI (RsvgHandle is
 * opaque, only ever passed back to librsvg itself; RsvgDimensionData's
 * four fields haven't changed since librsvg 2.x's first release). */
typedef void RsvgHandle;
typedef struct {
    int width;
    int height;
    double em;
    double ex;
} RsvgDimensionData;

static void *g_librsvg = NULL;
static int g_librsvg_attempted = 0;
static RsvgHandle *(*p_rsvg_handle_new_from_file)(const char *, void *);
static void (*p_rsvg_handle_get_dimensions)(RsvgHandle *, RsvgDimensionData *);
static int (*p_rsvg_handle_render_cairo)(RsvgHandle *, cairo_t *);
static void (*p_g_object_unref)(void *);

static int svg_ensure_loaded(void)
{
    if (g_librsvg) {
        return 1;
    }
    if (g_librsvg_attempted) {
        return 0;
    }
    g_librsvg_attempted = 1;
    g_librsvg = dlopen("librsvg-2.so.2", RTLD_NOW | RTLD_GLOBAL);
    if (!g_librsvg) {
        g_librsvg = dlopen("librsvg-2.so", RTLD_NOW | RTLD_GLOBAL);
    }
    if (!g_librsvg) {
        return 0;
    }
    *(void **)(&p_rsvg_handle_new_from_file) = dlsym(g_librsvg, "rsvg_handle_new_from_file");
    *(void **)(&p_rsvg_handle_get_dimensions) = dlsym(g_librsvg, "rsvg_handle_get_dimensions");
    *(void **)(&p_rsvg_handle_render_cairo) = dlsym(g_librsvg, "rsvg_handle_render_cairo");
    *(void **)(&p_g_object_unref) = dlsym(g_librsvg, "g_object_unref");
    if (!p_rsvg_handle_new_from_file || !p_rsvg_handle_get_dimensions || !p_rsvg_handle_render_cairo ||
        !p_g_object_unref) {
        dlclose(g_librsvg);
        g_librsvg = NULL;
        return 0;
    }
    return 1;
}

/* See xis_icon.h's doc comment. */
cairo_surface_t *xis_icon_load_svg(const char *path, int target_size)
{
    if (!path || !path[0] || target_size <= 0 || !svg_ensure_loaded()) {
        return NULL;
    }
    RsvgHandle *h = p_rsvg_handle_new_from_file(path, NULL);
    if (!h) {
        return NULL;
    }
    RsvgDimensionData dim = {0};
    p_rsvg_handle_get_dimensions(h, &dim);
    if (dim.width <= 0 || dim.height <= 0) {
        p_g_object_unref(h);
        return NULL;
    }
    double scale = (double)target_size / (double)(dim.width > dim.height ? dim.width : dim.height);
    int nw = (int)(dim.width * scale + 0.5);
    int nh = (int)(dim.height * scale + 0.5);
    if (nw < 1) {
        nw = 1;
    }
    if (nh < 1) {
        nh = 1;
    }
    cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, nw, nh);
    if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(surf);
        p_g_object_unref(h);
        return NULL;
    }
    cairo_t *cr = cairo_create(surf);
    cairo_scale(cr, scale, scale);
    /* Cairo composites RSVG's drawing straight into an ARGB32 surface
     * already premultiplied -- unlike xis_icon_load_image()'s manual Imlib2
     * premultiply above, there's nothing to convert here. */
    int ok = p_rsvg_handle_render_cairo(h, cr);
    cairo_destroy(cr);
    p_g_object_unref(h);
    if (!ok) {
        cairo_surface_destroy(surf);
        return NULL;
    }
    cairo_surface_mark_dirty(surf);
    return surf;
}

/* See xis_icon.h's doc comment. */
cairo_surface_t *xis_icon_shrink(cairo_surface_t *src, int target_size)
{
    if (!src || cairo_surface_status(src) != CAIRO_STATUS_SUCCESS || target_size <= 0) {
        return src;
    }
    int iw = cairo_image_surface_get_width(src);
    int ih = cairo_image_surface_get_height(src);
    if (iw <= 0 || ih <= 0 || (iw <= target_size && ih <= target_size)) {
        return src; /* already small enough -- never upscale */
    }
    double scale = (double)target_size / (double)(iw > ih ? iw : ih);
    int nw = (int)(iw * scale + 0.5);
    int nh = (int)(ih * scale + 0.5);
    if (nw < 1) {
        nw = 1;
    }
    if (nh < 1) {
        nh = 1;
    }
    cairo_surface_t *dst = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, nw, nh);
    if (cairo_surface_status(dst) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(dst);
        return src;
    }
    cairo_t *cr = cairo_create(dst);
    cairo_scale(cr, scale, scale);
    cairo_set_source_surface(cr, src, 0, 0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
    cairo_paint(cr);
    cairo_destroy(cr);
    cairo_surface_destroy(src);
    return dst;
}

/* See xis_icon.h's doc comment. */
cairo_surface_t *xis_icon_load_argb(const char *path, int target_size)
{
    return load_png_icon(path, target_size, NULL);
}

/* ---- on-disk cache of already-shrunk theme icons ---------------------
 * See shared/xis_icon_cache.h. Only files that actually cost something
 * are written: SVGs, and PNGs that had to be shrunk. */
static void icon_cache_store(const char *cpath, cairo_surface_t *surf)
{
    char tmp[PATH_MAX + 32];
    if (xis_icon_cache_begin(cpath, tmp, sizeof(tmp))) {
        xis_icon_cache_end(tmp, cpath, cairo_surface_write_to_png(surf, tmp) == CAIRO_STATUS_SUCCESS);
    }
}

/* See xis_icon.h's doc comment. */
cairo_surface_t *xis_icon_load_file(const char *path, int target_size)
{
    char cpath[PATH_MAX];
    int cacheable = xis_icon_cache_path(path, target_size, cpath, sizeof(cpath));
    if (cacheable && access(cpath, R_OK) == 0) {
        cairo_surface_t *surf = cairo_image_surface_create_from_png(cpath);
        if (cairo_surface_status(surf) == CAIRO_STATUS_SUCCESS) {
            return surf;
        }
        cairo_surface_destroy(surf); /* corrupt entry: decode the source, rewrite it */
    }

    size_t len = strlen(path);
    int worth_caching = 0;
    cairo_surface_t *surf;
    if (len > 4 && strcmp(path + len - 4, ".svg") == 0) {
        surf = xis_icon_shrink(xis_icon_load_svg(path, target_size), target_size);
        worth_caching = 1;
    } else {
        surf = load_png_icon(path, target_size, &worth_caching);
    }
    if (surf && cacheable && worth_caching) {
        icon_cache_store(cpath, surf);
    }
    return surf;
}

/* Some icon sources give only a themed name (e.g. a tray item's IconName,
 * or a well-known name like "folder") meant to be resolved via the
 * freedesktop icon theme spec (index.theme parsing, per-size subdirs,
 * theme inheritance...). Full spec compliance is deliberately out of
 * scope (see the original project plan's icon_theme.c note), so this is
 * an intentionally unsophisticated stand-in: generate a fixed grid of
 * candidate paths (theme base x category x size-or-"symbolic"/"scalable"
 * x extension) and load the first hit via xis_icon_load_file() (Imlib2,
 * already linked -- no new dependency), rather than a real recursive/
 * spec-aware search (which risks a synchronous multi-thousand-file
 * directory walk on the main thread the first time an icon needs
 * resolving -- a real stall risk on a theme with a large icon set,
 * unacceptable for what only saves a fallback letter icon from showing).
 * Themes disagree on directory order -- breeze nests size *under*
 * category (".../devices/symbolic/name.svg"), Adwaita/hicolor nest
 * category *under* size (".../scalable/devices/name.svg", confirmed
 * against both live) -- so both orderings are tried. Good enough to turn
 * a blank/fallback icon into a real one for the common case; finds
 * nothing for an icon this grid doesn't happen to cover, degrading back
 * to the fallback icon exactly like an absent pixmap already does. Also
 * handles the (seen in the wild) case of a caller passing an absolute
 * path as `name` directly. */
cairo_surface_t *xis_icon_resolve_theme(const char *name, int target_size, const char *theme)
{
    if (!name || !name[0]) {
        return NULL;
    }
    if (name[0] == '/') {
        return xis_icon_load_file(name, target_size);
    }

    /* The caller's configured icon theme (`theme` -- xispanel passes
     * THEME's icon_theme= from xispanel.conf; no other desktop's config
     * is read here) is searched first, ahead of the hardcoded
     * breeze/Adwaita/hicolor fallback list; built at runtime instead of
     * a compile-time array since the theme name/home dir aren't known
     * until now. Deliberately capped/deduped rather than walking a
     * theme's full index.theme Inherits= chain -- see this function's
     * doc comment above on why full spec compliance is out of scope.
     * NULL/"" theme: only the hardcoded roots are searched. */
    const char *home = getenv("HOME");

#define ICON_BASE_MAX 48
    char base_buf[ICON_BASE_MAX][PATH_MAX];
    const char *bases[ICON_BASE_MAX];
    int n_bases = 0;
    if (theme && theme[0]) {
        snprintf(base_buf[n_bases], PATH_MAX, "/usr/share/icons/%s", theme);
        bases[n_bases] = base_buf[n_bases];
        n_bases++;
        if (home) {
            snprintf(base_buf[n_bases], PATH_MAX, "%s/.local/share/icons/%s", home, theme);
            bases[n_bases] = base_buf[n_bases];
            n_bases++;
            snprintf(base_buf[n_bases], PATH_MAX, "%s/.icons/%s", home, theme);
            bases[n_bases] = base_buf[n_bases];
            n_bases++;
        }
    }
    static const char *hardcoded[] = {
        "/usr/share/icons/breeze",
        "/usr/share/icons/breeze-dark",
        "/usr/share/icons/Adwaita",
        "/usr/share/icons/hicolor",
    };
    for (size_t i = 0; i < sizeof(hardcoded) / sizeof(hardcoded[0]) && n_bases < ICON_BASE_MAX; i++) {
        int dup = 0;
        for (int j = 0; j < n_bases; j++) {
            // cppcheck-suppress uninitvar
            if (strcmp(bases[j], hardcoded[i]) == 0) {
                dup = 1;
                break;
            }
        }
        if (!dup) {
            bases[n_bases++] = hardcoded[i];
        }
    }
    /* Last resort: every OTHER installed theme under /usr/share/icons,
     * not just the curated shortlist above -- confirmed real gap (KDE's
     * "System Monitor" ships Icon=utilities-system-monitor, which exists
     * as a decodable PNG only in the "gnome"/"oxygen" themes on a live
     * system; breeze only has an SVG copy, which fails to decode when
     * Imlib2 has no SVG loader -- see the .png-before-.svg comment
     * below). A distro can ship a dozen+ icon themes though, so this is
     * a fallback of last resort, tried after every curated base above
     * comes up empty, not folded into the curated list itself. */
    DIR *icons_root = opendir("/usr/share/icons");
    if (icons_root) {
        struct dirent *de;
        while ((de = readdir(icons_root)) != NULL && n_bases < ICON_BASE_MAX) {
            if (de->d_name[0] == '.') {
                continue;
            }
            char cand[PATH_MAX];
            snprintf(cand, sizeof(cand), "/usr/share/icons/%s", de->d_name);
            struct stat st;
            if (stat(cand, &st) != 0 || !S_ISDIR(st.st_mode)) {
                continue;
            }
            int dup = 0;
            for (int j = 0; j < n_bases; j++) {
                if (strcmp(bases[j], cand) == 0) {
                    dup = 1;
                    break;
                }
            }
            if (!dup) {
                snprintf(base_buf[n_bases], PATH_MAX, "%s", cand);
                bases[n_bases] = base_buf[n_bases];
                n_bases++;
            }
        }
        closedir(icons_root);
    }

    /* "legacy" matters: some icon names from the freedesktop spec's
     * legacy list (e.g. konsole's Icon=utilities-terminal) only exist
     * there in Adwaita/hicolor, not under "apps" -- confirmed against a
     * live install (Adwaita/48x48/legacy/utilities-terminal.png exists,
     * .../apps/utilities-terminal.png doesn't; only a *-symbolic variant
     * does, a different filename that wouldn't match `name` anyway). */
    static const char *categories[] = {"status",     "apps",  "devices", "actions",
                                        "categories", "mimetypes", "places",  "legacy"};
    /* Both naming conventions are real: Adwaita/hicolor use "48x48" per
     * the icon-theme spec, but breeze/KDE themes use a bare "48" (plus
     * "@2x"/"@3x" HiDPI variants this doesn't bother with) -- confirmed
     * against a live breeze install (.../apps/48/kcolorchooser.svg, not
     * .../apps/48x48/...). Trying both forms for every theme is cheap
     * (just extra access() misses) and avoids needing to know which
     * convention a given theme uses ahead of time. 128/256/512 cover
     * hicolor-only apps that never ship a "scalable" SVG (confirmed:
     * OBS Studio's hicolor entry is 128x128/256x256/512x512 PNGs plus a
     * scalable SVG, no smaller sizes at all). */
    static const char *sizedirs_default[] = {"symbolic", "scalable", "48x48",   "48",  "32x32",   "32",     "24x24",
                                              "24",       "22x22",    "22",      "16x16", "16",   "64x64",  "64",
                                              "128x128",  "128",      "256x256", "256", "512x512", "512"};
    /* Reordered by proximity to target_size when known: ascending through
     * every size >= target_size first (the smallest that's still big
     * enough, avoiding decoding a needlessly larger PNG than what
     * xis_icon_shrink() will immediately downscale anyway), then
     * descending through sizes < target_size as a last resort (biggest
     * available rather than blurriest). Falls back to the fixed order
     * above when target_size is unknown (0). */
    static const int numeric_sizes[] = {16, 22, 24, 32, 48, 64, 128, 256, 512};
    char size_str_buf[sizeof(numeric_sizes) / sizeof(numeric_sizes[0]) * 2][24]; /* "%dx%d" of two ints */
    const char *sizedirs_ordered[2 + sizeof(numeric_sizes) / sizeof(numeric_sizes[0]) * 2];
    const char **sizedirs = sizedirs_default;
    size_t n_sizedirs = sizeof(sizedirs_default) / sizeof(sizedirs_default[0]);
    if (target_size > 0) {
        int n_numeric = (int)(sizeof(numeric_sizes) / sizeof(numeric_sizes[0]));
        int idx = 0, nb = 0;
        sizedirs_ordered[idx++] = "symbolic";
        sizedirs_ordered[idx++] = "scalable";
        for (int i = 0; i < n_numeric; i++) {
            if (numeric_sizes[i] >= target_size) {
                snprintf(size_str_buf[nb], sizeof(size_str_buf[0]), "%dx%d", numeric_sizes[i], numeric_sizes[i]);
                sizedirs_ordered[idx++] = size_str_buf[nb++];
                snprintf(size_str_buf[nb], sizeof(size_str_buf[0]), "%d", numeric_sizes[i]);
                sizedirs_ordered[idx++] = size_str_buf[nb++];
            }
        }
        for (int i = n_numeric - 1; i >= 0; i--) {
            if (numeric_sizes[i] < target_size) {
                snprintf(size_str_buf[nb], sizeof(size_str_buf[0]), "%dx%d", numeric_sizes[i], numeric_sizes[i]);
                sizedirs_ordered[idx++] = size_str_buf[nb++];
                snprintf(size_str_buf[nb], sizeof(size_str_buf[0]), "%d", numeric_sizes[i]);
                sizedirs_ordered[idx++] = size_str_buf[nb++];
            }
        }
        sizedirs = sizedirs_ordered;
        n_sizedirs = (size_t)idx;
    }
    /* .png before .svg: Imlib2's SVG support depends on an optional
     * loader plugin (librsvg-backed) that isn't guaranteed to be
     * installed -- confirmed on a live system where imlib_load_image()
     * silently fails on every .svg (breeze ships nothing else, so this
     * alone made konsole/kate unresolvable before the "legacy" fix
     * above gave Adwaita's PNG a chance to be tried at all). Trying .png
     * first costs nothing when only one extension exists in a given
     * directory, and wins outright when both do. An .svg candidate goes
     * through xis_icon_load_svg() (dlopen'd librsvg, above) instead
     * of xis_icon_load_image() -- confirmed real gap: Remmina's tray IconName
     * ("org.remmina.Remmina-status") and KDE Discover's update-available
     * IconName ("update-low") both exist *only* as .svg in every theme
     * that ships them (hicolor, breeze), so without this they always fell
     * back to the plain-letter icon regardless of how correct the path
     * grid above is. */
    static const char *exts[] = {".png", ".svg"};
    char path[PATH_MAX];
    for (int b = 0; b < n_bases; b++) {
        for (size_t c = 0; c < sizeof(categories) / sizeof(categories[0]); c++) {
            for (size_t s = 0; s < n_sizedirs; s++) {
                for (size_t e = 0; e < sizeof(exts) / sizeof(exts[0]); e++) {
                    /* breeze order: <category>/<sizedir>/<name> */
                    snprintf(path, sizeof(path), "%s/%s/%s/%s%s", bases[b], categories[c], sizedirs[s], name,
                             exts[e]);
                    cairo_surface_t *surf = access(path, R_OK) != 0 ? NULL : xis_icon_load_file(path, target_size);
                    if (surf) {
                        return surf;
                    }
                    /* Adwaita/hicolor order: <sizedir>/<category>/<name> */
                    snprintf(path, sizeof(path), "%s/%s/%s/%s%s", bases[b], sizedirs[s], categories[c], name,
                             exts[e]);
                    surf = access(path, R_OK) != 0 ? NULL : xis_icon_load_file(path, target_size);
                    if (surf) {
                        return surf;
                    }
                }
            }
        }
    }
    /* Flat fallback, no theme structure at all -- /usr/local/share/pixmaps
     * matters for anything installed outside the distro package manager
     * (confirmed: a manually-installed Anki only ships
     * /usr/local/share/pixmaps/anki.png, nothing under /usr/share at
     * all). */
    static const char *pixmap_dirs[] = {"/usr/share/pixmaps", "/usr/local/share/pixmaps"};
    static const char *exts2[] = {".png", ".svg", ".xpm"};
    for (size_t d = 0; d < sizeof(pixmap_dirs) / sizeof(pixmap_dirs[0]); d++) {
        for (size_t e = 0; e < sizeof(exts2) / sizeof(exts2[0]); e++) {
            snprintf(path, sizeof(path), "%s/%s%s", pixmap_dirs[d], name, exts2[e]);
            if (access(path, R_OK) != 0) {
                continue;
            }
            cairo_surface_t *surf = xis_icon_load_file(path, target_size);
            if (surf) {
                return surf;
            }
        }
    }
    return NULL;
}

void xis_icon_draw_scaled(cairo_t *cr, cairo_surface_t *icon, double x, double y, double size)
{
    if (!icon || cairo_surface_status(icon) != CAIRO_STATUS_SUCCESS) {
        return;
    }
    int iw = cairo_image_surface_get_width(icon);
    int ih = cairo_image_surface_get_height(icon);
    if (iw <= 0 || ih <= 0) {
        return;
    }
    double scale = size / (double)(iw > ih ? iw : ih);
    cairo_save(cr);
    cairo_translate(cr, x + (size - iw * scale) / 2.0, y + (size - ih * scale) / 2.0);
    cairo_scale(cr, scale, scale);
    cairo_set_source_surface(cr, icon, 0, 0);
    cairo_paint(cr);
    cairo_restore(cr);
}
