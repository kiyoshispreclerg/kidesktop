/* xns_spike - throwaway driver for shared/xis_namespace.c, to check
 * the X-NAMESPACE management protocol against a real server (XiS or
 * XLibre >= 25.3 with a namespace config; stock 25.2.x has the
 * static namespaces but no management protocol, so probe reports it
 * absent there). Not installed, not part of `make check`: build with
 * `make -C shared/tests spike` and run it inside the session.
 *
 *   xns_spike probe
 *       Connect, print the protocol version, our own namespace and
 *       every namespace the server knows.
 *
 *   xns_spike run [--caps a,b,c] [--prefix name] -- command [args...]
 *       Create a transient namespace with those capabilities, mint a
 *       token, run the command with $XAUTHORITY pointing at the
 *       cookie file, wait for it to connect, remove the token, wait
 *       for it to exit, and check the namespace is gone.
 *
 *   xns_spike run --existing NAME -- command [args...]
 *       Same, but join an existing namespace with a temporary token
 *       instead of creating a transient one.
 *
 *   xns_spike anon -- command [args...]
 *       Run the command with a cookie that is registered nowhere:
 *       does the server let it in (as anon), or refuse the
 *       connection? This is the open question behind an "Anonymous"
 *       menu entry.
 *
 *   xns_spike connect
 *       Just connect to $DISPLAY and say so; a payload for the
 *       modes above that needs no other program installed. When the
 *       management protocol is visible from inside, also print the
 *       namespace it landed in (from a restricted namespace it is
 *       invisible, which is itself the answer).
 */
#define _GNU_SOURCE
#include "xis_namespace.h"

#include <X11/Xlib.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

static const struct {
    const char *name;
    uint32_t bit;
} cap_names[] = {
    { "mouse-motion", XIS_NS_CAP_MOUSE_MOTION },
    { "shape", XIS_NS_CAP_SHAPE },
    { "transparency", XIS_NS_CAP_TRANSPARENCY },
    { "xinput", XIS_NS_CAP_INPUT },
    { "xkeyboard", XIS_NS_CAP_KEYBOARD },
    { "admin", XIS_NS_CAP_ADMIN },
    { "superpower", XIS_NS_CAP_ADMIN },
};

static void print_caps(uint32_t caps)
{
    int first = 1;
    for (size_t i = 0; i < sizeof(cap_names) / sizeof(cap_names[0]); i++) {
        if (i > 0 && cap_names[i].bit == cap_names[i - 1].bit)
            continue; /* admin/superpower alias */
        if (caps & cap_names[i].bit) {
            printf("%s%s", first ? "" : ",", cap_names[i].name);
            first = 0;
        }
    }
    if (first)
        printf("-");
}

static int parse_caps(const char *list, uint32_t *out)
{
    *out = 0;
    if (!list || !strcmp(list, "none") || !*list)
        return 0;
    if (!strcmp(list, "all")) {
        *out = XIS_NS_CAP_ALL;
        return 0;
    }
    char *copy = strdup(list);
    for (char *tok = strtok(copy, ","); tok; tok = strtok(NULL, ",")) {
        int found = 0;
        for (size_t i = 0; i < sizeof(cap_names) / sizeof(cap_names[0]); i++) {
            if (!strcmp(tok, cap_names[i].name)) {
                *out |= cap_names[i].bit;
                found = 1;
            }
        }
        if (!found) {
            fprintf(stderr, "unknown capability: %s\n", tok);
            free(copy);
            return -1;
        }
    }
    free(copy);
    return 0;
}

static XisNs *connect_or_report(void)
{
    XisNsStatus status;
    XisNs *ns = xis_ns_connect(NULL, &status);
    if (ns)
        return ns;
    switch (status) {
    case XIS_NS_NO_SERVER:
        fprintf(stderr, "cannot connect to display %s\n",
                getenv("DISPLAY") ? getenv("DISPLAY") : "(unset)");
        break;
    case XIS_NS_NO_PROTOCOL:
        fprintf(stderr,
                "X-NAMESPACE management protocol not visible: stock 25.2.x,\n"
                "namespaces disabled (no -namespace config), or this client\n"
                "is not in a superPower namespace.\n");
        break;
    case XIS_NS_BAD_VERSION:
        fprintf(stderr, "X-NAMESPACE answered with an unsupported major version\n");
        break;
    default:
        fprintf(stderr, "xis_ns_connect failed\n");
        break;
    }
    return NULL;
}

