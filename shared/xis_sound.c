/* xis_sound - see xis_sound.h. */
#define _GNU_SOURCE
#include "xis_sound.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MAX_MAPPED 64
/* At most this many theme sounds at once, across every KiDesktop
 * program: a burst of events (a window-manager action storm, a file
 * operation finishing over a bell) must not pile up player streams
 * and crowd out other programs' audio. The oldest is stopped to make
 * room for the newest. */
#define MAX_STREAMS 3
#define DEBOUNCE_MS 100
#define RECHECK_MS 2000
#define PATHBUF (PATH_MAX * 3 + 256)

/* KDE-style file names: event -> "<Event>" in <Theme>-<Event>.ogg. */
static const struct { const char *event, *kde; } kde_names[] = {
    { "window-minimize",         "Window-Minimize" },
    { "window-close",            "Window-Close" },
    { "window-maximize",         "Window-Maximize" },
    { "window-shade",            "Window-Shade-Down" },
    { "window-unshade",          "Window-Shade-Up" },
    { "window-all-desktops",     "Window-All-Desktops" },
    { "window-all-desktops-not", "Window-All-Desktops-Not" },
    { "window-move",             "Window-Move" },
    { "window-move-stop",        "Window-Move-Stop" },
    { "login",                   "Sys-Log-In" },
    { "logout",                  "Sys-Log-Out" },
    { "polkit-auth",             "Im-User-Auth" },
    { "trash-empty",             "Sys-Trash-Emptied" },
};

/* event -> file, strings owned. Heap-allocated at the theme's actual
 * size: fixed MAX_MAPPED x PATH_MAX tables here cost ~800 KB of BSS in
 * every program that links this file, most of it never used. */
struct xs_map {
    struct { char *event, *path; } *e;
    int n, cap;
};

static void xs_map_clear(struct xs_map *m)
{
    for (int i = 0; i < m->n; i++) {
        free(m->e[i].event);
        free(m->e[i].path);
    }
    free(m->e);
    m->e = NULL;
    m->n = m->cap = 0;
}

static void xs_map_add(struct xs_map *m, const char *event, const char *path)
{
    if (m->n >= MAX_MAPPED)
        return;
    if (m->n == m->cap) {
        int cap = m->cap ? m->cap * 2 : 8;
        void *e = realloc(m->e, (size_t)cap * sizeof(*m->e));
        if (!e)
            return;
        m->e = e;
        m->cap = cap;
    }
    char *ev = strdup(event), *pa = strdup(path);
    if (!ev || !pa) {
        free(ev);
        free(pa);
        return;
    }
    m->e[m->n].event = ev;
    m->e[m->n].path = pa;
    m->n++;
}

static struct {
    bool loaded, enabled;
    char theme[64];
    int volume;
    const char *player;
    long long checked_ms;
    time_t conf_mtime;
    struct xs_map map;
    /* sound.<event>= lines of the settings file: a per-event file chosen
     * over the theme's, or "none" for silence. */
    struct xs_map over;
    struct { char event[48]; long long ms; } last[MAX_MAPPED];
} S;

static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static char *trim(char *s)
{
    while (*s == ' ' || *s == '\t')
        s++;
    char *e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\n' || e[-1] == '\r'))
        *--e = '\0';
    return s;
}

static bool in_path(const char *prog)
{
    const char *p = getenv("PATH");
    if (!p)
        p = "/usr/local/bin:/usr/bin:/bin";
    char full[PATHBUF];
    while (*p) {
        size_t n = strcspn(p, ":");
        if (n > 0 && n < PATH_MAX) {
            snprintf(full, sizeof(full), "%.*s/%s", (int)n, p, prog);
            if (access(full, X_OK) == 0)
                return true;
        }
        p += n + (p[n] ? 1 : 0);
    }
    return false;
}

static void config_path(char *out, size_t sz)
{
    const char *xdg = getenv("XDG_CONFIG_HOME"), *home = getenv("HOME");
    if (xdg && *xdg)
        snprintf(out, sz, "%s/kidesktop-sound.conf", xdg);
    else
        snprintf(out, sz, "%s/.config/kidesktop-sound.conf", home ? home : "");
}

/* "<root>/<rel>" for each data root, home first. */
static int data_roots(char roots[3][PATH_MAX])
{
    const char *xdg = getenv("XDG_DATA_HOME"), *home = getenv("HOME");
    int n = 0;
    if (xdg && *xdg)
        snprintf(roots[n++], PATH_MAX, "%s", xdg);
    else if (home && *home)
        snprintf(roots[n++], PATH_MAX, "%s/.local/share", home);
    snprintf(roots[n++], PATH_MAX, "/usr/local/share");
    snprintf(roots[n++], PATH_MAX, "/usr/share");
    return n;
}

