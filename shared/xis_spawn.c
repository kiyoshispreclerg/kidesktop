/* xis_spawn - see xis_spawn.h for what "detached" has to mean here and
 * why the cgroup half of it needs systemd-run. */
#include "xis_spawn.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

/* A command that is more than one simple command can't be `exec`'d --
 * the shell has to stay alive to sequence it. Anything in this set means
 * "keep the shell": `;` and newline (sequence), `&` (background, and
 * `&&`), `|` (pipe, and `||`), `(`/`)` (subshell -- `exec (a)` is a
 * syntax error, not a command). Quotes, $VAR, redirections and leading
 * VAR=val assignments are all fine after an `exec` and deliberately not
 * listed. */
static int cmd_needs_shell(const char *cmd)
{
    return strpbrk(cmd, ";&|\n()") != NULL;
}

/* $PATH lookup for an executable, so a missing systemd-run is detected
 * before we commit to exec'ing it (and can fall back) rather than after.
 * Writes nothing and returns 0 if not found. */
static int find_in_path(const char *bin, char *out, size_t outsz)
{
    const char *path = getenv("PATH");
    if (!path || !path[0]) {
        path = "/usr/local/bin:/usr/bin:/bin";
    }
    for (const char *p = path; *p;) {
        const char *colon = strchr(p, ':');
        size_t len = colon ? (size_t)(colon - p) : strlen(p);
        /* An empty PATH element means the current directory; never
         * accept one for this lookup. */
        if (len > 0 && len < outsz) {
            snprintf(out, outsz, "%.*s/%s", (int)len, p, bin);
            if (access(out, X_OK) == 0) {
                return 1;
            }
        }
        if (!colon) {
            break;
        }
        p = colon + 1;
    }
    out[0] = 0;
    return 0;
}

/* Can this session hand a launched app its own transient scope? All
 * three have to hold: a systemd boot at all, a *live* systemd --user for
 * this uid (--user talks to that, not to PID 1), and systemd-run itself
 * installed. Cached: the answer can't change within one session, and
 * this runs on every launch. */
static int transient_scope_available(void)
{
    static int cached = -1;
    if (cached >= 0) {
        return cached;
    }
    cached = 0;

    if (access("/run/systemd/system", F_OK) != 0) {
        return cached; /* not a systemd boot (sysvinit) -- nothing to escape */
    }

    const char *runtime_dir = getenv("XDG_RUNTIME_DIR");
    char private_sock[256];
    if (runtime_dir && runtime_dir[0]) {
        snprintf(private_sock, sizeof(private_sock), "%s/systemd/private", runtime_dir);
    } else {
        snprintf(private_sock, sizeof(private_sock), "/run/user/%u/systemd/private", (unsigned)getuid());
    }
    if (access(private_sock, F_OK) != 0) {
        return cached; /* no per-user manager: --user would just fail */
    }

    char bin[512];
    if (!find_in_path("systemd-run", bin, sizeof(bin))) {
        return cached;
    }

    cached = 1;
    return cached;
}

/* Names the transient scope after the program being launched, in the
 * app-<name>-<unique>.scope shape systemd's own launchers use -- so a
 * cgroup-grouping task manager labels the app as itself instead of as
 * whatever generated name systemd-run would have picked (or, before any
 * of this, as xispanel). Unique part is the caller's pid, which is the
 * pid that ends up *in* the scope (we exec from here), so it is unique
 * for as long as that scope can exist.
 *
 * `cmd`'s first token is the program: leading VAR=val assignments and
 * any quoting the caller added are skipped, and only the basename's
 * name-safe characters are kept. */
static void build_scope_unit(const char *cmd, char *out, size_t outsz)
{
    const char *p = cmd;
    const char *tok_end;
    for (;;) {
        while (*p == ' ' || *p == '\t' || *p == '\'' || *p == '"') {
            p++;
        }
        tok_end = p;
        while (*tok_end && *tok_end != ' ' && *tok_end != '\t' && *tok_end != '\'' && *tok_end != '"') {
            tok_end++;
        }
        /* An =-containing first token is an environment assignment, not
         * the program (`GDK_SCALE=2 foo`); the program is the next one. */
        const char *eq = memchr(p, '=', (size_t)(tok_end - p));
        if (!eq || tok_end == p) {
            break;
        }
        p = tok_end;
        if (!*p) {
            break;
        }
    }
    const char *slash = p;
    for (const char *s = p; s < tok_end; s++) {
        if (*s == '/') {
            slash = s + 1;
        }
    }

    char name[64];
    size_t n = 0;
    for (const char *s = slash; s < tok_end && n + 1 < sizeof(name); s++) {
        unsigned char c = (unsigned char)*s;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '.') {
            name[n++] = (char)c;
        } else if (c == '-' && n > 0) {
            name[n++] = (char)c;
        }
    }
    name[n] = 0;
    if (!n) {
        snprintf(name, sizeof(name), "app");
    }

    snprintf(out, outsz, "app-%s-%u.scope", name, (unsigned)getpid());
}

