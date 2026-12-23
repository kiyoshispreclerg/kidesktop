/* xis_namespace - see xis_namespace.h. Wire format follows the
 * server's Xext/namespace/namespaceproto.h (XLibre 25.3.0 / XiS):
 * extension "X-NAMESPACE", version 1.0, minor opcodes below, fixed
 * request structs with the variable-length fields after them, each
 * padded to a 4-byte boundary, and a 32-byte reply to every request
 * (variable tails counted in the reply's length field, in 4-byte
 * units, as usual). */
#define _GNU_SOURCE
#include "xis_namespace.h"

#include <X11/Xlib.h>
#include <X11/Xlibint.h>
#include <X11/Xproto.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define XNS_EXTENSION_NAME "X-NAMESPACE"
#define XNS_MAJOR_VERSION 1
#define XNS_MINOR_VERSION 0

enum {
    XNS_QUERY_VERSION = 0,
    XNS_LIST_NAMESPACES = 1,
    XNS_CREATE_NAMESPACE = 2,
    XNS_DELETE_NAMESPACE = 3,
    XNS_QUERY_NAMESPACE = 4,
    XNS_SET_NAMESPACE_FLAGS = 5,
    XNS_ADD_AUTH_TOKEN = 6,
    XNS_REMOVE_AUTH_TOKEN = 7,
    XNS_LIST_AUTH_TOKENS = 8,
    XNS_GET_CLIENT_NAMESPACE = 9,
};

/* X error codes this protocol returns (core codes, no new ones). */
#define XERR_BAD_REQUEST 1
#define XERR_BAD_VALUE 2
#define XERR_BAD_ACCESS 10
#define XERR_BAD_ALLOC 11
#define XERR_BAD_NAME 15
#define XERR_BAD_MATCH 8

struct XisNs {
    Display *dpy;
    int opcode;
    int major, minor;
};

/* Request/reply structs, field for field as in namespaceproto.h.
 * They are filled in native byte order, which is the order the
 * server expects from this client (the handshake negotiated it). */
typedef struct {
    CARD8 reqType, xnsReqType;
    CARD16 length;
    CARD16 clientMajorVersion, clientMinorVersion;
} QueryVersionReq; /* 8 */

typedef struct {
    CARD8 reqType, xnsReqType;
    CARD16 length;
    CARD32 capabilities, attributes;
    CARD16 nameLen, pad0;
} CreateNamespaceReq; /* 16, then name */

typedef struct {
    CARD8 reqType, xnsReqType;
    CARD16 length;
    CARD8 onClients, pad0;
    CARD16 nameLen;
} DeleteNamespaceReq; /* 8, then name */

typedef struct {
    CARD8 reqType, xnsReqType;
    CARD16 length;
    CARD16 nameLen, pad0;
} NameReq; /* 8, then name: QueryNamespace, ListAuthTokens */

typedef struct {
    CARD8 reqType, xnsReqType;
    CARD16 length;
    CARD32 valueMask, values;
    CARD16 nameLen, pad0;
} SetNamespaceFlagsReq; /* 16, then name */

typedef struct {
    CARD8 reqType, xnsReqType;
    CARD16 length;
    CARD16 nameLen, protoLen, dataLen, pad0;
} AddAuthTokenReq; /* 12, then name, proto, data */

typedef struct {
    CARD8 reqType, xnsReqType;
    CARD16 length;
    CARD32 tokenHandle;
    CARD16 nameLen, pad0;
} RemoveAuthTokenReq; /* 12, then name */

typedef struct {
    CARD8 reqType, xnsReqType;
    CARD16 length;
    CARD32 clientResource;
} GetClientNamespaceReq; /* 8 */

/* Every reply is this 32-byte header; the fields after `length`
 * depend on the request and are read by offset below. */
typedef struct {
    BYTE type;
    BYTE pad0; /* GetClientNamespace: isServer */
    CARD16 sequenceNumber;
    CARD32 length; /* extra data after the header, in 4-byte units */
    CARD32 data[6];
} NsReply;

static uint32_t reply_card32(const NsReply *rep, int index)
{
    return rep->data[index];
}

static uint16_t reply_card16(const NsReply *rep, int byte_offset)
{
    uint16_t v;
    memcpy(&v, (const char *)rep + byte_offset, sizeof(v));
    return v;
}

