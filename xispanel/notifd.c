/*
 * notifd.c - minimal org.freedesktop.Notifications server, same dlopen'd-
 * libdbus-1 philosophy as mpris.c/sni.c (optional at runtime, never
 * linked -- see mpris.c's header comment for why).
 *
 * Unlike sni.c's StatusNotifierWatcher (which has a real multi-host
 * model -- xispanel can attach as a "second host" alongside an existing
 * tray), the Notifications spec has exactly one owner: whichever process
 * holds the well-known bus name is the only one that will ever receive a
 * Notify() call. So this checks NameHasOwner once at startup (same
 * technique sni.c uses for its own watcher names) and, if something else
 * already owns it, stays permanently dormant rather than trying to
 * coexist -- there's no fallback "read the real owner's state" path the
 * way sni.c has for an already-claimed tray watcher, since notifications
 * aren't a property xispanel could poll from the real owner even if it
 * wanted to.
 *
 * Same non-blocking poll-and-drain integration as sni.c: no libdbus-1
 * watch/timeout objects pulled into xispanel's select() loop, just
 * dbus_connection_read_write(0) + dbus_connection_pop_message() every
 * notifd_poll() tick, with method calls answered by hand (no
 * dbus_connection_register_object_path()/vtable machinery needed for
 * the handful of methods a real sender actually calls: Notify,
 * CloseNotification, GetCapabilities, GetServerInformation).
 *
 * Storage (the capped ring buffer) lives here, not in any widget -- see
 * the NotifEntry API doc comment in xispanel.h. Advertises the "actions"
 * capability: toast.c draws them as buttons and reports clicks back via
 * notifd_action_invoked() (ActionInvoked), and every way a popup goes
 * away ends in one NotificationClosed with its reason (notifd_closed()/
 * close_entry()).
 */
#include "xispanel.h"

#include <dbus/dbus.h>

#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define NOTIFD_POLL_MS 500
#define NOTIFD_MAX 50
#define NOTIFD_NAME "org.freedesktop.Notifications"
#define NOTIFD_PATH "/org/freedesktop/Notifications"
#define NOTIFD_IFACE "org.freedesktop.Notifications"
#define NOTIFD_DEFAULT_EXPIRE_MS 5000

static NotifEntry g_ring[NOTIFD_MAX];
static int g_head = 0; /* index of the oldest held entry */
static int g_count = 0;
static unsigned int g_next_id = 1;
static NotifArrivedFn g_arrived_fn = NULL;
static NotifCloseFn g_close_fn = NULL;
/* Overridable via notifd_set_default_expire_ms() (widgets/notif.c's
 * timeout= config) -- only applies to a Notify() call that didn't request
 * its own expire_timeout (the < 0 "server picks a default" case per the
 * spec), never overrides a sender's explicit request. */
static int g_default_expire_ms = NOTIFD_DEFAULT_EXPIRE_MS;

static void *g_libdbus = NULL;
static int g_load_attempted = 0;
static DBusConnection *g_conn = NULL;
static int g_is_owner = 0;
static uint64_t g_next_poll_ms = 0;

