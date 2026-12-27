/*
 * kisession - session leader and service supervisor for KiDesktop.
 *
 * Replaces the earlier shell prototype. The reason it stopped being a
 * script: supervising N services needs "tell me when *any* child died",
 * which POSIX sh doesn't have (`wait -n` is a bash/ksh extension, dash
 * rejects it), so shell supervision degenerates into a per-service
 * `kill -0` polling loop. Here SIGCHLD + waitpid(-1, WNOHANG) is exact
 * and instant, and the loop blocks in poll() with no timeout at all when
 * nothing is pending. The XDG autostart scan was the other half: parsing
 * ~50 .desktop files with awk cost ~313 subprocesses and ~485ms at login,
 * versus one fopen per file here.
 *
 * What it owns:
 *   - the session's lifetime. The display manager tracks *this* process,
 *     not the window manager, so a WM crash or a deliberate
 *     `some-wm --replace` doesn't end the session.
 *   - the session's own services, listed in kisession.conf and restarted
 *     with backoff when they die. This list is deliberately separate from
 *     XDG autostart (regular installed apps): these are the desktop's own
 *     pieces, and kiconf edits them in its own tab.
 *   - XDG autostart, run only once the base services are actually up and
 *     answering (see service_ready()) -- an app with a tray icon that
 *     starts before xispanel owns the StatusNotifierWatcher bus name gets
 *     no tray icon for the rest of its run.
 *
 * Config: $XDG_CONFIG_HOME/kisession.conf (fallback ~/.config/kisession.conf)
 *
 *   wm = <command>          which window manager to launch; unset or not
 *                           installed falls back to the first available of
 *                           a built-in candidate list.
 *   SERVICE <name> <0|1>    whitespace/tab separated. A service missing
 *                           from the file keeps its built-in default, so
 *                           adding a service in a later version doesn't
 *                           require the user to edit anything.
 *
 * The file is created with every service at its default if absent.
 *
 * SIGHUP re-reads it and applies the difference: newly enabled services
 * start, newly disabled ones stop, and a changed `wm =` restarts just the
 * window manager. That is what kiconf's "Aplicar" relies on, same pattern
 * as kiconfd and xiskeys -- kiconf writes the config file and signals the
 * daemon, no separate control protocol.
 *
 * SIGTERM/SIGINT shut the session down at once: autostart apps first,
 * then services in reverse start order, then the WM.
 *
 * SIGUSR1 is the polite logout (what xisserve's "Sair" sends): every
 * ordinary application window is asked to close (WM_DELETE_WINDOW), so
 * an app with unsaved work can ask its user, and the session only ends
 * once none is left. SIGUSR1 again asks the remaining ones once more,
 * SIGUSR2 gives up the logout, and SIGTERM still forces it. A request
 * can carry a follow-up: $XDG_RUNTIME_DIR/kisession.after holding
 * "poweroff" or "reboot" (xisserve writes it before signalling) makes the
 * machine do that once the session is down, so "Desligar" waits for the
 * same unsaved-work questions as "Sair".
 */

#include <X11/Xatom.h>
#include <X11/Xlib.h>

#include "../shared/xis_i18n.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "../shared/xis_safefile.h"

#define KISESSION_VERSION "0.1.27"

#define MAX_ARGS 16
#define MAX_PIDS_PER_SVC 4
#define MAX_AUTOSTART_PIDS 256
#define MAX_SEEN_ENTRIES 512
#define LINE_LEN 1024

/* A service that stays up this long is considered to have started
 * successfully, so its restart backoff resets. Anything dying sooner is
 * treated as a crash loop and backs off. */
#define BACKOFF_RESET_SEC 10
#define BACKOFF_MAX_SEC 30

/* How long autostart waits for the base services before giving up and
 * launching anyway: a service that is missing, disabled or wedged must
 * not cost the user their autostart apps. */
#define BASE_READY_TIMEOUT_SEC 15

static const char *const WM_CANDIDATES[] = {"kiwm", "compiz", "kwin_x11", "kwin", "openbox", NULL};

/* Polkit agents, first one installed wins. Enabled by default: kiconf's
 * Sistema tab shells out to localectl/timedatectl, both of which ask
 * polkit to authorize the change (systemd-localed/-timedated's own
 * policy, nothing kiconf implements) -- with no agent running that
 * authorization has nowhere to prompt and just fails. Harmless if none
 * of POLKIT_CANDIDATES is installed: start_polkit() turns the service
 * back off itself in that case, same as before this default flipped. */
static const char *const POLKIT_CANDIDATES[] = {
    "lxpolkit",
    "polkit-mate-authentication-agent-1",
    "/usr/lib/policykit-1-gnome/polkit-gnome-authentication-agent-1",
    "/usr/libexec/polkit-gnome-authentication-agent-1",
    NULL,
};

typedef enum {
    SVC_ENV,        /* not a process at all (dbus environment bootstrap) */
    SVC_ONESHOT,    /* started once, never restarted */
    SVC_SUPERVISED, /* restarted with backoff when it exits */
    SVC_WM,         /* supervised, plus external --replace adoption */
    SVC_AUTOSTART,  /* the XDG autostart pass */
} SvcKind;

typedef struct {
    const char *name;
    SvcKind kind;
    /* Fixed command line, or NULL when the service resolves its own at
     * runtime (wm, audio, polkit, and the env/autostart pseudo-services). */
    const char *const *argv;
    int default_enabled;
    const char *comment; /* written into the generated default config */
    /* Milliseconds the *initial* startup sequence waits for this service
     * to become ready before starting the next one. 0 = don't wait. Only
     * kiconfd uses it: the WM and the panel read the cursor theme and the
     * X resources it publishes once, at their own startup, so starting
     * them in the same pass is a race they can lose. Restarts later on
     * never wait. */
    int gate_ms;
} SvcDef;

/* at-spi-bus-launcher lives in libexec, at a path that differs per distro;
 * first one present wins. */
static const char *const ATSPI_CANDIDATES[] = {
    "/usr/libexec/at-spi-bus-launcher",
    "/usr/lib/at-spi2-core/at-spi-bus-launcher",
    "/usr/lib/at-spi2/at-spi-bus-launcher",
    NULL,
};

static const char *const ARGV_XISGUARD[] = {"xisguard", NULL};
static const char *const ARGV_KICONFD[] = {"kiconfd", NULL};
static const char *const ARGV_XISMENU[] = {"xismenu", NULL};
static const char *const ARGV_XISBACK[] = {"xisback", NULL};
static const char *const ARGV_XISPANEL[] = {"xispanel", NULL};
static const char *const ARGV_XISDESK[] = {"xisdesk", NULL};
static const char *const ARGV_XISKEYS[] = {"xiskeys", NULL};
static const char *const ARGV_KICOMP[] = {"kicomp", NULL};
static const char *const ARGV_KIMEMORYD[] = {"kimemoryd", NULL};
static const char *const ARGV_KISTORYD[] = {"kistoryd", NULL};
static const char *const ARGV_KIMOUNTD[] = {"kimountd", NULL};
static const char *const ARGV_LOCKER[] = {"xss-lock", "--", "kilock", NULL};
static const char *const ARGV_ORCA[] = {"orca", NULL};

/* Start order is table order. xisguard first so the XNOTIFY permission
 * daemon is already arbitrating before anything else touches the display;
 * kiconfd before the visible pieces so they come up already themed. */
static const SvcDef SERVICES[] = {
    {"dbus", SVC_ENV, NULL, 1, "session bus + activation environment", 0},
    /* Right after the bus, so every GTK/Qt program started below already
     * finds the accessibility bus. Off by default: it also loads
     * gail:atk-bridge into every GTK2 program (see setup_a11y_env()),
     * which costs memory and startup time nobody without assistive
     * technology needs. Toggling it only affects programs started after
     * the next login, since the environment is fixed at session start. */
    {"a11y", SVC_SUPERVISED, NULL, 0, "accessibility bus (AT-SPI) + toolkit bridges; takes effect at next login", 0},
    {"xisguard", SVC_ONESHOT, ARGV_XISGUARD, 1, "XNOTIFY permissions (exits by itself without the extension)", 0},
    {"kiconfd", SVC_SUPERVISED, ARGV_KICONFD, 1, "theme/cursor/settings daemon", 2000},
    /* Before the panel, and well before autostart, because it has to be
     * on the bus *first*: a Qt/KF5 application only builds its menu
     * exporter if the registrar already exists when the application
     * starts, so anything launched before xismenu never exports at all,
     * not even later. */
    {"xismenu", SVC_SUPERVISED, ARGV_XISMENU, 1, "application menu registrar (global menu)", 0},
    {"xisback", SVC_SUPERVISED, ARGV_XISBACK, 1, "wallpaper", 0},
    {"xispanel", SVC_SUPERVISED, ARGV_XISPANEL, 1, "panel/taskbar", 0},
    /* After xisback (wallpaper under the icons) and xispanel (its
     * strut is already up, though xisdesk subscribes to dock changes
     * and would reorganize anyway). No readiness gate: nothing waits
     * on the icons, and service_ready() defaults to ready. */
    {"xisdesk", SVC_SUPERVISED, ARGV_XISDESK, 1, "desktop icons", 0},
    {"xiskeys", SVC_SUPERVISED, ARGV_XISKEYS, 1, "global hotkeys", 0},
    /* Before the WM and autostart, so the first windows of the session
     * are already in the history; both just wait for _NET_CLIENT_LIST /
     * _NET_ACTIVE_WINDOW to appear once the WM is up. */
    {"kimemoryd", SVC_SUPERVISED, ARGV_KIMEMORYD, 1, "clipboard history", 0},
    /* Off by default: the day files hold window titles and file names
     * unprotected, so it is opt-in until they are protected. */
    {"kistoryd", SVC_SUPERVISED, ARGV_KISTORYD, 0, "desktop activity history", 0},
    /* Mounts only what kiconf's Discos tab marked, so on by default costs
     * nothing until something is marked. Before the panel's file manager
     * and autostart get to it, so marked disks are there at login. */
    {"kimountd", SVC_SUPERVISED, ARGV_KIMOUNTD, 1, "automount of the disks marked in kiconf (udisks2)", 0},
    {"audio", SVC_ONESHOT, NULL, 1, "pipewire/pulseaudio, only if nothing already started one", 0},
    {"locker", SVC_SUPERVISED, ARGV_LOCKER, 1, "xss-lock + kilock (i3lock) screen locking", 0},
    {"polkit", SVC_SUPERVISED, NULL, 1, "polkit authentication agent (needed by kiconf's Sistema tab)", 0},
    {"wm", SVC_WM, NULL, 1, "window manager, see 'wm =' above", 0},
    /* After the WM, because a compositor coming up into a session that
     * already has frames is the ordinary case it handles anyway, and a
     * WM that fails to start shouldn't leave a compositor redirecting an
     * unmanaged screen.
     *
     * Oneshot and not supervised, deliberately: compositing is a thing
     * the user switches off (xiskeys binds `kicomp --toggle` to
     * Alt+Shift+F12), and a supervised service would bring it straight
     * back and make that key do nothing. Skipped without complaint when
     * kicomp isn't installed -- it is optional, and kiwm is fully usable
     * uncomposited. */
    {"kicomp", SVC_ONESHOT, ARGV_KICOMP, 1, "compositor (optional; not restarted, so the toggle key can turn it off)", 0},
    /* Needs the a11y service (orca talks to applications over AT-SPI). */
    {"screenreader", SVC_SUPERVISED, ARGV_ORCA, 0, "orca screen reader (needs a11y)", 0},
    {"autostart", SVC_AUTOSTART, NULL, 1, "XDG autostart entries, started after the services above", 0},
};
#define N_SERVICES ((int)(sizeof(SERVICES) / sizeof(SERVICES[0])))

