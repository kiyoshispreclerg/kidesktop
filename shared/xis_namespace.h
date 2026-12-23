/* xis_namespace - client for the X-NAMESPACE management protocol, the
 * runtime half of XLibre's Xnamespace extension.
 *
 * Xnamespace separates the clients of one X server into namespaces,
 * assigned by the authentication token a client connects with. The
 * static half (namespace.conf at server startup) exists since the
 * 25.2 series; the management protocol this file speaks -- list,
 * create and delete namespaces at runtime, add and remove auth
 * tokens, transient namespaces that vanish with their last client --
 * arrived later (present in 25.3.0 and in XiS, absent from stock
 * 25.2.x, where the extension is not registered on the wire at all).
 * So "the server has namespaces" and "this protocol answers" are two
 * different questions, and only the second one is asked here: when
 * the protocol is absent, xis_ns_connect() says so and the caller
 * simply offers no container features.
 *
 * The whole extension is visible only to clients in a superPower
 * namespace (the built-in root, plus any namespace explicitly granted
 * the admin capability). KiDesktop is expected to run in root; a
 * launcher that itself sits in a restricted namespace cannot even
 * see the extension, which is the isolation working as intended, not
 * an error to report. The built-in root and anon namespaces are
 * immutable over the protocol: no tokens can be added to or removed
 * from them, their capabilities cannot change, they cannot be
 * deleted. Launching into root is just launching normally with the
 * session cookie; there is no token to mint for it.
 *
 * There is no client library for this protocol yet, so the wire
 * format is implemented here directly, following the server's
 * namespaceproto.h (extension name "X-NAMESPACE", version 1.0; the
 * design doc's STRING8 sketch and "Xnamespace-mgmt" name predate the
 * implementation and do not match it). The protocol is still a
 * draft, so QueryVersion is negotiated on connect and every request
 * carries a reply: failures come back as ordinary X errors
 * (BadName, BadAccess, BadValue, BadMatch, BadAlloc) instead of
 * asynchronous surprises.
 *
 * One XisNs is one dedicated connection to the server, opened for
 * management only and never used to draw. That keeps the error
 * trapping below away from the caller's main Display: a request that
 * the server refuses must not take the panel down with it. Calls are
 * synchronous round-trips; the traffic is a menu opening or a launch,
 * never a hot path.
 */
#ifndef XIS_NAMESPACE_H
#define XIS_NAMESPACE_H

#include <stddef.h>
#include <stdint.h>

/* Capability bits, exactly as on the wire. A namespace without a bit
 * is refused the corresponding feature for all its clients. */
#define XIS_NS_CAP_MOUSE_MOTION (1u << 0)
#define XIS_NS_CAP_SHAPE        (1u << 1)
#define XIS_NS_CAP_TRANSPARENCY (1u << 2)
#define XIS_NS_CAP_INPUT        (1u << 3) /* XInput */
#define XIS_NS_CAP_KEYBOARD     (1u << 4) /* XKeyboard */
#define XIS_NS_CAP_ADMIN        (1u << 5) /* superPower: may manage namespaces */
#define XIS_NS_CAP_ALL          0x3fu

/* Attribute bits. IMMUTABLE is set by the server on root/anon and is
 * rejected when a client tries to create with it. TRANSIENT asks the
 * server to destroy the namespace when its last client exits -- the
 * "container" lifecycle: it only ever fires on a client leaving, so
 * a transient namespace nobody ever connected to stays until it is
 * deleted explicitly. */
#define XIS_NS_ATTR_IMMUTABLE (1u << 0)
#define XIS_NS_ATTR_TRANSIENT (1u << 1)

#define XIS_NS_NAME_MAX 255 /* server limit; names are also config-file shaped:
                               printable, no whitespace, no '#' or '/' */

typedef struct XisNs XisNs;

typedef struct {
    char name[XIS_NS_NAME_MAX + 1];
    uint32_t capabilities;
    uint32_t attributes;
    uint32_t refcnt;     /* clients currently assigned */
    uint32_t num_tokens;
} XisNsInfo;

/* Why xis_ns_connect() returned NULL. */
typedef enum {
    XIS_NS_OK = 0,
    XIS_NS_NO_SERVER,    /* could not connect to the display at all */
    XIS_NS_NO_PROTOCOL,  /* connected, but X-NAMESPACE is not visible:
                            stock 25.2.x, namespaces disabled, or this
                            client is not in a superPower namespace */
    XIS_NS_BAD_VERSION,  /* protocol answered with a major version != 1 */
} XisNsStatus;

/* Opens a management connection to `display_name` (NULL = $DISPLAY)
 * and negotiates the protocol version. Returns NULL and stores the
 * reason in *status (when non-NULL) if the protocol is unusable for
 * any reason; that is a normal outcome, not a failure to log loudly. */
XisNs *xis_ns_connect(const char *display_name, XisNsStatus *status);
void xis_ns_close(XisNs *ns);

/* Negotiated protocol version (1.x). */
void xis_ns_version(const XisNs *ns, int *major, int *minor);