/* setenv() each "NAME=VALUE" of a NULL-terminated array. Only ever
 * called in the forked child, right before exec. An entry with no '=' or
 * an empty name is skipped rather than treated as an error -- there is
 * nobody left to report it to at this point. */
static void apply_env(const char *const *env)
{
    for (const char *const *e = env; e && *e; e++) {
        const char *eq = strchr(*e, '=');
        if (!eq || eq == *e) {
            continue;
        }
        char name[128];
        size_t len = (size_t)(eq - *e);
        if (len >= sizeof(name)) {
            continue;
        }
        memcpy(name, *e, len);
        name[len] = 0;
        setenv(name, eq + 1, 1);
    }
}

/* The grandchild's half of every launch: apply `env`, then exec the
 * command -- through its own transient systemd scope where the
 * session has one. Never returns. */
static void spawn_exec(const char *cmd, const char *const *env)
{
    apply_env(env);

    /* `exec ` so the shell replaces itself instead of parking in wait()
     * for the app -- see xis_spawn.h. */
    char shell_cmd[4096];
    if (cmd_needs_shell(cmd)) {
        snprintf(shell_cmd, sizeof(shell_cmd), "%s", cmd);
    } else {
        snprintf(shell_cmd, sizeof(shell_cmd), "exec %s", cmd);
    }

    if (transient_scope_available()) {
        char unit[160];
        build_scope_unit(cmd, unit, sizeof(unit));
        char unit_arg[176];
        snprintf(unit_arg, sizeof(unit_arg), "--unit=%s", unit);
        /* --collect: a scope whose app exits nonzero is garbage-collected
         * instead of lingering in "failed" state and blocking its own
         * name. -q: no "Running as unit ..." on our stderr.
         * The command still goes through a shell, because callers pass a
         * command *string* (quoting, $VAR, redirections) rather than an
         * argv -- but that shell exec's into the app per shell_cmd above,
         * so nothing extra survives in the tree. */
        char *argv[] = {"systemd-run", "--user", "--scope", "--collect", "-q", unit_arg,
                        "--", "/bin/sh", "-c", shell_cmd, NULL};
        execvp("systemd-run", argv);
        /* Only reachable if systemd-run vanished between the cached
         * availability check and now; launching the app un-escaped beats
         * not launching it. */
    }

    execl("/bin/sh", "sh", "-c", shell_cmd, (char *)NULL);
    _exit(127);
}

void xis_spawn_detached(const char *cmd)
{
    xis_spawn_detached_env(cmd, NULL);
}

void xis_spawn_detached_env(const char *cmd, const char *const *env)
{
    if (!cmd || !cmd[0]) {
        return;
    }

    pid_t pid = fork();
    if (pid < 0) {
        perror("xis_spawn: fork");
        return;
    }
    if (pid != 0) {
        /* Reap the intermediate child here rather than relying on the
         * caller's SIGCHLD disposition: it has already exited (or is
         * about to -- all it does is fork and _exit), so this doesn't
         * block on the application, and it means a caller with no
         * SIGCHLD handler and no SIG_IGN (kiwm) collects no zombie
         * either. Harmlessly fails with ECHILD where SIGCHLD *is*
         * SIG_IGN and the kernel got there first (xispanel/xisserve). */
        waitpid(pid, NULL, 0);
        return;
    }

    setsid();
    /* The double fork: this first child exits immediately below,
     * orphaning the grandchild that execs `cmd` -- the kernel reparents
     * it to init (or whatever subreaper owns the tree), not to us.
     * setsid() alone detaches the controlling terminal but leaves ppid
     * pointing at the caller for as long as the app runs. */
    pid_t pid2 = fork();
    if (pid2 < 0) {
        _exit(1);
    }
    if (pid2 > 0) {
        _exit(0);
    }

    spawn_exec(cmd, env);
}