/* ---- dlopen'd libdbus-1 symbols ---------------------------------- */
static void (*p_dbus_error_init)(DBusError *);
static void (*p_dbus_error_free)(DBusError *);
static dbus_bool_t (*p_dbus_error_is_set)(const DBusError *);
static DBusConnection *(*p_dbus_bus_get_private)(DBusBusType, DBusError *);
static int (*p_dbus_bus_request_name)(DBusConnection *, const char *, unsigned int, DBusError *);
static dbus_bool_t (*p_dbus_bus_name_has_owner)(DBusConnection *, const char *, DBusError *);
static DBusMessage *(*p_dbus_message_new_method_return)(DBusMessage *);
static DBusMessage *(*p_dbus_message_new_error)(DBusMessage *, const char *, const char *);
static DBusMessage *(*p_dbus_message_new_signal)(const char *, const char *, const char *);
static void (*p_dbus_connection_flush)(DBusConnection *);
static void (*p_dbus_message_unref)(DBusMessage *);
static dbus_bool_t (*p_dbus_connection_send)(DBusConnection *, DBusMessage *, dbus_uint32_t *);
static dbus_bool_t (*p_dbus_connection_read_write)(DBusConnection *, int);
static dbus_bool_t (*p_dbus_connection_get_unix_fd)(DBusConnection *, int *);
static DBusMessage *(*p_dbus_connection_pop_message)(DBusConnection *);
static dbus_bool_t (*p_dbus_message_iter_init)(DBusMessage *, DBusMessageIter *);
static dbus_bool_t (*p_dbus_message_iter_next)(DBusMessageIter *);
static void (*p_dbus_message_iter_recurse)(DBusMessageIter *, DBusMessageIter *);
static int (*p_dbus_message_iter_get_arg_type)(DBusMessageIter *);
static void (*p_dbus_message_iter_get_basic)(DBusMessageIter *, void *);
static void (*p_dbus_message_iter_init_append)(DBusMessage *, DBusMessageIter *);
static dbus_bool_t (*p_dbus_message_iter_append_basic)(DBusMessageIter *, int, const void *);
static dbus_bool_t (*p_dbus_message_iter_open_container)(DBusMessageIter *, int, const char *, DBusMessageIter *);
static dbus_bool_t (*p_dbus_message_iter_close_container)(DBusMessageIter *, DBusMessageIter *);
static int (*p_dbus_message_get_type)(DBusMessage *);
static const char *(*p_dbus_message_get_interface)(DBusMessage *);
static const char *(*p_dbus_message_get_member)(DBusMessage *);
static dbus_bool_t (*p_dbus_message_get_no_reply)(DBusMessage *);