typedef struct {
    int enabled;
    pid_t pids[MAX_PIDS_PER_SVC];
    int n_pids;
    /* wm and xisdesk only: a pid we did not fork (an external
     * `--replace`), so waitpid() can never see it and it has to be
     * polled instead. */
    int adopted;
    /* Oneshot services are started exactly once per session, and that has
     * to be remembered independently of whether a process is still
     * running: xisguard exiting immediately (no XNOTIFY) and audio
     * declining to start (a server is already up) both leave no pid
     * behind, and without this flag the main loop would read that as
     * "not running yet" and start them again every pass. */
    int oneshot_done;
    int fail_count;
    time_t started_at;
    time_t next_start; /* 0 = may start now; otherwise a backoff deadline */
} SvcState;

static SvcState g_state[N_SERVICES];
static char g_configpath[PATH_MAX];
static time_t g_config_mtime = 0; /* last kisession.conf mtime applied */
static char g_wm_cmd[PATH_MAX];

static Display *g_dpy;
static Window g_root;

static volatile sig_atomic_t g_quit = 0;
static volatile sig_atomic_t g_reload = 0;
static volatile sig_atomic_t g_child = 0;
static volatile sig_atomic_t g_logout = 0;        /* SIGUSR1: start or repeat a polite logout */
static volatile sig_atomic_t g_logout_cancel = 0; /* SIGUSR2: give it up */
static int g_logging_out = 0;
static char g_after[16]; /* "poweroff"/"reboot" to run once the session is down, or "" */
static int g_sigpipe[2] = {-1, -1};

static pid_t g_autostart_pids[MAX_AUTOSTART_PIDS];
static int g_n_autostart_pids = 0;
static int g_autostart_done = 0;
static time_t g_services_started_at = 0;

/* ------------------------------------------------------------------ */
/* small helpers                                                       */
/* ------------------------------------------------------------------ */

static char *trim(char *s)
{
    while (*s == ' ' || *s == '\t') {
        s++;
    }
    char *end = s + strlen(s);
    while (end > s && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\n' || end[-1] == '\r')) {
        *--end = '\0';
    }
    return s;
}

static const char *env_or(const char *name, const char *fallback)
{
    const char *v = getenv(name);
    return (v && *v) ? v : fallback;
}

/* Resolves `cmd` the way a shell would: an absolute/relative path is
 * checked directly, a bare name is searched along $PATH. Returns 1 and
 * fills `out` with a runnable path, or 0 if nothing was found. */
static int find_in_path(const char *cmd, char *out, size_t outsz)
{
    if (!cmd || !*cmd) {
        return 0;
    }
    if (strchr(cmd, '/')) {
        if (access(cmd, X_OK) == 0) {
            snprintf(out, outsz, "%s", cmd);
            return 1;
        }
        return 0;
    }
    const char *path = env_or("PATH", "/usr/local/bin:/usr/bin:/bin");
    const char *p = path;
    while (*p) {
        const char *colon = strchr(p, ':');
        size_t len = colon ? (size_t)(colon - p) : strlen(p);
        char cand[PATH_MAX];
        if (len == 0) {
            snprintf(cand, sizeof(cand), "./%s", cmd);
        } else {
            snprintf(cand, sizeof(cand), "%.*s/%s", (int)len, p, cmd);
        }
        if (access(cand, X_OK) == 0) {
            snprintf(out, outsz, "%s", cand);
            return 1;
        }
        if (!colon) {
            break;
        }
        p = colon + 1;
    }
    return 0;
}

/* True if a process with exactly this name (/proc/<pid>/comm) is running.
 * Exact match on comm only -- never a substring or command-line match, so
 * it can't be fooled by an unrelated process that merely mentions the
 * name somewhere in its arguments. */
static int process_running(const char *comm)
{
    DIR *d = opendir("/proc");
    if (!d) {
        return 0;
    }
    struct dirent *ent;
    int found = 0;
    while (!found && (ent = readdir(d)) != NULL) {
        if (ent->d_name[0] < '0' || ent->d_name[0] > '9') {
            continue;
        }
        char path[PATH_MAX];
        snprintf(path, sizeof(path), "/proc/%s/comm", ent->d_name);
        FILE *f = fopen(path, "r");
        if (!f) {
            continue;
        }
        char buf[256] = "";
        if (fgets(buf, sizeof(buf), f)) {
            char *nl = strchr(buf, '\n');
            if (nl) {
                *nl = '\0';
            }
            found = (strcmp(buf, comm) == 0);
        }
        fclose(f);
    }
    closedir(d);
    return found;
}

static int svc_index(const char *name)
{
    for (int i = 0; i < N_SERVICES; i++) {
        if (strcmp(SERVICES[i].name, name) == 0) {
            return i;
        }
    }
    return -1;
}

static int svc_enabled(const char *name)
{
    int i = svc_index(name);
    return i >= 0 && g_state[i].enabled;
}

/* ------------------------------------------------------------------ */
/* config                                                              */
/* ------------------------------------------------------------------ */

static void resolve_configpath(void)
{
    /* The explicit precisions keep the compiler from assuming $HOME or
     * $XDG_CONFIG_HOME could fill the whole buffer and leave no room for
     * the suffix -- they can't, but it can't prove that. */
    const char *xdg = getenv("XDG_CONFIG_HOME");
    char dir[PATH_MAX];
    if (xdg && *xdg) {
        snprintf(dir, sizeof(dir), "%s", xdg);
    } else {
        snprintf(dir, sizeof(dir), "%.*s/.config", (int)(sizeof(dir) - sizeof("/.config") - 1),
                 env_or("HOME", "/tmp"));
    }
    mkdir(dir, 0700);
    snprintf(g_configpath, sizeof(g_configpath), "%.*s/kisession.conf",
             (int)(sizeof(g_configpath) - sizeof("/kisession.conf") - 1), dir);
}

static void write_default_config(void)
{
    char sf_tmp[PATH_MAX + 8];
    xis_write_tmpname(g_configpath, sf_tmp, sizeof(sf_tmp));
    FILE *f = xis_write_open(sf_tmp, g_configpath);
    if (!f) {
        fprintf(stderr, "kisession: could not write '%s': %s\n", g_configpath, strerror(errno));
        return;
    }
    fprintf(f, "# kisession config\n");
    fprintf(f, "#\n");
    fprintf(f, "# wm = <command>       which window manager to launch. Empty or not\n");
    fprintf(f, "#                      installed falls back to the first available of:\n");
    fprintf(f, "#                      ");
    for (int i = 0; WM_CANDIDATES[i]; i++) {
        fprintf(f, "%s%s", i ? " " : "", WM_CANDIDATES[i]);
    }
    fprintf(f, "\n#\n");
    fprintf(f, "# SERVICE <name> <0|1>  KiDesktop's own services. Separate from XDG\n");
    fprintf(f, "#                      autostart (regular installed apps), which has\n");
    fprintf(f, "#                      its own tab in kiconf. A service missing from\n");
    fprintf(f, "#                      this file keeps its built-in default.\n");
    fprintf(f, "\n");
    fprintf(f, "wm =\n");
    fprintf(f, "\n");
    for (int i = 0; i < N_SERVICES; i++) {
        fprintf(f, "SERVICE\t%s\t%d\t# %s\n", SERVICES[i].name, SERVICES[i].default_enabled, SERVICES[i].comment);
    }
    xis_write_commit(f, sf_tmp, g_configpath, xis_check_lines);
}

/* Fills `enabled_out` (one entry per service) and `wm_out` from the
 * config file, starting from the built-in defaults so an absent file or
 * an absent line both mean "default". */
static void read_config(int *enabled_out, char *wm_out, size_t wm_sz)
{
    for (int i = 0; i < N_SERVICES; i++) {
        enabled_out[i] = SERVICES[i].default_enabled;
    }
    wm_out[0] = '\0';

    FILE *f = xis_fopen_read(g_configpath, xis_check_usable);
    if (!f) {
        return;
    }
    char line[LINE_LEN];
    while (fgets(line, sizeof(line), f)) {
        char *hash = strchr(line, '#');
        if (hash) {
            *hash = '\0';
        }
        char *l = trim(line);
        if (!*l) {
            continue;
        }

        if (strncmp(l, "SERVICE", 7) == 0 && (l[7] == ' ' || l[7] == '\t')) {
            char *p = trim(l + 7);
            char *name = p;
            while (*p && *p != ' ' && *p != '\t') {
                p++;
            }
            if (*p) {
                *p++ = '\0';
            }
            char *val = trim(p);
            int idx = svc_index(name);
            if (idx < 0) {
                fprintf(stderr, "kisession: config: unknown service '%s', ignoring\n", name);
                continue;
            }
            enabled_out[idx] = (val[0] == '0') ? 0 : 1;
            continue;
        }

        if (strncmp(l, "wm", 2) == 0) {
            char *eq = strchr(l, '=');
            if (eq) {
                snprintf(wm_out, wm_sz, "%s", trim(eq + 1));
                continue;
            }
        }
        fprintf(stderr, "kisession: config: skipping unrecognized line: '%s'\n", l);
    }
    fclose(f);
}

/* The WM to actually run: the configured one if installed, else the first
 * installed candidate. Empty output means none is usable at all, which is
 * the one condition that ends the session. */
