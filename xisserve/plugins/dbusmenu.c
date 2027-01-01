/*
 * dbusmenu.c - see dbusmenu.h. Ported from xispanel/dbusmenu.c (that
 * file's own header comment has the full wire-protocol reasoning this
 * doesn't repeat) -- same dlopen'd-libdbus-1-independently philosophy
 * (own dlopen(), own symbol table, own session-bus connection, never
 * linked at build time; see the Makefile's HAVE_DBUS block and
 * dbusmenu_stub.c for what a system without libdbus-1-dev gets instead).
 */
#include "dbusmenu.h"
#include "../xisserve.h"

#include <dbus/dbus.h>

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define DBUSMENU_IFACE "com.canonical.dbusmenu"
#define DBUSMENU_CALL_TIMEOUT_MS 200
/* Cap on a single item's icon-data payload (raw embedded PNG bytes) --
 * generous for a menu icon (real ones are a few KB at most) while still
 * bounding how much a misbehaving app could make us buffer for one icon.
 * Buffered on the stack inside the (recursive) dbusmenu_parse_node(), so
 * this also has to stay small enough that deep nesting can't blow the
 * stack -- static, not stack-allocated, for exactly that reason (see
 * the xispanel original). */
#define DBUSMENU_ICON_DATA_MAX (32 * 1024)

static void *g_libdbus = NULL;
static int g_load_attempted = 0;
static DBusConnection *g_conn = NULL;

static void (*p_dbus_error_init)(DBusError *);
static void (*p_dbus_error_free)(DBusError *);
static dbus_bool_t (*p_dbus_error_is_set)(const DBusError *);
static DBusConnection *(*p_dbus_bus_get)(DBusBusType, DBusError *);
static DBusMessage *(*p_dbus_message_new_method_call)(const char *, const char *, const char *, const char *);
static void (*p_dbus_message_unref)(DBusMessage *);
static DBusMessage *(*p_dbus_connection_send_with_reply_and_block)(DBusConnection *, DBusMessage *, int, DBusError *);
static dbus_bool_t (*p_dbus_connection_send_with_reply)(DBusConnection *, DBusMessage *, DBusPendingCall **, int);
static dbus_bool_t (*p_dbus_connection_read_write_dispatch)(DBusConnection *, int);
static DBusDispatchStatus (*p_dbus_connection_dispatch)(DBusConnection *);
static dbus_bool_t (*p_dbus_pending_call_set_notify)(DBusPendingCall *, DBusPendingCallNotifyFunction, void *,
                                                     DBusFreeFunction);
static void (*p_dbus_pending_call_cancel)(DBusPendingCall *);
static void (*p_dbus_pending_call_unref)(DBusPendingCall *);
static DBusMessage *(*p_dbus_pending_call_steal_reply)(DBusPendingCall *);
static int (*p_dbus_message_get_type)(DBusMessage *);
static dbus_bool_t (*p_dbus_connection_send)(DBusConnection *, DBusMessage *, dbus_uint32_t *);
static void (*p_dbus_connection_flush)(DBusConnection *);
static dbus_bool_t (*p_dbus_message_iter_init)(DBusMessage *, DBusMessageIter *);
static dbus_bool_t (*p_dbus_message_iter_next)(DBusMessageIter *);
static int (*p_dbus_message_iter_get_arg_type)(DBusMessageIter *);
static void (*p_dbus_message_iter_recurse)(DBusMessageIter *, DBusMessageIter *);
static void (*p_dbus_message_iter_get_basic)(DBusMessageIter *, void *);
static void (*p_dbus_message_iter_init_append)(DBusMessage *, DBusMessageIter *);
static dbus_bool_t (*p_dbus_message_iter_append_basic)(DBusMessageIter *, int, const void *);
static dbus_bool_t (*p_dbus_message_iter_open_container)(DBusMessageIter *, int, const char *, DBusMessageIter *);
static dbus_bool_t (*p_dbus_message_iter_close_container)(DBusMessageIter *, DBusMessageIter *);