#define LOAD_SYM(name)                                                                                               \
    do {                                                                                                             \
        *(void **)(&p_##name) = dlsym(g_libdbus, #name);                                                            \
        if (!p_##name) {                                                                                             \
            fprintf(stderr, "xispanel: notifd: symbol '%s' missing from libdbus-1, disabling notifications\n",      \
                    #name);                                                                                          \
            return 0;                                                                                                \
        }                                                                                                            \
    } while (0)

static int notifd_load_symbols(void)
{
    LOAD_SYM(dbus_error_init);
    LOAD_SYM(dbus_error_free);
    LOAD_SYM(dbus_error_is_set);
    LOAD_SYM(dbus_bus_get_private);
    LOAD_SYM(dbus_bus_request_name);
    LOAD_SYM(dbus_bus_name_has_owner);
    LOAD_SYM(dbus_message_new_method_return);
    LOAD_SYM(dbus_message_new_error);
    LOAD_SYM(dbus_message_new_signal);
    LOAD_SYM(dbus_connection_flush);
    LOAD_SYM(dbus_message_unref);
    LOAD_SYM(dbus_connection_send);
    LOAD_SYM(dbus_connection_read_write);
    LOAD_SYM(dbus_connection_get_unix_fd);
    LOAD_SYM(dbus_connection_pop_message);
    LOAD_SYM(dbus_message_iter_init);
    LOAD_SYM(dbus_message_iter_next);
    LOAD_SYM(dbus_message_iter_recurse);
    LOAD_SYM(dbus_message_iter_get_arg_type);
    LOAD_SYM(dbus_message_iter_get_basic);
    LOAD_SYM(dbus_message_iter_init_append);
    LOAD_SYM(dbus_message_iter_append_basic);
    LOAD_SYM(dbus_message_iter_open_container);
    LOAD_SYM(dbus_message_iter_close_container);
    LOAD_SYM(dbus_message_get_type);
    LOAD_SYM(dbus_message_get_interface);
    LOAD_SYM(dbus_message_get_member);
    LOAD_SYM(dbus_message_get_no_reply);
    return 1;
}

static int notifd_ensure_connected(void)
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
    if (!notifd_load_symbols()) {
        dlclose(g_libdbus);
        g_libdbus = NULL;
        return 0;
    }

    /* A *private* connection (not the shared per-process one dbus_bus_get()
     * hands out) is essential here, not just tidy: mpris.c/sni.c/
     * dbusmenu.c all share that one connection's message queue, and
     * sni.c's own poll loop unconditionally pop_message()s and error-
     * replies to any method call it doesn't recognize once xispanel is
     * the tray watcher -- on a shared connection it would silently steal
     * (and reject) every incoming Notify() before notifd_poll() ever got
     * a chance to see it. Confirmed live: a real Notify() call timed out
     * with no reply until this was switched to a private connection. */
    DBusError err;
    p_dbus_error_init(&err);
    g_conn = p_dbus_bus_get_private(DBUS_BUS_SESSION, &err);
    if (p_dbus_error_is_set(&err)) {
        fprintf(stderr, "xispanel: notifd: could not connect to session bus (%s), disabling notifications\n",
                err.message);
        p_dbus_error_free(&err);
    }
    if (!g_conn) {
        return 0;
    }

    DBusError herr;
    p_dbus_error_init(&herr);
    dbus_bool_t owned = p_dbus_bus_name_has_owner(g_conn, NOTIFD_NAME, &herr);
    p_dbus_error_free(&herr);
    if (owned) {
        fprintf(stderr, "xispanel: notifd: %s is already owned by another process -- xispanel will not "
                        "receive notifications\n",
                NOTIFD_NAME);
        return 1; /* connected, but permanently not the owner -- notifd_poll() just idles */
    }

    DBusError rerr;
    p_dbus_error_init(&rerr);
    /* DBUS_NAME_FLAG_DO_NOT_QUEUE = 4, same flag sni.c uses -- fail
     * immediately instead of queuing behind a racing claimant. */
    int ret = p_dbus_bus_request_name(g_conn, NOTIFD_NAME, 4, &rerr);
    p_dbus_error_free(&rerr);
    g_is_owner = (ret == 1); /* DBUS_REQUEST_NAME_REPLY_PRIMARY_OWNER */
    if (g_is_owner) {
        fprintf(stderr, "xispanel: notifd: registered as %s\n", NOTIFD_NAME);
    } else {
        fprintf(stderr, "xispanel: notifd: could not claim %s, notifications disabled\n", NOTIFD_NAME);
    }
    return 1;
}

/* Loads app_icon per the spec's own rules: an absolute path, a
 * "file://" URI, or a themed icon name to resolve against the freedesktop
 * icon theme grid (see xis_icon_resolve_theme() in shared/xis_icon.c) -- same
 * three forms sni.c already handles for a tray item's IconName/
 * IconPixmap fallback. NULL if empty or nothing resolved. */
/* Matches toast.c's TOAST_ICON -- the only place a notification's icon is
 * ever drawn, at a fixed size regardless of which panel/output shows the
 * toast. Shrinking to it here (rather than caching whatever an icon
 * theme/PNG happens to be) keeps the ring buffer's held icons cheap even
 * when all NOTIFD_MAX ring entries are holding one. */
#define NOTIFD_ICON_TARGET_PX 40

static cairo_surface_t *resolve_notif_icon(const char *app_icon)
{
    if (!app_icon || !app_icon[0]) {
        return NULL;
    }
    if (app_icon[0] == '/') {
        return xis_icon_load_argb(app_icon, icon_fetch_size_for(NOTIFD_ICON_TARGET_PX));
    }
    if (!strncmp(app_icon, "file://", 7)) {
        return xis_icon_load_argb(app_icon + 7, icon_fetch_size_for(NOTIFD_ICON_TARGET_PX));
    }
    return xis_icon_resolve_theme(app_icon, icon_fetch_size_for(NOTIFD_ICON_TARGET_PX), g_icon_theme);
}

static NotifEntry *find_entry(unsigned int id)
{
    for (int i = 0; id && i < g_count; i++) {
        NotifEntry *e = &g_ring[(g_head + i) % NOTIFD_MAX];
        if (e->id == id) {
            return e;
        }
    }
    return NULL;
}

static void emit_closed(unsigned int id, int reason)
{
    if (!g_conn || !g_is_owner) {
        return;
    }
    DBusMessage *sig = p_dbus_message_new_signal(NOTIFD_PATH, NOTIFD_IFACE, "NotificationClosed");
    if (!sig) {
        return;
    }
    DBusMessageIter it;
    p_dbus_message_iter_init_append(sig, &it);
    dbus_uint32_t uid = id, ureason = (dbus_uint32_t)reason;
    p_dbus_message_iter_append_basic(&it, DBUS_TYPE_UINT32, &uid);
    p_dbus_message_iter_append_basic(&it, DBUS_TYPE_UINT32, &ureason);
    p_dbus_connection_send(g_conn, sig, NULL);
    p_dbus_message_unref(sig);
    p_dbus_connection_flush(g_conn);
}

/* notifd-initiated close: takes the popup down (if still showing) and
 * emits NotificationClosed, once per entry. */
static void close_entry(NotifEntry *e, int reason)
{
    if (e->closed) {
        return;
    }
    e->closed = 1;
    if (g_close_fn) {
        g_close_fn(e->id);
    }
    emit_closed(e->id, reason);
}

/* Returns the entry's id. A replaces_id still held is updated in place
 * (same id, same spot in the history, unread again, toast refreshed --
 * no NotificationClosed for the old content); an unknown one is just a
 * new notification, as the spec asks. */
static unsigned int ring_append(unsigned int replaces_id, const char *app_name, const char *app_icon,
                                const char *summary, const char *body, const NotifAction *actions, int n_actions,
                                int resident, int transient, int expire_timeout_ms)
{
    NotifEntry *dst = find_entry(replaces_id);
    unsigned int id = replaces_id;
    if (dst) {
        if (dst->icon) {
            cairo_surface_destroy(dst->icon); /* toast.c re-borrows the new one in g_arrived_fn below */
        }
    } else if (g_count < NOTIFD_MAX) {
        dst = &g_ring[(g_head + g_count) % NOTIFD_MAX];
        g_count++;
        id = g_next_id++;
    } else {
        /* Full -- evict the oldest, freeing its icon before overwrite. */
        dst = &g_ring[g_head];
        close_entry(dst, NOTIF_CLOSED_EXPIRED);
        if (dst->icon) {
            cairo_surface_destroy(dst->icon);
        }
        g_head = (g_head + 1) % NOTIFD_MAX;
        dst = &g_ring[(g_head + NOTIFD_MAX - 1) % NOTIFD_MAX];
        id = g_next_id++;
    }
    memset(dst, 0, sizeof(*dst));
    dst->id = id;
    snprintf(dst->app_name, sizeof(dst->app_name), "%s", app_name);
    snprintf(dst->summary, sizeof(dst->summary), "%s", summary);
    snprintf(dst->body, sizeof(dst->body), "%s", body);
    dst->icon = resolve_notif_icon(app_icon);
    memcpy(dst->actions, actions, sizeof(NotifAction) * (size_t)n_actions);
    dst->n_actions = n_actions;
    dst->resident = resident;
    dst->transient = transient;
    dst->read = 0;
    /* Wall-clock, not now_ms()'s CLOCK_MONOTONIC -- this is a calendar
     * timestamp meant to be shown back as a date/time (see xisserve's
     * --notifications page), not a poll-interval reference point. */
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    dst->received_ms = (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);

    fprintf(stderr, "xispanel: notifd: notification received (id=%u app=%s summary=%s)\n", dst->id,
            dst->app_name[0] ? dst->app_name : "?", dst->summary);

    if (g_arrived_fn) {
        g_arrived_fn(dst, expire_timeout_ms);
    }
    return id;
}

/* actions[] is a flat as: key, label, key, label... A trailing key with
 * no label (malformed) is dropped. */
static int parse_actions(DBusMessageIter *it, NotifAction *out)
{
    if (p_dbus_message_iter_get_arg_type(it) != DBUS_TYPE_ARRAY) {
        return 0;
    }
    DBusMessageIter arr;
    p_dbus_message_iter_recurse(it, &arr);
    int n = 0;
    while (n < NOTIFD_ACTIONS_MAX && p_dbus_message_iter_get_arg_type(&arr) == DBUS_TYPE_STRING) {
        const char *key = NULL, *label = NULL;
        p_dbus_message_iter_get_basic(&arr, &key);
        if (!p_dbus_message_iter_next(&arr) || p_dbus_message_iter_get_arg_type(&arr) != DBUS_TYPE_STRING) {
            break;
        }
        p_dbus_message_iter_get_basic(&arr, &label);
        snprintf(out[n].key, sizeof(out[n].key), "%s", key ? key : "");
        snprintf(out[n].label, sizeof(out[n].label), "%s", label ? label : "");
        n++;
        if (!p_dbus_message_iter_next(&arr)) {
            break;
        }
    }
    return n;
}

/* hints a{sv}: only the two booleans that change how long an entry stays
 * open -- "resident" (an action doesn't close it) and "transient" (no
 * history, so its actions die with the toast). Every other hint is
 * stepped over. */
static void parse_hints(DBusMessageIter *it, int *resident, int *transient)
{
    if (p_dbus_message_iter_get_arg_type(it) != DBUS_TYPE_ARRAY) {
        return;
    }
    DBusMessageIter arr;
    p_dbus_message_iter_recurse(it, &arr);
    while (p_dbus_message_iter_get_arg_type(&arr) == DBUS_TYPE_DICT_ENTRY) {
        DBusMessageIter ent, var;
        const char *key = NULL;
        p_dbus_message_iter_recurse(&arr, &ent);
        if (p_dbus_message_iter_get_arg_type(&ent) == DBUS_TYPE_STRING) {
            p_dbus_message_iter_get_basic(&ent, &key);
        }
        int *dst = !key ? NULL : !strcmp(key, "resident") ? resident : !strcmp(key, "transient") ? transient : NULL;
        if (dst && p_dbus_message_iter_next(&ent) && p_dbus_message_iter_get_arg_type(&ent) == DBUS_TYPE_VARIANT) {
            p_dbus_message_iter_recurse(&ent, &var);
            if (p_dbus_message_iter_get_arg_type(&var) == DBUS_TYPE_BOOLEAN) {
                dbus_bool_t b = FALSE;
                p_dbus_message_iter_get_basic(&var, &b);
                *dst = b ? 1 : 0;
            }
        }
        if (!p_dbus_message_iter_next(&arr)) {
            break;
        }
    }
}

/* Parses Notify()'s args in order. Returns the new entry's id (>=1), or
 * 0 if the message was malformed. */
static unsigned int handle_notify(DBusMessage *msg)
{
    DBusMessageIter it;
    if (!p_dbus_message_iter_init(msg, &it)) {
        return 0;
    }
    char app_name[NOTIFD_APP_NAME_MAX] = "";
    char app_icon[256] = "";
    char summary[NOTIFD_SUMMARY_MAX] = "";
    char body[NOTIFD_BODY_MAX] = "";
    dbus_int32_t expire_timeout = -1;
    dbus_uint32_t replaces_id = 0;
    NotifAction actions[NOTIFD_ACTIONS_MAX];
    int n_actions = 0;
    int resident = 0, transient = 0;

    if (p_dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_STRING) {
        const char *s = NULL;
        p_dbus_message_iter_get_basic(&it, &s);
        snprintf(app_name, sizeof(app_name), "%s", s ? s : "");
    }
    if (!p_dbus_message_iter_next(&it)) {
        goto done;
    }
    if (p_dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_UINT32) {
        p_dbus_message_iter_get_basic(&it, &replaces_id);
    }
    if (!p_dbus_message_iter_next(&it)) {
        goto done;
    }
    if (p_dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_STRING) {
        const char *s = NULL;
        p_dbus_message_iter_get_basic(&it, &s);
        snprintf(app_icon, sizeof(app_icon), "%s", s ? s : "");
    }
    if (!p_dbus_message_iter_next(&it)) {
        goto done;
    }
    if (p_dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_STRING) {
        const char *s = NULL;
        p_dbus_message_iter_get_basic(&it, &s);
        snprintf(summary, sizeof(summary), "%s", s ? s : "");
    }
    if (!p_dbus_message_iter_next(&it)) {
        goto done;
    }
    if (p_dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_STRING) {
        const char *s = NULL;
        p_dbus_message_iter_get_basic(&it, &s);
        snprintf(body, sizeof(body), "%s", s ? s : "");
    }
    if (!p_dbus_message_iter_next(&it)) {
        goto done;
    }
    n_actions = parse_actions(&it, actions);
    if (!p_dbus_message_iter_next(&it)) { /* hints a{sv} */
        goto done;
    }
    parse_hints(&it, &resident, &transient);
    if (!p_dbus_message_iter_next(&it)) { /* expire_timeout */
        goto done;
    }
    if (p_dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_INT32) {
        p_dbus_message_iter_get_basic(&it, &expire_timeout);
    }
done:
    if (!summary[0] && !body[0]) {
        return 0; /* nothing worth showing */
    }
    int expire_ms = expire_timeout >= 0 ? expire_timeout : g_default_expire_ms;
    return ring_append(replaces_id, app_name, app_icon, summary, body, actions, n_actions, resident, transient,
                       expire_ms);
}

static void handle_close_notification(DBusMessage *msg)
{
    DBusMessageIter it;
    if (!p_dbus_message_iter_init(msg, &it) || p_dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_UINT32) {
        return;
    }
    dbus_uint32_t id = 0;
    p_dbus_message_iter_get_basic(&it, &id);
    NotifEntry *e = find_entry(id);
    if (e) {
        e->read = 1;
        close_entry(e, NOTIF_CLOSED_BY_CALL);
    }
}

static void notifd_handle_incoming(void)
{
    p_dbus_connection_read_write(g_conn, 0);
    DBusMessage *msg;
    while ((msg = p_dbus_connection_pop_message(g_conn)) != NULL) {
        if (p_dbus_message_get_type(msg) != DBUS_MESSAGE_TYPE_METHOD_CALL) {
            p_dbus_message_unref(msg);
            continue;
        }
        const char *iface = p_dbus_message_get_interface(msg);
        const char *member = p_dbus_message_get_member(msg);
        DBusMessage *reply = NULL;

        if (iface && member && !strcmp(iface, NOTIFD_IFACE) && !strcmp(member, "Notify")) {
            unsigned int id = handle_notify(msg);
            reply = p_dbus_message_new_method_return(msg);
            DBusMessageIter rit;
            p_dbus_message_iter_init_append(reply, &rit);
            dbus_uint32_t out_id = id;
            p_dbus_message_iter_append_basic(&rit, DBUS_TYPE_UINT32, &out_id);
        } else if (iface && member && !strcmp(iface, NOTIFD_IFACE) && !strcmp(member, "CloseNotification")) {
            handle_close_notification(msg);
            reply = p_dbus_message_new_method_return(msg);
        } else if (iface && member && !strcmp(iface, NOTIFD_IFACE) && !strcmp(member, "GetCapabilities")) {
            reply = p_dbus_message_new_method_return(msg);
            DBusMessageIter rit, arr;
            p_dbus_message_iter_init_append(reply, &rit);
            p_dbus_message_iter_open_container(&rit, DBUS_TYPE_ARRAY, "s", &arr);
            const char *caps[] = {"body", "actions"};
            for (size_t c = 0; c < sizeof(caps) / sizeof(caps[0]); c++) {
                p_dbus_message_iter_append_basic(&arr, DBUS_TYPE_STRING, &caps[c]);
            }
            p_dbus_message_iter_close_container(&rit, &arr);
        } else if (iface && member && !strcmp(iface, NOTIFD_IFACE) && !strcmp(member, "GetServerInformation")) {
            reply = p_dbus_message_new_method_return(msg);
            DBusMessageIter rit;
            p_dbus_message_iter_init_append(reply, &rit);
            const char *name = "xispanel", *vendor = "xnsguard", *version = "1.0", *spec = "1.2";
            p_dbus_message_iter_append_basic(&rit, DBUS_TYPE_STRING, &name);
            p_dbus_message_iter_append_basic(&rit, DBUS_TYPE_STRING, &vendor);
            p_dbus_message_iter_append_basic(&rit, DBUS_TYPE_STRING, &version);
            p_dbus_message_iter_append_basic(&rit, DBUS_TYPE_STRING, &spec);
        } else if (iface && member && !strcmp(iface, "org.freedesktop.DBus.Introspectable") &&
                   !strcmp(member, "Introspect")) {
            reply = p_dbus_message_new_method_return(msg);
            DBusMessageIter rit;
            const char *xml = "<node/>";
            p_dbus_message_iter_init_append(reply, &rit);
            p_dbus_message_iter_append_basic(&rit, DBUS_TYPE_STRING, &xml);
        } else if (!p_dbus_message_get_no_reply(msg)) {
            reply = p_dbus_message_new_error(msg, "org.freedesktop.DBus.Error.UnknownMethod", "not implemented");
        }

        if (reply) {
            p_dbus_connection_send(g_conn, reply, NULL);
            p_dbus_message_unref(reply);
        }
        p_dbus_message_unref(msg);
    }
}

/* Bus fd for the main loop's select(): Notify() is a synchronous call, so
 * answering it only on the next unrelated wake (plus the NOTIFD_POLL_MS
 * throttle) left the sender -- a browser, say -- blocked for ~1s. */
int notifd_fd(void)
{
    int fd = -1;
    if (!g_conn || !g_is_owner || !p_dbus_connection_get_unix_fd || !p_dbus_connection_get_unix_fd(g_conn, &fd)) {
        return -1;
    }
    return fd;
}

void notifd_wake(void)
{
    g_next_poll_ms = 0;
}

/* Retry wake for the main loop's timeout: while notifd_fd() is -1 (not
 * connected yet, or not owning the bus name) nothing can wake the
 * loop for us, so declare the next poll; once the fd exists, bus
 * traffic wakes the loop and this returns 0. */
uint64_t notifd_next_wake_ms(void)
{
    return notifd_fd() < 0 ? g_next_poll_ms : 0;
}

void notifd_poll(uint64_t now)
{
    if (now < g_next_poll_ms) {
        return;
    }
    g_next_poll_ms = now + NOTIFD_POLL_MS;

    if (!notifd_ensure_connected() || !g_is_owner) {
        return;
    }
    notifd_handle_incoming();
}

int notifd_count(void)
{
    return g_count;
}

const NotifEntry *notifd_get(int idx)
{
    if (idx < 0 || idx >= g_count) {
        return NULL;
    }
    return &g_ring[(g_head + idx) % NOTIFD_MAX];
}

int notifd_unread_count(void)
{
    int n = 0;
    for (int i = 0; i < g_count; i++) {
        if (!g_ring[(g_head + i) % NOTIFD_MAX].read) {
            n++;
        }
    }
    return n;
}

void notifd_mark_read(unsigned int id)
{
    for (int i = 0; i < g_count; i++) {
        NotifEntry *e = &g_ring[(g_head + i) % NOTIFD_MAX];
        if (e->id == id) {
            e->read = 1;
            return;
        }
    }
}

/* Removes one entry by id (xisserve's --notifications page, "remover" per
 * row -- see xispanel.c's DELETE_NOTIFICATION). No-op if id isn't
 * currently held. Closes the gap by shifting every later entry one slot
 * towards g_head rather than leaving a hole, so notifd_get()'s
 * (g_head+idx)%NOTIFD_MAX indexing stays contiguous for every index below
 * the new g_count -- the shifted-past slot at the old tail is left with a
 * stale duplicate struct (harmless: its icon pointer is never destroyed
 * from there, only from whichever slot the entry currently lives in when
 * it's eventually evicted or removed for real; ring_append() memset()s
 * over it, if reused, before anything reads it). */
void notifd_remove(unsigned int id)
{
    int found = -1;
    for (int i = 0; i < g_count; i++) {
        if (g_ring[(g_head + i) % NOTIFD_MAX].id == id) {
            found = i;
            break;
        }
    }
    if (found < 0) {
        return;
    }
    NotifEntry *fe = &g_ring[(g_head + found) % NOTIFD_MAX];
    close_entry(fe, NOTIF_CLOSED_DISMISSED);
    if (fe->icon) {
        cairo_surface_destroy(fe->icon);
    }
    for (int i = found; i < g_count - 1; i++) {
        g_ring[(g_head + i) % NOTIFD_MAX] = g_ring[(g_head + i + 1) % NOTIFD_MAX];
    }
    g_count--;
}

/* Drops every held entry ("Limpar tudo" in xisserve's --notifications
 * page) -- see xispanel.c's CLEAR_NOTIFICATIONS. */
void notifd_clear(void)
{
    for (int i = 0; i < g_count; i++) {
        NotifEntry *e = &g_ring[(g_head + i) % NOTIFD_MAX];
        close_entry(e, NOTIF_CLOSED_DISMISSED);
        if (e->icon) {
            cairo_surface_destroy(e->icon);
        }
    }
    g_head = 0;
    g_count = 0;
}

void notifd_set_arrived_callback(NotifArrivedFn fn)
{
    g_arrived_fn = fn;
}

void notifd_set_close_callback(NotifCloseFn fn)
{
    g_close_fn = fn;
}

void notifd_action_invoked(unsigned int id, const char *key)
{
    if (!find_entry(id) || !g_conn || !g_is_owner) {
        return;
    }
    DBusMessage *sig = p_dbus_message_new_signal(NOTIFD_PATH, NOTIFD_IFACE, "ActionInvoked");
    if (!sig) {
        return;
    }
    DBusMessageIter it;
    p_dbus_message_iter_init_append(sig, &it);
    dbus_uint32_t uid = id;
    p_dbus_message_iter_append_basic(&it, DBUS_TYPE_UINT32, &uid);
    p_dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &key);
    p_dbus_connection_send(g_conn, sig, NULL);
    p_dbus_message_unref(sig);
    p_dbus_connection_flush(g_conn);
}