static int resolve_wm(const char *configured, char *out, size_t outsz)
{
    char found[PATH_MAX];
    if (configured && *configured) {
        if (find_in_path(configured, found, sizeof(found))) {
            snprintf(out, outsz, "%s", configured);
            return 1;
        }
        fprintf(stderr, "kisession: configured wm '%s' not found, falling back\n", configured);
    }
    for (int i = 0; WM_CANDIDATES[i]; i++) {
        if (find_in_path(WM_CANDIDATES[i], found, sizeof(found))) {
            snprintf(out, outsz, "%s", WM_CANDIDATES[i]);
            return 1;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* spawning                                                            */
/* ------------------------------------------------------------------ */

/* Forks and execs argv, returning the child pid (or -1). The child gets
 * default signal dispositions back: everything kisession blocks or traps
 * would otherwise be inherited across exec and confuse the service. */
static pid_t spawn_argv(char *const argv[])
{
    char found[PATH_MAX];
    if (!find_in_path(argv[0], found, sizeof(found))) {
        fprintf(stderr, "kisession: %s not found; skipping\n", argv[0]);
        return -1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "kisession: fork failed: %s\n", strerror(errno));
        return -1;
    }
    if (pid == 0) {
        signal(SIGCHLD, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        signal(SIGINT, SIG_DFL);
        signal(SIGHUP, SIG_DFL);
        signal(SIGPIPE, SIG_DFL);
        execv(found, argv);
        _exit(127);
    }
    return pid;
}

static pid_t spawn_const(const char *const *argv)
{
    char *args[MAX_ARGS];
    int n = 0;
    while (n < MAX_ARGS - 1 && argv[n]) {
        args[n] = (char *)argv[n];
        n++;
    }
    args[n] = NULL;
    return spawn_argv(args);
}

/* Runs a command line through the shell, the way a .desktop Exec is
 * meant to be run. */
static pid_t spawn_shell(const char *cmdline)
{
    pid_t pid = fork();
    if (pid < 0) {
        return -1;
    }
    if (pid == 0) {
        signal(SIGCHLD, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        signal(SIGINT, SIG_DFL);
        signal(SIGHUP, SIG_DFL);
        signal(SIGPIPE, SIG_DFL);
        execl("/bin/sh", "sh", "-c", cmdline, (char *)NULL);
        _exit(127);
    }
    return pid;
}

/* Waits for a short-lived helper we don't want to supervise (e.g.
 * dbus-update-activation-environment) so it can't show up in the main
 * loop's reaper as an unknown child. */
static void run_and_wait(const char *const *argv)
{
    pid_t pid = spawn_const(argv);
    if (pid > 0) {
        int status;
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
            /* retry */
        }
    }
}

/* ------------------------------------------------------------------ */
/* service start/stop                                                  */
/* ------------------------------------------------------------------ */

static void schedule_restart(int idx);
static int adopt_xisdesk_replacement(int idx, pid_t exited);

static void svc_record_pid(int idx, pid_t pid)
{
    SvcState *st = &g_state[idx];
    if (pid <= 0 || st->n_pids >= MAX_PIDS_PER_SVC) {
        return;
    }
    st->pids[st->n_pids++] = pid;
    st->started_at = time(NULL);
}

/* pipewire/pulseaudio are normally socket-activated by the systemd/elogind
 * user manager, in which case this is a no-op -- spawning a second one
 * would just fight the first over the audio devices. Only start one when
 * nothing is running yet (no user manager, or a from-scratch install). */
static void start_audio(int idx)
{
    if (process_running("pipewire") || process_running("pulseaudio")) {
        fprintf(stderr, "kisession: audio server already running, not starting a second one\n");
        return;
    }
    char found[PATH_MAX];
    if (find_in_path("pipewire", found, sizeof(found))) {
        static const char *const a_pw[] = {"pipewire", NULL};
        static const char *const a_pwp[] = {"pipewire-pulse", NULL};
        static const char *const a_wp[] = {"wireplumber", NULL};
        svc_record_pid(idx, spawn_const(a_pw));
        if (find_in_path("pipewire-pulse", found, sizeof(found))) {
            svc_record_pid(idx, spawn_const(a_pwp));
        }
        if (find_in_path("wireplumber", found, sizeof(found))) {
            svc_record_pid(idx, spawn_const(a_wp));
        }
    } else if (find_in_path("pulseaudio", found, sizeof(found))) {
        static const char *const a_pa[] = {"pulseaudio", "--start", NULL};
        svc_record_pid(idx, spawn_const(a_pa));
    } else {
        fprintf(stderr, "kisession: no audio server found (pipewire/pulseaudio); skipping\n");
    }
}

static void start_polkit(int idx)
{
    char found[PATH_MAX];
    for (int i = 0; POLKIT_CANDIDATES[i]; i++) {
        if (find_in_path(POLKIT_CANDIDATES[i], found, sizeof(found))) {
            const char *argv[] = {POLKIT_CANDIDATES[i], NULL};
            svc_record_pid(idx, spawn_const(argv));
            return;
        }
    }
    fprintf(stderr, "kisession: no polkit agent installed; skipping\n");
    g_state[idx].enabled = 0;
}

static void start_a11y(int idx)
{
    for (int i = 0; ATSPI_CANDIDATES[i]; i++) {
        if (access(ATSPI_CANDIDATES[i], X_OK) == 0) {
            /* --launch-immediately: start the bus now instead of waiting
             * for the first client to ask org.a11y.Bus for it. */
            const char *argv[] = {ATSPI_CANDIDATES[i], "--launch-immediately", NULL};
            fprintf(stderr, "kisession: starting %s\n", argv[0]);
            svc_record_pid(idx, spawn_const(argv));
            return;
        }
    }
    fprintf(stderr, "kisession: at-spi-bus-launcher not installed (at-spi2-core); skipping a11y\n");
    g_state[idx].enabled = 0;
}

static void start_wm(int idx)
{
    char wm[PATH_MAX];
    if (!resolve_wm(g_wm_cmd, wm, sizeof(wm))) {
        fprintf(stderr, "kisession: no window manager found (looked for the configured one, then:");
        for (int i = 0; WM_CANDIDATES[i]; i++) {
            fprintf(stderr, " %s", WM_CANDIDATES[i]);
        }
        fprintf(stderr, ")\n");
        g_quit = 1;
        return;
    }
    fprintf(stderr, "kisession: starting %s\n", wm);
    const char *argv[] = {wm, NULL};
    g_state[idx].adopted = 0;
    svc_record_pid(idx, spawn_const(argv));
}

static void start_service(int idx)
{
    const SvcDef *def = &SERVICES[idx];
    SvcState *st = &g_state[idx];

    if (!st->enabled || st->n_pids > 0) {
        return;
    }
    time_t now = time(NULL);
    if (st->next_start && now < st->next_start) {
        return;
    }
    st->next_start = 0;

    switch (def->kind) {
    case SVC_ENV:
    case SVC_AUTOSTART:
        return; /* handled elsewhere, never a process */
    case SVC_WM:
        start_wm(idx);
        return;
    case SVC_ONESHOT:
        if (st->oneshot_done) {
            return;
        }
        st->oneshot_done = 1;
        if (strcmp(def->name, "audio") == 0) {
            start_audio(idx);
        } else if (def->argv) {
            /* Installed? Asked here rather than left to the exec in the
             * child, so "not installed" reads as one line instead of a
             * failed spawn -- these are optional pieces (kicomp), and a
             * session without one is a supported session. */
            char found[PATH_MAX];
            if (!find_in_path(def->argv[0], found, sizeof(found))) {
                fprintf(stderr, "kisession: %s not available (%s missing); skipping\n", def->name, def->argv[0]);
                st->enabled = 0;
                return;
            }
            fprintf(stderr, "kisession: starting %s\n", def->argv[0]);
            svc_record_pid(idx, spawn_const(def->argv));
        }
        return;
    case SVC_SUPERVISED:
        if (strcmp(def->name, "a11y") == 0) {
            start_a11y(idx);
            return;
        }
        if (strcmp(def->name, "polkit") == 0) {
            start_polkit(idx);
            /* Nothing installed: start_polkit() turned the service off
             * rather than leaving a start that can never succeed to be
             * retried forever. */
            return;
        }
        if (def->argv) {
            /* Every element must exist: the locker is xss-lock, kilock *and*
             * the i3lock kilock runs, and half of it is worse than none. */
            char found[PATH_MAX];
            if (strcmp(def->name, "locker") == 0 && !find_in_path("i3lock", found, sizeof(found))) {
                fprintf(stderr, "kisession: %s not available (i3lock missing); skipping\n", def->name);
                st->enabled = 0;
                return;
            }
            for (int i = 0; def->argv[i]; i++) {
                if (def->argv[i][0] == '-') {
                    continue;
                }
                if (!find_in_path(def->argv[i], found, sizeof(found))) {
                    fprintf(stderr, "kisession: %s not available (%s missing); skipping\n", def->name, def->argv[i]);
                    st->enabled = 0;
                    return;
                }
            }
            /* A --replace may have taken the lock since the exit that
             * scheduled this start; adopt it instead of spawning an
             * instance that would only exit "already running". */
            if (strcmp(def->name, "xisdesk") == 0 &&
                adopt_xisdesk_replacement(idx, -1)) {
                return;
            }
            fprintf(stderr, "kisession: starting %s\n", def->argv[0]);
            pid_t pid = spawn_const(def->argv);
            if (pid > 0) {
                svc_record_pid(idx, pid);
            } else {
                /* Back off instead of retrying instantly: a fork failure
                 * or a binary that just vanished would otherwise spin the
                 * loop as fast as the CPU allows. */
                schedule_restart(idx);
            }
        }
        return;
    }
}

static void stop_service(int idx, int sig)
{
    SvcState *st = &g_state[idx];
    for (int i = 0; i < st->n_pids; i++) {
        if (st->pids[i] > 0) {
            kill(st->pids[i], sig);
        }
    }
}

/* ------------------------------------------------------------------ */
/* EWMH: who currently owns the window manager role                    */
/* ------------------------------------------------------------------ */

/* The window a running WM advertises itself through, or 0 if nobody is
 * managing the display. Per EWMH the property must exist on *both* the
 * root and that window, pointing at the window itself -- checking the
 * second one is what tells a live WM apart from a stale property left
 * behind by one that died without cleaning up. Reading a property off a
 * destroyed window raises BadWindow, which is why the ignoring error
 * handler installed in main() is not optional here. */
static Window wm_check_window(void)
{
    if (!g_dpy) {
        return 0;
    }
    Atom check = XInternAtom(g_dpy, "_NET_SUPPORTING_WM_CHECK", True);
    if (check == None) {
        return 0;
    }

    Atom type;
    int format;
    unsigned long nitems, after;
    unsigned char *data = NULL;
    if (XGetWindowProperty(g_dpy, g_root, check, 0, 1, False, XA_WINDOW, &type, &format, &nitems, &after, &data) !=
            Success ||
        !data) {
        return 0;
    }
    Window win = *(Window *)(void *)data;
    XFree(data);
    if (!win) {
        return 0;
    }

    data = NULL;
    if (XGetWindowProperty(g_dpy, win, check, 0, 1, False, XA_WINDOW, &type, &format, &nitems, &after, &data) !=
            Success ||
        !data) {
        return 0;
    }
    Window back = *(Window *)(void *)data;
    XFree(data);
    return back == win ? win : 0;
}

/* Is *someone* managing the display? Deliberately separate from
 * current_wm_pid() below: kiwm sets _NET_SUPPORTING_WM_CHECK but not
 * _NET_WM_PID (checked against kiwm/atoms.c), so requiring a pid here
 * would mean the autostart readiness gate never passed under the
 * KiDesktop WM itself and always waited out its full timeout. */
static int wm_present(void)
{
    return wm_check_window() != 0;
}

/* Best-effort pid of whatever is managing the display, via the check
 * window's _NET_WM_PID. 0 when it can't be told -- no WM, or (commonly)
 * a WM that simply doesn't publish it. This is what lets a
 * `some-wm --replace` typed in a terminal be adopted rather than fought:
 * such a WM isn't our child, so waitpid() will never see it. */
static pid_t current_wm_pid(void)
{
    Window win = wm_check_window();
    if (!win) {
        return 0;
    }
    Atom netpid = XInternAtom(g_dpy, "_NET_WM_PID", True);
    if (netpid == None) {
        return 0;
    }
    Atom type;
    int format;
    unsigned long nitems, after;
    unsigned char *data = NULL;
    if (XGetWindowProperty(g_dpy, win, netpid, 0, 1, False, XA_CARDINAL, &type, &format, &nitems, &after, &data) !=
            Success ||
        !data) {
        return 0;
    }
    pid_t pid = (pid_t) * (unsigned long *)(void *)data;
    XFree(data);
    return pid;
}

/* Xlib's default error handler exits the process. kisession queries
 * windows that belong to other programs and may vanish mid-query (the WM
 * check window above, most of all), so a BadWindow must be a shrug, not
 * the end of the session. */
static int x_error_ignore(Display *dpy, XErrorEvent *ev)
{
    (void)dpy;
    (void)ev;
    return 0;
}

/* ------------------------------------------------------------------ */
/* pidfile -- lets another process (xisserve's "Sair") find us to ask  */
/* for a graceful shutdown, without inventing a control socket for the */
/* one thing a signal already does (see shutdown_session()).           */
/* ------------------------------------------------------------------ */

static void pidfile_path(char *out, size_t outsz)
{
    snprintf(out, outsz, "%s/kisession.pid", env_or("XDG_RUNTIME_DIR", "/tmp"));
}

static void write_pidfile(void)
{
    char path[PATH_MAX];
    pidfile_path(path, sizeof(path));
    FILE *f = fopen(path, "w");
    if (!f) {
        fprintf(stderr, "kisession: could not write pidfile '%s': %s\n", path, strerror(errno));
        return;
    }
    fprintf(f, "%d\n", (int)getpid());
    fclose(f);
}

/* Only removed if it's still ours -- a second kisession instance failing
 * to start (singleton check elsewhere, if any) must never delete the
 * running one's pidfile out from under it. */
static void remove_pidfile(void)
{
    char path[PATH_MAX];
    pidfile_path(path, sizeof(path));
    FILE *f = fopen(path, "r");
    if (!f) {
        return;
    }
    int pid = 0;
    int scanned = fscanf(f, "%d", &pid);
    fclose(f);
    if (scanned == 1 && pid == (int)getpid()) {
        unlink(path);
    }
}

/* ------------------------------------------------------------------ */
/* readiness probes (what gates XDG autostart)                         */
/* ------------------------------------------------------------------ */

static int runtime_socket_exists(const char *name)
{
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/%s", env_or("XDG_RUNTIME_DIR", "/tmp"), name);
    struct stat sb;
    return stat(path, &sb) == 0 && S_ISSOCK(sb.st_mode);
}

/* kiconfd writes Xcursor.theme into RESOURCE_MANAGER as part of its first
 * apply, so this reports "the settings are live", not merely "the process
 * exists". Read straight off the root window -- no xrdb subprocess. */
static int resource_manager_has_cursor(void)
{
    if (!g_dpy) {
        return 1; /* can't tell; don't hold autostart hostage to it */
    }
    Atom resman = XInternAtom(g_dpy, "RESOURCE_MANAGER", True);
    if (resman == None) {
        return 0;
    }
    Atom type;
    int format;
    unsigned long nitems, after;
    unsigned char *data = NULL;
    if (XGetWindowProperty(g_dpy, g_root, resman, 0, 65536, False, XA_STRING, &type, &format, &nitems, &after, &data) !=
            Success ||
        !data) {
        return 0;
    }
    int found = strstr((const char *)data, "Xcursor.theme") != NULL;
    XFree(data);
    return found;
}

/* Whether the tray's StatusNotifierWatcher name is claimed yet. This is
 * the probe that actually matters for autostart: an app with a tray icon
 * checks for this name when *it* starts, and one that misses it falls
 * back to the XEmbed tray (which nothing owns here) and shows no icon at
 * all for the rest of its run. Uses dbus-send rather than linking libdbus
 * for one question asked a handful of times at login. */
static int tray_watcher_up(void)
{
    char found[PATH_MAX];
    if (!find_in_path("dbus-send", found, sizeof(found))) {
        return 1; /* can't ask; fall back to the socket check alone */
    }
    pid_t pid = fork();
    if (pid < 0) {
        return 1;
    }
    if (pid == 0) {
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
        }
        execl(found, "dbus-send", "--session", "--print-reply", "--dest=org.freedesktop.DBus",
              "/org/freedesktop/DBus", "org.freedesktop.DBus.GetNameOwner",
              "string:org.kde.StatusNotifierWatcher", (char *)NULL);
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        /* retry */
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

/* "Up and answering", not "we called fork on it": each probe checks what
 * a *client* of that service would look for, since that is what an
 * autostart app racing us would find. */
static int service_ready(const char *name)
{
    if (strcmp(name, "dbus") == 0) {
        const char *addr = getenv("DBUS_SESSION_BUS_ADDRESS");
        return addr && *addr;
    }
    if (strcmp(name, "kiconfd") == 0) {
        return resource_manager_has_cursor();
    }
    if (strcmp(name, "xisback") == 0) {
        return runtime_socket_exists("xisback.sock");
    }
    if (strcmp(name, "xispanel") == 0) {
        return runtime_socket_exists("xispanel-ctl.sock") && tray_watcher_up();
    }
    if (strcmp(name, "audio") == 0) {
        return process_running("pipewire") || process_running("pulseaudio");
    }
    if (strcmp(name, "wm") == 0) {
        /* Autostart apps map windows immediately; a WM already managing
         * the display keeps them from coming up undecorated. */
        return wm_present();
    }
    return 1;
}

static const char *const BASE_FOR_AUTOSTART[] = {"dbus", "xisback", "xispanel", "kiconfd", "audio", "wm", NULL};

static int base_services_ready(void)
{
    for (int i = 0; BASE_FOR_AUTOSTART[i]; i++) {
        if (!svc_enabled(BASE_FOR_AUTOSTART[i])) {
            continue;
        }
        if (!service_ready(BASE_FOR_AUTOSTART[i])) {
            return 0;
        }
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* cache prewarm                                                       */
/* ------------------------------------------------------------------ */

#define PREWARM_MAX_BYTES (32L * 1024 * 1024)

typedef struct {
    unsigned long ino;
    char name[96];
} PrewarmEnt;
#define PREWARM_MAX_FILES 4096

static PrewarmEnt g_prewarm_ents[PREWARM_MAX_FILES];

static int prewarm_cmp_ino(const void *a, const void *b)
{
    unsigned long x = ((const PrewarmEnt *)a)->ino, y = ((const PrewarmEnt *)b)->ino;
    return (x > y) - (x < y);
}

static void prewarm_file(const char *path)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        posix_fadvise(fd, 0, 0, POSIX_FADV_WILLNEED);
        close(fd);
    }
}

/* Pulls the launcher's on-disk caches (the apps list and the shrunk-icon
 * PNGs shared with xispanel) into the kernel page cache, so the first
 * open of xisserve doesn't pay one disk seek per icon on a spinning disk.
 * Page cache only: no process keeps the data, and the kernel drops it
 * under memory pressure. Runs in a forked child at idle I/O priority and
 * nice 19, so on any disk it only ever uses time nothing else wants; the
 * files are visited in inode order for locality. Capped, and silent when
 * the caches don't exist yet. */
static void prewarm_caches(void)
{
    pid_t pid = fork();
    if (pid != 0) {
        return;
    }
    setpriority(PRIO_PROCESS, 0, 19);
    syscall(SYS_ioprio_set, 1 /* IOPRIO_WHO_PROCESS */, 0, 3 << 13 /* IOPRIO_CLASS_IDLE */);

    char dir[PATH_MAX / 2];
    const char *xdg = getenv("XDG_CACHE_HOME");
    const char *home = getenv("HOME");
    if (xdg && xdg[0] == '/') {
        snprintf(dir, sizeof(dir), "%s", xdg);
    } else if (home && *home) {
        snprintf(dir, sizeof(dir), "%s/.cache", home);
    } else {
        _exit(0);
    }
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/xisserve-apps.cache", dir);
    prewarm_file(path);

    snprintf(path, sizeof(path), "%s/xispanel/icons", dir);
    DIR *d = opendir(path);
    if (!d) {
        _exit(0);
    }
    size_t n = 0;
    struct dirent *de;
    while (n < PREWARM_MAX_FILES && (de = readdir(d))) {
        if (de->d_name[0] == '.' || strlen(de->d_name) >= sizeof(g_prewarm_ents[0].name)) {
            continue;
        }
        g_prewarm_ents[n].ino = (unsigned long)de->d_ino;
        snprintf(g_prewarm_ents[n].name, sizeof(g_prewarm_ents[n].name), "%s", de->d_name);
        n++;
    }
    closedir(d);
    qsort(g_prewarm_ents, n, sizeof(g_prewarm_ents[0]), prewarm_cmp_ino);
    long total = 0;
    for (size_t i = 0; i < n && total < PREWARM_MAX_BYTES; i++) {
        char f[PATH_MAX];
        struct stat st;
        snprintf(f, sizeof(f), "%s/xispanel/icons/%s", dir, g_prewarm_ents[i].name);
        if (stat(f, &st) == 0) {
            total += st.st_size;
            prewarm_file(f);
        }
    }
    _exit(0);
}

/* ------------------------------------------------------------------ */
/* XDG autostart                                                       */
/* ------------------------------------------------------------------ */

/* Reads one key from a .desktop file's [Desktop Entry] group only (a
 * "[Desktop Action ...]" group must not answer for it), matching the
 * unlocalized key exactly -- a "Name[pt_BR]" never satisfies "Name".
 * Returns 1 when found. */
static int desktop_get(const char *path, const char *key, char *out, size_t outsz)
{
    FILE *f = fopen(path, "r");
    if (!f) {
        return 0;
    }
    int in_entry = 0;
    int found = 0;
    size_t keylen = strlen(key);
    char line[LINE_LEN];
    while (!found && fgets(line, sizeof(line), f)) {
        char *l = trim(line);
        if (l[0] == '[') {
            in_entry = (strcmp(l, "[Desktop Entry]") == 0);
            continue;
        }
        if (!in_entry || l[0] == '#' || !*l) {
            continue;
        }
        char *eq = strchr(l, '=');
        if (!eq) {
            continue;
        }
        *eq = '\0';
        char *k = trim(l);
        if (strlen(k) == keylen && strcmp(k, key) == 0) {
            snprintf(out, outsz, "%s", trim(eq + 1));
            found = 1;
        }
    }
    fclose(f);
    return found;
}

/* True if a ";"-separated desktop-name list (OnlyShowIn/NotShowIn)
 * mentions KiDesktop. */
static int list_has_kidesktop(const char *list)
{
    const char *p = list;
    while (*p) {
        const char *semi = strchr(p, ';');
        size_t len = semi ? (size_t)(semi - p) : strlen(p);
        if (len == strlen("KiDesktop") && strncmp(p, "KiDesktop", len) == 0) {
            return 1;
        }
        if (!semi) {
            break;
        }
        p = semi + 1;
    }
    return 0;
}

/* Implements the subset of the Desktop Entry spec that actually gates
 * autostart, plus X-GNOME-Autostart-enabled -- not in the spec, but
 * honoured by every session out there, and the key the GNOME control
 * panel writes when a user disables an entry there. */
static int autostart_entry_wanted(const char *path)
{
    char buf[LINE_LEN];

    if (desktop_get(path, "Type", buf, sizeof(buf)) && strcmp(buf, "Application") != 0) {
        return 0;
    }
    if (desktop_get(path, "Hidden", buf, sizeof(buf)) && strcmp(buf, "true") == 0) {
        return 0;
    }
    if (desktop_get(path, "X-GNOME-Autostart-enabled", buf, sizeof(buf)) && strcmp(buf, "false") == 0) {
        return 0;
    }
    if (desktop_get(path, "OnlyShowIn", buf, sizeof(buf)) && !list_has_kidesktop(buf)) {
        return 0;
    }
    if (desktop_get(path, "NotShowIn", buf, sizeof(buf)) && list_has_kidesktop(buf)) {
        return 0;
    }
    if (desktop_get(path, "TryExec", buf, sizeof(buf))) {
        char found[PATH_MAX];
        if (!find_in_path(buf, found, sizeof(found))) {
            return 0;
        }
    }
    return 1;
}

/* Strips the Exec field codes (%f %F %u %U %d %D %n %N %i %c %k %v %m),
 * none of which mean anything for an autostart entry -- there is no file
 * or URL to hand it -- and unescapes "%%". */
static void strip_field_codes(char *s)
{
    char *out = s;
    for (char *p = s; *p; p++) {
        if (*p != '%') {
            *out++ = *p;
            continue;
        }
        char c = p[1];
        if (c == '%') {
            *out++ = '%';
            p++;
        } else if (strchr("fFuUdDnNickvm", c)) {
            p++; /* drop both characters */
        } else {
            *out++ = *p;
        }
    }
    *out = '\0';
}

typedef struct {
    char names[MAX_SEEN_ENTRIES][NAME_MAX + 1];
    int n;
} SeenSet;

static int seen_add(SeenSet *s, const char *name)
{
    for (int i = 0; i < s->n; i++) {
        if (strcmp(s->names[i], name) == 0) {
            return 0; /* already handled by a higher-priority directory */
        }
    }
    if (s->n < MAX_SEEN_ENTRIES) {
        snprintf(s->names[s->n], sizeof(s->names[0]), "%s", name);
        s->n++;
    }
    return 1;
}

static void autostart_scan_dir(const char *dir, SeenSet *seen)
{
    DIR *d = opendir(dir);
    if (!d) {
        return;
    }
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        size_t len = strlen(ent->d_name);
        if (len < 9 || strcmp(ent->d_name + len - 8, ".desktop") != 0) {
            continue;
        }
        if (!seen_add(seen, ent->d_name)) {
            continue;
        }
        char path[PATH_MAX];
        snprintf(path, sizeof(path), "%s/%s", dir, ent->d_name);
        struct stat sb;
        if (stat(path, &sb) != 0 || !S_ISREG(sb.st_mode)) {
            continue;
        }
        if (!autostart_entry_wanted(path)) {
            continue;
        }
        char exec[LINE_LEN];
        if (!desktop_get(path, "Exec", exec, sizeof(exec)) || !exec[0]) {
            fprintf(stderr, "kisession: autostart: '%s' has no Exec, skipping\n", ent->d_name);
            continue;
        }
        strip_field_codes(exec);
        fprintf(stderr, "kisession: autostart: %s: %s\n", ent->d_name, exec);
        pid_t pid = spawn_shell(exec);
        if (pid > 0 && g_n_autostart_pids < MAX_AUTOSTART_PIDS) {
            g_autostart_pids[g_n_autostart_pids++] = pid;
        }
    }
    closedir(d);
}

/* ~/.config/autostart wins over the same basename in $XDG_CONFIG_DIRS,
 * per spec: that is how a user disables (Hidden=true) a system entry. */
static void run_autostart(void)
{
    SeenSet seen;
    seen.n = 0;

    char userdir[PATH_MAX];
    const char *xdg = getenv("XDG_CONFIG_HOME");
    if (xdg && *xdg) {
        snprintf(userdir, sizeof(userdir), "%s/autostart", xdg);
    } else {
        snprintf(userdir, sizeof(userdir), "%s/.config/autostart", env_or("HOME", "/tmp"));
    }
    autostart_scan_dir(userdir, &seen);

    char dirs[LINE_LEN];
    snprintf(dirs, sizeof(dirs), "%s", env_or("XDG_CONFIG_DIRS", "/etc/xdg"));
    char *save = NULL;
    for (char *tok = strtok_r(dirs, ":", &save); tok; tok = strtok_r(NULL, ":", &save)) {
        if (!*tok) {
            continue;
        }
        char path[PATH_MAX];
        snprintf(path, sizeof(path), "%s/autostart", tok);
        autostart_scan_dir(path, &seen);
    }
}

/* Called from the main loop until it fires exactly once. */
static void maybe_run_autostart(void)
{
    if (g_autostart_done || !svc_enabled("autostart") || g_quit) {
        return;
    }
    int ready = base_services_ready();
    if (!ready) {
        if (time(NULL) - g_services_started_at < BASE_READY_TIMEOUT_SEC) {
            return;
        }
        fprintf(stderr, "kisession: base services not all ready after %ds, starting autostart anyway\n",
                BASE_READY_TIMEOUT_SEC);
    }
    g_autostart_done = 1;
    /* Audio is up by now (it is a base service); the child is reaped like
     * any other. */
    spawn_const((const char *const[]){"xis-sound", "login", NULL});
    run_autostart();
}

/* ------------------------------------------------------------------ */
/* signals                                                             */
/* ------------------------------------------------------------------ */

static void handle_signal(int sig)
{
    int saved = errno;
    switch (sig) {
    case SIGCHLD:
        g_child = 1;
        break;
    case SIGHUP:
        g_reload = 1;
        break;
    case SIGUSR1:
        g_logout = 1;
        break;
    case SIGUSR2:
        g_logout_cancel = 1;
        break;
    default:
        g_quit = 1;
        break;
    }
    /* Wake the poll() in the main loop. A self-pipe rather than relying on
     * EINTR: with SA_RESTART semantics differing between libcs, this is
     * the portable way to make a blocking wait return promptly. */
    if (g_sigpipe[1] >= 0) {
        char c = 1;
        ssize_t n = write(g_sigpipe[1], &c, 1);
        (void)n;
    }
    errno = saved;
}

static void install_signals(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    sigaction(SIGCHLD, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    sigaction(SIGUSR1, &sa, NULL);
    sigaction(SIGUSR2, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
}

/* ------------------------------------------------------------------ */
/* polite logout                                                       */
/* ------------------------------------------------------------------ */

#define MAX_LOGOUT_WINDOWS 128
#define LOGOUT_TICK_MS 500

static int window_has_atom(Window win, Atom prop, Atom want)
{
    Atom type;
    int format;
    unsigned long n, after;
    unsigned char *data = NULL;
    int found = 0;
    if (XGetWindowProperty(g_dpy, win, prop, 0, 64, False, XA_ATOM, &type, &format, &n, &after, &data) == Success &&
        data) {
        if (format == 32) {
            for (unsigned long i = 0; i < n; i++) {
                if ((Atom)((long *)(void *)data)[i] == want) {
                    found = 1;
                }
            }
        }
        XFree(data);
    }
    return found;
}

static int window_has_property(Window win, Atom prop)
{
    Atom type;
    int format;
    unsigned long n, after;
    unsigned char *data = NULL;
    int has = 0;
    if (XGetWindowProperty(g_dpy, win, prop, 0, 1, False, AnyPropertyType, &type, &format, &n, &after, &data) ==
            Success &&
        type != None) {
        has = 1;
    }
    if (data) {
        XFree(data);
    }
    return has;
}

static int pid_is_service(pid_t pid)
{
    for (int i = 0; i < N_SERVICES; i++) {
        for (int j = 0; j < g_state[i].n_pids; j++) {
            if (g_state[i].pids[j] == pid) {
                return 1;
            }
        }
    }
    return 0;
}

/* The ordinary application windows still open: normal-type, not a dialog
 * of another window, not hidden from the taskbar (desktop widgets and
 * helpers), not owned by one of our own services, and able to be asked
 * to close. Anything else is left for the shutdown that follows. */
static int collect_app_windows(Window *out, int max)
{
    if (!g_dpy) {
        return 0;
    }
    Atom a_list = XInternAtom(g_dpy, "_NET_CLIENT_LIST", False);
    Atom a_type = XInternAtom(g_dpy, "_NET_WM_WINDOW_TYPE", False);
    Atom a_normal = XInternAtom(g_dpy, "_NET_WM_WINDOW_TYPE_NORMAL", False);
    Atom a_state = XInternAtom(g_dpy, "_NET_WM_STATE", False);
    Atom a_skip = XInternAtom(g_dpy, "_NET_WM_STATE_SKIP_TASKBAR", False);
    Atom a_pid = XInternAtom(g_dpy, "_NET_WM_PID", False);
    Atom a_protocols = XInternAtom(g_dpy, "WM_PROTOCOLS", False);
    Atom a_delete = XInternAtom(g_dpy, "WM_DELETE_WINDOW", False);

    Atom type;
    int format;
    unsigned long n = 0, after;
    unsigned char *data = NULL;
    if (XGetWindowProperty(g_dpy, g_root, a_list, 0, 4096, False, XA_WINDOW, &type, &format, &n, &after, &data) !=
            Success ||
        !data) {
        return 0;
    }
    int count = 0;
    for (unsigned long i = 0; i < n && count < max; i++) {
        Window w = (Window)((long *)(void *)data)[i];

        if (window_has_property(w, a_type)) {
            if (!window_has_atom(w, a_type, a_normal)) {
                continue;
            }
        } else if (window_has_property(w, XA_WM_TRANSIENT_FOR)) {
            continue;
        }
        if (window_has_atom(w, a_state, a_skip) || !window_has_atom(w, a_protocols, a_delete)) {
            continue;
        }
        Atom t2;
        int f2;
        unsigned long n2, a2;
        unsigned char *pd = NULL;
        if (XGetWindowProperty(g_dpy, w, a_pid, 0, 1, False, XA_CARDINAL, &t2, &f2, &n2, &a2, &pd) == Success && pd) {
            pid_t pid = f2 == 32 && n2 >= 1 ? (pid_t)((long *)(void *)pd)[0] : 0;
            XFree(pd);
            if (pid > 0 && pid_is_service(pid)) {
                continue;
            }
        }
        out[count++] = w;
    }
    XFree(data);
    return count;
}

static void ask_windows_to_close(const Window *wins, int n)
{
    Atom a_protocols = XInternAtom(g_dpy, "WM_PROTOCOLS", False);
    Atom a_delete = XInternAtom(g_dpy, "WM_DELETE_WINDOW", False);
    for (int i = 0; i < n; i++) {
        XEvent ev;
        memset(&ev, 0, sizeof(ev));
        ev.xclient.type = ClientMessage;
        ev.xclient.window = wins[i];
        ev.xclient.message_type = a_protocols;
        ev.xclient.format = 32;
        ev.xclient.data.l[0] = (long)a_delete;
        ev.xclient.data.l[1] = CurrentTime;
        XSendEvent(g_dpy, wins[i], False, NoEventMask, &ev);
    }
    XFlush(g_dpy);
}

static void after_path(char *out, size_t outsz)
{
    snprintf(out, outsz, "%s/kisession.after", env_or("XDG_RUNTIME_DIR", "/tmp"));
}

/* Re-read on every request, so the latest button pressed wins. Only the
 * two known words are accepted: the file is never a command. */
static void read_after(void)
{
    char path[PATH_MAX];
    after_path(path, sizeof(path));
    g_after[0] = '\0';
    FILE *f = fopen(path, "r");
    if (!f) {
        return;
    }
    char word[16] = { 0 };
    if (fgets(word, sizeof(word), f)) {
        char *w = trim(word);
        if (!strcmp(w, "poweroff") || !strcmp(w, "reboot")) {
            snprintf(g_after, sizeof(g_after), "%s", w);
        }
    }
    fclose(f);
}

static void run_after(void)
{
    if (!g_after[0]) {
        return;
    }
    /* elogind (Devuan, no systemd) has no systemctl; its loginctl takes
     * the same poweroff/reboot verbs. */
    char found[PATH_MAX];
    const char *tool = find_in_path("systemctl", found, sizeof(found)) ? "systemctl" : "loginctl";
    fprintf(stderr, "kisession: running '%s %s'\n", tool, g_after);
    const char *const argv[] = {tool, g_after, NULL};
    run_and_wait(argv);
}

/* One step of the logout: on a (new) request ask every window, then end
 * the session -- g_quit, which runs the usual shutdown -- once none is
 * left. Run from the main loop, so services stay supervised meanwhile. */
static void logout_tick(void)
{
    if (g_logout_cancel) {
        g_logout_cancel = 0;
        if (g_logging_out) {
            fprintf(stderr, "kisession: logout cancelled\n");
        }
        g_logging_out = 0;
        g_logout = 0;
        g_after[0] = '\0';
        char path[PATH_MAX];
        after_path(path, sizeof(path));
        unlink(path);
        return;
    }
    Window wins[MAX_LOGOUT_WINDOWS];
    if (g_logout) {
        g_logout = 0;
        int first = !g_logging_out;
        g_logging_out = 1;
        read_after();
        int n = collect_app_windows(wins, MAX_LOGOUT_WINDOWS);
        fprintf(stderr, "kisession: logout: asking %d window(s) to close\n", n);
        if (n > 0) {
            ask_windows_to_close(wins, n);
            if (first) {
                const char *const note[] = {"notify-send", "-i", "system-log-out", _("Encerrando a sessão"),
                                             _("Salve ou feche os documentos abertos para concluir."), NULL};
                char found[PATH_MAX] = { 0 };
                if (find_in_path("notify-send", found, sizeof(found))) {
                    spawn_const(note);
                }
            }
        }
    }
    if (!g_logging_out) {
        return;
    }
    if (collect_app_windows(wins, MAX_LOGOUT_WINDOWS) == 0) {
        fprintf(stderr, "kisession: logout: no windows left, ending the session\n");
        g_quit = 1;
    }
}

/* ------------------------------------------------------------------ */
/* reaping + restart policy                                            */
/* ------------------------------------------------------------------ */

/* Which service owns `pid`, and which slot within it. -1 if it's not a
 * service child (an autostart app, or a helper). */
static int find_pid(pid_t pid, int *slot_out)
{
    for (int i = 0; i < N_SERVICES; i++) {
        for (int j = 0; j < g_state[i].n_pids; j++) {
            if (g_state[i].pids[j] == pid) {
                if (slot_out) {
                    *slot_out = j;
                }
                return i;
            }
        }
    }
    return -1;
}

static void drop_pid(int idx, int slot)
{
    SvcState *st = &g_state[idx];
    for (int j = slot; j < st->n_pids - 1; j++) {
        st->pids[j] = st->pids[j + 1];
    }
    st->n_pids--;
}

/* A service that stayed up long enough is treated as healthy, so its next
 * crash starts from a 1s delay again rather than from wherever an earlier
 * crash loop left the counter. */
static void schedule_restart(int idx)
{
    SvcState *st = &g_state[idx];
    time_t now = time(NULL);
    if (st->started_at && now - st->started_at >= BACKOFF_RESET_SEC) {
        st->fail_count = 0;
    }
    int delay = 1 << (st->fail_count < 5 ? st->fail_count : 5);
    if (delay > BACKOFF_MAX_SEC) {
        delay = BACKOFF_MAX_SEC;
    }
    if (st->fail_count < 100) {
        st->fail_count++;
    }
    st->next_start = now + delay;
    fprintf(stderr, "kisession: %s exited, restarting in %ds\n", SERVICES[idx].name, delay);
}

static void handle_wm_exit(int idx)
{
    SvcState *st = &g_state[idx];
    if (g_quit || g_reload) {
        return;
    }
    /* Tell a crash apart from an external `some-wm --replace`: if someone
     * else already owns the WM role, adopt and supervise them instead of
     * fighting the display back to the configured default. */
    pid_t other = current_wm_pid();
    if (other > 0 && kill(other, 0) == 0) {
        fprintf(stderr, "kisession: detected external WM replace (pid %ld), adopting it\n", (long)other);
        st->pids[0] = other;
        st->n_pids = 1;
        st->adopted = 1;
        st->started_at = time(NULL);
        st->next_start = 0;
        return;
    }
    if (wm_present()) {
        /* Someone is managing the display but doesn't publish a pid
         * (kiwm among them). Starting "our" WM now would fight a live
         * one, so adopt it anyway and track it by presence instead --
         * pids[0] == 0 marks exactly that in check_adopted_wm(). */
        fprintf(stderr, "kisession: another window manager is running (no pid published), adopting it\n");
        st->pids[0] = 0;
        st->n_pids = 1;
        st->adopted = 1;
        st->started_at = time(NULL);
        st->next_start = 0;
        return;
    }
    schedule_restart(idx);
}

/* xisdesk --replace adoption, the same idea as the WM's: the
 * replacement writes its pid into the instance lock file, so when
 * our supervised xisdesk exits and a different, live xisdesk already
 * holds the lock, adopt and supervise that one instead of respawning
 * a second instance that would only exit "already running" and
 * back off forever against the replacement. */
static pid_t xisdesk_lock_pid(void)
{
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/xisdesk.lock",
             env_or("XDG_RUNTIME_DIR", "/tmp"));
    FILE *f = fopen(path, "r");
    if (!f) {
        return -1;
    }
    long pid = -1;
    if (fscanf(f, "%ld", &pid) != 1 || pid <= 1) {
        pid = -1;
    }
    fclose(f);
    if (pid < 0 || kill((pid_t)pid, 0) != 0) {
        return -1;
    }
    char cmdpath[64];
    snprintf(cmdpath, sizeof(cmdpath), "/proc/%ld/cmdline", pid);
    f = fopen(cmdpath, "r");
    if (!f) {
        return -1;
    }
    char buf[PATH_MAX];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    if (n == 0) {
        return -1;
    }
    buf[n] = '\0';
    const char *base = strrchr(buf, '/');
    base = base ? base + 1 : buf;
    return strcmp(base, "xisdesk") == 0 ? (pid_t)pid : -1;
}

static int adopt_xisdesk_replacement(int idx, pid_t exited)
{
    pid_t other = xisdesk_lock_pid();
    if (other < 0 || other == exited) {
        return 0;
    }
    SvcState *st = &g_state[idx];
    fprintf(stderr, "kisession: detected external xisdesk replace (pid %ld), adopting it\n",
            (long)other);
    st->pids[0] = other;
    st->n_pids = 1;
    st->adopted = 1;
    st->started_at = time(NULL);
    st->next_start = 0;
    st->fail_count = 0;
    return 1;
}

static void reap_children(void)
{
    pid_t pid;
    int status;
    while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
        int slot = 0;
        int idx = find_pid(pid, &slot);
        if (idx < 0) {
            /* An autostart app, or a helper we already waited for. */
            for (int i = 0; i < g_n_autostart_pids; i++) {
                if (g_autostart_pids[i] == pid) {
                    g_autostart_pids[i] = g_autostart_pids[--g_n_autostart_pids];
                    break;
                }
            }
            continue;
        }
        drop_pid(idx, slot);
        if (g_quit) {
            continue;
        }
        switch (SERVICES[idx].kind) {
        case SVC_WM:
            g_state[idx].adopted = 0;
            handle_wm_exit(idx);
            break;
        case SVC_SUPERVISED:
            if (g_state[idx].enabled && g_state[idx].n_pids == 0 &&
                !(strcmp(SERVICES[idx].name, "xisdesk") == 0 &&
                  adopt_xisdesk_replacement(idx, pid))) {
                schedule_restart(idx);
            }
            break;
        case SVC_ONESHOT:
            /* xisguard exiting is the normal outcome on a server without
             * XNOTIFY, and restarting it would just repeat that. Audio
             * helpers are the user manager's business, not ours. */
            break;
        case SVC_ENV:
        case SVC_AUTOSTART:
            break;
        }
    }
}

/* The adopted WM isn't our child, so waitpid() can never report it --
 * poll it instead, which is why the main loop caps its timeout while an
 * adoption is in effect. */
static void check_adopted_wm(void)
{
    int idx = svc_index("wm");
    SvcState *st = &g_state[idx];
    if (!st->adopted || st->n_pids == 0) {
        return;
    }
    /* pids[0] == 0 means an adopted WM that publishes no pid, so its
     * liveness can only be read off the display itself. */
    if (st->pids[0] > 0 ? (kill(st->pids[0], 0) == 0) : wm_present()) {
        return;
    }
    fprintf(stderr, "kisession: adopted wm (pid %ld) exited\n", (long)st->pids[0]);
    st->n_pids = 0;
    st->adopted = 0;
    if (!g_quit) {
        handle_wm_exit(idx);
    }
}

/* Same polling as the adopted WM, for an adopted xisdesk: when it
 * exits, another --replace may already have taken the lock (adopt
 * that one), otherwise the service restarts as usual. */
static void check_adopted_xisdesk(void)
{
    int idx = svc_index("xisdesk");
    if (idx < 0) {
        return;
    }
    SvcState *st = &g_state[idx];
    if (!st->adopted || st->n_pids == 0) {
        return;
    }
    if (kill(st->pids[0], 0) == 0) {
        return;
    }
    pid_t exited = st->pids[0];
    fprintf(stderr, "kisession: adopted xisdesk (pid %ld) exited\n", (long)exited);
    st->n_pids = 0;
    st->adopted = 0;
    if (!g_quit && st->enabled && !adopt_xisdesk_replacement(idx, exited)) {
        schedule_restart(idx);
    }
}

/* ------------------------------------------------------------------ */
/* config reload                                                       */
/* ------------------------------------------------------------------ */

/* Applies the difference rather than restarting the world: newly enabled
 * services start, newly disabled ones stop, and the WM restarts only when
 * its command actually changed. kiconf's "Aplicar" is a config write plus
 * a SIGHUP, exactly like kiconfd and xiskeys. */
static time_t config_mtime(void)
{
    struct stat sb;
    return stat(g_configpath, &sb) == 0 ? sb.st_mtime : 0;
}

static void reload_config(void)
{
    g_config_mtime = config_mtime();
    int enabled[N_SERVICES];
    char wm[PATH_MAX];
    read_config(enabled, wm, sizeof(wm));

    fprintf(stderr, "kisession: reloading config\n");

    for (int i = 0; i < N_SERVICES; i++) {
        if (enabled[i] == g_state[i].enabled) {
            continue;
        }
        g_state[i].enabled = enabled[i];
        if (enabled[i]) {
            fprintf(stderr, "kisession: service '%s' enabled\n", SERVICES[i].name);
            g_state[i].fail_count = 0;
            g_state[i].next_start = 0;
            /* A oneshot that already ran this session (kicomp toggled
             * off, xisguard exited) must run again when re-enabled:
             * oneshot_done means "started once since it was enabled",
             * not "once per session". */
            g_state[i].oneshot_done = 0;
        } else {
            fprintf(stderr, "kisession: service '%s' disabled\n", SERVICES[i].name);
            stop_service(i, SIGTERM);
        }
    }

    int wm_idx = svc_index("wm");
    if (strcmp(wm, g_wm_cmd) != 0) {
        snprintf(g_wm_cmd, sizeof(g_wm_cmd), "%s", wm);
        if (g_state[wm_idx].n_pids > 0) {
            fprintf(stderr, "kisession: window manager changed to '%s', restarting it\n",
                    g_wm_cmd[0] ? g_wm_cmd : "(auto)");
            g_state[wm_idx].fail_count = 0;
            stop_service(wm_idx, SIGTERM);
        }
    }
}

/* ------------------------------------------------------------------ */
/* startup / shutdown                                                  */
/* ------------------------------------------------------------------ */

/* True if any Qt platform-theme plugin with this name is installed, for
 * either Qt version. The plugin directory is multiarch- and
 * distro-dependent, so this globs rather than hardcoding a path. */
static int qt_platformtheme_available(const char *name)
{
    static const char *const patterns[] = {
        "/usr/lib/*/qt5/plugins/platformthemes/lib%s.so",
        "/usr/lib/*/qt6/plugins/platformthemes/lib%s.so",
        "/usr/lib/qt5/plugins/platformthemes/lib%s.so",
        "/usr/lib/qt6/plugins/platformthemes/lib%s.so",
        NULL,
    };
    for (int i = 0; patterns[i]; i++) {
        char pat[PATH_MAX];
        snprintf(pat, sizeof(pat), patterns[i], name);
        glob_t g;
        memset(&g, 0, sizeof(g));
        int hit = (glob(pat, 0, NULL, &g) == 0 && g.gl_pathc > 0);
        globfree(&g);
        if (hit) {
            return 1;
        }
    }
    return 0;
}

/* True if a GTK module of this name is installed for GTK2 or GTK3 -- same
 * glisted-directory reasoning as qt_platformtheme_available(). */
static int gtk_module_available(const char *name)
{
    static const char *const patterns[] = {
        "/usr/lib/*/gtk-2.0/modules/lib%s.so",
        "/usr/lib/*/gtk-3.0/modules/lib%s.so",
        "/usr/lib/gtk-2.0/modules/lib%s.so",
        "/usr/lib/gtk-3.0/modules/lib%s.so",
        NULL,
    };
    for (int i = 0; patterns[i]; i++) {
        char pat[PATH_MAX];
        snprintf(pat, sizeof(pat), patterns[i], name);
        glob_t g;
        memset(&g, 0, sizeof(g));
        int hit = (glob(pat, 0, NULL, &g) == 0 && g.gl_pathc > 0);
        globfree(&g);
        if (hit) {
            return 1;
        }
    }
    return 0;
}

/* appmenu-gtk-module is what makes GTK2 apps (GIMP) and classic-widget-menu
 * GTK3 apps (most of them -- only GApplication+GMenuModel ones export on
 * their own) show up in xismenu's translator (../xismenu/gmenu.c) instead
 * of keeping their menu in-window. GTK loads it from two independent
 * places: this GTK_MODULES environment variable, and the "gtk-modules="
 * key in ~/.gtkrc-2.0 / ~/.config/gtk-3.0/settings.ini -- and the latter
 * is not something kisession owns or can rely on staying put (kiconfd
 * never touches that key, but something outside this codebase evidently
 * can: it was observed missing from both files despite having been
 * present in an earlier session, with nothing here having written to
 * either file since). Setting it here too means the module loads even
 * when a dotfile gets rewritten by something that doesn't know it needs
 * to preserve that one token in a colon-list it doesn't otherwise touch.
 * Appends to (rather than replacing) an existing GTK_MODULES, same as the
 * "appmenu-gtk-module.service" systemd unit XFCE/GNOME/MATE sessions get
 * does -- kisession is the equivalent for a session that reaches none of
 * those targets. */
static int gtk_modules_has(const char *existing, const char *want)
{
    /* Match on the bare token, not just any substring -- a module name
     * that happens to be a *suffix* of another one must not look present. */
    const char *p = existing;
    size_t want_len = strlen(want);
    while (*p) {
        const char *colon = strchr(p, ':');
        size_t tok_len = colon ? (size_t)(colon - p) : strlen(p);
        if (tok_len == want_len && strncmp(p, want, want_len) == 0) {
            return 1;
        }
        p = colon ? colon + 1 : p + tok_len;
    }
    return 0;
}

static void gtk_modules_append(const char *module)
{
    const char *existing = getenv("GTK_MODULES");
    if (existing && *existing) {
        if (gtk_modules_has(existing, module)) {
            return;
        }
        char joined[512];
        snprintf(joined, sizeof(joined), "%s:%s", existing, module);
        setenv("GTK_MODULES", joined, 1);
    } else {
        setenv("GTK_MODULES", module, 1);
    }
}

static void setup_gtk_modules(void)
{
    if (gtk_module_available("appmenu-gtk-module")) {
        gtk_modules_append("appmenu-gtk-module");
    }
}

/* Only GTK2 needs to be told to load its accessibility bridge (GTK3 has it
 * built in, and only skips it under NO_AT_BRIDGE=1); Qt needs
 * QT_ACCESSIBILITY=1 before it creates its bridge at all. Set only with
 * the a11y service on, for the cost reason given at its table entry. */
static void setup_a11y_env(void)
{
    if (!svc_enabled("a11y")) {
        return;
    }
    if (gtk_module_available("atk-bridge")) {
        gtk_modules_append("gail");
        gtk_modules_append("atk-bridge");
    } else {
        fprintf(stderr, "kisession: GTK2 atk-bridge module not installed; GTK2 programs stay inaccessible\n");
    }
    setenv("QT_ACCESSIBILITY", "1", 1);
    setenv("QT_LINUX_ACCESSIBILITY_ALWAYS_ON", "1", 1);
}

/* True when some installed Qt (5 or 6) has the KiTheme style plugin. It is
 * built per Qt version and only when that Qt's development files existed,
 * so it can be missing without anything else being wrong. */
static int kitheme_qt_style_available(void)
{
    static const char *const patterns[] = {
        "/usr/lib/*/qt5/plugins/styles/kitheme.so",
        "/usr/lib/*/qt6/plugins/styles/kitheme.so",
        "/usr/lib/qt5/plugins/styles/kitheme.so",
        "/usr/lib/qt6/plugins/styles/kitheme.so",
        "/usr/local/lib/*/qt5/plugins/styles/kitheme.so",
        "/usr/local/lib/*/qt6/plugins/styles/kitheme.so",
        NULL,
    };
    for (int i = 0; patterns[i]; i++) {
        glob_t g;
        memset(&g, 0, sizeof(g));
        int hit = (glob(patterns[i], 0, NULL, &g) == 0 && g.gl_pathc > 0);
        globfree(&g);
        if (hit) {
            return 1;
        }
    }
    return 0;
}

/* The QStyle Qt applications use. The platform theme chosen below decides
 * colors and fonts but not the style (the gtk3 one always says Fusion), so
 * kiconfd.conf's qt_style goes out as QT_STYLE_OVERRIDE -- for this
 * session only, like the rest. Before kiconfd has ever written the file
 * this follows its default: KiTheme when installed. Read once at login: a
 * new choice reaches Qt applications from the next session on. Never
 * overrides a value the user set themselves. */
static void setup_qt_style(void)
{
    const char *existing = getenv("QT_STYLE_OVERRIDE");
    if (existing && *existing)
        return;
    char path[PATH_MAX], style[128] = "";
    const char *xdg = getenv("XDG_CONFIG_HOME");
    if (xdg && *xdg)
        snprintf(path, sizeof(path), "%s/kiconfd.conf", xdg);
    else
        snprintf(path, sizeof(path), "%s/.config/kiconfd.conf", env_or("HOME", "/tmp"));
    FILE *f = fopen(path, "r");
    if (f) {
        char line[LINE_LEN];
        while (fgets(line, sizeof(line), f)) {
            char *k = line;
            while (*k == ' ' || *k == '\t')
                k++;
            if (strncmp(k, "qt_style", 8) != 0)
                continue;
            char *eq = strchr(k + 8, '=');
            if (!eq)
                continue;
            char *v = eq + 1;
            while (*v == ' ' || *v == '\t')
                v++;
            v[strcspn(v, " \t\r\n")] = '\0';
            snprintf(style, sizeof(style), "%s", v);
        }
        fclose(f);
    }
    if (!style[0] && access("/usr/share/themes/KiTheme/gtk-2.0/gtkrc", R_OK) == 0)
        snprintf(style, sizeof(style), "KiTheme");
    if (!style[0])
        return;
    /* Without the plugin Qt would warn and fall back to Fusion anyway; do
     * not export a name nothing can load. */
    if (!strcasecmp(style, "KiTheme") && !kitheme_qt_style_available()) {
        fprintf(stderr, "kisession: qt_style is KiTheme but no Qt has the plugin; leaving Qt's style alone\n");
        return;
    }
    setenv("QT_STYLE_OVERRIDE", style, 1);
    fprintf(stderr, "kisession: QT_STYLE_OVERRIDE=%s\n", style);
}

/* Qt reads its appearance from whatever QT_QPA_PLATFORMTHEME names, and
 * nothing else sets it -- so without this everything kiconfd writes for Qt
 * is inert, which is exactly what "the session doesn't start with my
 * appearance" looks like on the Qt half of the desktop.
 *
 * "gtk3" (libqgtk3, shipped with Qt itself) is preferred over qt5ct/qt6ct
 * because it puts both toolkits on one source of truth: it follows the
 * GTK3 settings, which kiconfd both writes to settings.ini *and*
 * broadcasts over XSETTINGS, so Qt apps restyle live on "Aplicar" like
 * GTK ones instead of only at their next launch. qt5ct/qt6ct are the
 * fallback for systems without that plugin, and there the version-specific
 * name means only that Qt major version is covered -- one environment
 * variable can't name both.
 *
 * Never overrides a value the user set themselves in their profile. */
static void setup_qt_platformtheme(void)
{
    const char *existing = getenv("QT_QPA_PLATFORMTHEME");
    if (existing && *existing) {
        fprintf(stderr, "kisession: QT_QPA_PLATFORMTHEME already set to '%s', leaving it\n", existing);
        return;
    }

    char found[PATH_MAX];
    const char *choice = NULL;
    if (qt_platformtheme_available("qgtk3")) {
        choice = "gtk3";
    } else if (qt_platformtheme_available("qt6ct") || find_in_path("qt6ct", found, sizeof(found))) {
        choice = "qt6ct";
    } else if (qt_platformtheme_available("qt5ct") || find_in_path("qt5ct", found, sizeof(found))) {
        choice = "qt5ct";
    }

    if (!choice) {
        fprintf(stderr, "kisession: no Qt platform theme plugin found (gtk3/qt5ct/qt6ct); "
                        "Qt apps will keep their default appearance\n");
        return;
    }
    setenv("QT_QPA_PLATFORMTHEME", choice, 1);
    fprintf(stderr, "kisession: QT_QPA_PLATFORMTHEME=%s\n", choice);
}

/* Prepends $XDG_DATA_HOME/kidesktop (fallback ~/.local/share/kidesktop)
 * to $XDG_DATA_DIRS. kiconf's Menu de programas writes session-only
 * copies of .desktop entries (extra env vars/args in Exec=) under its
 * applications/ subdir; being in XDG_DATA_DIRS ahead of /usr/share, they
 * shadow the system entry for every XDG-following launcher in this
 * session (xispanel, xisserve, pcmanfm, gio/xdg-open) and for nothing
 * outside it. A copy in $XDG_DATA_HOME/applications still wins over them
 * -- the spec puts XDG_DATA_HOME first -- which kiconf warns about.
 *
 * The dir is created even when empty so a launcher's directory monitor
 * can see the first override appear mid-session. Skipped if already
 * present (the dbus-run-session re-exec inherits it). */
static void setup_data_dirs(void)
{
    char dir[PATH_MAX];
    const char *xdg = getenv("XDG_DATA_HOME");
    if (xdg && *xdg) {
        snprintf(dir, sizeof(dir), "%.*s/kidesktop", (int)(sizeof(dir) - sizeof("/kidesktop") - 1), xdg);
    } else {
        snprintf(dir, sizeof(dir), "%.*s/.local/share/kidesktop",
                 (int)(sizeof(dir) - sizeof("/.local/share/kidesktop") - 1), env_or("HOME", "/tmp"));
    }
    char apps[PATH_MAX + 16];
    snprintf(apps, sizeof(apps), "%s/applications", dir);
    mkdir(dir, 0700);
    mkdir(apps, 0700);

    const char *cur = env_or("XDG_DATA_DIRS", "/usr/local/share:/usr/share");
    size_t dlen = strlen(dir);
    for (const char *p = cur; *p;) {
        const char *colon = strchr(p, ':');
        size_t len = colon ? (size_t)(colon - p) : strlen(p);
        if (len == dlen && !strncmp(p, dir, len)) {
            return;
        }
        if (!colon) {
            break;
        }
        p = colon + 1;
    }
    size_t sz = dlen + 1 + strlen(cur) + 1;
    char *joined = malloc(sz);
    if (!joined) {
        return;
    }
    snprintf(joined, sz, "%s:%s", dir, cur);
    setenv("XDG_DATA_DIRS", joined, 1);
    free(joined);
}

static void setup_environment(char **argv)
{
    setenv("XDG_CURRENT_DESKTOP", "KiDesktop", 1);
    setenv("XDG_SESSION_DESKTOP", "kidesktop", 1);
    setenv("XDG_MENU_PREFIX", "kidesktop-", 1);
    setenv("XDG_SESSION_TYPE", "x11", 1);
    setup_data_dirs();
    setup_qt_platformtheme();
    setup_qt_style();
    setup_gtk_modules();
    setup_a11y_env();
    if (getenv("GTK_MODULES")) {
        fprintf(stderr, "kisession: GTK_MODULES=%s\n", getenv("GTK_MODULES"));
    }

    if (!svc_enabled("dbus")) {
        return;
    }

    /* A session bus is not optional for KiDesktop: xispanel's system tray
     * is StatusNotifierItem-only (a DBus protocol), so no bus means no
     * tray, no notifications and no MPRIS. On systemd/elogind the user
     * manager socket-activates dbus-daemon on $XDG_RUNTIME_DIR/bus and the
     * display manager passes the address down, so there is nothing to do.
     * Bare startx on a machine without a user manager has neither, and
     * that is exactly the case where the tray silently comes up empty. */
    const char *addr = getenv("DBUS_SESSION_BUS_ADDRESS");
    if (!addr || !*addr) {
        char sock[PATH_MAX];
        snprintf(sock, sizeof(sock), "%s/bus", env_or("XDG_RUNTIME_DIR", "/nonexistent"));
        struct stat sb;
        if (stat(sock, &sb) == 0 && S_ISSOCK(sb.st_mode)) {
            char val[PATH_MAX + 16];
            snprintf(val, sizeof(val), "unix:path=%s", sock);
            setenv("DBUS_SESSION_BUS_ADDRESS", val, 1);
            fprintf(stderr, "kisession: using the user manager's session bus at %s\n", sock);
        } else if (!getenv("KISESSION_DBUS_REEXEC")) {
            char found[PATH_MAX];
            if (find_in_path("dbus-run-session", found, sizeof(found))) {
                fprintf(stderr, "kisession: no session bus found, restarting under dbus-run-session\n");
                setenv("KISESSION_DBUS_REEXEC", "1", 1);
                char *args[MAX_ARGS];
                int n = 0;
                args[n++] = (char *)"dbus-run-session";
                args[n++] = (char *)"--";
                for (int i = 0; argv[i] && n < MAX_ARGS - 1; i++) {
                    args[n++] = argv[i];
                }
                args[n] = NULL;
                execv(found, args);
                fprintf(stderr, "kisession: exec dbus-run-session failed: %s\n", strerror(errno));
            } else {
                fprintf(stderr, "kisession: no session bus and no dbus-run-session; "
                                "tray and notifications will not work\n");
            }
        }
    }

    static const char *const upd[] = {
        "dbus-update-activation-environment", "--systemd", "DISPLAY", "XAUTHORITY",
        "XDG_CURRENT_DESKTOP", "XDG_SESSION_DESKTOP", "XDG_SESSION_TYPE", "XDG_DATA_DIRS",
        "QT_QPA_PLATFORMTHEME", "QT_STYLE_OVERRIDE", "GTK_MODULES", "QT_ACCESSIBILITY", "QT_LINUX_ACCESSIBILITY_ALWAYS_ON", NULL,
    };
    char found[PATH_MAX];
    if (find_in_path(upd[0], found, sizeof(found))) {
        run_and_wait(upd);
    }
}

static void shutdown_session(void)
{
    fprintf(stderr, "kisession: shutting down\n");

    /* Autostart apps first (they may want to save something), then the
     * services in reverse start order so the WM goes last. */
    for (int i = 0; i < g_n_autostart_pids; i++) {
        kill(g_autostart_pids[i], SIGTERM);
    }
    for (int i = N_SERVICES - 1; i >= 0; i--) {
        /* An adopted WM is not ours to stop; an adopted xisdesk is
         * (it is this session's icon layer, whoever started it). */
        if (!g_state[i].adopted || strcmp(SERVICES[i].name, "xisdesk") == 0) {
            stop_service(i, SIGTERM);
        }
    }

    /* Give them a moment to go on their own before insisting. */
    for (int waited = 0; waited < 30; waited++) {
        int alive = 0;
        while (waitpid(-1, NULL, WNOHANG) > 0) {
            /* drain */
        }
        for (int i = 0; i < N_SERVICES; i++) {
            for (int j = 0; j < g_state[i].n_pids; j++) {
                if ((!g_state[i].adopted || strcmp(SERVICES[i].name, "xisdesk") == 0) &&
                kill(g_state[i].pids[j], 0) == 0) {
                    alive = 1;
                }
            }
        }
        if (!alive) {
            return;
        }
        struct timespec ts = {0, 100L * 1000L * 1000L}; /* 100ms */
        nanosleep(&ts, NULL);
    }

    for (int i = N_SERVICES - 1; i >= 0; i--) {
        if (!g_state[i].adopted || strcmp(SERVICES[i].name, "xisdesk") == 0) {
            stop_service(i, SIGKILL);
        }
    }
}

/* Milliseconds until the loop must wake on its own: the soonest backoff
 * deadline, capped while something needs periodic checking. -1 means
 * "block until a signal arrives", which is the steady state. */
static int loop_timeout_ms(void)
{
    int timeout = -1;
    time_t now = time(NULL);

    for (int i = 0; i < N_SERVICES; i++) {
        if (!g_state[i].enabled || g_state[i].n_pids > 0 || !g_state[i].next_start) {
            continue;
        }
        int delta = (int)(g_state[i].next_start - now) * 1000;
        if (delta < 0) {
            delta = 0;
        }
        if (timeout < 0 || delta < timeout) {
            timeout = delta;
        }
    }

    int wm_idx = svc_index("wm");
    if (g_state[wm_idx].adopted && (timeout < 0 || timeout > 1000)) {
        timeout = 1000; /* an adopted WM can only be polled */
    }
    int xd_idx = svc_index("xisdesk");
    if (xd_idx >= 0 && g_state[xd_idx].adopted && (timeout < 0 || timeout > 1000)) {
        timeout = 1000; /* an adopted xisdesk can only be polled */
    }
    if (g_logging_out && (timeout < 0 || timeout > LOGOUT_TICK_MS)) {
        timeout = LOGOUT_TICK_MS;
    }
    if (!g_autostart_done && svc_enabled("autostart") && (timeout < 0 || timeout > 500)) {
        timeout = 500; /* still waiting on base readiness */
    }
    if (timeout < 0 || timeout > 1000) {
        timeout = 1000; /* kisession.conf mtime check in the main loop */
    }
    return timeout;
}

/* kiconf's ~/.xsessionrc block exports KISESSION_SSH_AGENT_PID only for an
 * agent it started itself, so an agent we did not start (gnome-keyring,
 * the Xsession wrapper) is never touched. */
static void kill_own_ssh_agent(void)
{
    const char *v = getenv("KISESSION_SSH_AGENT_PID");
    char *end = NULL;
    long pid = v ? strtol(v, &end, 10) : 0;
    if (pid > 1 && end && !*end) {
        kill((pid_t)pid, SIGTERM);
    }
}

int main(int argc, char **argv)
{
    xis_i18n_init("kisession");

    if (argc > 1 && (!strcmp(argv[1], "-h") || !strcmp(argv[1], "--help"))) {
        printf("kisession %s - %s\n", KISESSION_VERSION,
               _("session leader and service supervisor for KiDesktop"));
        printf("%s\n", _("Usage: kisession"));
        printf("%s\n", _("Config: $XDG_CONFIG_HOME/kisession.conf (fallback ~/.config/kisession.conf)"));
        printf("%s\n", _("SIGHUP reloads the config and applies the difference."));
        return 0;
    }
    if (argc > 1 && (!strcmp(argv[1], "-v") || !strcmp(argv[1], "--version"))) {
        printf("kisession %s\n", KISESSION_VERSION);
        return 0;
    }

    resolve_configpath();
    struct stat sb;
    if (stat(g_configpath, &sb) != 0 && !xis_file_or_backup_exists(g_configpath)) {
        fprintf(stderr, "kisession: no config at '%s', writing default\n", g_configpath);
        write_default_config();
    }

    int enabled[N_SERVICES];
    read_config(enabled, g_wm_cmd, sizeof(g_wm_cmd));
    g_config_mtime = config_mtime();
    memset(g_state, 0, sizeof(g_state));
    for (int i = 0; i < N_SERVICES; i++) {
        g_state[i].enabled = enabled[i];
    }

    if (pipe(g_sigpipe) != 0) {
        fprintf(stderr, "kisession: pipe failed: %s\n", strerror(errno));
        return 1;
    }
    fcntl(g_sigpipe[0], F_SETFL, O_NONBLOCK);
    fcntl(g_sigpipe[1], F_SETFL, O_NONBLOCK);
    install_signals();

    /* setup_environment() may re-exec this process under dbus-run-session
     * (see its own comment) -- execvp() never returns when that happens,
     * so the pidfile is only ever written by the process that's actually
     * going to stay alive as kisession, with the PID that's actually
     * going to keep meaning something. */
    setup_environment(argv);
    write_pidfile();

    /* Opened after the environment is settled (a dbus-run-session re-exec
     * above would have thrown this away). Not fatal if it fails: only the
     * WM-adoption check and the kiconfd readiness probe need it. */
    g_dpy = XOpenDisplay(NULL);
    if (g_dpy) {
        g_root = DefaultRootWindow(g_dpy);
        XSetErrorHandler(x_error_ignore);
    } else {
        fprintf(stderr, "kisession: could not open X display; WM adoption and readiness probes are degraded\n");
    }

    for (int i = 0; i < N_SERVICES; i++) {
        if (g_quit) {
            break;
        }
        start_service(i);
        /* Hold the sequence until this one is actually usable, when the
         * services after it read something it publishes exactly once at
         * their own startup (see SvcDef.gate_ms). */
        for (int waited = 0; SERVICES[i].gate_ms > 0 && g_state[i].enabled && waited < SERVICES[i].gate_ms;
             waited += 50) {
            if (service_ready(SERVICES[i].name)) {
                break;
            }
            struct timespec ts = {0, 50L * 1000L * 1000L};
            nanosleep(&ts, NULL);
        }
    }
    g_services_started_at = time(NULL);
    if (!g_quit) {
        prewarm_caches();
    }

    while (!g_quit) {
        if (g_child) {
            g_child = 0;
            reap_children();
        }
        if (g_reload) {
            g_reload = 0;
            reload_config();
        } else if (config_mtime() != g_config_mtime) {
            /* The SIGHUP is the fast path; this catches a config edit
             * whose signal never arrived (kiconf in another namespace,
             * a hand edit), within the loop's 1s poll cap. */
            reload_config();
        }
        check_adopted_wm();
        check_adopted_xisdesk();
        if (g_quit) {
            break;
        }
        if (g_logout || g_logout_cancel || g_logging_out) {
            logout_tick();
            if (g_quit) {
                break;
            }
        }
        for (int i = 0; i < N_SERVICES; i++) {
            start_service(i);
        }
        maybe_run_autostart();
        if (g_quit) {
            break;
        }

        struct pollfd pfd;
        pfd.fd = g_sigpipe[0];
        pfd.events = POLLIN;
        pfd.revents = 0;
        int r = poll(&pfd, 1, loop_timeout_ms());
        if (r > 0 && (pfd.revents & POLLIN)) {
            char buf[64];
            while (read(g_sigpipe[0], buf, sizeof(buf)) > 0) {
                /* drain */
            }
        }
    }

    shutdown_session();
    kill_own_ssh_agent();
    remove_pidfile();
    {
        char path[PATH_MAX];
        after_path(path, sizeof(path));
        unlink(path);
    }
    if (g_dpy) {
        XCloseDisplay(g_dpy);
    }
    run_after();
    return 0;
}