static void load_kidesktop_theme(const char *theme, struct xs_map *m)
{
    char roots[3][PATH_MAX];
    int nr = data_roots(roots);
    for (int r = 0; r < nr; r++) {
        char dir[PATHBUF], path[PATHBUF + 16];
        snprintf(dir, sizeof(dir), "%s/kidesktop/sounds/%s", roots[r], theme);
        snprintf(path, sizeof(path), "%s/sounds.conf", dir);
        FILE *f = fopen(path, "r");
        if (!f)
            continue;
        char line[PATHBUF];
        while (fgets(line, sizeof(line), f) && m->n < MAX_MAPPED) {
            char *s = trim(line);
            if (*s == '#' || !*s)
                continue;
            char *eq = strchr(s, '=');
            if (!eq)
                continue;
            *eq = '\0';
            char *key = trim(s), *val = trim(eq + 1);
            if (!*key || !*val || strlen(key) >= 48)
                continue;
            if (val[0] == '/') {
                xs_map_add(m, key, val);
            } else {
                char full[PATHBUF];
                snprintf(full, sizeof(full), "%.*s/%s", PATH_MAX / 2, dir, val);
                xs_map_add(m, key, full);
            }
        }
        fclose(f);
        return;
    }
}

static void load_config(void)
{
    xs_map_clear(&S.map);
    xs_map_clear(&S.over);
    S.theme[0] = '\0';
    S.enabled = false;
    S.volume = 80;
    S.conf_mtime = 0;

    char path[PATHBUF];
    config_path(path, sizeof(path));
    struct stat st;
    if (stat(path, &st) == 0)
        S.conf_mtime = st.st_mtime;
    FILE *f = fopen(path, "r");
    if (f) {
        char line[512];
        while (fgets(line, sizeof(line), f)) {
            char *s = trim(line);
            char *eq = strchr(s, '=');
            if (*s == '#' || !eq)
                continue;
            *eq = '\0';
            char *key = trim(s), *val = trim(eq + 1);
            if (strncmp(key, "sound.", 6) == 0) {
                if (key[6] && strlen(key + 6) < 48)
                    xs_map_add(&S.over, key + 6, val);
            } else if (strcmp(key, "theme") == 0)
                snprintf(S.theme, sizeof(S.theme), "%s", val);
            else if (strcmp(key, "enabled") == 0)
                S.enabled = atoi(val) != 0;
            else if (strcmp(key, "volume") == 0) {
                int v = atoi(val);
                S.volume = v < 0 ? 0 : v > 100 ? 100 : v;
            }
        }
        fclose(f);
    }

    /* paplay first: it speaks the Pulse protocol, served by both PulseAudio
     * and pipewire-pulse, while pw-play blocks forever when a stray pipewire
     * runs beside a real PulseAudio with no session manager. */
    S.player = in_path("paplay") ? "paplay" : in_path("pw-play") ? "pw-play" : NULL;
    if (S.enabled && S.theme[0] && !strchr(S.theme, '/'))
        load_kidesktop_theme(S.theme, &S.map);
    S.loaded = true;
}

static void maybe_reload(void)
{
    long long t = now_ms();
    if (S.loaded && t - S.checked_ms < RECHECK_MS)
        return;
    S.checked_ms = t;
    if (S.loaded) {
        char path[PATHBUF];
        struct stat st;
        config_path(path, sizeof(path));
        time_t m = stat(path, &st) == 0 ? st.st_mtime : 0;
        if (m == S.conf_mtime)
            return;
    }
    load_config();
}

void xis_sound_reload(void)
{
    S.loaded = false;
}

/* Looks <event> up in freedesktop theme <theme> and the themes it
 * inherits. Names come from index.theme; a theme with no Directories=
 * line is searched in "stereo". */