/* --- error trapping -------------------------------------------------
 * A refused request gets an X error where its reply would have been.
 * _XReply() reports that by returning 0 after running the process
 * error handler, so for the duration of one round-trip the handler
 * is swapped for one that records the error when it belongs to this
 * connection and this request, and chains to the previous handler
 * for anything else. The swap is process-global (that is how Xlib
 * error handlers work), so management calls must not run
 * concurrently from several threads; the launchers that will use
 * this are single-threaded around their X work, and the connection
 * itself is dedicated, so no unrelated error can carry its serial. */
static struct {
    Display *dpy;
    unsigned long serial;
    int code;
    XErrorHandler prev;
} g_trap;

static int trap_handler(Display *dpy, XErrorEvent *ev)
{
    if (dpy == g_trap.dpy && ev->serial == g_trap.serial) {
        g_trap.code = ev->error_code;
        return 0;
    }
    if (g_trap.prev)
        return g_trap.prev(dpy, ev);
    return 0;
}

/* Sends one request (fixed struct plus up to three variable fields)
 * and reads its reply. On success returns 0, fills *rep, and hands
 * the caller a malloc'd copy of the variable tail in *extra_out
 * (NULL when the reply has none). On refusal returns the X error
 * code; on local failure (out of memory, broken connection) -1. */
static int ns_request(XisNs *ns, int minor_opcode, const void *fixed, size_t fixed_len,
                      const void *const *var, const size_t *var_len, int nvar,
                      NsReply *rep, unsigned char **extra_out, size_t *extra_len_out)
{
    if (extra_out)
        *extra_out = NULL;
    if (extra_len_out)
        *extra_len_out = 0;

    size_t total = fixed_len;
    for (int i = 0; i < nvar; i++)
        total += (var_len[i] + 3) & ~(size_t)3;
    if (total > 0xffff * 4)
        return -1; /* would need BIG-REQUESTS; names/tokens never get near */

    Display *dpy = ns->dpy;
    g_trap.dpy = dpy;
    g_trap.serial = 0;
    g_trap.code = 0;
    g_trap.prev = XSetErrorHandler(trap_handler);

    LockDisplay(dpy);
    char *buf = (char *)_XGetRequest(dpy, ns->opcode, (long)total);
    memset(buf, 0, total);
    memcpy(buf, fixed, fixed_len);
    buf[0] = (char)ns->opcode;
    buf[1] = (char)minor_opcode;
    CARD16 length_units = (CARD16)(total / 4);
    memcpy(buf + 2, &length_units, sizeof(length_units));
    size_t off = fixed_len;
    for (int i = 0; i < nvar; i++) {
        memcpy(buf + off, var[i], var_len[i]);
        off += (var_len[i] + 3) & ~(size_t)3;
    }
    g_trap.serial = NextRequest(dpy) - 1;

    memset(rep, 0, sizeof(*rep));
    int ok = _XReply(dpy, (xReply *)rep, 0, xFalse);
    unsigned char *extra = NULL;
    size_t extra_len = 0;
    if (ok && rep->length > 0) {
        extra_len = (size_t)rep->length * 4;
        extra = malloc(extra_len);
        if (extra)
            _XRead(dpy, (char *)extra, (long)extra_len);
        else
            _XReadPad(dpy, NULL, (long)extra_len); /* keep the stream in sync */
    }
    UnlockDisplay(dpy);
    SyncHandle();
    XSetErrorHandler(g_trap.prev);

    if (!ok) {
        /* The error packet itself lands in the reply buffer (type 0,
         * error code in the second byte); for an extension request
         * Xlib does not also run the error handler for it. The trap
         * above is the belt to this braces, in case a libX11 does. */
        if (rep->type == 0 && rep->pad0 != 0)
            return rep->pad0;
        return g_trap.code ? g_trap.code : -1;
    }
    if (rep->length > 0 && !extra)
        return -1;
    if (extra_out)
        *extra_out = extra;
    else
        free(extra);
    if (extra_len_out)
        *extra_len_out = extra_len;
    return 0;
}