/* The namespace this connection itself belongs to ("root" for a
 * normal KiDesktop session). Returns 0 on success, an X error code
 * on refusal, or -1 on a local failure; same convention everywhere
 * below. xis_ns_strerror() names the codes. */
int xis_ns_own_namespace(XisNs *ns, char *out, size_t outsz);
const char *xis_ns_strerror(int err);

/* Lists every namespace the server knows, root and anon included.
 * Fills up to `max` entries and stores the total count in *count
 * (which may exceed max). Re-read at menu-open time: the protocol
 * has no change events, so a cached list goes stale silently. */
int xis_ns_list(XisNs *ns, XisNsInfo *out, int max, int *count);
int xis_ns_query(XisNs *ns, const char *name, XisNsInfo *out);

/* Creates a namespace. `transient` sets XIS_NS_ATTR_TRANSIENT.
 * Duplicate or malformed names come back as BadName. */
int xis_ns_create(XisNs *ns, const char *name, uint32_t capabilities, int transient);

/* Deletes a namespace. With kill_clients=0 a namespace that still
 * has clients is refused (BadAccess); with 1 its clients are
 * disconnected first. Built-ins and the caller's own namespace are
 * always refused. Deleting one that is already gone is BadName --
 * for a transient namespace that auto-removed, treat that as the
 * success it is. */
int xis_ns_delete(XisNs *ns, const char *name, int kill_clients);

/* Masked capability update: new = (old & ~mask) | (values & mask).
 * Stores the resulting capabilities in *result when non-NULL. */
int xis_ns_set_capabilities(XisNs *ns, const char *name, uint32_t mask,
                            uint32_t values, uint32_t *result);

/* Registers an auth token in a namespace: a client that connects
 * presenting (proto, data) lands in that namespace. The server
 * copies both; the handle it returns is the only way to remove this
 * token again, and token secrets are never readable back. Removing
 * a token does not disconnect clients already using it, it only
 * stops future connections -- which is what makes the launch dance
 * possible: mint token, launch, wait for the client, remove token,
 * and from then on only the already-running program is inside. */
int xis_ns_add_token(XisNs *ns, const char *name, const char *proto,
                     const void *data, size_t data_len, uint32_t *handle_out);
int xis_ns_remove_token(XisNs *ns, const char *name, uint32_t handle);

/* --- launching into a namespace ----------------------------------- */

/* A ready-to-launch container: a namespace plus one token in it,
 * materialised as a private Xauthority file the launched program
 * points $XAUTHORITY at. `created` says whether this call also
 * created the namespace (transient) or merely added a token to an
 * existing one; cleanup differs accordingly. */
typedef struct {
    char name[XIS_NS_NAME_MAX + 1];
    char cookie_path[512]; /* Xauthority file, mode 0600; unlink when done */
    uint32_t token_handle;
    int created;
} XisNsLaunch;

/* Creates a transient namespace with a generated unique name
 * ("<prefix>-<pid>-<random>", prefix sanitised, "ki" when NULL) and
 * `capabilities`, mints a fresh MIT-MAGIC-COOKIE-1 token in it and
 * writes the cookie file. On failure everything half-created is
 * torn down again and the error returned. */
int xis_ns_launch_new(XisNs *ns, const char *prefix, uint32_t capabilities,
                      XisNsLaunch *out);

/* Same token+cookie for an existing (non-built-in) namespace. The
 * namespace itself is left alone by cleanup. */
int xis_ns_launch_existing(XisNs *ns, const char *name, XisNsLaunch *out);

/* A cookie file for launching into the built-in anon namespace.
 * Anon is where the server puts a client whose credential belongs
 * to no namespace, and being immutable it takes no token -- so the
 * launch credential is a fresh cookie that is registered nowhere.
 * Whether the server lets such a client in at all depends on its
 * authentication setup; where it does, the program lands in anon
 * with no capabilities. The caller unlinks the file once the
 * program has connected (or given up). Returns 0 or -1 locally. */
int xis_ns_anon_cookie_file(char *path_out, size_t pathsz);

/* Waits until at least `min_clients` clients are assigned to the
 * namespace, polling -- the protocol has no events. This is the
 * moment the token may be removed: before it, the launched program
 * may not have connected yet and removing the token would lock it
 * out. Returns 0 when reached, -2 on timeout, an X error code
 * (BadName: the namespace is already gone), or -1 locally. The
 * caller decides the timeout and what a program that never connects
 * means; xis_ns_launch_abort() is the matching teardown. */
int xis_ns_wait_clients(XisNs *ns, const char *name, uint32_t min_clients,
                        int timeout_ms);

/* The program is in: remove the token and unlink the cookie file.
 * The namespace lives on -- transiently, until its last client
 * exits, if this launch created it. */
int xis_ns_launch_commit(XisNs *ns, XisNsLaunch *launch);

/* The program never made it: remove the token, unlink the cookie
 * file, and delete the namespace too if this launch created it
 * (a transient namespace with no client ever would otherwise stay
 * forever). Best effort; the first error is returned. */
int xis_ns_launch_abort(XisNs *ns, XisNsLaunch *launch);

#endif /* XIS_NAMESPACE_H */