static bool find_in_fd_theme(const char *theme, const char *event, int depth,
                             char *out, size_t sz)
{
    if (depth > 4 || !*theme || strchr(theme, '/'))
        return false;
    char roots[3][PATH_MAX];
    int nr = data_roots(roots);
    for (int r = 0; r < nr; r++) {
        char base[PATHBUF], idx[PATHBUF + 16];
        snprintf(base, sizeof(base), "%s/sounds/%s", roots[r], theme);
        snprintf(idx, sizeof(idx), "%s/index.theme", base);
        FILE *f = fopen(idx, "r");
        if (!f)
            continue;
        char dirs[512] = "stereo", inherits[512] = "", line[1024];
        while (fgets(line, sizeof(line), f)) {
            char *s = trim(line);
            if (strncmp(s, "Directories=", 12) == 0)
                snprintf(dirs, sizeof(dirs), "%s", trim(s + 12));
            else if (strncmp(s, "Inherits=", 9) == 0)
                snprintf(inherits, sizeof(inherits), "%s", trim(s + 9));
        }
        fclose(f);

        char *save = NULL;
        for (char *d = strtok_r(dirs, ",", &save); d; d = strtok_r(NULL, ",", &save)) {
            static const char *ext[] = { "oga", "ogg", "wav" };
            for (int e = 0; e < 3; e++) {
                char cand[PATHBUF * 2];
                int n = snprintf(cand, sizeof(cand), "%s/%s/%s.%s", base, trim(d), event, ext[e]);
                if (n > 0 && (size_t)n < sizeof(cand) && (size_t)n < sz &&
                    access(cand, R_OK) == 0) {
                    memcpy(out, cand, (size_t)n + 1);
                    return true;
                }
            }
        }
        save = NULL;
        for (char *p = strtok_r(inherits, ",", &save); p; p = strtok_r(NULL, ",", &save))
            if (find_in_fd_theme(trim(p), event, depth + 1, out, sz))
                return true;
    }
    return false;
}

/* The file `theme` gives `event` (map = that theme's sounds.conf, already
 * loaded), ignoring per-event overrides. */
static bool resolve_theme(const struct xs_map *map, const char *theme, const char *event,
                          char *out, size_t sz)
{
    for (int i = 0; i < map->n; i++) {
        if (strcmp(map->e[i].event, event) == 0) {
            snprintf(out, sz, "%s", map->e[i].path);
            return access(out, R_OK) == 0;
        }
    }
    if (find_in_fd_theme(theme, event, 0, out, sz))
        return true;
    for (size_t i = 0; i < sizeof(kde_names) / sizeof(kde_names[0]); i++) {
        if (strcmp(kde_names[i].event, event) == 0) {
            snprintf(out, sz, "/usr/share/sounds/%s-%s.ogg", theme, kde_names[i].kde);
            return access(out, R_OK) == 0;
        }
    }
    return false;
}

static bool resolve(const char *event, char *out, size_t sz)
{
    for (int i = 0; i < S.over.n; i++) {
        if (strcmp(S.over.e[i].event, event) == 0) {
            if (strcmp(S.over.e[i].path, "none") == 0)
                return false;
            snprintf(out, sz, "%s", S.over.e[i].path);
            return access(out, R_OK) == 0;
        }
    }
    return resolve_theme(&S.map, S.theme, event, out, sz);
}

/* True if `event` already played within DEBOUNCE_MS; otherwise records it. */
static bool debounced(const char *event)
{
    long long t = now_ms();
    int slot = -1;
    for (int i = 0; i < MAX_MAPPED; i++) {
        if (S.last[i].event[0] && strcmp(S.last[i].event, event) == 0) {
            slot = i;
            break;
        }
        if (slot < 0 && (!S.last[i].event[0] || t - S.last[i].ms >= DEBOUNCE_MS))
            slot = i;
    }
    if (slot < 0)
        return false;
    if (S.last[slot].event[0] && strcmp(S.last[slot].event, event) == 0 &&
        t - S.last[slot].ms < DEBOUNCE_MS)
        return true;
    snprintf(S.last[slot].event, sizeof(S.last[slot].event), "%s", event);
    S.last[slot].ms = t;
    return false;
}

/* ---- stream cap -----------------------------------------------------------
 *
 * Every KiDesktop program links this file and forks its own player, so
 * the cap cannot live in one process's memory: the players' pids are
 * kept in a small registry file in $XDG_RUNTIME_DIR, updated under an
 * flock. Entries whose process is gone are pruned on each play; a pid
 * is only ever signalled after checking /proc/<pid>/cmdline still
 * names the player, so a recycled pid is never killed by mistake. */

static void registry_path(char *out, size_t sz)
{
    const char *rt = getenv("XDG_RUNTIME_DIR");
    snprintf(out, sz, "%s/kidesktop-sound-streams", rt && *rt ? rt : "/tmp");
}

static bool pid_is_player(pid_t pid)
{
    char path[64], buf[256];
    snprintf(path, sizeof(path), "/proc/%d/cmdline", (int)pid);
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return false;
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0)
        return false;
    buf[n] = '\0';
    /* argv[0] normally; scan every token so a wrapper script named
     * paplay (interpreter first) still counts as ours. */
    for (char *tok = buf; tok < buf + n; tok += strlen(tok) + 1) {
        const char *base = strrchr(tok, '/');
        base = base ? base + 1 : tok;
        if (strcmp(base, "paplay") == 0 || strcmp(base, "pw-play") == 0)
            return true;
    }
    return false;
}