#ifndef XIS_SPAWN_NO_NAMESPACE
/* Container launches (xis_spawn_detached_ns). The setup -- namespace,
 * token, cookie file -- happens in the caller, synchronously, so a
 * failure is reported before anything is launched; the waiting does
 * not. A monitor child, detached the same way the app itself is,
 * launches the command through spawn_exec() above and then watches
 * the namespace's client count: once the program has connected, the
 * token is removed (only the running program stays inside); if it
 * never connects, everything is torn down. The monitor opens its
 * own management connection, so no Display is ever used across a
 * fork, and it exits as soon as the token question is settled --
 * the namespace itself then lives and dies with the program. */
#include "xis_namespace.h"
#include "xis_namespace_conf.h"

#include <time.h>

/* How long the monitor waits for the program to connect before
 * giving up and tearing the container down. Generous: a cold
 * Firefox or LibreOffice can take a while to first touch the
 * display, and the cost of waiting is one idle monitor process. */
#define NS_CONNECT_TIMEOUT_MS 30000
/* After the first connection, a short grace before the token goes,
 * for programs that open a second display connection at startup. */
#define NS_COMMIT_GRACE_MS 250

struct ns_launch_job {
    XisNsLaunch launch;
    uint32_t baseline; /* clients already in the namespace at setup */
};

/* The monitor's half, after the app child has been forked off. */
static void ns_monitor_wait(struct ns_launch_job *job)
{
    XisNs *ns = xis_ns_connect(NULL, NULL);
    if (!ns) {
        /* Cannot even ask the server: the cookie file is the one
         * piece of cleanup that needs no connection. The token and
         * a transient namespace leak until the server restarts --
         * logged, because silently leaking them would be worse. */
        fprintf(stderr, "xis_spawn: container monitor lost the server; "
                        "token for %s left behind\n", job->launch.name);
        if (job->launch.cookie_path[0])
            unlink(job->launch.cookie_path);
        return;
    }

    int rc = xis_ns_wait_clients(ns, job->launch.name, job->baseline + 1,
                                 NS_CONNECT_TIMEOUT_MS);
    if (rc == 0) {
        struct timespec grace = { 0, NS_COMMIT_GRACE_MS * 1000 * 1000 };
        nanosleep(&grace, NULL);
        rc = xis_ns_launch_commit(ns, &job->launch);
        if (rc != 0)
            fprintf(stderr, "xis_spawn: removing container token for %s: %s\n",
                    job->launch.name, xis_ns_strerror(rc));
    } else if (rc == 15 && job->launch.created) {
        /* BadName while waiting: the transient namespace is already
         * gone, which only happens if a client connected and left
         * again between polls. The launch worked, just faster than
         * the polling; only the cookie file remains to clean. */
        if (job->launch.cookie_path[0])
            unlink(job->launch.cookie_path);
    } else {
        fprintf(stderr, "xis_spawn: program never connected to container %s (%s); "
                        "tearing it down\n",
                job->launch.name,
                rc == -2 ? "timeout" : xis_ns_strerror(rc));
        xis_ns_launch_abort(ns, &job->launch);
    }
    xis_ns_close(ns);
}

/* Anon setup: no token exists to mint, only the unregistered
 * cookie file and the client count to watch from. */
static int ns_setup_anon(XisNs *ns, struct ns_launch_job *job)
{
    XisNsInfo info;
    int rc = xis_ns_query(ns, "anon", &info);
    if (rc != 0)
        return rc;
    job->baseline = info.refcnt;
    snprintf(job->launch.name, sizeof(job->launch.name), "anon");
    return xis_ns_anon_cookie_file(job->launch.cookie_path,
                                   sizeof(job->launch.cookie_path));
}