void notifd_closed(unsigned int id, int reason)
{
    NotifEntry *e = find_entry(id);
    if (!e || e->closed) {
        return;
    }
    /* A toast timing out (or pushed out by a newer one) with actions still
     * on it: the entry stays open in the history, where xisserve's
     * --notifications page can still invoke them -- NotificationClosed
     * waits until it leaves the history (removed, cleared, evicted, or
     * xispanel quitting). Sending it now would make the sender drop its
     * action handler, as Plasma/GNOME servers avoid too. */
    if (reason == NOTIF_CLOSED_EXPIRED && e->n_actions > 0 && !e->transient) {
        return;
    }
    e->closed = 1;
    emit_closed(id, reason);
}

int notifd_invoke_action(unsigned int id, const char *key)
{
    NotifEntry *e = find_entry(id);
    if (!e || e->closed || !key) {
        return 0;
    }
    int found = 0;
    for (int i = 0; i < e->n_actions; i++) {
        found |= !strcmp(e->actions[i].key, key);
    }
    if (!found) {
        return 0;
    }
    e->read = 1;
    notifd_action_invoked(id, key);
    if (!e->resident) {
        close_entry(e, NOTIF_CLOSED_DISMISSED);
    }
    return 1;
}

void notifd_shutdown(void)
{
    for (int i = 0; i < g_count; i++) {
        NotifEntry *e = &g_ring[(g_head + i) % NOTIFD_MAX];
        if (!e->closed) {
            e->closed = 1;
            emit_closed(e->id, NOTIF_CLOSED_EXPIRED);
        }
    }
}

void notifd_post(const char *app_name, const char *app_icon, const char *summary, const char *body)
{
    NotifAction none[1] = {{"", ""}};
    ring_append(0, app_name ? app_name : "", app_icon ? app_icon : "", summary ? summary : "", body ? body : "",
                none, 0, 0, 0, g_default_expire_ms);
}

void notifd_set_default_expire_ms(int ms)
{
    if (ms > 0) {
        g_default_expire_ms = ms;
    }
}