/* One name-carrying request with no interesting reply tail. */
static int ns_name_request(XisNs *ns, int minor_opcode, const void *fixed,
                           size_t fixed_len, const char *name, NsReply *rep)
{
    const void *var[1] = { name };
    size_t var_len[1] = { strlen(name) };
    return ns_request(ns, minor_opcode, fixed, fixed_len, var, var_len, 1,
                      rep, NULL, NULL);
}

const char *xis_ns_strerror(int err)
{
    switch (err) {
    case 0: return "success";
    case -1: return "local failure (memory or connection)";
    case -2: return "timed out";
    case XERR_BAD_REQUEST: return "BadRequest (unknown request)";
    case XERR_BAD_VALUE: return "BadValue (reserved capability/attribute bit)";
    case XERR_BAD_MATCH: return "BadMatch (token handle not in that namespace)";
    case XERR_BAD_ACCESS: return "BadAccess (built-in, busy, or not superPower)";
    case XERR_BAD_ALLOC: return "BadAlloc (server out of memory)";
    case XERR_BAD_NAME: return "BadName (no such namespace, duplicate, or bad name)";
    default: return "unknown X error";
    }
}

XisNs *xis_ns_connect(const char *display_name, XisNsStatus *status)
{
    XisNsStatus st = XIS_NS_OK;
    Display *dpy = XOpenDisplay(display_name);
    if (!dpy) {
        st = XIS_NS_NO_SERVER;
        goto out;
    }
    int opcode, event, error;
    if (!XQueryExtension(dpy, XNS_EXTENSION_NAME, &opcode, &event, &error)) {
        /* Absent, disabled, or invisible to a non-superPower client:
         * indistinguishable from here, and all mean "no containers". */
        st = XIS_NS_NO_PROTOCOL;
        XCloseDisplay(dpy);
        goto out;
    }
    XisNs *ns = calloc(1, sizeof(*ns));
    if (!ns) {
        st = XIS_NS_NO_SERVER;
        XCloseDisplay(dpy);
        goto out;
    }
    ns->dpy = dpy;
    ns->opcode = opcode;

    QueryVersionReq req = {
        .clientMajorVersion = XNS_MAJOR_VERSION,
        .clientMinorVersion = XNS_MINOR_VERSION,
    };
    NsReply rep;
    if (ns_request(ns, XNS_QUERY_VERSION, &req, sizeof(req), NULL, NULL, 0,
                   &rep, NULL, NULL) != 0) {
        st = XIS_NS_NO_PROTOCOL;
        xis_ns_close(ns);
        ns = NULL;
        goto out;
    }
    ns->major = reply_card16(&rep, 8);
    ns->minor = reply_card16(&rep, 10);
    if (ns->major != XNS_MAJOR_VERSION) {
        st = XIS_NS_BAD_VERSION;
        xis_ns_close(ns);
        ns = NULL;
        goto out;
    }
    if (status)
        *status = XIS_NS_OK;
    return ns;
out:
    if (status)
        *status = st;
    return NULL;
}

void xis_ns_close(XisNs *ns)
{
    if (!ns)
        return;
    if (ns->dpy)
        XCloseDisplay(ns->dpy);
    free(ns);
}

void xis_ns_version(const XisNs *ns, int *major, int *minor)
{
    if (major)
        *major = ns->major;
    if (minor)
        *minor = ns->minor;
}

int xis_ns_own_namespace(XisNs *ns, char *out, size_t outsz)
{
    GetClientNamespaceReq req = { .clientResource = 0 };
    NsReply rep;
    unsigned char *extra = NULL;
    size_t extra_len = 0;
    int rc = ns_request(ns, XNS_GET_CLIENT_NAMESPACE, &req, sizeof(req),
                        NULL, NULL, 0, &rep, &extra, &extra_len);
    if (rc != 0)
        return rc;
    size_t name_len = reply_card16(&rep, 8);
    if (name_len > extra_len)
        name_len = extra_len;
    if (out && outsz > 0) {
        size_t copy = name_len < outsz - 1 ? name_len : outsz - 1;
        memcpy(out, extra, copy);
        out[copy] = '\0';
    }
    free(extra);
    return 0;
}