int xis_spawn_detached_ns(const char *cmd, const char *const *env,
                          const XisSpawnNs *target)
{
    if (!cmd || !cmd[0] || !target)
        return -1;
    if (target->kind == XIS_SPAWN_NS_NONE || target->kind == XIS_SPAWN_NS_ROOT ||
        (target->kind == XIS_SPAWN_NS_EXISTING && target->name &&
         !strcmp(target->name, "root"))) {
        xis_spawn_detached_env(cmd, env);
        return 0;
    }

    /* Setup, synchronously: verify the protocol answers and mint
     * everything the launch needs, so a container that cannot be
     * created launches nothing instead of launching into root. */
    XisNs *ns = xis_ns_connect(NULL, NULL);
    if (!ns)
        return -1;

    struct ns_launch_job job;
    memset(&job, 0, sizeof(job));
    int rc;
    XisNsInfo info;
    switch (target->kind) {
    case XIS_SPAWN_NS_ANON:
        rc = ns_setup_anon(ns, &job);
        break;
    case XIS_SPAWN_NS_EXISTING:
        if (!target->name || !target->name[0]) {
            rc = -1;
            break;
        }
        if (!strcmp(target->name, "anon")) {
            /* Anon takes no token; the unregistered-cookie launch
             * is the only way in, same as XIS_SPAWN_NS_ANON. */
            rc = ns_setup_anon(ns, &job);
            break;
        }
        rc = xis_ns_query(ns, target->name, &info);
        if (rc == 0) {
            job.baseline = info.refcnt;
            rc = xis_ns_launch_existing(ns, target->name, &job.launch);
        }
        break;
    case XIS_SPAWN_NS_NEW:
        job.baseline = 0;
        rc = xis_ns_launch_new(ns, target->name, target->capabilities,
                               &job.launch);
        break;
    default:
        rc = -1;
        break;
    }
    xis_ns_close(ns);
    if (rc != 0)
        return rc;

    /* Detach a monitor the same way xis_spawn_detached_env detaches
     * the app: intermediate child exits at once, caller reaps it and
     * returns; the monitor is orphaned to init, in its own session. */
    pid_t pid = fork();
    if (pid < 0) {
        perror("xis_spawn: fork");
        ns = xis_ns_connect(NULL, NULL);
        if (ns) {
            xis_ns_launch_abort(ns, &job.launch);
            xis_ns_close(ns);
        } else if (job.launch.cookie_path[0]) {
            unlink(job.launch.cookie_path);
        }
        return -1;
    }
    if (pid != 0) {
        waitpid(pid, NULL, 0);
        return 0;
    }

    setsid();
    pid_t monitor = fork();
    if (monitor < 0)
        _exit(1);
    if (monitor > 0)
        _exit(0);

    /* Monitor: fork the app off through the ordinary detached exec
     * path, with $XAUTHORITY pointed at the container cookie (any
     * XAUTHORITY the caller passed is replaced, never kept -- it
     * would name the session cookie and land the app in root). */
    char xauth_env[600];
    snprintf(xauth_env, sizeof(xauth_env), "XAUTHORITY=%s", job.launch.cookie_path);
    const char *app_env[130];
    int n_env = 0;
    for (const char *const *e = env; e && *e && n_env < 128; e++) {
        if (strncmp(*e, "XAUTHORITY=", 11) != 0)
            app_env[n_env++] = *e;
    }
    app_env[n_env++] = xauth_env;
    app_env[n_env] = NULL;

    pid_t app = fork();
    if (app == 0)
        spawn_exec(cmd, app_env);
    if (app < 0) {
        /* Nothing launched: tear the container down now instead of
         * waiting out the connect timeout. */
        struct ns_launch_job dead = job;
        XisNs *mns = xis_ns_connect(NULL, NULL);
        if (mns) {
            xis_ns_launch_abort(mns, &dead.launch);
            xis_ns_close(mns);
        } else if (dead.launch.cookie_path[0]) {
            unlink(dead.launch.cookie_path);
        }
        _exit(1);
    }

    ns_monitor_wait(&job);
    _exit(0);
}
int xis_spawn_ns_targets(XisSpawnNsTarget *out, int max)
{
    if (!out || max <= 0)
        return 0;
    XisNs *ns = xis_ns_connect(NULL, NULL);
    if (!ns)
        return 0;

    int n = 0;
    out[n].kind = XIS_SPAWN_NS_ANON;
    out[n].name[0] = '\0';
    out[n].capabilities = 0;
    n++;

    XisNsInfo infos[64];
    int count = 0;
    if (xis_ns_list(ns, infos, 64, &count) == 0) {
        int listed = count < 64 ? count : 64;
        for (int i = 0; i < listed && n < max; i++) {
            if (strcmp(infos[i].name, "root") == 0 ||
                strcmp(infos[i].name, "anon") == 0)
                continue;
            out[n].kind = XIS_SPAWN_NS_EXISTING;
            strcpy(out[n].name, infos[i].name);
            out[n].capabilities = 0;
            n++;
        }
    }
    xis_ns_close(ns);

    XisNsType types[XIS_NS_TYPES_MAX];
    int n_types = xis_ns_types_load(types, XIS_NS_TYPES_MAX);
    for (int i = 0; i < n_types && n < max; i++) {
        out[n].kind = XIS_SPAWN_NS_NEW;
        strcpy(out[n].name, types[i].name);
        out[n].capabilities = types[i].capabilities;
        n++;
    }
    return n;
}

#endif /* !XIS_SPAWN_NO_NAMESPACE */