static int cmd_probe(void)
{
    XisNs *ns = connect_or_report();
    if (!ns)
        return 2;
    int major, minor;
    xis_ns_version(ns, &major, &minor);
    printf("protocol: X-NAMESPACE %d.%d\n", major, minor);
    char own[XIS_NS_NAME_MAX + 1];
    int rc = xis_ns_own_namespace(ns, own, sizeof(own));
    if (rc == 0)
        printf("own namespace: %s\n", own);
    else
        printf("own namespace: error %d (%s)\n", rc, xis_ns_strerror(rc));

    XisNsInfo infos[64];
    int count = 0;
    rc = xis_ns_list(ns, infos, 64, &count);
    if (rc != 0) {
        printf("list: error %d (%s)\n", rc, xis_ns_strerror(rc));
        xis_ns_close(ns);
        return 1;
    }
    printf("namespaces: %d\n", count);
    for (int i = 0; i < count && i < 64; i++) {
        printf("  %-32s caps=", infos[i].name);
        print_caps(infos[i].capabilities);
        printf(" attrs=%s%s refcnt=%u tokens=%u\n",
               infos[i].attributes & XIS_NS_ATTR_IMMUTABLE ? "immutable " : "",
               infos[i].attributes & XIS_NS_ATTR_TRANSIENT ? "transient" : "",
               infos[i].refcnt, infos[i].num_tokens);
    }
    xis_ns_close(ns);
    return 0;
}

/* Fork+exec the command with XAUTHORITY set (or unset when path is
 * NULL), wait for it, return its exit status. */
static pid_t spawn_with_cookie(const char *cookie_path, char *const argv[])
{
    pid_t pid = fork();
    if (pid == 0) {
        if (cookie_path)
            setenv("XAUTHORITY", cookie_path, 1);
        execvp(argv[0], argv);
        perror(argv[0]);
        _exit(127);
    }
    return pid;
}

static int wait_status(pid_t pid)
{
    int status = 0;
    while (waitpid(pid, &status, 0) < 0)
        ;
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    if (WIFSIGNALED(status))
        return 128 + WTERMSIG(status);
    return 1;
}

static int cmd_run(int argc, char **argv)
{
    uint32_t caps = 0;
    const char *prefix = "spike";
    const char *existing = NULL;
    int i = 0;
    for (; i < argc; i++) {
        if (!strcmp(argv[i], "--"))
            break;
        if (!strcmp(argv[i], "--caps") && i + 1 < argc) {
            if (parse_caps(argv[++i], &caps) != 0)
                return 1;
        } else if (!strcmp(argv[i], "--prefix") && i + 1 < argc) {
            prefix = argv[++i];
        } else if (!strcmp(argv[i], "--existing") && i + 1 < argc) {
            existing = argv[++i];
        } else {
            fprintf(stderr, "run: unknown option %s\n", argv[i]);
            return 1;
        }
    }
    if (i >= argc || !argv[i + 1]) {
        fprintf(stderr, "run: missing -- command\n");
        return 1;
    }
    char **cmd = &argv[i + 1];

    XisNs *ns = connect_or_report();
    if (!ns)
        return 2;

    XisNsLaunch launch;
    int rc = existing ? xis_ns_launch_existing(ns, existing, &launch)
                      : xis_ns_launch_new(ns, prefix, caps, &launch);
    if (rc != 0) {
        fprintf(stderr, "launch setup: error %d (%s)\n", rc, xis_ns_strerror(rc));
        xis_ns_close(ns);
        return 1;
    }
    printf("namespace: %s (%s), cookie: %s\n", launch.name,
           launch.created ? "transient, created" : "existing", launch.cookie_path);

    XisNsInfo before;
    uint32_t baseline = 0;
    if (xis_ns_query(ns, launch.name, &before) == 0)
        baseline = before.refcnt;

    pid_t pid = spawn_with_cookie(launch.cookie_path, cmd);
    if (pid < 0) {
        perror("fork");
        xis_ns_launch_abort(ns, &launch);
        xis_ns_close(ns);
        return 1;
    }

    /* Wait for the client, but not past the command's own exit: a
     * program that dies before connecting will never connect. */
    int child_status = 0, child_done = 0;
    rc = -2;
    for (int waited = 0; waited < 10000 && rc == -2; waited += 200) {
        rc = xis_ns_wait_clients(ns, launch.name, baseline + 1, 200);
        if (rc == -2 && waitpid(pid, &child_status, WNOHANG) == pid)
            child_done = 1;
        if (child_done)
            break;
    }
    if (rc == 15 && launch.created) {
        /* BadName while waiting: the transient namespace is already
         * gone, which only happens if a client connected and left
         * again between polls. That is a launch that worked, just
         * faster than the polling. */
        printf("namespace already gone: client connected and exited between polls\n");
        rc = 0;
        launch.created = 0; /* nothing left to check or clean */
        launch.token_handle = 0;
        unlink(launch.cookie_path);
        launch.cookie_path[0] = '\0';
    }
    if (rc == 0) {
        if (launch.token_handle) {
            printf("client connected; removing token\n");
            rc = xis_ns_launch_commit(ns, &launch);
            if (rc != 0)
                printf("token removal: error %d (%s)\n", rc, xis_ns_strerror(rc));
        }
    } else {
        printf("client never connected (%s); aborting launch\n",
               rc == -2 ? "timeout" : xis_ns_strerror(rc));
        xis_ns_launch_abort(ns, &launch);
    }

    int status;
    if (child_done) {
        if (WIFEXITED(child_status))
            status = WEXITSTATUS(child_status);
        else if (WIFSIGNALED(child_status))
            status = 128 + WTERMSIG(child_status);
        else
            status = 1;
    } else {
        status = wait_status(pid);
    }
    printf("command exited: %d\n", status);

    if (launch.created) {
        /* The transient namespace should have vanished with its
         * last client; give the server a moment to notice. */
        int gone = 0;
        for (int tries = 0; tries < 40 && !gone; tries++) {
            XisNsInfo info;
            gone = xis_ns_query(ns, launch.name, &info) == 15; /* BadName */
            if (!gone)
                usleep(50 * 1000);
        }
        printf("transient namespace %s after exit\n",
               gone ? "is gone, as expected" : "STILL EXISTS (unexpected)");
        if (!gone) {
            xis_ns_delete(ns, launch.name, 0);
            printf("deleted it explicitly\n");
        }
    }
    xis_ns_close(ns);
    return status;
}

