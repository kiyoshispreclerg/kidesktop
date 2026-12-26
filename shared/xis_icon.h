/* xis_icon - themed-icon resolution and icon loading, shared by xispanel
 * and xisdesk.
 *
 * Extracted from xispanel (xispanel.c's image loading, ewmh.c's theme
 * resolution and scaled drawing) so the desktop-icon layer can resolve
 * and draw exactly the same icons the panel does, without either program
 * linking a toolkit: raster decoding is Imlib2, SVG is librsvg dlopen'd
 * on first use (never linked), and theme lookup is a fixed grid of
 * candidate paths rather than a full freedesktop icon-theme-spec walk
 * (see xis_icon_resolve_theme()'s doc comment in xis_icon.c for the
 * tradeoffs). Already-shrunk results are kept in the on-disk cache
 * shared/xis_icon_cache.h names and places.
 *
 * Every function returns a premultiplied-alpha CAIRO_FORMAT_ARGB32 image
 * surface the caller owns, or NULL on any failure (missing file,
 * unreadable, decode error, no theme match) -- callers treat NULL as
 * "no icon", never as a fatal error.
 */
#ifndef XIS_ICON_H
#define XIS_ICON_H

#include <cairo/cairo.h>

/* Decodes any format Imlib2 understands (PNG, XPM, SVG if librsvg's
 * loader is present at runtime, etc.) at its natural size, or NULL on
 * any failure (missing file, decode error, larger than 4096px either
 * side). */
cairo_surface_t *xis_icon_load_image(const char *path);

/* Renders an .svg file straight to a target_size x target_size (or
 * intrinsic-aspect, capped to target_size on the long side) surface via
 * librsvg, dlopen'd at first call (never linked). NULL whenever librsvg
 * isn't installed, the file fails to parse, or target_size <= 0 --
 * callers (xis_icon_resolve_theme()) treat that exactly like a missing
 * file and keep trying the next candidate. Exists because Imlib2 has no
 * built-in SVG support of its own and its optional loader plugin (which
 * itself just shells out to librsvg) isn't guaranteed installed -- see
 * xis_icon_resolve_theme()'s doc comment in xis_icon.c for the
 * real-world icons (Remmina's tray icon, KDE Discover's update-available
 * icon) that are SVG-only in every theme that ships them at all. */
cairo_surface_t *xis_icon_load_svg(const char *path, int target_size);

/* Downscales `src` to fit within target_size x target_size (aspect
 * preserved), replacing it with a new smaller surface and destroying the
 * original. Never upscales -- if `src` is already <= target_size on both
 * axes (or NULL/invalid, or target_size <= 0), it's returned unchanged.
 * Every icon source (icon-theme lookup, _NET_WM_ICON, SNI IconPixmap, a
 * user's icon=<path>) can hand back something much larger than anyone
 * actually needs (icon themes commonly ship 256/512px PNGs even for
 * icons only ever drawn at 16-48px) -- calling this once right after
 * resolving/decoding, instead of leaving the full-res surface around to
 * be re-scaled on every repaint, is what actually saves the memory and
 * per-frame scaling CPU that matters (xis_icon_draw_scaled() itself
 * still does the final tiny fit, but scaling a 24x24 source is nearly
 * free next to scaling a 512x512 one every paint). */
cairo_surface_t *xis_icon_shrink(cairo_surface_t *src, int target_size);

/* One raster icon file at a known draw size: xis_icon_load_image() plus
 * a shrink to fit target_size x target_size, without ever holding two
 * full-size copies. No SVG rendering and no on-disk cache -- use for a
 * user-supplied icon=<path> that's about to be drawn at a fixed size. */
cairo_surface_t *xis_icon_load_argb(const char *path, int target_size);

/* One icon file found by xis_icon_resolve_theme(): .svg through
 * xis_icon_load_svg(), anything else through Imlib2, shrunk to
 * target_size either way. NULL if it can't be decoded (caller tries the
 * next candidate). Results worth keeping are cached on disk under
 * $XDG_CACHE_HOME/xispanel/icons/ -- see shared/xis_icon_cache.h. */
cairo_surface_t *xis_icon_load_file(const char *path, int target_size);

/* Resolves a themed icon name (e.g. "folder", or a tray item's IconName)
 * against a fixed grid of common icon-theme paths -- see the doc comment
 * in xis_icon.c for the tradeoffs. `theme` is the caller's configured
 * icon theme name, searched ahead of the hardcoded breeze/Adwaita/
 * hicolor roots; NULL or "" searches only those roots. `target_size`
 * (the pixel size the icon will actually be drawn at) steers which
 * per-size theme directory is tried first -- the smallest one that's
 * still >= target_size, to avoid pulling in and decoding a much larger
 * PNG than needed -- and the result is shrunk to fit target_size before
 * returning (see xis_icon_shrink()). Pass 0 to skip both (fixed
 * size-directory order, no shrink) -- only meant for the rare caller
 * that doesn't know its target size yet. An absolute path as `name` is
 * loaded directly. NULL if nothing matched. */
cairo_surface_t *xis_icon_resolve_theme(const char *name, int target_size, const char *theme);

/* Draws `icon` scaled to fit a size x size box at (x, y), centered,
 * aspect preserved -- the final tiny fit after xis_icon_shrink() has
 * already brought the source close to the draw size. NULL/invalid icon
 * draws nothing. */
void xis_icon_draw_scaled(cairo_t *cr, cairo_surface_t *icon, double x, double y, double size);

#endif /* XIS_ICON_H */