int xis_ns_list(XisNs *ns, XisNsInfo *out, int max, int *count)
{
    /* ListNamespaces is a bare 4-byte request. */
    struct {
        CARD8 reqType, xnsReqType;
        CARD16 length;
    } req = { 0 };
    NsReply rep;
    unsigned char *extra = NULL;
    size_t extra_len = 0;
    int rc = ns_request(ns, XNS_LIST_NAMESPACES, &req, sizeof(req),
                        NULL, NULL, 0, &rep, &extra, &extra_len);
    if (rc != 0)
        return rc;
    uint32_t total = reply_card32(&rep, 0);
    if (count)
        *count = (int)total;

    /* Records: capabilities, attributes, refcnt, numTokens (CARD32
     * each), nameLen (CARD16), pad (CARD16), name padded to 4. */
    size_t off = 0;
    for (uint32_t i = 0; i < total; i++) {
        if (off + 20 > extra_len)
            break; /* truncated tail: stop rather than read past it */
        uint32_t caps, attrs, refcnt, tokens;
        uint16_t name_len;
        memcpy(&caps, extra + off, 4);
        memcpy(&attrs, extra + off + 4, 4);
        memcpy(&refcnt, extra + off + 8, 4);
        memcpy(&tokens, extra + off + 12, 4);
        memcpy(&name_len, extra + off + 16, 2);
        off += 20;
        if (off + name_len > extra_len)
            break;
        if (out && (int)i < max) {
            XisNsInfo *info = &out[i];
            size_t copy = name_len < sizeof(info->name) - 1
                              ? name_len : sizeof(info->name) - 1;
            memcpy(info->name, extra + off, copy);
            info->name[copy] = '\0';
            info->capabilities = caps;
            info->attributes = attrs;
            info->refcnt = refcnt;
            info->num_tokens = tokens;
        }
        off += (name_len + 3) & ~(size_t)3;
    }
    free(extra);
    return 0;
}

int xis_ns_query(XisNs *ns, const char *name, XisNsInfo *out)
{
    NameReq req = { .nameLen = (CARD16)strlen(name) };
    NsReply rep;
    int rc = ns_name_request(ns, XNS_QUERY_NAMESPACE, &req, sizeof(req), name, &rep);
    if (rc != 0)
        return rc;
    if (out) {
        memset(out, 0, sizeof(*out));
        snprintf(out->name, sizeof(out->name), "%s", name);
        out->capabilities = reply_card32(&rep, 0);
        out->attributes = reply_card32(&rep, 1);
        out->refcnt = reply_card32(&rep, 2);
        out->num_tokens = reply_card32(&rep, 3);
    }
    return 0;
}

int xis_ns_create(XisNs *ns, const char *name, uint32_t capabilities, int transient)
{
    CreateNamespaceReq req = {
        .capabilities = capabilities,
        .attributes = transient ? XIS_NS_ATTR_TRANSIENT : 0,
        .nameLen = (CARD16)strlen(name),
    };
    NsReply rep;
    return ns_name_request(ns, XNS_CREATE_NAMESPACE, &req, sizeof(req), name, &rep);
}

int xis_ns_delete(XisNs *ns, const char *name, int kill_clients)
{
    DeleteNamespaceReq req = {
        .onClients = kill_clients ? 1 : 0,
        .nameLen = (CARD16)strlen(name),
    };
    NsReply rep;
    return ns_name_request(ns, XNS_DELETE_NAMESPACE, &req, sizeof(req), name, &rep);
}

int xis_ns_set_capabilities(XisNs *ns, const char *name, uint32_t mask,
                            uint32_t values, uint32_t *result)
{
    SetNamespaceFlagsReq req = {
        .valueMask = mask,
        .values = values,
        .nameLen = (CARD16)strlen(name),
    };
    NsReply rep;
    int rc = ns_name_request(ns, XNS_SET_NAMESPACE_FLAGS, &req, sizeof(req), name, &rep);
    if (rc == 0 && result)
        *result = reply_card32(&rep, 0);
    return rc;
}

