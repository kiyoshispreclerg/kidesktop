/*
 * dbusmenu.h - generic com.canonical.dbusmenu client, ported from
 * xispanel/dbusmenu.c for plugins/globalmenu.c's use (see that file's
 * header comment for the full protocol notes -- GetLayout(parent_id,
 * depth, []) with depth=-1 returns a whole subtree in one call, which is
 * all globalmenu.c needs: everything at once, flattened, so it can
 * search across every submenu level at once). Only real difference from
 * the xispanel original: icons decode to GdkPixbuf (this is a standalone
 * GTK2 binary, no Imlib2 dependency to reuse), straight from the
 * DBusMenu reply's in-memory bytes via GdkPixbufLoader -- no temp file
 * needed at all, unlike Imlib2's load-from-path-only API.
 */
#ifndef XISSERVE_DBUSMENU_H
#define XISSERVE_DBUSMENU_H

#include <gtk/gtk.h>
#include <stdint.h>

/* Same cap and same reasoning as xispanel/xispanel.h's MENU_TREE_MAX_ITEMS
 * (bumped there for the identical symptom): a whole-tree GetLayout fetch
 * flattens *every* item across *every* submenu level into one array, and
 * dbusmenu_parse_node() silently stops recursing once this is hit -- no
 * error, just a menu quietly missing its later entries. Real menu-heavy
 * apps (LibreOffice, GIMP, Blender) sum well past 512 once every submenu
 * is counted. */
#define DBUSMENU_MAX_ITEMS 4096

typedef struct {
    char label[128];
    GdkPixbuf *icon; /* owned; NULL = no icon for this item */
    int is_separator;
    int enabled;
    int toggle;  /* 0 none, 1 checkmark, 2 radio */
    int checked;
} DbusMenuItem;

/* Flattens parent_id's subtree into parallel out_items[]/out_ids[]/
 * out_depth[] arrays (out_depth[i] = item i's nesting depth relative to
 * parent_id). Returns the item count, or -1 on any failure (no dbus, no
 * reply, timeout, no such busname/path). Blocking: AboutToShow +
 * GetLayout round trips on the caller's thread, 200ms allowed each --
 * for one-shot callers (--menu) that have nothing else to do meanwhile.
 * Must not overlap a dbusmenu_fetch_async() in flight (it returns -1
 * then); the two share one connection and one parser. */
int dbusmenu_fetch(const char *busname, const char *path, int32_t parent_id, int32_t depth, DbusMenuItem *out_items,
                    int *out_ids, int *out_depth, int max_items);

/* Called once with the item count (or -1 on failure, same meaning as
 * dbusmenu_fetch()'s return) when an async fetch settles. The out_*
 * arrays are populated by then and stay the caller's to free icons
 * from; they must not be read before this runs. */
typedef void (*DbusMenuFetchDoneFn)(int n, void *user_data);

/* dbusmenu_fetch() without the blocking: the same AboutToShow +
 * GetLayout sequence (plus one pair per lazy submenu), driven from the
 * GLib main loop, so a slow or hung app never stalls typing. Parsing
 * and icon resolution still happen on the main thread when each reply
 * lands, exactly as the synchronous path does them -- only the waiting
 * moved. Returns FALSE without calling done when the fetch cannot even
 * start (no D-Bus at all, or another async fetch already in flight --
 * one at a time, the caller queues); otherwise done runs exactly once,
 * possibly before this returns if every send fails outright. */
gboolean dbusmenu_fetch_async(const char *busname, const char *path, int32_t parent_id, int32_t depth,
                              DbusMenuItem *out_items, int *out_ids, int *out_depth, int max_items,
                              DbusMenuFetchDoneFn done, void *user_data);

/* Frees every item's icon (if any) -- call once done with an array
 * dbusmenu_fetch() populated. */
void dbusmenu_free_item_icons(DbusMenuItem *items, int n);

/* Fire-and-forget DBusMenu Event(id, "clicked", <int32 0>, 0) -- the
 * same effect as activating that item for real in the exporting app's
 * own menu. */
void dbusmenu_send_event(const char *busname, const char *path, int32_t id);

#endif