/* Registers `pid` as the newest stream, stopping the oldest ones so at
 * most MAX_STREAMS remain. Best effort: any registry failure just lets
 * the sound play uncapped, as before. */
static void registry_add(pid_t pid)
{
    char path[PATHBUF];
    registry_path(path, sizeof(path));
    int fd = open(path, O_RDWR | O_CREAT, 0600);
    if (fd < 0)
        return;
    if (flock(fd, LOCK_EX) != 0) {
        close(fd);
        return;
    }
    char buf[1024];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    if (n < 0)
        n = 0;
    buf[n] = '\0';

    pid_t alive[64];
    int nalive = 0;
    char *save = NULL;
    for (char *tok = strtok_r(buf, " \n", &save); tok && nalive < 64; tok = strtok_r(NULL, " \n", &save)) {
        pid_t p = (pid_t)atoi(tok);
        if (p > 0 && p != pid && pid_is_player(p))
            alive[nalive++] = p;
    }
    while (nalive >= MAX_STREAMS) {
        kill(alive[0], SIGTERM);
        memmove(alive, alive + 1, (size_t)(nalive - 1) * sizeof(pid_t));
        nalive--;
    }
    alive[nalive++] = pid;

    if (ftruncate(fd, 0) == 0 && lseek(fd, 0, SEEK_SET) == 0) {
        char out[1024];
        size_t o = 0;
        for (int i = 0; i < nalive; i++)
            o += (size_t)snprintf(out + o, sizeof(out) - o, "%d\n", (int)alive[i]);
        ssize_t w = write(fd, out, o);
        (void)w;
    }
    flock(fd, LOCK_UN);
    close(fd);
}

static void spawn_player(const char *file, int volume)
{
    char vol[32];
    if (strcmp(S.player, "pw-play") == 0)
        snprintf(vol, sizeof(vol), "--volume=%.2f", volume / 100.0);
    else
        snprintf(vol, sizeof(vol), "--volume=%d", volume * 65536 / 100);

    /* The intermediate child reports the player's pid over a pipe
     * before exiting, so the caller can register it for the stream cap
     * while the player itself stays double-forked and reparented --
     * still no zombie and no SIGCHLD for the caller to handle. */
    int pipefd[2];
    if (pipe(pipefd) != 0)
        pipefd[0] = pipefd[1] = -1;
    pid_t pid = fork();
    if (pid < 0) {
        if (pipefd[0] >= 0) {
            close(pipefd[0]);
            close(pipefd[1]);
        }
        return;
    }
    if (pid == 0) {
        if (pipefd[0] >= 0)
            close(pipefd[0]);
        pid_t player = fork();
        if (player != 0) {
            if (pipefd[1] >= 0) {
                ssize_t w = write(pipefd[1], &player, sizeof(player));
                (void)w;
                close(pipefd[1]);
            }
            _exit(0);
        }
        if (pipefd[1] >= 0)
            close(pipefd[1]);
        setsid();
        int nul = open("/dev/null", O_RDWR);
        if (nul >= 0) {
            dup2(nul, 0);
            dup2(nul, 1);
            dup2(nul, 2);
            if (nul > 2)
                close(nul);
        }
        execlp(S.player, S.player, vol, file, (char *)NULL);
        _exit(127);
    }
    if (pipefd[1] >= 0)
        close(pipefd[1]);
    pid_t player = -1;
    if (pipefd[0] >= 0) {
        ssize_t n = read(pipefd[0], &player, sizeof(player));
        if (n != (ssize_t)sizeof(player))
            player = -1;
        close(pipefd[0]);
    }
    waitpid(pid, NULL, 0);
    if (player > 0)
        registry_add(player);
}

void xis_sound_play(const char *event)
{
    if (!event || !*event)
        return;
    maybe_reload();
    if (!S.enabled || !S.theme[0] || !S.player || S.volume == 0)
        return;

    char file[PATHBUF];
    if (!resolve(event, file, sizeof(file)) || debounced(event))
        return;
    spawn_player(file, S.volume);
}

bool xis_sound_theme_file(const char *theme, const char *event, char *out, size_t sz)
{
    if (!theme || !*theme || !event || !*event)
        return false;
    struct xs_map map = {0};
    if (!strchr(theme, '/'))
        load_kidesktop_theme(theme, &map);
    bool ok = resolve_theme(&map, theme, event, out, sz);
    xs_map_clear(&map);
    return ok;
}

void xis_sound_play_file(const char *path, int volume_pct)
{
    maybe_reload();
    if (!S.player || !path || !*path)
        return;
    spawn_player(path, volume_pct < 0 ? 0 : volume_pct > 100 ? 100 : volume_pct);
}