int xis_ns_add_token(XisNs *ns, const char *name, const char *proto,
                     const void *data, size_t data_len, uint32_t *handle_out)
{
    AddAuthTokenReq req = {
        .nameLen = (CARD16)strlen(name),
        .protoLen = (CARD16)strlen(proto),
        .dataLen = (CARD16)data_len,
    };
    const void *var[3] = { name, proto, data };
    size_t var_len[3] = { strlen(name), strlen(proto), data_len };
    NsReply rep;
    int rc = ns_request(ns, XNS_ADD_AUTH_TOKEN, &req, sizeof(req),
                        var, var_len, 3, &rep, NULL, NULL);
    if (rc == 0 && handle_out)
        *handle_out = reply_card32(&rep, 0);
    return rc;
}

int xis_ns_remove_token(XisNs *ns, const char *name, uint32_t handle)
{
    RemoveAuthTokenReq req = {
        .tokenHandle = handle,
        .nameLen = (CARD16)strlen(name),
    };
    NsReply rep;
    return ns_name_request(ns, XNS_REMOVE_AUTH_TOKEN, &req, sizeof(req), name, &rep);
}

/* --- launching into a namespace ----------------------------------- */

static int random_bytes(unsigned char *buf, size_t len)
{
    size_t done = 0;
    while (done < len) {
        ssize_t n = getrandom(buf + done, len - done, 0);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        done += (size_t)n;
    }
    if (done == len)
        return 0;
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0)
        return -1;
    done = 0;
    while (done < len) {
        ssize_t n = read(fd, buf + done, len - done);
        if (n <= 0) {
            if (n < 0 && errno == EINTR)
                continue;
            close(fd);
            return -1;
        }
        done += (size_t)n;
    }
    close(fd);
    return 0;
}

/* Writes a one-entry Xauthority file holding `cookie` as a
 * MIT-MAGIC-COOKIE-1. FamilyWild with empty address/number matches
 * any display, which is what a file minted for one launch wants;
 * the file itself is the secret and is created 0600 in
 * $XDG_RUNTIME_DIR (falling back to /tmp). The format is the libXau
 * one: CARD16 family, then counted strings (address, number, name,
 * data), lengths big-endian. Written by hand so nothing depends on
 * the xauth command being installed. */
static int write_cookie_file(const unsigned char cookie[16], char *path_out, size_t pathsz)
{
    const char *dir = getenv("XDG_RUNTIME_DIR");
    if (!dir || !*dir)
        dir = "/tmp";
    if (snprintf(path_out, pathsz, "%s/xis-ns-cookie-XXXXXX", dir) >= (int)pathsz)
        return -1;
    int fd = mkstemp(path_out);
    if (fd < 0)
        return -1;

    static const char proto[] = "MIT-MAGIC-COOKIE-1";
    unsigned char buf[2 + 2 + 2 + 2 + (sizeof(proto) - 1) + 2 + 16];
    size_t off = 0;
    /* family = FamilyWild (65535), address "", number "" */
    buf[off++] = 0xff; buf[off++] = 0xff;
    buf[off++] = 0; buf[off++] = 0;
    buf[off++] = 0; buf[off++] = 0;
    buf[off++] = 0; buf[off++] = (unsigned char)(sizeof(proto) - 1);
    memcpy(buf + off, proto, sizeof(proto) - 1);
    off += sizeof(proto) - 1;
    buf[off++] = 0; buf[off++] = 16;
    memcpy(buf + off, cookie, 16);
    off += 16;

    size_t written = 0;
    while (written < off) {
        ssize_t n = write(fd, buf + written, off - written);
        if (n <= 0) {
            if (n < 0 && errno == EINTR)
                continue;
            close(fd);
            unlink(path_out);
            return -1;
        }
        written += (size_t)n;
    }
    if (close(fd) != 0) {
        unlink(path_out);
        return -1;
    }
    return 0;
}

/* Token + cookie file for a namespace that already exists (whether
 * xis_ns_launch_new() just created it or it was already there). */
static int launch_token(XisNs *ns, XisNsLaunch *out)
{
    unsigned char cookie[16];
    if (random_bytes(cookie, sizeof(cookie)) != 0)
        return -1;
    uint32_t handle = 0;
    int rc = xis_ns_add_token(ns, out->name, "MIT-MAGIC-COOKIE-1",
                              cookie, sizeof(cookie), &handle);
    if (rc != 0)
        return rc;
    out->token_handle = handle;
    if (write_cookie_file(cookie, out->cookie_path, sizeof(out->cookie_path)) != 0) {
        xis_ns_remove_token(ns, out->name, handle);
        out->token_handle = 0;
        return -1;
    }
    return 0;
}