static int cmd_anon(int argc, char **argv)
{
    if (argc < 2 || strcmp(argv[0], "--")) {
        fprintf(stderr, "anon: missing -- command\n");
        return 1;
    }
    /* A cookie file whose cookie is registered in no namespace:
     * reuse the launch machinery against a namespace we then abort,
     * which removes the token and leaves the file's cookie unknown
     * to the server -- but commit/abort also unlink the file, so
     * instead mint one directly through a throwaway transient and
     * keep a copy of the path before aborting. Simpler: create the
     * launch, copy the cookie file, abort, run with the copy. */
    XisNs *ns = connect_or_report();
    if (!ns)
        return 2;
    XisNsLaunch launch;
    int rc = xis_ns_launch_new(ns, "anon-probe", 0, &launch);
    if (rc != 0) {
        fprintf(stderr, "anon setup: error %d (%s)\n", rc, xis_ns_strerror(rc));
        xis_ns_close(ns);
        return 1;
    }
    char copy_path[520];
    snprintf(copy_path, sizeof(copy_path), "%s.anon", launch.cookie_path);
    FILE *in = fopen(launch.cookie_path, "rb");
    FILE *out = fopen(copy_path, "wb");
    if (!in || !out) {
        perror("cookie copy");
        if (in) fclose(in);
        if (out) fclose(out);
        xis_ns_launch_abort(ns, &launch);
        xis_ns_close(ns);
        return 1;
    }
    int ch;
    while ((ch = fgetc(in)) != EOF)
        fputc(ch, out);
    fclose(in);
    fclose(out);
    /* Now the cookie in copy_path is registered nowhere. */
    xis_ns_launch_abort(ns, &launch);
    xis_ns_close(ns);

    printf("running with an unregistered cookie: %s\n", copy_path);
    pid_t pid = spawn_with_cookie(copy_path, &argv[1]);
    int status = pid < 0 ? 1 : wait_status(pid);
    unlink(copy_path);
    printf("command exited: %d (%s)\n", status,
           status == 0 ? "server let it in -- anon is launchable"
                       : "refused or failed -- anon may not be launchable");
    return status;
}

static int cmd_connect(int hold_seconds)
{
    Display *dpy = XOpenDisplay(NULL);
    if (!dpy) {
        printf("connect: refused\n");
        return 1;
    }
    printf("connect: ok\n");
    if (hold_seconds > 0) {
        /* Keep the connection (and with it a transient namespace)
         * alive while the manager side does its waiting. */
        sleep((unsigned)hold_seconds);
        XCloseDisplay(dpy);
        printf("connect: held %ds, closing\n", hold_seconds);
        return 0;
    }
    XCloseDisplay(dpy);
    XisNsStatus status;
    XisNs *ns = xis_ns_connect(NULL, &status);
    if (ns) {
        char own[XIS_NS_NAME_MAX + 1];
        if (xis_ns_own_namespace(ns, own, sizeof(own)) == 0)
            printf("management visible from inside; own namespace: %s\n", own);
        xis_ns_close(ns);
    } else {
        printf("management protocol not visible from inside (restricted namespace)\n");
    }
    return 0;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc < 2) {
        fprintf(stderr, "usage: %s probe | run [opts] -- cmd... | anon -- cmd... | connect\n",
                argv[0]);
        return 1;
    }
    if (!strcmp(argv[1], "probe"))
        return cmd_probe();
    if (!strcmp(argv[1], "run"))
        return cmd_run(argc - 2, argv + 2);
    if (!strcmp(argv[1], "anon"))
        return cmd_anon(argc - 2, argv + 2);
    if (!strcmp(argv[1], "connect"))
        return cmd_connect(argc > 2 ? atoi(argv[2]) : 0);
    fprintf(stderr, "unknown mode: %s\n", argv[1]);
    return 1;
}