#define LOAD_SYM(name)                                                                                               \
    do {                                                                                                             \
        *(void **)(&p_##name) = dlsym(g_libdbus, #name);                                                            \
        if (!p_##name) {                                                                                             \
            fprintf(stderr, "xisserve: dbusmenu: symbol '%s' missing from libdbus-1, disabling\n", #name);          \
            return 0;                                                                                                \
        }                                                                                                            \
    } while (0)

static int dbusmenu_load_symbols(void)
{
    LOAD_SYM(dbus_error_init);
    LOAD_SYM(dbus_error_free);
    LOAD_SYM(dbus_error_is_set);
    LOAD_SYM(dbus_bus_get);
    LOAD_SYM(dbus_message_new_method_call);
    LOAD_SYM(dbus_message_unref);
    LOAD_SYM(dbus_connection_send_with_reply_and_block);
    LOAD_SYM(dbus_connection_send_with_reply);
    LOAD_SYM(dbus_connection_read_write_dispatch);
    LOAD_SYM(dbus_connection_dispatch);
    LOAD_SYM(dbus_pending_call_set_notify);
    LOAD_SYM(dbus_pending_call_cancel);
    LOAD_SYM(dbus_pending_call_unref);
    LOAD_SYM(dbus_pending_call_steal_reply);
    LOAD_SYM(dbus_message_get_type);
    LOAD_SYM(dbus_connection_send);
    LOAD_SYM(dbus_connection_flush);
    LOAD_SYM(dbus_message_iter_init);
    LOAD_SYM(dbus_message_iter_next);
    LOAD_SYM(dbus_message_iter_get_arg_type);
    LOAD_SYM(dbus_message_iter_recurse);
    LOAD_SYM(dbus_message_iter_get_basic);
    LOAD_SYM(dbus_message_iter_init_append);
    LOAD_SYM(dbus_message_iter_append_basic);
    LOAD_SYM(dbus_message_iter_open_container);
    LOAD_SYM(dbus_message_iter_close_container);
    return 1;
}

static int dbusmenu_ensure_connected(void)
{
    if (g_conn) {
        return 1;
    }
    if (g_load_attempted) {
        return 0;
    }
    g_load_attempted = 1;

    g_libdbus = dlopen("libdbus-1.so.3", RTLD_NOW | RTLD_GLOBAL);
    if (!g_libdbus) {
        g_libdbus = dlopen("libdbus-1.so", RTLD_NOW | RTLD_GLOBAL);
    }
    if (!g_libdbus) {
        return 0;
    }
    if (!dbusmenu_load_symbols()) {
        dlclose(g_libdbus);
        g_libdbus = NULL;
        return 0;
    }

    DBusError err;
    p_dbus_error_init(&err);
    g_conn = p_dbus_bus_get(DBUS_BUS_SESSION, &err);
    if (p_dbus_error_is_set(&err)) {
        fprintf(stderr, "xisserve: dbusmenu: could not connect to session bus (%s)\n", err.message);
        p_dbus_error_free(&err);
    }
    return g_conn != NULL;
}

/* icon-data is a raw embedded image file (PNG in every real
 * implementation seen), decoded straight from memory via GdkPixbufLoader
 * -- no temp file needed (unlike the Imlib2-based xispanel original,
 * which has no from-memory entry point). Scaled to XISSERVE_ICON_PX so
 * every result row's icon column lines up regardless of what size the
 * exporting app embedded. */
static GdkPixbuf *decode_icon_data(const unsigned char *data, int len)
{
    if (!data || len <= 0) {
        return NULL;
    }
    GdkPixbufLoader *loader = gdk_pixbuf_loader_new();
    GdkPixbuf *result = NULL;
    if (gdk_pixbuf_loader_write(loader, data, (gsize)len, NULL) && gdk_pixbuf_loader_close(loader, NULL)) {
        GdkPixbuf *decoded = gdk_pixbuf_loader_get_pixbuf(loader); /* owned by loader */
        if (decoded) {
            result = gdk_pixbuf_scale_simple(decoded, XISSERVE_ICON_PX, XISSERVE_ICON_PX, GDK_INTERP_BILINEAR);
        }
    }
    g_object_unref(loader);
    return result;
}

/* Recursively flattens one (ia{sv}av) node (already positioned at a
 * DBUS_TYPE_VARIANT wrapping that struct) into out_items[]/out_ids[]/
 * out_depth[], recording each item's nesting depth (relative to the
 * subtree's own root) rather than baking it into the label. Skips
 * invisible items and their entire subtree; disabled items are still
 * listed (globalmenu.c filters those out of search results itself). */
static void dbusmenu_parse_node(DBusMessageIter *variant_iter, int depth, DbusMenuItem *out_items, int *out_ids,
                                 int *out_depth, int *out_has_submenu, int max_items, int *n)
{
    if (*n >= max_items) {
        return;
    }
    /* Two recurses, not one: the first lands *at* the (ia{sv}av) struct
     * the variant wraps (its arg type, not inside its fields yet); the
     * second actually enters that struct to reach its fields (id, then
     * props, then children). */
    DBusMessageIter node_struct, node;
    p_dbus_message_iter_recurse(variant_iter, &node_struct);
    p_dbus_message_iter_recurse(&node_struct, &node);

    int32_t id = 0;
    if (p_dbus_message_iter_get_arg_type(&node) == DBUS_TYPE_INT32) {
        p_dbus_message_iter_get_basic(&node, &id);
    }
    p_dbus_message_iter_next(&node);

    char label[128] = "";
    char icon_name[256] = "";
    static unsigned char icon_data[DBUSMENU_ICON_DATA_MAX];
    int icon_data_len = 0;
    int is_separator = 0, enabled = 1, visible = 1, declares_submenu = 0;
    int toggle = 0, checked = 0;   /* toggle-type/toggle-state */
    if (p_dbus_message_iter_get_arg_type(&node) == DBUS_TYPE_ARRAY) {
        DBusMessageIter props;
        p_dbus_message_iter_recurse(&node, &props);
        while (p_dbus_message_iter_get_arg_type(&props) == DBUS_TYPE_DICT_ENTRY) {
            DBusMessageIter entry;
            p_dbus_message_iter_recurse(&props, &entry);
            const char *key = NULL;
            if (p_dbus_message_iter_get_arg_type(&entry) == DBUS_TYPE_STRING) {
                p_dbus_message_iter_get_basic(&entry, &key);
            }
            p_dbus_message_iter_next(&entry);
            if (key && p_dbus_message_iter_get_arg_type(&entry) == DBUS_TYPE_VARIANT) {
                DBusMessageIter val;
                p_dbus_message_iter_recurse(&entry, &val);
                int vt = p_dbus_message_iter_get_arg_type(&val);
                if (!strcmp(key, "label") && vt == DBUS_TYPE_STRING) {
                    const char *s = NULL;
                    p_dbus_message_iter_get_basic(&val, &s);
                    /* DBusMenu labels use "_" for mnemonics (like GTK) --
                     * stripped, xisserve has no keyboard-mnemonic
                     * underline rendering to hook it up to anyway. */
                    if (s) {
                        size_t o = 0;
                        for (size_t j = 0; s[j] && o + 1 < sizeof(label); j++) {
                            if (s[j] != '_') {
                                label[o++] = s[j];
                            }
                        }
                        label[o] = 0;
                    }
                } else if (!strcmp(key, "type") && vt == DBUS_TYPE_STRING) {
                    const char *s = NULL;
                    p_dbus_message_iter_get_basic(&val, &s);
                    if (s && !strcmp(s, "separator")) {
                        is_separator = 1;
                    }
                } else if (!strcmp(key, "enabled") && vt == DBUS_TYPE_BOOLEAN) {
                    dbus_bool_t b = TRUE;
                    p_dbus_message_iter_get_basic(&val, &b);
                    enabled = b;
                } else if (!strcmp(key, "visible") && vt == DBUS_TYPE_BOOLEAN) {
                    dbus_bool_t b = TRUE;
                    p_dbus_message_iter_get_basic(&val, &b);
                    visible = b;
                } else if (!strcmp(key, "children-display") && vt == DBUS_TYPE_STRING) {
                    const char *s = NULL;
                    p_dbus_message_iter_get_basic(&val, &s);
                    if (s && !strcmp(s, "submenu")) {
                        declares_submenu = 1;
                    }
                } else if (!strcmp(key, "toggle-type") && vt == DBUS_TYPE_STRING) {
                    const char *s = NULL;
                    p_dbus_message_iter_get_basic(&val, &s);
                    if (s && !strcmp(s, "checkmark"))
                        toggle = 1;
                    else if (s && !strcmp(s, "radio"))
                        toggle = 2;
                } else if (!strcmp(key, "toggle-state") && vt == DBUS_TYPE_INT32) {
                    int32_t v = 0;
                    p_dbus_message_iter_get_basic(&val, &v);
                    checked = v == 1;
                } else if (!strcmp(key, "icon-name") && vt == DBUS_TYPE_STRING) {
                    const char *s = NULL;
                    p_dbus_message_iter_get_basic(&val, &s);
                    if (s) {
                        snprintf(icon_name, sizeof(icon_name), "%s", s);
                    }
                } else if (!strcmp(key, "icon-data") && vt == DBUS_TYPE_ARRAY) {
                    DBusMessageIter bytes;
                    p_dbus_message_iter_recurse(&val, &bytes);
                    icon_data_len = 0;
                    while (p_dbus_message_iter_get_arg_type(&bytes) == DBUS_TYPE_BYTE &&
                           icon_data_len < DBUSMENU_ICON_DATA_MAX) {
                        unsigned char b;
                        p_dbus_message_iter_get_basic(&bytes, &b);
                        icon_data[icon_data_len++] = b;
                        if (!p_dbus_message_iter_next(&bytes)) {
                            break;
                        }
                    }
                }
            }
            if (!p_dbus_message_iter_next(&props)) {
                break;
            }
        }
        p_dbus_message_iter_next(&node);
    }

    if (visible) {
        DbusMenuItem *mi = &out_items[*n];
        memset(mi, 0, sizeof(*mi));
        mi->is_separator = is_separator;
        mi->enabled = enabled;
        mi->toggle = toggle;
        mi->checked = checked;
        if (!is_separator) {
            snprintf(mi->label, sizeof(mi->label), "%s", label);
            /* icon-data (an embedded image) wins over icon-name (a
             * themed name to resolve) when an item somehow has both --
             * an app that bothered to embed actual pixel data
             * presumably wants exactly that rendered, not a theme's
             * substitute. */
            if (icon_data_len > 0) {
                mi->icon = decode_icon_data(icon_data, icon_data_len);
            }
            if (!mi->icon && icon_name[0]) {
                mi->icon = xisserve_resolve_icon(icon_name, XISSERVE_ICON_PX);
            }
        }
        out_ids[*n] = id;
        out_depth[*n] = depth;
        out_has_submenu[*n] = declares_submenu;
        (*n)++;
    }

    /* Third field: av (array of variant), each wrapping a child node --
     * present (possibly empty) whether or not this item has visible
     * children; recurse only if actually visible, matching the skip
     * above. An item can declare children-display=submenu and still land
     * here with zero actual children -- servers that populate a submenu
     * lazily (Electron's, at least) only do it in response to that
     * specific item's own AboutToShow, which a single recursive
     * GetLayout never sends; dbusmenu_fetch() checks out_has_submenu
     * after this returns and resolves any such item with its own
     * AboutToShow+GetLayout round trip. */
    if (visible && p_dbus_message_iter_get_arg_type(&node) == DBUS_TYPE_ARRAY) {
        DBusMessageIter children;
        p_dbus_message_iter_recurse(&node, &children);
        while (p_dbus_message_iter_get_arg_type(&children) == DBUS_TYPE_VARIANT && *n < max_items) {
            dbusmenu_parse_node(&children, depth + 1, out_items, out_ids, out_depth, out_has_submenu, max_items, n);
            if (!p_dbus_message_iter_next(&children)) {
                break;
            }
        }
    }
}

void dbusmenu_free_item_icons(DbusMenuItem *items, int n)
{
    for (int i = 0; i < n; i++) {
        if (items[i].icon) {
            g_object_unref(items[i].icon);
            items[i].icon = NULL;
        }
    }
}

static gboolean dbusmenu_async_in_flight(void);
static void async_notify(DBusPendingCall *pending, void *data);

/* Many real DBusMenu servers (GIMP/GTK2-era apps via appmenu-gtk-module,
 * Electron/Chromium apps like VSCodium) only populate a submenu's children
 * lazily, in response to this call naming the item about to be displayed;
 * without it GetLayout can return that item with an empty (or absent)
 * child list even though it really has one. The reply's "needUpdateLayout"
 * bool is ignored -- we're about to call GetLayout right after regardless,
 * so there is nothing to act on differently either way. Servers that don't
 * implement AboutToShow at all just error the call, which is harmless:
 * fall through to GetLayout unchanged. */
static DBusMessage *build_about_to_show(const char *busname, const char *path, int32_t parent_id)
{
    DBusMessage *msg = p_dbus_message_new_method_call(busname, path, DBUSMENU_IFACE, "AboutToShow");
    if (!msg) {
        return NULL;
    }
    DBusMessageIter it;
    p_dbus_message_iter_init_append(msg, &it);
    p_dbus_message_iter_append_basic(&it, DBUS_TYPE_INT32, &parent_id);
    return msg;
}

static DBusMessage *build_get_layout(const char *busname, const char *path, int32_t parent_id, int32_t depth)
{
    DBusMessage *msg = p_dbus_message_new_method_call(busname, path, DBUSMENU_IFACE, "GetLayout");
    if (!msg) {
        return NULL;
    }
    DBusMessageIter it, str_arr;
    p_dbus_message_iter_init_append(msg, &it);
    p_dbus_message_iter_append_basic(&it, DBUS_TYPE_INT32, &parent_id);
    p_dbus_message_iter_append_basic(&it, DBUS_TYPE_INT32, &depth);
    p_dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "s", &str_arr);
    p_dbus_message_iter_close_container(&it, &str_arr);
    return msg;
}

/* Flattens one GetLayout reply into the out_* arrays. The caller keeps
 * owning (and unreffing) the reply; an error reply never reaches here. */
static int parse_layout_reply(DBusMessage *reply, DbusMenuItem *out_items, int *out_ids, int *out_depth,
                              int *out_has_submenu, int max_items)
{
    int n = 0;
    DBusMessageIter rit;
    if (p_dbus_message_iter_init(reply, &rit) && p_dbus_message_iter_get_arg_type(&rit) == DBUS_TYPE_UINT32) {
        p_dbus_message_iter_next(&rit); /* skip revision */
        if (p_dbus_message_iter_get_arg_type(&rit) == DBUS_TYPE_STRUCT) {
            /* dbusmenu_parse_node() expects a variant-wrapped struct
             * (that's the shape every *child* comes in); the top-level
             * reply's struct isn't itself variant-wrapped, but its own
             * children (what we actually want -- the root item is just
             * an unlabeled container) are, via the same av field every
             * node has. Walk into the root struct by hand once to reach
             * them. */
            DBusMessageIter root;
            p_dbus_message_iter_recurse(&rit, &root); /* now at field 1: id */
            p_dbus_message_iter_next(&root);          /* now at field 2: props dict (a{sv}) */
            if (p_dbus_message_iter_get_arg_type(&root) == DBUS_TYPE_ARRAY) {
                p_dbus_message_iter_next(&root); /* now at field 3: children (av) */
            }
            if (p_dbus_message_iter_get_arg_type(&root) == DBUS_TYPE_ARRAY) {
                DBusMessageIter children;
                p_dbus_message_iter_recurse(&root, &children);
                while (p_dbus_message_iter_get_arg_type(&children) == DBUS_TYPE_VARIANT && n < max_items) {
                    dbusmenu_parse_node(&children, 0, out_items, out_ids, out_depth, out_has_submenu, max_items, &n);
                    if (!p_dbus_message_iter_next(&children)) {
                        break;
                    }
                }
            }
        }
    }
    return n;
}

/* One item's own subtree, used only to resolve a single lazy submenu
 * found by the expansion pass -- kept well under DBUSMENU_MAX_ITEMS
 * since it only ever needs to hold one submenu's worth of items, not a
 * whole tree. */
#define DBUSMENU_EXPAND_MAX 512

/* Some servers (Electron's DBusMenu implementation, at least --
 * confirmed live against VSCodium) only populate a submenu's children
 * in response to *that specific item's* own AboutToShow, no matter
 * how the root request was made -- a single recursive GetLayout(0,-1)
 * comes back with every "children-display":"submenu" item present but
 * empty. Both fetch paths below resolve each such item with its own
 * AboutToShow+GetLayout and splice the result in at its place,
 * repeating since a freshly spliced-in item can itself be another lazy
 * submenu, until nothing lazy is left or max_items is reached. This
 * finds the next item still needing that; -1 when none does. */
static int find_lazy_submenu(const int *has_submenu, const int *out_depth, int n)
{
    for (int i = 0; i < n; i++) {
        int has_children = (i + 1 < n) && out_depth[i + 1] > out_depth[i];
        if (has_submenu[i] && !has_children)
            return i;
    }
    return -1;
}

/* Splices sub_* in right after item i (its children), truncating to
 * the room left under max_items and freeing the icons of whatever did
 * not fit. The caller has already cleared has_submenu[i]. */
static void splice_expansion(DbusMenuItem *out_items, int *out_ids, int *out_depth, int *has_submenu, int max_items,
                             int *n_io, int i, DbusMenuItem *sub_items, const int *sub_ids, const int *sub_depth,
                             const int *sub_has, int sub_n)
{
    int n = *n_io;
    int room = max_items - n;
    if (sub_n > room) {
        dbusmenu_free_item_icons(&sub_items[room], sub_n - room);
        sub_n = room;
    }
    if (sub_n <= 0)
        return;
    int base_depth = out_depth[i] + 1;
    int at = i + 1;
    size_t tail = (size_t)(n - at);
    memmove(&out_items[at + sub_n], &out_items[at], tail * sizeof(*out_items));
    memmove(&out_ids[at + sub_n], &out_ids[at], tail * sizeof(*out_ids));
    memmove(&out_depth[at + sub_n], &out_depth[at], tail * sizeof(*out_depth));
    memmove(&has_submenu[at + sub_n], &has_submenu[at], tail * sizeof(*has_submenu));
    for (int j = 0; j < sub_n; j++) {
        out_items[at + j] = sub_items[j];
        out_ids[at + j] = sub_ids[j];
        out_depth[at + j] = sub_depth[j] + base_depth;
        has_submenu[at + j] = sub_has[j];
    }
    *n_io = n + sub_n;
}

/* ---- synchronous fetch (--menu) --------------------------------------- */

static void dbusmenu_about_to_show(const char *busname, const char *path, int32_t parent_id)
{
    DBusMessage *msg = build_about_to_show(busname, path, parent_id);
    if (!msg) {
        return;
    }
    DBusError err;
    p_dbus_error_init(&err);
    DBusMessage *reply = p_dbus_connection_send_with_reply_and_block(g_conn, msg, DBUSMENU_CALL_TIMEOUT_MS, &err);
    p_dbus_message_unref(msg);
    if (p_dbus_error_is_set(&err)) {
        p_dbus_error_free(&err);
    }
    if (reply) {
        p_dbus_message_unref(reply);
    }
}

/* The actual GetLayout round trip + flattening, no AboutToShow and no
 * lazy-submenu expansion -- dbusmenu_fetch() below is the public entry
 * point and does both around this. */
static int dbusmenu_fetch_one(const char *busname, const char *path, int32_t parent_id, int32_t depth,
                               DbusMenuItem *out_items, int *out_ids, int *out_depth, int *out_has_submenu,
                               int max_items)
{
    DBusMessage *msg = build_get_layout(busname, path, parent_id, depth);
    if (!msg) {
        return -1;
    }
    DBusError err;
    p_dbus_error_init(&err);
    DBusMessage *reply = p_dbus_connection_send_with_reply_and_block(g_conn, msg, DBUSMENU_CALL_TIMEOUT_MS, &err);
    p_dbus_message_unref(msg);
    if (p_dbus_error_is_set(&err)) {
        p_dbus_error_free(&err);
        return -1;
    }
    if (!reply) {
        return -1;
    }
    int n = parse_layout_reply(reply, out_items, out_ids, out_depth, out_has_submenu, max_items);
    p_dbus_message_unref(reply);
    return n;
}

int dbusmenu_fetch(const char *busname, const char *path, int32_t parent_id, int32_t depth, DbusMenuItem *out_items,
                    int *out_ids, int *out_depth, int max_items)
{
    if (dbusmenu_async_in_flight() || !dbusmenu_ensure_connected()) {
        return -1;
    }

    dbusmenu_about_to_show(busname, path, parent_id);

    int has_submenu[DBUSMENU_MAX_ITEMS];
    int n = dbusmenu_fetch_one(busname, path, parent_id, depth, out_items, out_ids, out_depth, has_submenu, max_items);
    if (n <= 0 || depth >= 0) {
        /* depth >= 0 asked for a bounded number of levels on purpose; an
         * item stopping short of its own children there is the requested
         * shape, not a lazy server -- only an unbounded (depth<0) fetch
         * can tell the two apart. */
        return n;
    }

    int i;
    while (n < max_items && (i = find_lazy_submenu(has_submenu, out_depth, n)) >= 0) {
        dbusmenu_about_to_show(busname, path, out_ids[i]);
        DbusMenuItem sub_items[DBUSMENU_EXPAND_MAX];
        int sub_ids[DBUSMENU_EXPAND_MAX], sub_depth[DBUSMENU_EXPAND_MAX], sub_has[DBUSMENU_EXPAND_MAX];
        int sub_n = dbusmenu_fetch_one(busname, path, out_ids[i], -1, sub_items, sub_ids, sub_depth, sub_has,
                                        DBUSMENU_EXPAND_MAX);
        has_submenu[i] = 0; /* resolved either way -- an empty reply really is an empty menu */
        if (sub_n > 0)
            splice_expansion(out_items, out_ids, out_depth, has_submenu, max_items, &n, i, sub_items, sub_ids,
                             sub_depth, sub_has, sub_n);
    }
    return n;
}

/* ---- asynchronous fetch (search plugin) --------------------------------
 *
 * The same sequence as dbusmenu_fetch(), one round trip at a time, so
 * the launcher never waits on another app: each call goes out with
 * dbus_connection_send_with_reply() and the reply is picked up from a
 * short GLib timeout that pumps the connection. Polling rather than
 * libdbus's watch/timeout main-loop integration on purpose: that
 * integration takes over the connection's dispatch (which the
 * synchronous --menu path and Event sends also use), while a 5ms pump
 * that exists only while a fetch is in flight is contained and costs
 * nothing at idle. It also means libdbus's own per-call timeout never
 * expires here -- without timeout functions registered, nothing fires
 * it -- so each call carries its own deadline below: past it, the
 * pending call is cancelled (its notify then never runs and a late
 * reply is ignored) and the sequence moves on exactly as the
 * synchronous path moves on from a timed-out call. Parsing and icon
 * resolution stay on the main thread when a reply lands; a worker
 * thread would have to touch the icon-theme cache, which is not
 * thread-safe. */

#define DBUSMENU_ASYNC_PUMP_MS 5

typedef struct {
    char busname[128];
    char path[128];
    int32_t parent_id;
    int32_t depth;
    DbusMenuItem *items;
    int *ids;
    int *depths;
    int max_items;
    int n;
    int *has_submenu;
    DbusMenuItem *sub_items;
    int *sub_ids;
    int *sub_depths;
    int *sub_has;
    int expand_idx;
    enum { ASYNC_ABOUT, ASYNC_LAYOUT, ASYNC_EXPAND_ABOUT, ASYNC_EXPAND_LAYOUT } step;
    DBusPendingCall *pending;
    gint64 deadline_us;
    int gen; /* tells a leftover pump tick apart from a newer fetch */
    DbusMenuFetchDoneFn done;
    void *user_data;
} AsyncFetch;

static AsyncFetch *g_async;
static int g_async_gen;

static gboolean dbusmenu_async_in_flight(void)
{
    return g_async != NULL;
}

static void async_finish(AsyncFetch *f, int n)
{
    if (g_async == f)
        g_async = NULL;
    if (f->pending) {
        p_dbus_pending_call_cancel(f->pending);
        p_dbus_pending_call_unref(f->pending);
    }
    DbusMenuFetchDoneFn done = f->done;
    void *user_data = f->user_data;
    g_free(f->has_submenu);
    g_free(f->sub_items);
    g_free(f->sub_ids);
    g_free(f->sub_depths);
    g_free(f->sub_has);
    g_free(f);
    /* Last: done may start the next fetch straight away. */
    done(n, user_data);
}

/* Sends one call of the sequence. FALSE when it could not even go out
 * (no memory, dead connection) -- the caller then advances with a NULL
 * reply, which is the same shape a timeout takes. */
static gboolean async_send(AsyncFetch *f, DBusMessage *msg)
{
    if (!msg)
        return FALSE;
    DBusPendingCall *pending = NULL;
    /* -1: no libdbus timeout; the deadline below is the timeout. */
    dbus_bool_t ok = p_dbus_connection_send_with_reply(g_conn, msg, &pending, -1);
    p_dbus_message_unref(msg);
    if (!ok || !pending)
        return FALSE;
    f->pending = pending;
    f->deadline_us = g_get_monotonic_time() + DBUSMENU_CALL_TIMEOUT_MS * 1000;
    p_dbus_pending_call_set_notify(pending, async_notify, f, NULL);
    return TRUE;
}

/* One call of the sequence settled: `reply` is owned here, NULL on
 * timeout/send failure, an error message when the app refused. Loops
 * instead of recursing when the next send fails outright, so a dead
 * connection unwinds in one frame however many lazy submenus there
 * were left. */
static void async_advance(AsyncFetch *f, DBusMessage *reply)
{
    for (;;) {
        if (f->step == ASYNC_ABOUT || f->step == ASYNC_EXPAND_ABOUT) {
            /* AboutToShow's reply (or lack of one) changes nothing:
             * GetLayout follows regardless, as in the sync path. */
            if (reply)
                p_dbus_message_unref(reply);
            int32_t pid = f->step == ASYNC_ABOUT ? f->parent_id : f->ids[f->expand_idx];
            int32_t dep = f->step == ASYNC_ABOUT ? f->depth : -1;
            f->step = f->step == ASYNC_ABOUT ? ASYNC_LAYOUT : ASYNC_EXPAND_LAYOUT;
            if (async_send(f, build_get_layout(f->busname, f->path, pid, dep)))
                return;
            reply = NULL;
            continue;
        }
        if (f->step == ASYNC_LAYOUT) {
            if (!reply || p_dbus_message_get_type(reply) == DBUS_MESSAGE_TYPE_ERROR) {
                if (reply)
                    p_dbus_message_unref(reply);
                async_finish(f, -1);
                return;
            }
            f->n = parse_layout_reply(reply, f->items, f->ids, f->depths, f->has_submenu, f->max_items);
            p_dbus_message_unref(reply);
            reply = NULL;
            if (f->n <= 0 || f->depth >= 0) {
                async_finish(f, f->n);
                return;
            }
        } else { /* ASYNC_EXPAND_LAYOUT */
            int sub_n = -1;
            if (reply && p_dbus_message_get_type(reply) != DBUS_MESSAGE_TYPE_ERROR)
                sub_n = parse_layout_reply(reply, f->sub_items, f->sub_ids, f->sub_depths, f->sub_has,
                                           DBUSMENU_EXPAND_MAX);
            if (reply)
                p_dbus_message_unref(reply);
            reply = NULL;
            f->has_submenu[f->expand_idx] = 0; /* resolved either way */
            if (sub_n > 0)
                splice_expansion(f->items, f->ids, f->depths, f->has_submenu, f->max_items, &f->n, f->expand_idx,
                                 f->sub_items, f->sub_ids, f->sub_depths, f->sub_has, sub_n);
        }
        int i = f->n < f->max_items ? find_lazy_submenu(f->has_submenu, f->depths, f->n) : -1;
        if (i < 0) {
            async_finish(f, f->n);
            return;
        }
        f->expand_idx = i;
        f->step = ASYNC_EXPAND_ABOUT;
        if (async_send(f, build_about_to_show(f->busname, f->path, f->ids[i])))
            return;
        reply = NULL; /* AboutToShow never went out: still try its GetLayout */
    }
}

static void async_notify(DBusPendingCall *pending, void *data)
{
    AsyncFetch *f = data;
    DBusMessage *reply = p_dbus_pending_call_steal_reply(pending);
    if (f->pending == pending)
        f->pending = NULL;
    p_dbus_pending_call_unref(pending);
    async_advance(f, reply);
}

static gboolean async_pump(gpointer data)
{
    int gen = GPOINTER_TO_INT(data);
    if (!g_async || g_async->gen != gen)
        return FALSE; /* settled already, or a newer fetch owns the pump */
    AsyncFetch *f = g_async;
    p_dbus_connection_read_write_dispatch(g_conn, 0);
    while (g_async == f && p_dbus_connection_dispatch(g_conn) == DBUS_DISPATCH_DATA_REMAINS) {
    }
    if (g_async != f)
        return FALSE; /* the notify finished this fetch (and may have started another) */
    if (f->pending && g_get_monotonic_time() >= f->deadline_us) {
        DBusPendingCall *pending = f->pending;
        f->pending = NULL;
        p_dbus_pending_call_cancel(pending);
        p_dbus_pending_call_unref(pending);
        async_advance(f, NULL);
    }
    return g_async == f;
}

gboolean dbusmenu_fetch_async(const char *busname, const char *path, int32_t parent_id, int32_t depth,
                              DbusMenuItem *out_items, int *out_ids, int *out_depth, int max_items,
                              DbusMenuFetchDoneFn done, void *user_data)
{
    if (g_async || !dbusmenu_ensure_connected())
        return FALSE;
    AsyncFetch *f = g_new0(AsyncFetch, 1);
    g_strlcpy(f->busname, busname, sizeof(f->busname));
    g_strlcpy(f->path, path, sizeof(f->path));
    f->parent_id = parent_id;
    f->depth = depth;
    f->items = out_items;
    f->ids = out_ids;
    f->depths = out_depth;
    f->max_items = max_items;
    f->has_submenu = g_new(int, max_items);
    f->sub_items = g_new(DbusMenuItem, DBUSMENU_EXPAND_MAX);
    f->sub_ids = g_new(int, DBUSMENU_EXPAND_MAX);
    f->sub_depths = g_new(int, DBUSMENU_EXPAND_MAX);
    f->sub_has = g_new(int, DBUSMENU_EXPAND_MAX);
    f->step = ASYNC_ABOUT;
    f->gen = ++g_async_gen;
    f->done = done;
    f->user_data = user_data;
    g_async = f;
    g_timeout_add(DBUSMENU_ASYNC_PUMP_MS, async_pump, GINT_TO_POINTER(f->gen));
    if (!async_send(f, build_about_to_show(busname, path, parent_id)))
        async_advance(f, NULL);
    return TRUE;
}

/* Fire-and-forget DBusMenu Event(id, "clicked", <int32 0>, timestamp) --
 * nothing here waits for or cares about a reply. */
void dbusmenu_send_event(const char *busname, const char *path, int32_t id)
{
    if (!dbusmenu_ensure_connected()) {
        return;
    }
    DBusMessage *msg = p_dbus_message_new_method_call(busname, path, DBUSMENU_IFACE, "Event");
    if (!msg) {
        return;
    }
    DBusMessageIter it, variant;
    p_dbus_message_iter_init_append(msg, &it);
    p_dbus_message_iter_append_basic(&it, DBUS_TYPE_INT32, &id);
    const char *event_id = "clicked";
    p_dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &event_id);
    p_dbus_message_iter_open_container(&it, DBUS_TYPE_VARIANT, "i", &variant);
    int32_t dummy = 0;
    p_dbus_message_iter_append_basic(&variant, DBUS_TYPE_INT32, &dummy);
    p_dbus_message_iter_close_container(&it, &variant);
    dbus_uint32_t timestamp = 0;
    p_dbus_message_iter_append_basic(&it, DBUS_TYPE_UINT32, &timestamp);
    p_dbus_connection_send(g_conn, msg, NULL);
    /* Flush now: the caller may exit right after this (xisserve --menu
     * does), and a queued-but-unsent Event would die with the process --
     * the click that opened the menu the first time doing nothing. */
    p_dbus_connection_flush(g_conn);
    p_dbus_message_unref(msg);
}