int xis_ns_anon_cookie_file(char *path_out, size_t pathsz)
{
    unsigned char cookie[16];
    if (random_bytes(cookie, sizeof(cookie)) != 0)
        return -1;
    return write_cookie_file(cookie, path_out, pathsz);
}

int xis_ns_launch_existing(XisNs *ns, const char *name, XisNsLaunch *out)
{
    memset(out, 0, sizeof(*out));
    snprintf(out->name, sizeof(out->name), "%s", name);
    out->created = 0;
    return launch_token(ns, out);
}

int xis_ns_launch_new(XisNs *ns, const char *prefix, uint32_t capabilities,
                      XisNsLaunch *out)
{
    /* Sanitise the prefix into the server's name charset; it is a
     * label for humans reading the namespace list, nothing more. */
    char clean[33];
    size_t n = 0;
    for (const char *p = prefix ? prefix : ""; *p && n < sizeof(clean) - 1; p++) {
        unsigned char c = (unsigned char)*p;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.')
            clean[n++] = (char)c;
        else if (n > 0 && clean[n - 1] != '-')
            clean[n++] = '-';
    }
    while (n > 0 && clean[n - 1] == '-')
        n--;
    clean[n] = '\0';
    if (n == 0)
        snprintf(clean, sizeof(clean), "ki");

    memset(out, 0, sizeof(*out));
    int rc = XERR_BAD_NAME;
    for (int attempt = 0; attempt < 8 && rc == XERR_BAD_NAME; attempt++) {
        unsigned char rnd[4];
        if (random_bytes(rnd, sizeof(rnd)) != 0)
            return -1;
        snprintf(out->name, sizeof(out->name), "%s-%ld-%02x%02x%02x%02x",
                 clean, (long)getpid(), rnd[0], rnd[1], rnd[2], rnd[3]);
        rc = xis_ns_create(ns, out->name, capabilities, 1 /* transient */);
    }
    if (rc != 0)
        return rc;
    out->created = 1;
    rc = launch_token(ns, out);
    if (rc != 0) {
        xis_ns_delete(ns, out->name, 0);
        out->created = 0;
        return rc;
    }
    return 0;
}

int xis_ns_wait_clients(XisNs *ns, const char *name, uint32_t min_clients,
                        int timeout_ms)
{
    struct timespec deadline;
    clock_gettime(CLOCK_MONOTONIC, &deadline);
    deadline.tv_sec += timeout_ms / 1000;
    deadline.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (deadline.tv_nsec >= 1000000000L) {
        deadline.tv_sec++;
        deadline.tv_nsec -= 1000000000L;
    }
    for (;;) {
        XisNsInfo info;
        int rc = xis_ns_query(ns, name, &info);
        if (rc != 0)
            return rc;
        if (info.refcnt >= min_clients)
            return 0;
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec > deadline.tv_sec ||
            (now.tv_sec == deadline.tv_sec && now.tv_nsec >= deadline.tv_nsec))
            return -2;
        struct timespec nap = { 0, 50 * 1000 * 1000 };
        nanosleep(&nap, NULL);
    }
}

int xis_ns_launch_commit(XisNs *ns, XisNsLaunch *launch)
{
    int rc = 0;
    if (launch->token_handle)
        rc = xis_ns_remove_token(ns, launch->name, launch->token_handle);
    /* The cookie file goes either way: it is a live credential for
     * as long as the token exists, and dead weight after. */
    if (launch->cookie_path[0])
        unlink(launch->cookie_path);
    launch->token_handle = 0;
    launch->cookie_path[0] = '\0';
    return rc;
}

int xis_ns_launch_abort(XisNs *ns, XisNsLaunch *launch)
{
    int rc = xis_ns_launch_commit(ns, launch);
    if (launch->created) {
        int drc = xis_ns_delete(ns, launch->name, 0);
        /* Already gone (auto-removed, or never created) is the
         * outcome abort wanted anyway. */
        if (rc == 0 && drc != 0 && drc != XERR_BAD_NAME)
            rc = drc;
        launch->created = 0;
    }
    return rc;
}
