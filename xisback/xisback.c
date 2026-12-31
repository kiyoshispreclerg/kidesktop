/*
 * xisback - minimal desktop-layer wallpaper daemon.
 *
 * Creates one or more windows tagged _NET_WM_WINDOW_TYPE_DESKTOP so
 * compositing window managers (KWin included) have something to composite
 * for the desktop layer -- without such a window a compositor just clears
 * that area to black instead of reading the X root pixmap the way
 * feh/xwallpaper/nitrogen expect.
 *
 * Each wallpaper "layer" is keyed by (output, desktop):
 *   - output: "*" (spans the whole virtual screen) or an XRandR output
 *     name (e.g. "HDMI-1"), in which case the window is sized/positioned
 *     to exactly that output's CRTC geometry.
 *   - desktop: "*" (sticky, _NET_WM_DESKTOP = 0xFFFFFFFF, shown on every
 *     virtual desktop) or a 0-based virtual desktop index (_NET_WM_DESKTOP
 *     = N); the window manager takes care of showing/hiding it when the
 *     desktop is switched, this program does not track desktop switches
 *     itself.
 *
 * Layers never need to be stacking-ordered against each other as long as
 * the caller doesn't define overlapping (output, desktop) coverage for the
 * same moment in time -- it is the caller's responsibility (see
 * PROTOCOL.md) to keep that consistent, e.g. by using --clear-all before
 * switching between "single wallpaper" and "per-output" mode.
 *
 * A source can be a single image file (static) or a directory (slideshow,
 * cycled every --interval seconds, crossfaded per --fade; sorted alphabetically
 * by default or, with --shuffle, in random order that reshuffles every
 * time it wraps around) -- or left empty for a solid-color layer with no
 * image at all. Every layer also has a --color: it's what gets shown
 * whenever there's no image to show instead (no source, a source that
 * doesn't exist, or one that fails to decode), falling back to plain black
 * if --color itself is unset -- so a layer, once created, never ends up
 * showing nothing / garbage pixels.
 *
 * Only one instance runs per session (guarded by an flock'd lock file under
 * XDG_RUNTIME_DIR). Any further invocation - including simply running this
 * binary again with new arguments - talks to the already running instance
 * over a Unix socket instead of spawning a second process. See
 * PROTOCOL.md for the wire format, meant to be driven from other tools
 * (e.g. a Python GUI) without needing to link against this program.
 *
 * The daemon persists every successful SET/CLEAR/CLEARALL to
 * $XDG_CONFIG_HOME/xisback.conf (fallback ~/.config/xisback.conf) and
 * replays it on startup, so a plain `xisback` with no arguments (e.g. run
 * from a login autostart entry) comes back up showing whatever was last
 * configured instead of a blank desktop. If that config doesn't exist yet
 * or has no layers in it at all (first run), the daemon auto-provisions
 * one black, all-desktops layer per currently connected output instead --
 * see create_default_layers() -- so there's always *something* covering
 * every screen from the very first launch, no external tool required to
 * set an initial wallpaper.
 *
 * As a further safety net, every OVERLAP_CHECK_INTERVAL_SEC seconds the
 * daemon checks whether any two named-output layers' on-screen rectangles
 * are overlapping (which should never happen -- CRTCs don't overlap) and,
 * if so, re-resolves every layer's geometry fresh from RandR to try to
 * correct it; see check_layer_overlap()'s own doc comment for what this
 * can and can't fix.
 */

#include <Imlib2.h>
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/Xfixes.h>
#include <X11/extensions/Xrandr.h>
#include <X11/extensions/Xrender.h>

#include "../shared/xis_fmt.h"
#include "../shared/xis_outputs.h"
#include "../shared/xis_spawn.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <malloc.h>
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include "../shared/xis_safefile.h"
#include "../shared/xis_double_click.h"

#define XISBACK_VERSION "0.5.5"
#define MAX_LAYERS 32
#define LINE_MAX_LEN (PATH_MAX + 256)
#define FADE_MS_MIN 0
#define FADE_MS_MAX 5000
#define FADE_TICK_USEC 33000 /* ~30fps while a crossfade is in flight */
#define ACTION_CMD_LEN 512
#define COLOR_STR_LEN 16
#define OVERLAP_CHECK_INTERVAL_SEC 10

enum mode { MODE_FILL, MODE_STRETCH };

/* Click action commands travel as tab-separated protocol fields and
 * newline-terminated config lines, so a literal tab/CR/LF embedded in one
 * would corrupt the parsing of whatever comes after it. Flatten those to
 * spaces rather than rejecting the command outright -- multi-line shell
 * isn't supported here anyway (point the command at a script if you need
 * that). */
static void sanitize_action_cmd(char *s)
{
    for (char *p = s; *p; p++) {
        if (*p == '\t' || *p == '\n' || *p == '\r') {
            *p = ' ';
        }
    }
}

static int clamp_fade_ms(int ms)
{
    if (ms < FADE_MS_MIN) {
        return FADE_MS_MIN;
    }
    if (ms > FADE_MS_MAX) {
        return FADE_MS_MAX;
    }
    return ms;
}

typedef struct {
    int in_use;
    char output[64]; /* "*" or an XRandR output name */
    int desktop; /* -1 for "*" (sticky), else 0-based virtual desktop index */
    enum mode mode;
    int interval; /* seconds between slideshow switches; 0 = never auto-advance */
    int shuffle; /* 0 = alphabetical order, 1 = random order (reshuffled each wrap) */
    int fade_ms; /* crossfade duration on image switch, ms; 0 = instant swap */
    char source[PATH_MAX]; /* image file or directory; "" = no image, color only */
    char color[COLOR_STR_LEN]; /* "#RRGGBB" fallback color, used when source is empty
                                 * or fails to load; "" itself falls back to black */

    /* The real connector this layer is drawn on right now, decided by
     * place_layers() from `output` and the screens actually present; ""
     * = none (no window). Never saved: `output` is what the config keeps. */
    char place[XIS_OUTPUT_STR_LEN];
    /* Created by place_layers() for a screen nothing in the config went
     * to; not saved, not listed, replaced by any SET for that screen. */
    int auto_default;

    Window win;
    Pixmap cur_pixmap;
    int x, y, width, height;

    /* X-DENSITY (TESTS/X-DENSITY.md). On a scaled output the window has
     * the output's logical size, but the screen has more pixels than that:
     * pw x ph, the output's mode. While a density manager is present every
     * pixmap of the layer is made at pw x ph and the one on show is
     * published as _X_DENSITY_PIXMAP, for the compositor to show in the
     * window's place; the window itself just holds the fallback color.
     * dnum/dden = pw/width, 1/1 when pw x ph is the window's own size.
     * published: the pixmap announced right now, None at 1x.
     * render_on_map: a hidden dense layer whose image changed while the
     * compositor kept the old one (lazy mode): redrawn when shown.
     * unload_due: lazy mode's deferred unload of a hidden dense layer,
     * waiting to see whether the compositor keeps it (layer_kept()). */
    int dnum, dden;
    int pw, ph;
    Pixmap published;
    int render_on_map;
    double unload_due;

    /* Hidden-layer memory, see layer_try_borrow()/layer_unload():
     * borrowed -- cur_pixmap is the compositor's kept picture of this
     *   window (_KICOMP_STOWED_PIXMAP), not ours: never XFreePixmap it.
     * mapped -- l->win is on screen (Map/UnmapNotify).
     * content_stale -- the background changed while hidden, so any kept
     *   picture shows an older image and must not be borrowed.
     * unloaded -- lazy mode dropped the image; the window shows its
     *   fallback color until it is mapped again and re-rendered. */
    int borrowed;
    int mapped;
    int content_stale;
    int unloaded;

    /* in-flight crossfade transition (only meaningful while fading != 0):
     * fade_frame is win's background for the duration, redrawn every tick
     * as cur_pixmap with fade_pixmap blended over it (XRender) at
     * increasing alpha. Once the fade completes, fade_pixmap becomes
     * win's background and cur_pixmap, and fade_frame is freed. */
    int fading;
    Pixmap fade_frame;
    Pixmap fade_pixmap;
    struct timespec fade_start;

    char **images;
    int n_images;
    int img_idx;
    time_t next_switch; /* 0 = no pending auto-advance */
} Layer;

static Display *g_dpy;
static Window g_root;
static int g_screen;
static int g_depth;
static Visual *g_visual;
static Colormap g_cmap;
static GC g_gc;
static int g_rr_event_base;
static volatile sig_atomic_t g_quit = 0;
static Layer g_layers[MAX_LAYERS];
static char g_configpath[PATH_MAX];
/* XRender, for the crossfade: absent (or no format for the visual) just
 * means image switches are instant. */
static int g_render_ok;
static XRenderPictFormat *g_render_fmt;
static Atom g_atom_stowed_pixmap;
/* X-DENSITY: whether someone holds _X_DENSITY_MANAGER_S<screen>, the
 * protocol's "a compositor shows dense pixmaps" (section 5.2). */
static Atom g_atom_density_manager;
static Atom g_atom_density_scale;
static Atom g_atom_density_pixmap;
static int g_density_manager;
/* LAZY: hidden layers the compositor kept no picture of drop their image
 * too, and decode it again when shown (see layer_unload()). */
static int g_lazy;
/* load_config() in progress: placement waits until every layer is in. */
static int g_loading;

/* WM_S<screen>/_NET_WM_CM_S<screen> manager-selection tracking (ICCCM
 * 4.3 and the EWMH compositing-manager convention respectively): whichever
 * WM/compositor is active holds ownership of these for as long as it's
 * running, so an XFixes selection-owner-changed notification is a cheap,
 * event-driven way to learn "the WM/compositor just changed" without
 * polling or watching PropertyNotify on anything. Used only to redo the
 * output-rename/geometry/overlap checks below in case the new WM/
 * compositor manages outputs or reparenting differently than the old one did -- see the XFixesSelectionNotify
 * handling in main()'s event loop. */
static int g_xfixes_available;
static int g_xfixes_event_base;
static Atom g_atom_wm_sn;
static Atom g_atom_cm_sn;

/* Click actions are global (not per-layer): one shell command per mouse
 * button, plus one for double-click (any button) and one each for the
 * scroll wheel (Button4 = up, Button5 = down). Run via `sh -c` with
 * XISBACK_OUTPUT/XISBACK_DESKTOP set to the clicked layer's key,
 * XISBACK_IMAGE set to that layer's currently-shown image path, and
 * XISBACK_CLICK_X/XISBACK_CLICK_Y set to the root-relative click position,
 * so a single generic command (e.g. `xisback --next`) can react to
 * whichever layer was clicked without the daemon needing to know what
 * "next wallpaper" even means for click purposes, and a menu-popping
 * command (e.g. `xisserve --applications`) knows where to appear. */
/* Left-click defaults to opening kiconf's panel-configuration tab (the
 * one place a wallpaper-desktop click would plausibly want to lead to)
 * so a first run isn't left with a dead left-click, and right-click to
 * kifiles' desktop menu (the menu a desktop right-click is expected to
 * open; the click point/output reach it through the XISBACK_* env).
 * These initializers are only the no-config-yet defaults: load_config
 * persists them into the config's ACTIONS line on first run, and from
 * then on the saved line is the truth -- an empty field saved by the
 * user means no command and the default never comes back. The other
 * buttons have no sensible default action and stay empty. */
static char g_action_left[ACTION_CMD_LEN] = "kiconf --tab Paineis";
static char g_action_right[ACTION_CMD_LEN] = "kifiles --desktop-menu";
static char g_action_middle[ACTION_CMD_LEN];
static char g_action_double[ACTION_CMD_LEN];
static char g_action_scroll_up[ACTION_CMD_LEN];
static char g_action_scroll_down[ACTION_CMD_LEN];

/* Single in-flight click debounce: waiting to see if a second same-button
 * click arrives within the double-click time before deciding it was a single
 * click. Only used when a double-click action is actually configured --
 * otherwise single clicks fire immediately with zero added latency. Scroll
 * (Button4/5) never goes through this: there's no "double-scroll" concept,
 * so those always fire immediately regardless of g_action_double. */
static int g_click_pending_button; /* 0 = none */
static struct timespec g_click_pending_time;
static char g_click_pending_output[64];
static int g_click_pending_desktop;
static char g_click_pending_image[PATH_MAX];
static int g_click_pending_x;
static int g_click_pending_y;

/* ------------------------------------------------------------------ */
/* command line / wire protocol                                       */
/* ------------------------------------------------------------------ */

typedef enum { CMD_NONE, CMD_SET, CMD_CLEAR, CMD_CLEARALL, CMD_LIST, CMD_PING, CMD_QUIT,
               CMD_NEXT, CMD_SETACTIONS, CMD_GETACTIONS, CMD_SETLAZY, CMD_GETLAZY } CmdType;

typedef struct {
    CmdType type;
    char output[64];
    char desktop_str[16];
    int desktop;
    char mode_str[16];
    enum mode mode;
    int interval;
    int shuffle;
    int fade_ms;
    char source[PATH_MAX];
    char color[COLOR_STR_LEN];

    /* CMD_SETACTIONS: only the *_set flags that are true get applied on top
     * of whatever the daemon currently has (run_as_client fetches the
     * current bindings first) -- so `--on-left-click foo` alone doesn't
     * wipe out the other three (now five: scroll up/down included). */
    char action_left[ACTION_CMD_LEN];
    char action_right[ACTION_CMD_LEN];
    char action_middle[ACTION_CMD_LEN];
    char action_double[ACTION_CMD_LEN];
    char action_scroll_up[ACTION_CMD_LEN];
    char action_scroll_down[ACTION_CMD_LEN];
    int action_left_set, action_right_set, action_middle_set, action_double_set;
    int action_scroll_up_set, action_scroll_down_set;

    int lazy; /* CMD_SETLAZY */
} Command;

static void usage(const char *prog)
{
    fprintf(stderr,
            "usage: %s [options] [image-or-folder]\n"
            "\n"
            "  --output NAME|*     target xrandr output (default *: all)\n"
            "  --desktop N|*       target virtual desktop, 0-based (default *: all)\n"
            "  --mode fill|stretch scaling mode (default fill)\n"
            "  --interval SECONDS  slideshow interval, folders only (default 300)\n"
            "  --shuffle           slideshow in random order (default: alphabetical)\n"
            "  --fade SECONDS      crossfade duration on image switch, 0-5 (default 1)\n"
            "  --color '#RRGGBB'   fallback color for this layer: shown if no image is\n"
            "                      given, or if the given image fails to load (default:\n"
            "                      black); can be used with no image at all for a solid\n"
            "                      color layer\n"
            "  --clear             remove the given (output,desktop) layer\n"
            "  --clear-all         remove all layers\n"
            "  --list              list active layers\n"
            "  --next              advance the given layer's slideshow now (no-op if\n"
            "                      it isn't a slideshow); honors --output/--desktop\n"
            "  --on-left-click CMD, --on-right-click CMD, --on-middle-click CMD,\n"
            "  --on-double-click CMD, --on-scroll-up CMD, --on-scroll-down CMD\n"
            "                      shell command to run when a layer's window is\n"
            "                      clicked or scrolled (global, not per-layer); empty\n"
            "                      string clears it. Runs with XISBACK_OUTPUT/\n"
            "                      XISBACK_DESKTOP set to the clicked layer's key,\n"
            "                      XISBACK_IMAGE set to that layer's current image\n"
            "                      path, and XISBACK_CLICK_X/XISBACK_CLICK_Y set to\n"
            "                      the click's root-relative pointer position, so e.g.\n"
            "                      `--on-left-click 'xisback --next'` advances\n"
            "                      whichever layer was clicked, or a menu command can\n"
            "                      pop up right where the pointer was\n"
            "  --get-actions       print the currently configured click/scroll commands\n"
            "  --lazy on|off       on: layers hidden with their desktop keep no image in\n"
            "                      memory and decode it again when shown (less RAM/VRAM,\n"
            "                      more CPU and a brief fallback color on switch); off\n"
            "                      (default) keeps every layer ready\n"
            "  --get-lazy          print the current --lazy setting (1 or 0)\n"
            "  --quit              stop the daemon\n"
            "  --version           print version and exit\n"
            "\n"
            "If an xisback instance is already running in this session, the command\n"
            "is sent to it over a socket instead of spawning a second process. See\n"
            "PROTOCOL.md for the wire format.\n",
            prog);
}

static int parse_argv(int argc, char **argv, Command *cmd)
{
    memset(cmd, 0, sizeof(*cmd));
    cmd->type = CMD_NONE;
    snprintf(cmd->output, sizeof(cmd->output), "*");
    snprintf(cmd->desktop_str, sizeof(cmd->desktop_str), "*");
    cmd->desktop = -1;
    snprintf(cmd->mode_str, sizeof(cmd->mode_str), "fill");
    cmd->mode = MODE_FILL;
    cmd->interval = 300;
    cmd->fade_ms = 1000;

    /* Lets a click-bound command like `xisback --next` (with no explicit
     * --output/--desktop) target whichever layer was actually clicked: the
     * daemon sets these env vars on the child before exec. An explicit
     * --output/--desktop flag below still overrides. */
    const char *env_output = getenv("XISBACK_OUTPUT");
    if (env_output && *env_output) {
        snprintf(cmd->output, sizeof(cmd->output), "%s", env_output);
    }
    const char *env_desktop = getenv("XISBACK_DESKTOP");
    if (env_desktop && *env_desktop) {
        snprintf(cmd->desktop_str, sizeof(cmd->desktop_str), "%s", env_desktop);
        cmd->desktop = (strcmp(env_desktop, "*") == 0) ? -1 : atoi(env_desktop);
    }

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--output") && i + 1 < argc) {
            snprintf(cmd->output, sizeof(cmd->output), "%s", argv[++i]);
        } else if (!strcmp(argv[i], "--desktop") && i + 1 < argc) {
            i++;
            snprintf(cmd->desktop_str, sizeof(cmd->desktop_str), "%s", argv[i]);
            cmd->desktop = (strcmp(argv[i], "*") == 0) ? -1 : atoi(argv[i]);
        } else if (!strcmp(argv[i], "--mode") && i + 1 < argc) {
            i++;
            snprintf(cmd->mode_str, sizeof(cmd->mode_str), "%s", argv[i]);
            cmd->mode = (strcmp(argv[i], "stretch") == 0) ? MODE_STRETCH : MODE_FILL;
        } else if (!strcmp(argv[i], "--interval") && i + 1 < argc) {
            cmd->interval = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--shuffle")) {
            cmd->shuffle = 1;
        } else if (!strcmp(argv[i], "--fade") && i + 1 < argc) {
            cmd->fade_ms = clamp_fade_ms((int)(atof(argv[++i]) * 1000.0 + 0.5));
        } else if (!strcmp(argv[i], "--color") && i + 1 < argc) {
            snprintf(cmd->color, sizeof(cmd->color), "%s", argv[++i]);
            if (cmd->type == CMD_NONE) {
                cmd->type = CMD_SET;
            }
        } else if (!strcmp(argv[i], "--version")) {
            printf("xisback %s\n", XISBACK_VERSION);
            exit(0);
        } else if (!strcmp(argv[i], "--clear")) {
            cmd->type = CMD_CLEAR;
        } else if (!strcmp(argv[i], "--clear-all")) {
            cmd->type = CMD_CLEARALL;
        } else if (!strcmp(argv[i], "--list")) {
            cmd->type = CMD_LIST;
        } else if (!strcmp(argv[i], "--next")) {
            cmd->type = CMD_NEXT;
        } else if (!strcmp(argv[i], "--on-left-click") && i + 1 < argc) {
            snprintf(cmd->action_left, sizeof(cmd->action_left), "%s", argv[++i]);
            sanitize_action_cmd(cmd->action_left);
            cmd->action_left_set = 1;
            cmd->type = CMD_SETACTIONS;
        } else if (!strcmp(argv[i], "--on-right-click") && i + 1 < argc) {
            snprintf(cmd->action_right, sizeof(cmd->action_right), "%s", argv[++i]);
            sanitize_action_cmd(cmd->action_right);
            cmd->action_right_set = 1;
            cmd->type = CMD_SETACTIONS;
        } else if (!strcmp(argv[i], "--on-middle-click") && i + 1 < argc) {
            snprintf(cmd->action_middle, sizeof(cmd->action_middle), "%s", argv[++i]);
            sanitize_action_cmd(cmd->action_middle);
            cmd->action_middle_set = 1;
            cmd->type = CMD_SETACTIONS;
        } else if (!strcmp(argv[i], "--on-double-click") && i + 1 < argc) {
            snprintf(cmd->action_double, sizeof(cmd->action_double), "%s", argv[++i]);
            sanitize_action_cmd(cmd->action_double);
            cmd->action_double_set = 1;
            cmd->type = CMD_SETACTIONS;
        } else if (!strcmp(argv[i], "--on-scroll-up") && i + 1 < argc) {
            snprintf(cmd->action_scroll_up, sizeof(cmd->action_scroll_up), "%s", argv[++i]);
            sanitize_action_cmd(cmd->action_scroll_up);
            cmd->action_scroll_up_set = 1;
            cmd->type = CMD_SETACTIONS;
        } else if (!strcmp(argv[i], "--on-scroll-down") && i + 1 < argc) {
            snprintf(cmd->action_scroll_down, sizeof(cmd->action_scroll_down), "%s", argv[++i]);
            sanitize_action_cmd(cmd->action_scroll_down);
            cmd->action_scroll_down_set = 1;
            cmd->type = CMD_SETACTIONS;
        } else if (!strcmp(argv[i], "--get-actions")) {
            cmd->type = CMD_GETACTIONS;
        } else if (!strcmp(argv[i], "--lazy") && i + 1 < argc) {
            const char *v = argv[++i];
            cmd->lazy = !strcmp(v, "on") || !strcmp(v, "1") || !strcmp(v, "yes");
            cmd->type = CMD_SETLAZY;
        } else if (!strcmp(argv[i], "--get-lazy")) {
            cmd->type = CMD_GETLAZY;
        } else if (!strcmp(argv[i], "--quit")) {
            cmd->type = CMD_QUIT;
        } else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            return -1;
        } else if (argv[i][0] != '-') {
            snprintf(cmd->source, sizeof(cmd->source), "%s", argv[i]);
            if (cmd->type == CMD_NONE) {
                cmd->type = CMD_SET;
            }
        } else {
            fprintf(stderr, "xisback: unknown option '%s'\n", argv[i]);
            return -1;
        }
    }
    return 0;
}

static void build_line(const Command *c, char *buf, size_t bufsz)
{
    switch (c->type) {
    case CMD_SET:
        snprintf(buf, bufsz, "SET\t%s\t%s\t%s\t%d\t%d\t%d\t%s\t%s\n", c->output, c->desktop_str, c->mode_str, c->interval, c->shuffle, c->fade_ms, c->source, c->color);
        break;
    case CMD_CLEAR:
        snprintf(buf, bufsz, "CLEAR\t%s\t%s\n", c->output, c->desktop_str);
        break;
    case CMD_CLEARALL:
        snprintf(buf, bufsz, "CLEARALL\n");
        break;
    case CMD_LIST:
        snprintf(buf, bufsz, "LIST\n");
        break;
    case CMD_NEXT:
        snprintf(buf, bufsz, "NEXT\t%s\t%s\n", c->output, c->desktop_str);
        break;
    case CMD_SETACTIONS:
        snprintf(buf, bufsz, "SETACTIONS\t%s\t%s\t%s\t%s\t%s\t%s\n", c->action_left, c->action_right, c->action_middle, c->action_double, c->action_scroll_up, c->action_scroll_down);
        break;
    case CMD_GETACTIONS:
        snprintf(buf, bufsz, "ACTIONS\n");
        break;
    case CMD_SETLAZY:
        snprintf(buf, bufsz, "SETLAZY\t%d\n", c->lazy);
        break;
    case CMD_GETLAZY:
        snprintf(buf, bufsz, "LAZY\n");
        break;
    case CMD_PING:
        snprintf(buf, bufsz, "PING\n");
        break;
    case CMD_QUIT:
        snprintf(buf, bufsz, "QUIT\n");
        break;
    default:
        buf[0] = 0;
    }
}

/* ------------------------------------------------------------------ */
/* layer bookkeeping                                                   */
/* ------------------------------------------------------------------ */

static int parse_desktop(const char *s)
{
    return (strcmp(s, "*") == 0) ? -1 : atoi(s);
}

static int find_layer(const char *output, int desktop)
{
    for (int i = 0; i < MAX_LAYERS; i++) {
        if (g_layers[i].in_use && strcmp(g_layers[i].output, output) == 0 && g_layers[i].desktop == desktop) {
            return i;
        }
    }
    return -1;
}

/* Drops the layer's reference to its current image: frees it if it is
 * ours, only forgets it if it is the compositor's (borrowed). Either way
 * the window's background keeps the pixels alive until it is replaced. */
static double mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

/* A pixmap that may have been published (_X_DENSITY_PIXMAP) is freed a
 * moment later, not at once: the compositor reads the XID from the
 * property and binds it on its next frame, and freeing it in the same
 * breath as publishing its replacement lets a frame land in between and
 * bind a drawable that no longer exists (kiwm's density.c says more).
 * Every layer pixmap goes this way -- a 1x one just lives a second longer
 * than it would have. */
#define RETIRE_MS 1000.0
#define RETIRE_MAX 64
static struct {
    Pixmap pixmap;
    double due;
} g_retired[RETIRE_MAX];
static int g_n_retired;

static void retire_pixmap(Pixmap p)
{
    if (p == None) {
        return;
    }
    if (g_n_retired == RETIRE_MAX) {
        XFreePixmap(g_dpy, g_retired[0].pixmap);
        memmove(&g_retired[0], &g_retired[1], sizeof(g_retired[0]) * (RETIRE_MAX - 1));
        g_n_retired--;
    }
    g_retired[g_n_retired].pixmap = p;
    g_retired[g_n_retired].due = mono_ms() + RETIRE_MS;
    g_n_retired++;
}

static void run_retired(void)
{
    double now = mono_ms();
    int kept = 0;
    for (int i = 0; i < g_n_retired; i++) {
        if (g_retired[i].due <= now) {
            XFreePixmap(g_dpy, g_retired[i].pixmap);
        } else {
            g_retired[kept++] = g_retired[i];
        }
    }
    if (kept != g_n_retired) {
        g_n_retired = kept;
        XFlush(g_dpy);
    }
}

static long retired_timeout_ms(void)
{
    if (g_n_retired == 0) {
        return -1;
    }
    double in = g_retired[0].due - mono_ms(); /* appended in due order */
    return in <= 0 ? 0 : (long)in + 1;
}

static int layer_dense(const Layer *l)
{
    return l->dnum != l->dden;
}

/* Withdraws the announced pixmap -- before it is freed, never after. */
static void layer_unpublish(Layer *l)
{
    if (l->published == None) {
        return;
    }
    l->published = None;
    if (l->win != None) {
        XDeleteProperty(g_dpy, l->win, g_atom_density_pixmap);
        XDeleteProperty(g_dpy, l->win, g_atom_density_scale);
    }
}

static unsigned long layer_fallback_pixel(const Layer *l);

/* Puts `pm` on show: as the window's background at 1x, as the published
 * dense pixmap otherwise (announced only when it is a different one --
 * redraws into it reach the compositor as Damage). Contents first,
 * announcement after: `pm` must already be drawn. */
static void layer_show(Layer *l, Pixmap pm)
{
    if (!layer_dense(l)) {
        XSetWindowBackgroundPixmap(g_dpy, l->win, pm);
        XClearWindow(g_dpy, l->win);
        layer_unpublish(l);
        return;
    }
    if (pm == l->published) {
        return;
    }
    int first = l->published == None;
    long scale[2] = {l->dnum, l->dden};
    XChangeProperty(g_dpy, l->win, g_atom_density_scale, XA_CARDINAL, 32, PropModeReplace, (unsigned char *)scale, 2);
    long value = (long)pm;
    XChangeProperty(g_dpy, l->win, g_atom_density_pixmap, XA_CARDINAL, 32, PropModeReplace, (unsigned char *)&value, 1);
    l->published = pm;
    if (first) {
        /* Never seen while the compositor shows the dense pixmap: the
         * window keeps no image of its own. */
        XSetWindowBackground(g_dpy, l->win, layer_fallback_pixel(l));
        XClearWindow(g_dpy, l->win);
    }
}

static void layer_release_pixmap(Layer *l)
{
    if (l->cur_pixmap != None && !l->borrowed) {
        retire_pixmap(l->cur_pixmap);
    }
    l->cur_pixmap = None;
    l->borrowed = 0;
}

/* Lazy mode: a hidden layer keeps no image of its own -- the window falls
 * back to its plain color, and layer_render() runs again on MapNotify. */
static unsigned long layer_fallback_pixel(const Layer *l);
static void layer_unload(Layer *l)
{
    if (l->win == None || l->unloaded || l->borrowed) {
        return;
    }
    layer_unpublish(l);
    XSetWindowBackground(g_dpy, l->win, layer_fallback_pixel(l));
    layer_release_pixmap(l);
    l->unloaded = 1;
    l->render_on_map = 0;
    l->unload_due = 0;
}

static int g_x_error_trapped;
static int trap_x_error(Display *dpy, XErrorEvent *ev)
{
    (void)dpy;
    (void)ev;
    g_x_error_trapped = 1;
    return 0;
}

/* A hidden layer and the compositor's kept picture of it (kicomp's
 * _KICOMP_STOWED_PIXMAP, published on l->win) hold the same pixels
 * twice. Making that picture the window's background lets ours go: the
 * server keeps a pixmap alive for as long as a background refers to it,
 * even after the compositor frees its own name for it, so the window
 * still repaints instantly when shown again -- no decode, no flash. Only
 * a picture of the *current* image is taken (not content_stale), and
 * only one that matches the window exactly; anything else keeps ours. */
static Pixmap layer_stowed(const Layer *l)
{
    Atom type;
    int format;
    unsigned long n, after;
    unsigned char *data = NULL;
    Pixmap stowed = None;
    if (l->win != None && g_atom_stowed_pixmap != None &&
        XGetWindowProperty(g_dpy, l->win, g_atom_stowed_pixmap, 0, 1, False, XA_PIXMAP, &type, &format, &n,
                           &after, &data) == Success &&
        data && type == XA_PIXMAP && format == 32 && n == 1) {
        stowed = (Pixmap)((unsigned long *)(void *)data)[0];
    }
    if (data) {
        XFree(data);
    }
    return stowed;
}

/* A hidden dense layer has nothing to borrow -- the compositor's kept
 * picture of a window is its 1x contents, the fallback color here. What
 * kicomp does instead is offer the layer's own published pixmap as that
 * picture: it is drawing from it (the expo grid, the cube), so the layer
 * keeps it rather than unloading it, and it is still the only copy. */
static int layer_kept(const Layer *l)
{
    /* A property left behind by a compositor that is gone says nothing. */
    return g_density_manager && l->published != None && layer_stowed(l) == l->published;
}

/* Lazy mode, a dense layer just hidden: whether the compositor keeps it
 * is only known once it has published (or not) its kept picture, a frame
 * or so after the unmap -- unloading at once would withdraw the very
 * pixmap it was about to keep. So the unload waits a little, and goes
 * ahead only if nobody claimed it (run_lazy_unloads()). */
#define DENSE_UNLOAD_GRACE_MS 1500.0
static void layer_schedule_unload(Layer *l)
{
    if (l->unloaded || l->mapped || layer_kept(l)) {
        l->unload_due = 0;
        return;
    }
    l->unload_due = mono_ms() + DENSE_UNLOAD_GRACE_MS;
}

static void layer_try_borrow(Layer *l)
{
    if (l->win == None || l->mapped) {
        return;
    }
    if (layer_dense(l)) {
        if (layer_kept(l)) {
            l->unload_due = 0;
        }
        return;
    }
    if (l->fading || l->content_stale || g_atom_stowed_pixmap == None) {
        return;
    }
    Pixmap stowed = layer_stowed(l);
    if (stowed == None || (l->borrowed && stowed == l->cur_pixmap)) {
        return;
    }

    /* The compositor may free it at any moment (the window came back, it
     * restarted): every error here just means "keep ours". */
    XSync(g_dpy, False);
    g_x_error_trapped = 0;
    int (*old_handler)(Display *, XErrorEvent *) = XSetErrorHandler(trap_x_error);
    Window root;
    int gx, gy;
    unsigned int gw = 0, gh = 0, bw, depth = 0;
    int ok = XGetGeometry(g_dpy, stowed, &root, &gx, &gy, &gw, &gh, &bw, &depth) && !g_x_error_trapped &&
             (int)gw == l->pw && (int)gh == l->ph && (int)depth == g_depth;
    if (ok) {
        XSetWindowBackgroundPixmap(g_dpy, l->win, stowed);
        XSync(g_dpy, False);
        ok = !g_x_error_trapped;
    }
    XSetErrorHandler(old_handler);
    if (!ok) {
        return;
    }
    layer_release_pixmap(l);
    l->cur_pixmap = stowed;
    l->borrowed = 1;
    l->unloaded = 0;
}

static int find_layer_by_window(Window w)
{
    for (int i = 0; i < MAX_LAYERS; i++) {
        if (g_layers[i].in_use && g_layers[i].win == w) {
            return i;
        }
    }
    return -1;
}

static int alloc_layer(void)
{
    for (int i = 0; i < MAX_LAYERS; i++) {
        if (!g_layers[i].in_use) {
            return i;
        }
    }
    return -1;
}

static void destroy_layer(Layer *l)
{
    if (l->fading) {
        retire_pixmap(l->fade_frame);
        retire_pixmap(l->fade_pixmap);
    }
    if (l->win != None) {
        layer_unpublish(l);
        XDestroyWindow(g_dpy, l->win);
    }
    layer_release_pixmap(l);
    for (int i = 0; i < l->n_images; i++) {
        free(l->images[i]);
    }
    free(l->images);
    memset(l, 0, sizeof(*l));
}

/* ------------------------------------------------------------------ */
/* click actions                                                       */
/* ------------------------------------------------------------------ */

/* Runs `cmd` via `sh -c`, detached, without waiting for it: SIGCHLD is set
 * to SIG_IGN in run_as_daemon() so the child is auto-reaped and never
 * becomes a zombie. output/desktop identify the layer whose window was
 * clicked and are exposed to the command as XISBACK_OUTPUT/
 * XISBACK_DESKTOP, so e.g. `xisback --next` run as the command reacts to
 * whichever layer triggered it instead of needing a hardcoded target.
 * image is that layer's currently-shown image path, exposed as
 * XISBACK_IMAGE (empty string if the layer somehow has none). x/y are the
 * click's root-relative pointer position (ev.xbutton.x_root/y_root),
 * exposed as XISBACK_CLICK_X/XISBACK_CLICK_Y so a command like `xisserve
 * --applications` can pop its menu right where the user clicked instead
 * of guessing a position. */
static void run_action(const char *cmd, const char *output, int desktop, const char *image, int x, int y)
{
    if (!cmd || !cmd[0]) {
        return;
    }
    char env_output[512];
    char env_desktop[32];
    char env_image[PATH_MAX + 32];
    char env_x[32];
    char env_y[32];
    snprintf(env_output, sizeof(env_output), "XISBACK_OUTPUT=%s", output ? output : "*");
    if (desktop < 0) {
        snprintf(env_desktop, sizeof(env_desktop), "XISBACK_DESKTOP=*");
    } else {
        snprintf(env_desktop, sizeof(env_desktop), "XISBACK_DESKTOP=%d", desktop);
    }
    snprintf(env_image, sizeof(env_image), "XISBACK_IMAGE=%s", image ? image : "");
    snprintf(env_x, sizeof(env_x), "XISBACK_CLICK_X=%d", x);
    snprintf(env_y, sizeof(env_y), "XISBACK_CLICK_Y=%d", y);
    const char *env[] = {env_output, env_desktop, env_image, env_x, env_y, NULL};

    /* Everything a click action needs to be independent of xisback --
     * the double fork, the `exec` that leaves no shell parked in the
     * tree, and the transient systemd scope that stops the launched app
     * from being a member of xisback's own cgroup (and from being killed
     * with it) -- lives in shared/xis_spawn.c, shared with xispanel/
     * xisserve/xiskeys. */
    xis_spawn_detached_env(cmd, env);
}

/* ------------------------------------------------------------------ */
/* X11 / RandR / rendering                                             */
/* ------------------------------------------------------------------ */

/* *pw x *ph: the output's mode, i.e. its real pixels -- more than the
 * footprint *ow x *oh on a scaled output (the scale is the CRTC's
 * transform), the same otherwise. */
static int resolve_output_geometry(const char *name, int *ox, int *oy, int *ow, int *oh, int *pw, int *ph)
{
    XRRScreenResources *res = XRRGetScreenResourcesCurrent(g_dpy, g_root);
    if (!res) {
        return 0;
    }
    int found = 0;
    for (int i = 0; i < res->noutput && !found; i++) {
        XRROutputInfo *oi = XRRGetOutputInfo(g_dpy, res, res->outputs[i]);
        if (oi && oi->connection == RR_Connected && oi->crtc && strcmp(oi->name, name) == 0) {
            XRRCrtcInfo *ci = XRRGetCrtcInfo(g_dpy, res, oi->crtc);
            if (ci) {
                *ox = ci->x;
                *oy = ci->y;
                *ow = (int)ci->width;
                *oh = (int)ci->height;
                *pw = *ow;
                *ph = *oh;
                for (int m = 0; m < res->nmode; m++) {
                    if (res->modes[m].id == ci->mode) {
                        int rotated = (ci->rotation & (RR_Rotate_90 | RR_Rotate_270)) != 0;
                        *pw = (int)(rotated ? res->modes[m].height : res->modes[m].width);
                        *ph = (int)(rotated ? res->modes[m].width : res->modes[m].height);
                        break;
                    }
                }
                found = 1;
                XRRFreeCrtcInfo(ci);
            }
        }
        if (oi) {
            XRRFreeOutputInfo(oi);
        }
    }
    XRRFreeScreenResources(res);
    return found;
}

/* A "*" layer spans the whole virtual screen; any other is drawn on its
 * l->place. Returns 0 when it has no screen to be drawn on. */
/* *pw x *ph as resolve_output_geometry(); a "*" layer spans outputs that
 * may each have a scale of their own, so it is always drawn at 1x. */
static int layer_geometry(Layer *l, int *x, int *y, int *w, int *h, int *pw, int *ph)
{
    if (strcmp(l->output, "*") == 0) {
        *x = 0;
        *y = 0;
        *w = DisplayWidth(g_dpy, g_screen);
        *h = DisplayHeight(g_dpy, g_screen);
        *pw = *w;
        *ph = *h;
        return 1;
    }
    return l->place[0] && resolve_output_geometry(l->place, x, y, w, h, pw, ph);
}

static int gcd_int(int a, int b)
{
    while (b) {
        int t = a % b;
        a = b;
        b = t;
    }
    return a;
}

static Window create_layer_window(Layer *l, int x, int y, int w, int h)
{
    Window win = XCreateSimpleWindow(g_dpy, g_root, x, y, (unsigned)w, (unsigned)h, 0, 0, BlackPixel(g_dpy, g_screen));

    char title[128];
    snprintf(title, sizeof(title), "xisback:%s:%d", l->output, l->desktop);
    XStoreName(g_dpy, win, title);

    XClassHint ch;
    ch.res_name = (char *)"xisback";
    ch.res_class = (char *)"xisback";
    XSetClassHint(g_dpy, win, &ch);

    Atom wmWindowType = XInternAtom(g_dpy, "_NET_WM_WINDOW_TYPE", False);
    Atom wmWindowTypeDesktop = XInternAtom(g_dpy, "_NET_WM_WINDOW_TYPE_DESKTOP", False);
    XChangeProperty(g_dpy, win, wmWindowType, XA_ATOM, 32, PropModeReplace, (unsigned char *)&wmWindowTypeDesktop, 1);

    Atom wmDesktop = XInternAtom(g_dpy, "_NET_WM_DESKTOP", False);
    long desktopVal = (l->desktop < 0) ? 0xFFFFFFFFL : (long)l->desktop;
    XChangeProperty(g_dpy, win, wmDesktop, XA_CARDINAL, 32, PropModeReplace, (unsigned char *)&desktopVal, 1);

    /* This window is exactly output-sized, so some compositors' "unredirect
     * fullscreen windows" optimization (a real thing in compiz, among
     * others -- skip compositing a window that fills the screen and paint
     * it straight to the framebuffer instead, for performance) can kick in
     * and take it out of compositing entirely, and a wallpaper gains
     * nothing from that but a handover on every window that opens over it.
     * _NET_WM_BYPASS_COMPOSITOR (originally a
     * KDE convention, also honored by mutter/xfwm/compiz) with value 2
     * ("prefer NOT to bypass") tells a compositor that does this opt-out
     * heuristic to leave this window composited anyway; compositors that
     * don't know the atom just ignore it, so this is a no-op everywhere
     * else. */
    Atom wmBypassCompositor = XInternAtom(g_dpy, "_NET_WM_BYPASS_COMPOSITOR", False);
    long bypassVal = 2;
    XChangeProperty(g_dpy, win, wmBypassCompositor, XA_CARDINAL, 32, PropModeReplace, (unsigned char *)&bypassVal, 1);

    /* ICCCM InputHint: True means the WM may hand this window the keyboard
     * focus, False means it never should. We don't rely on the WM's own
     * click-to-focus policy either way (that would focus the wallpaper on
     * any button, and we only want Button1 to) -- the ButtonPress handler
     * calls XSetInputFocus() itself; the hint just keeps a compliant WM
     * from refusing/reverting that focus on the layer window. */
    XWMHints hints;
    hints.flags = InputHint;
    hints.input = True;
    XSetWMHints(g_dpy, win, &hints);

    /* Clicks, plus being shown/hidden and the compositor publishing its
     * kept picture (layer_try_borrow()). */
    XSelectInput(g_dpy, win, ButtonPressMask | StructureNotifyMask | PropertyChangeMask);

    return win;
}

static void layer_finish_fade(Layer *l);

/* A layer with no screen keeps its settings but no window or image. */
static void layer_drop_window(Layer *l)
{
    layer_finish_fade(l);
    if (l->win != None) {
        XDestroyWindow(g_dpy, l->win); /* its properties go with it */
        l->win = None;
    }
    l->published = None;
    layer_release_pixmap(l);
    l->render_on_map = 0;
    l->unload_due = 0;
    l->mapped = 0;
    l->content_stale = 0;
    l->unloaded = 0;
}

static void layer_ensure_window(Layer *l)
{
    int x, y, w, h, pw, ph;
    if (!layer_geometry(l, &x, &y, &w, &h, &pw, &ph)) {
        layer_drop_window(l);
        return;
    }
    /* Dense only where it is shown dense: no manager, no point. */
    if (g_density_manager && w > 0 && h > 0 && pw > w && ph > h) {
        int g = gcd_int(pw, w);
        l->dnum = pw / g;
        l->dden = w / g;
    } else {
        pw = w;
        ph = h;
        l->dnum = l->dden = 1;
    }
    l->pw = pw;
    l->ph = ph;

    if (l->win == None) {
        l->win = create_layer_window(l, x, y, w, h);
        XMapWindow(g_dpy, l->win);
        XLowerWindow(g_dpy, l->win);
        l->x = x;
        l->y = y;
        l->width = w;
        l->height = h;
    } else if (x != l->x || y != l->y || w != l->width || h != l->height) {
        XMoveResizeWindow(g_dpy, l->win, x, y, (unsigned)w, (unsigned)h);
        l->x = x;
        l->y = y;
        l->width = w;
        l->height = h;
    }
}

static int is_probably_image(const char *name)
{
    const char *dot = strrchr(name, '.');
    if (!dot) {
        return 0;
    }
    static const char *exts[] = {".png", ".jpg", ".jpeg", ".bmp", ".gif", ".webp", ".tif", ".tiff", ".pnm", ".tga", NULL};
    for (int i = 0; exts[i]; i++) {
        if (strcasecmp(dot, exts[i]) == 0) {
            return 1;
        }
    }
    return 0;
}

static int cmp_str(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static void shuffle_images(char **arr, int n)
{
    for (int i = n - 1; i > 0; i--) {
        int j = rand() % (i + 1);
        char *tmp = arr[i];
        arr[i] = arr[j];
        arr[j] = tmp;
    }
}

static void layer_load_sources(Layer *l)
{
    for (int i = 0; i < l->n_images; i++) {
        free(l->images[i]);
    }
    free(l->images);
    l->images = NULL;
    l->n_images = 0;
    l->img_idx = 0;

    struct stat st;
    if (stat(l->source, &st) != 0) {
        fprintf(stderr, "xisback: could not find '%s'\n", l->source);
        return;
    }

    if (S_ISDIR(st.st_mode)) {
        DIR *d = opendir(l->source);
        if (!d) {
            return;
        }
        struct dirent *de;
        char **list = NULL;
        int n = 0, cap = 0;
        while ((de = readdir(d))) {
            if (de->d_name[0] == '.' || !is_probably_image(de->d_name)) {
                continue;
            }
            if (n == cap) {
                cap = cap ? cap * 2 : 16;
                char **grown = realloc(list, sizeof(char *) * (size_t)cap);
                if (!grown) {
                    break; /* out of memory: keep what was listed */
                }
                list = grown;
            }
            char full[PATH_MAX];
            if (xis_fmt_fits(full, sizeof(full), "%s/%s", l->source, de->d_name)) {
                list[n++] = strdup(full);
            }
        }
        closedir(d);
        if (n > 0) {
            if (l->shuffle) {
                shuffle_images(list, n);
            } else {
                qsort(list, (size_t)n, sizeof(char *), cmp_str);
            }
        }
        l->images = list;
        l->n_images = n;
    } else {
        l->images = malloc(sizeof(char *));
        l->images[0] = strdup(l->source);
        l->n_images = 1;
    }
}

/* Parses a "#RRGGBB" (the leading '#' is optional) layer color into an
 * allocated X pixel value. Returns 0 (leaving *pixel untouched) for an
 * empty/malformed string or an XAllocColor failure -- callers treat that
 * exactly like an unset color, falling back to plain black. */
static int parse_layer_color(const char *s, unsigned long *pixel)
{
    if (!s || !s[0]) {
        return 0;
    }
    if (s[0] == '#') {
        s++;
    }
    unsigned int r, g, b;
    if (strlen(s) != 6 || sscanf(s, "%02x%02x%02x", &r, &g, &b) != 3) {
        return 0;
    }
    XColor xc;
    xc.red = (unsigned short)(r * 257);
    xc.green = (unsigned short)(g * 257);
    xc.blue = (unsigned short)(b * 257);
    xc.flags = DoRed | DoGreen | DoBlue;
    if (!XAllocColor(g_dpy, g_cmap, &xc)) {
        return 0;
    }
    *pixel = xc.pixel;
    return 1;
}

/* The pixel a layer falls back to whenever it has no image to show (no
 * source configured, or the image failed to load): the layer's own --color
 * if it parses, else plain black -- so a layer is never left showing
 * whatever garbage bits happened to be in a freshly allocated pixmap. */
static unsigned long layer_fallback_pixel(const Layer *l)
{
    unsigned long pixel;
    if (parse_layer_color(l->color, &pixel)) {
        return pixel;
    }
    return BlackPixel(g_dpy, g_screen);
}

/* Renders one layer's current slide (or, with path NULL/empty or a failed
 * load, a solid fill of fallback_pixel) into a freshly allocated w*h
 * pixmap. The fallback fill always happens first, underneath any image --
 * fill mode always covers the whole area anyway (scale = max), but this
 * also gives a transparent image sane matting instead of a hardcoded black
 * background. */
static Pixmap render_pixmap(int w, int h, const char *path, enum mode mode, unsigned long fallback_pixel)
{
    Pixmap pmap = XCreatePixmap(g_dpy, g_root, (unsigned)w, (unsigned)h, (unsigned)g_depth);
    XSetForeground(g_dpy, g_gc, fallback_pixel);
    XFillRectangle(g_dpy, pmap, g_gc, 0, 0, (unsigned)w, (unsigned)h);

    Imlib_Image image = (path && path[0]) ? imlib_load_image(path) : NULL;
    if (!image) {
        if (path && path[0]) {
            fprintf(stderr, "xisback: failed to load '%s', using fallback color\n", path);
        }
        return pmap;
    }
    imlib_context_set_image(image);
    int iw = imlib_image_get_width();
    int ih = imlib_image_get_height();
    imlib_context_set_drawable(pmap);

    if (mode == MODE_STRETCH) {
        imlib_render_image_on_drawable_at_size(0, 0, w, h);
    } else {
        double scale = fmax((double)w / iw, (double)h / ih);
        int dw = (int)(iw * scale + 0.5);
        int dh = (int)(ih * scale + 0.5);
        int dx = (w - dw) / 2;
        int dy = (h - dh) / 2;
        imlib_render_image_on_drawable_at_size(dx, dy, dw, dh);
    }
    imlib_free_image();
    return pmap;
}

/* Ends an in-flight crossfade: the faded-in image becomes the layer
 * window's own background and the blend frame goes away -- used both when
 * a fade completes naturally and when it needs to be cut short (a new
 * switch arrives, or the layer is being resized/destroyed). The window
 * itself never changes across a switch, so whatever had the focus (the
 * wallpaper included) still has it afterwards. */
static void layer_finish_fade(Layer *l)
{
    if (!l->fading) {
        return;
    }
    if (l->win != None && l->fade_pixmap != None) {
        layer_show(l, l->fade_pixmap);
        if (!l->mapped) {
            l->content_stale = 1;
        }
    }
    retire_pixmap(l->fade_frame);
    layer_release_pixmap(l);
    l->cur_pixmap = l->fade_pixmap;
    l->unloaded = 0;
    l->fade_frame = None;
    l->fade_pixmap = None;
    l->fading = 0;
}

/* One crossfade frame: fade_frame = cur_pixmap, then fade_pixmap OVER it
 * through a solid mask of the given alpha -- the old image fading out and
 * the new one fading in, within the one window. */
static void layer_draw_fade_frame(Layer *l, double alpha)
{
    Picture old_pic = XRenderCreatePicture(g_dpy, l->cur_pixmap, g_render_fmt, 0, NULL);
    Picture new_pic = XRenderCreatePicture(g_dpy, l->fade_pixmap, g_render_fmt, 0, NULL);
    Picture dst_pic = XRenderCreatePicture(g_dpy, l->fade_frame, g_render_fmt, 0, NULL);
    XRenderColor c = {0, 0, 0, (unsigned short)(alpha * 0xffff)};
    Picture mask = XRenderCreateSolidFill(g_dpy, &c);

    XRenderComposite(g_dpy, PictOpSrc, old_pic, None, dst_pic, 0, 0, 0, 0, 0, 0, (unsigned)l->pw, (unsigned)l->ph);
    XRenderComposite(g_dpy, PictOpOver, new_pic, mask, dst_pic, 0, 0, 0, 0, 0, 0, (unsigned)l->pw, (unsigned)l->ph);

    XRenderFreePicture(g_dpy, mask);
    XRenderFreePicture(g_dpy, dst_pic);
    XRenderFreePicture(g_dpy, new_pic);
    XRenderFreePicture(g_dpy, old_pic);
    /* Dense, the composite into the published frame is its own Damage. */
    if (!layer_dense(l)) {
        XClearWindow(g_dpy, l->win);
    }
}

/* Renders the current slide into the layer's window. With use_fade and a
 * configured fade_ms, the switch is a crossfade (animated from
 * layer_fade_tick()) blended by the X server into a frame pixmap that
 * serves as the window's background meanwhile -- no second window, so
 * nothing depends on how the WM stacks one, and it looks the same with or
 * without a compositor. use_fade is turned off for geometry-driven
 * re-renders (e.g. an output resize), where an animated transition doesn't
 * make sense. A hidden window just swaps. */
static void layer_render(Layer *l, int use_fade)
{
    if (l->win == None) {
        return; /* no screen to be drawn on */
    }
    if (g_lazy && !l->mapped) {
        /* Nobody can see it: whatever it would show now gets decoded when
         * it is mapped. A kept picture of it would be an older image. */
        layer_finish_fade(l);
        if (layer_kept(l)) {
            /* The compositor draws the old one meanwhile (and holds no
             * copy of its own): kept until the layer is shown again. */
            l->render_on_map = 1;
        } else if (l->borrowed) {
            /* The lent picture is of the old geometry (layer_unload() keeps
             * it, as it is free): left as the background, a resized hidden
             * window would show it tiled, and nothing would redraw it. */
            XSetWindowBackground(g_dpy, l->win, layer_fallback_pixel(l));
            layer_release_pixmap(l);
            l->unloaded = 1;
        } else {
            layer_unload(l);
        }
        l->content_stale = 1;
        return;
    }
    const char *path = (l->n_images > 0) ? l->images[l->img_idx] : NULL;
    Pixmap next = render_pixmap(l->pw, l->ph, path, l->mode, layer_fallback_pixel(l));
    if (next == None) {
        return;
    }

    if (l->fading) {
        layer_finish_fade(l);
    }

    l->unloaded = 0;
    l->render_on_map = 0;
    l->unload_due = 0;
    int fade = use_fade && l->fade_ms > 0 && g_render_ok && l->mapped && l->cur_pixmap != None;
    if (fade && l->borrowed) {
        /* The compositor's kept picture may be freed under us now that the
         * window is shown again, so fade from a copy of what the window
         * shows -- complete, as the compositor that lent it redirects it. */
        Pixmap copy = XCreatePixmap(g_dpy, g_root, (unsigned)l->width, (unsigned)l->height, (unsigned)g_depth);
        XCopyArea(g_dpy, l->win, copy, g_gc, 0, 0, (unsigned)l->width, (unsigned)l->height, 0, 0);
        layer_release_pixmap(l);
        l->cur_pixmap = copy;
    }
    if (!fade) {
        layer_show(l, next);
        if (!l->mapped) {
            l->content_stale = 1;
        }
        layer_release_pixmap(l);
        l->cur_pixmap = next;
        return;
    }

    l->fade_frame = XCreatePixmap(g_dpy, g_root, (unsigned)l->pw, (unsigned)l->ph, (unsigned)g_depth);
    l->fade_pixmap = next;
    l->fading = 1;
    clock_gettime(CLOCK_MONOTONIC, &l->fade_start);
    layer_draw_fade_frame(l, 0.0);
    layer_show(l, l->fade_frame);
}

static void layer_render_current(Layer *l)
{
    layer_render(l, 1);
}

/* Advances any in-flight crossfade by one animation step. Returns non-zero
 * while still fading (caller keeps ticking at FADE_TICK_USEC), 0 once the
 * transition has completed or there was nothing to do. */
static int layer_fade_tick(Layer *l, const struct timespec *now)
{
    if (!l->fading) {
        return 0;
    }
    double elapsed_ms = (double)(now->tv_sec - l->fade_start.tv_sec) * 1000.0 + (double)(now->tv_nsec - l->fade_start.tv_nsec) / 1e6;
    double progress = elapsed_ms / (double)l->fade_ms;
    if (progress >= 1.0) {
        layer_finish_fade(l);
        return 0;
    }
    layer_draw_fade_frame(l, progress);
    return 1;
}

/* Renders whatever l->img_idx currently points at and (re)schedules the
 * next slideshow tick, without changing which slide is "current" -- used
 * right after a fresh SET (img_idx is freshly 0 from layer_load_sources,
 * nothing to advance from yet) so that l->img_idx always means "the slide
 * presently on screen", never "the slide that's about to be shown".
 * Getting that invariant right matters beyond just this function: any
 * geometry-only re-render (layer_render(), called by RandR handling on a
 * resize) reads l->img_idx directly to redraw the same
 * slide at a new size -- if img_idx ever pointed at the *next* slide
 * instead of the current one, a resize would visibly jump the slideshow
 * ahead by one without any of the bookkeeping (next_switch, shuffle-on-
 * wrap) that a real advance does, which is exactly the bug this split
 * fixes (previously layer_advance() rendered-then-incremented, so
 * img_idx spent almost its entire life one slide ahead of what was
 * actually being displayed). */
static void layer_show_current(Layer *l, time_t now)
{
    layer_render_current(l);
    if (l->n_images > 1 && l->interval > 0) {
        l->next_switch = now + l->interval;
    } else {
        l->next_switch = 0;
    }
    /* Decoding a big source image leaves freed heap behind that glibc
     * won't hand back to the OS on its own; force it so RSS actually
     * drops after a slideshow switch instead of just sitting there. */
    malloc_trim(0);
}

/* The actual "a slideshow transition happened" operation: moves to the
 * next slide (reshuffling on wraparound if configured) and shows it, so
 * l->img_idx reflects the new current slide both during and after this
 * call. Used by the slideshow timer and by NEXT -- never by a
 * geometry-only re-render, which must show the *current* slide via
 * layer_show_current()/layer_render() instead. */
static void layer_advance(Layer *l, time_t now)
{
    if (l->n_images > 1 && l->interval > 0) {
        l->img_idx = (l->img_idx + 1) % l->n_images;
        if (l->img_idx == 0 && l->shuffle) {
            shuffle_images(l->images, l->n_images);
        }
    }
    layer_show_current(l, now);
}

/* Re-resolves every layer's geometry and redraws at its (possibly new) size
 * -- called by the RandR handler (a monitor was reconfigured or rescaled),
 * when the WM/compositor changes and when two layers overlap. Any in-flight
 * crossfade is snapped to its final state first: an animated transition
 * doesn't make sense for a geometry change forced from outside. */
static void refresh_all_layer_geometries(int force)
{
    for (int i = 0; i < MAX_LAYERS; i++) {
        if (g_layers[i].in_use) {
            Layer *l = &g_layers[i];
            layer_finish_fade(l);
            Window old_win = l->win;
            int ow = l->pw, oh = l->ph, odn = l->dnum, odd = l->dden;
            layer_ensure_window(l);
            /* Same window, same size and an image already on it: the
             * WM/compositor taking its selection at login lands here with
             * nothing changed, and decoding every wallpaper again (big
             * PNGs, on a slow disk) only makes the background flash. */
            if (!force && l->win != None && l->win == old_win && l->pw == ow && l->ph == oh && l->dnum == odn &&
                l->dden == odd && l->cur_pixmap != None && !l->unloaded) {
                continue;
            }
            layer_render(l, 0);
        }
    }
    malloc_trim(0);
    XFlush(g_dpy);
}

/* Any RandR change (mode, DPI/scale, CRTC or output) re-resolves layers and
 * forces a redraw now -- a resized window whose background pixmap kept the
 * old size shows it tiled -- and once more after the burst settles, since
 * the CRTC info can lag the first event. */
static void place_layers(int forced, Layer *skip);
static struct timespec g_rr_settle;
static int g_rr_settle_pending;

static void rr_changed(void)
{
    place_layers(1, NULL);
    refresh_all_layer_geometries(1);
    clock_gettime(CLOCK_MONOTONIC, &g_rr_settle);
    g_rr_settle.tv_nsec += 250 * 1000000L;
    if (g_rr_settle.tv_nsec >= 1000000000L) {
        g_rr_settle.tv_sec++;
        g_rr_settle.tv_nsec -= 1000000000L;
    }
    g_rr_settle_pending = 1;
}

static int rects_overlap(int x1, int y1, int w1, int h1, int x2, int y2, int w2, int h2)
{
    if (w1 <= 0 || h1 <= 0 || w2 <= 0 || h2 <= 0) {
        return 0;
    }
    return x1 < x2 + w2 && x2 < x1 + w1 && y1 < y2 + h2 && y2 < y1 + h1;
}

/* Belt-and-suspenders sanity check, run every OVERLAP_CHECK_INTERVAL_SEC
 * from the daemon loop: two layers pinned to *different* named outputs
 * should never end up with intersecting on-screen rectangles -- each is
 * sized/positioned to exactly its own CRTC's geometry, and CRTCs don't
 * overlap. If they do anyway (a missed/racy RandR event, a stale cached
 * geometry, ...), the only corrective action available from here is to
 * re-resolve every layer's geometry fresh from live RandR state, exactly
 * like a real RandR event would trigger -- so that's what this does.
 *
 * Deliberately skips pairs sharing the same output (different desktops of
 * the same output legitimately share geometry -- the WM shows only one at
 * a time) and any pair involving a "*" (whole-screen) layer -- a "*" layer
 * is *expected* to overlap every named-output layer whenever both exist at
 * once, and no amount of re-resolving geometry can change that; avoiding
 * that mix in the first place is the caller's responsibility (see the
 * file's top comment). If overlap persists right after a refresh, the
 * cause is outside xisback (e.g. the window manager not honoring the
 * window's actual geometry) and there is nothing more this daemon can do
 * about it. */
static void check_layer_overlap(void)
{
    for (int i = 0; i < MAX_LAYERS; i++) {
        if (!g_layers[i].in_use || g_layers[i].win == None || strcmp(g_layers[i].output, "*") == 0) {
            continue;
        }
        for (int j = i + 1; j < MAX_LAYERS; j++) {
            if (!g_layers[j].in_use || g_layers[j].win == None || strcmp(g_layers[j].output, "*") == 0) {
                continue;
            }
            if (strcmp(g_layers[i].place, g_layers[j].place) == 0) {
                continue;
            }
            if (rects_overlap(g_layers[i].x, g_layers[i].y, g_layers[i].width, g_layers[i].height,
                               g_layers[j].x, g_layers[j].y, g_layers[j].width, g_layers[j].height)) {
                fprintf(stderr,
                        "xisback: layers '%s' and '%s' have overlapping geometry, "
                        "re-resolving from RandR\n",
                        g_layers[i].output, g_layers[j].output);
                refresh_all_layer_geometries(0);
                return;
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* config persistence ($XDG_CONFIG_HOME/xisback.conf)                  */
/* ------------------------------------------------------------------ */

/* Applies a SET (creating or replacing the (output,desktop) layer) directly
 * against the layer table. Shared by the protocol's SET handler and by
 * load_config() at startup, so restoring last session's layers goes through
 * the exact same path a live client would use. On failure returns -1 and
 * writes a human-readable reason into errbuf.
 *
 * path may be "" (color-only layer, no image at all) and, even when it
 * isn't, a failed image load is no longer fatal here -- layer_render()
 * falls back to `color` (or black) either way, so a SET only ever fails on
 * running out of layer slots. A missing/unreadable path is still logged
 * (by layer_load_sources()/render_pixmap()), just not rejected. */
static void place_layers(int forced, Layer *skip);

static int layer_apply_set(const char *output, int desktop, enum mode mode, int interval, int shuffle, int fade_ms, const char *path, const char *color, char *errbuf, size_t errbufsz)
{
    int idx = find_layer(output, desktop);
    if (idx < 0) {
        idx = alloc_layer();
    }
    if (idx < 0) {
        snprintf(errbuf, errbufsz, "limit of %d layers reached", MAX_LAYERS);
        return -1;
    }

    Layer *l = &g_layers[idx];
    snprintf(l->output, sizeof(l->output), "%s", output);
    l->auto_default = 0;
    l->desktop = desktop;
    l->mode = mode;
    l->interval = interval;
    l->shuffle = shuffle;
    l->fade_ms = clamp_fade_ms(fade_ms);
    snprintf(l->source, sizeof(l->source), "%s", path ? path : "");
    snprintf(l->color, sizeof(l->color), "%s", color ? color : "");
    l->in_use = 1;

    place_layers(0, l);
    layer_ensure_window(l);
    if (l->source[0]) {
        layer_load_sources(l);
    } else {
        for (int i = 0; i < l->n_images; i++) {
            free(l->images[i]);
        }
        free(l->images);
        l->images = NULL;
        l->n_images = 0;
        l->img_idx = 0;
    }
    layer_show_current(l, time(NULL));
    return 0;
}

static void save_config(void)
{
    if (!g_configpath[0]) {
        return;
    }
    char tmp[PATH_MAX + 8]; /* path + ".tmp" */
    snprintf(tmp, sizeof(tmp), "%s.tmp", g_configpath);
    FILE *f = xis_write_open(tmp, g_configpath);
    if (!f) {
        fprintf(stderr, "xisback: could not write '%s': %s\n", tmp, strerror(errno));
        return;
    }
    for (int i = 0; i < MAX_LAYERS; i++) {
        if (!g_layers[i].in_use || g_layers[i].auto_default) {
            continue;
        }
        Layer *l = &g_layers[i];
        char dstr[16];
        if (l->desktop < 0) {
            snprintf(dstr, sizeof(dstr), "*");
        } else {
            snprintf(dstr, sizeof(dstr), "%d", l->desktop);
        }
        fprintf(f, "LAYER\t%s\t%s\t%s\t%d\t%d\t%d\t%s\t%s\n", l->output, dstr, l->mode == MODE_STRETCH ? "stretch" : "fill", l->interval, l->shuffle, l->fade_ms, l->source, l->color);
    }
    fprintf(f, "ACTIONS\t%s\t%s\t%s\t%s\t%s\t%s\n", g_action_left, g_action_right, g_action_middle, g_action_double, g_action_scroll_up, g_action_scroll_down);
    if (g_lazy) {
        fprintf(f, "LAZY\t1\n");
    }
    if (xis_write_commit(f, tmp, g_configpath, xis_check_lines) != 0) {
        fprintf(stderr, "xisback: could not save '%s': %s\n", g_configpath, strerror(errno));
    }
}

/* No wallpaper layers configured at all (first run, or a hand-edited/
 * corrupted config with no LAYER lines) -- auto-provision one black,
 * all-desktops layer per currently connected output instead of leaving
 * the desktop showing whatever the compositor paints behind an unmanaged
 * desktop-type window. Prefers each output's stable EDID id over its bare
 * connector name: it keeps matching the same physical monitor across a
 * reboot/replug that renames connectors. Falls
 * back to a single "*" (whole virtual screen) layer if RandR reports no
 * connected outputs at all (or the extension isn't available). */
static void create_default_layers(void)
{
    XisOutput outs[XIS_MAX_OUTPUTS];
    int n = xis_list_outputs(g_dpy, outs, XIS_MAX_OUTPUTS, 1);
    char errbuf[256];
    if (n <= 0) {
        layer_apply_set("*", -1, MODE_FILL, 300, 0, 1000, "", "", errbuf, sizeof(errbuf));
        return;
    }
    for (int i = 0; i < n; i++) {
        const char *id = outs[i].id[0] ? outs[i].id : outs[i].name;
        if (layer_apply_set(id, -1, MODE_FILL, 300, 0, 1000, "", "", errbuf, sizeof(errbuf)) != 0) {
            fprintf(stderr, "xisback: could not create default layer for '%s': %s\n", id, errbuf);
        }
    }
}

static void load_config_file(void)
{
    /* Tracks whether the file held any wallpaper layer at all (LAYER or
     * legacy-format lines), regardless of whether applying each one
     * actually succeeded -- an empty/missing config (first run, or one a
     * user hand-edited down to nothing) is what triggers auto-provisioning
     * default layers below; a config that merely failed to apply some
     * layer (e.g. a stale output) is left alone. */
    int layer_lines_seen = 0;
    int actions_line_seen = 0;

    FILE *f = xis_fopen_read(g_configpath, xis_check_usable);
    if (!f) {
        create_default_layers();
        save_config();
        return;
    }
    char line[LINE_MAX_LEN];
    while (fgets(line, sizeof(line), f)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = 0;
        }
        if (len == 0) {
            continue;
        }

        char *fields[9];
        int nf = 0;
        char *p = line;
        fields[nf++] = p;
        while (nf < 9 && (p = strchr(p, '\t'))) {
            *p = 0;
            p++;
            fields[nf++] = p;
        }

        if (strcmp(fields[0], "LAYER") == 0) {
            layer_lines_seen++;
            if (nf < 8) {
                fprintf(stderr, "xisback: config: skipping malformed line: '%s'\n", line);
                continue;
            }
            enum mode mode = (strcmp(fields[3], "stretch") == 0) ? MODE_STRETCH : MODE_FILL;
            const char *output = fields[1];
            const char *color = (nf >= 9) ? fields[8] : "";
            char errbuf[256];
            if (layer_apply_set(output, parse_desktop(fields[2]), mode, atoi(fields[4]), atoi(fields[5]), atoi(fields[6]), fields[7], color, errbuf, sizeof(errbuf)) != 0) {
                fprintf(stderr, "xisback: config: %s\n", errbuf);
            }
        } else if (strcmp(fields[0], "ACTIONS") == 0) {
            if (nf < 5) {
                fprintf(stderr, "xisback: config: skipping malformed line: '%s'\n", line);
                continue;
            }
            actions_line_seen = 1;
            snprintf(g_action_left, sizeof(g_action_left), "%s", fields[1]);
            snprintf(g_action_right, sizeof(g_action_right), "%s", fields[2]);
            snprintf(g_action_middle, sizeof(g_action_middle), "%s", fields[3]);
            snprintf(g_action_double, sizeof(g_action_double), "%s", fields[4]);
            /* Pre-scroll-actions config lines only had these first four --
             * leave the scroll bindings empty (their static-global default)
             * rather than treat a 5-field line as malformed. */
            if (nf >= 7) {
                snprintf(g_action_scroll_up, sizeof(g_action_scroll_up), "%s", fields[5]);
                snprintf(g_action_scroll_down, sizeof(g_action_scroll_down), "%s", fields[6]);
            }
        } else if (strcmp(fields[0], "LAZY") == 0) {
            g_lazy = nf >= 2 && atoi(fields[1]) != 0;
        } else if (nf == 7) {
            /* Pre-0.4 config lines had no leading LAYER tag -- keep reading
             * them so upgrading the binary doesn't silently drop whatever
             * wallpaper was already configured. */
            layer_lines_seen++;
            enum mode mode = (strcmp(fields[2], "stretch") == 0) ? MODE_STRETCH : MODE_FILL;
            const char *output = fields[0];
            char errbuf[256];
            if (layer_apply_set(output, parse_desktop(fields[1]), mode, atoi(fields[3]), atoi(fields[4]), atoi(fields[5]), fields[6], "", errbuf, sizeof(errbuf)) != 0) {
                fprintf(stderr, "xisback: config: %s\n", errbuf);
            }
        } else {
            fprintf(stderr, "xisback: config: skipping unknown line: '%s'\n", line);
        }
    }
    fclose(f);

    if (layer_lines_seen == 0) {
        create_default_layers();
        save_config();
    } else if (!actions_line_seen) {
        /* Layers were already configured but the file predates (or never
         * got) an ACTIONS line -- persist the in-memory click-action
         * defaults now instead of silently re-deriving them from the
         * static initializers on every run. */
        save_config();
    }
}

/* Puts a color-only, all-desktops layer on a screen the config gave
 * nothing (see place_layers()). */
static void create_auto_layer(const XisOutput *o)
{
    int idx = alloc_layer();
    if (idx < 0) {
        return;
    }
    Layer *l = &g_layers[idx];
    snprintf(l->output, sizeof(l->output), "%.*s", (int)sizeof(l->output) - 1, o->id[0] ? o->id : o->name);
    snprintf(l->place, sizeof(l->place), "%.*s", (int)sizeof(l->place) - 1, o->name);
    l->desktop = -1;
    l->mode = MODE_FILL;
    l->interval = 300;
    l->fade_ms = 1000;
    l->auto_default = 1;
    l->in_use = 1;
    fprintf(stderr, "xisback: nothing configured for screen '%s', using a default layer\n", o->name);
    layer_ensure_window(l);
    layer_show_current(l, time(NULL));
}

/* Whether l is on its own saved screen, not one given by order. */
static int placed_exactly(const XisOutput *real, int n_real, const Layer *l)
{
    for (int j = 0; j < n_real; j++) {
        if (strcmp(real[j].name, l->place) == 0) {
            return xis_output_matches(&real[j], l->output);
        }
    }
    return 0;
}

/* Decides which real screen each layer is drawn on (l->place), with
 * xis_match_outputs(): a saved screen that is present gets its own, the
 * rest go to the remaining screens by order, saved screens left over get
 * none (their layers keep no window), and screens left over get an
 * auto_default layer -- unless a "*" layer already covers them all. The config itself is never rewritten here, so the
 * original screens find their layers again once they are back. Layers
 * whose screen changed are redrawn, except `skip` (its caller does). */
static void place_layers(int forced, Layer *skip)
{
    if (g_loading) {
        return;
    }
    XisOutput real[XIS_MAX_OUTPUTS];
    int n_real = xis_list_outputs(g_dpy, real, XIS_MAX_OUTPUTS, forced);

    const char *saved[MAX_LAYERS] = { NULL };
    int layer_of[MAX_LAYERS] = {0};
    int n_saved = 0;
    int whole_screen = 0; /* a "*" layer already covers every screen */
    for (int i = 0; i < MAX_LAYERS; i++) {
        if (g_layers[i].in_use && !g_layers[i].auto_default) {
            saved[n_saved] = g_layers[i].output;
            layer_of[n_saved++] = i;
            whole_screen |= strcmp(g_layers[i].output, "*") == 0;
        }
    }
    int saved_to_real[MAX_LAYERS];
    int real_to_saved[XIS_MAX_OUTPUTS];
    xis_match_outputs(saved, n_saved, real, n_real, saved_to_real, real_to_saved);

    char old_place[MAX_LAYERS][XIS_OUTPUT_STR_LEN];
    for (int i = 0; i < MAX_LAYERS; i++) {
        snprintf(old_place[i], sizeof(old_place[i]), "%s", g_layers[i].place);
    }
    for (int k = 0; k < n_saved; k++) {
        Layer *l = &g_layers[layer_of[k]];
        int r = saved_to_real[k];
        snprintf(l->place, sizeof(l->place), "%s", r >= 0 ? real[r].name : "");
    }

    /* auto layers stay only on screens still present and still unclaimed */
    int covered[XIS_MAX_OUTPUTS] = {0};
    for (int i = 0; i < MAX_LAYERS; i++) {
        Layer *l = &g_layers[i];
        if (!l->in_use || !l->auto_default) {
            continue;
        }
        int keep = 0;
        for (int j = 0; j < n_real; j++) {
            if (!whole_screen && real_to_saved[j] < 0 && !covered[j] && xis_output_matches(&real[j], l->output)) {
                snprintf(l->place, sizeof(l->place), "%.*s", (int)sizeof(l->place) - 1, real[j].name);
                covered[j] = 1;
                keep = 1;
                break;
            }
        }
        if (!keep) {
            destroy_layer(l);
        }
    }

    for (int i = 0; i < MAX_LAYERS; i++) {
        Layer *l = &g_layers[i];
        if (!l->in_use || l == skip || strcmp(l->output, "*") == 0 || strcmp(old_place[i], l->place) == 0) {
            continue;
        }
        int logged = 0; /* once per saved screen, not per layer */
        for (int k = 0; k < i && !logged; k++) {
            logged = g_layers[k].in_use && strcmp(g_layers[k].output, l->output) == 0 && strcmp(old_place[k], g_layers[k].place) != 0;
        }
        if (!logged && !l->auto_default && !placed_exactly(real, n_real, l)) {
            if (l->place[0]) {
                fprintf(stderr, "xisback: screen '%s' not found, drawing its layers on '%s' (by screen order)\n", l->output, l->place);
            } else {
                fprintf(stderr, "xisback: screen '%s' not found and no screen left for it, its layers stay hidden\n", l->output);
            }
        }
        layer_ensure_window(l);
        layer_render(l, 0);
    }

    for (int j = 0; j < n_real; j++) {
        if (!whole_screen && real_to_saved[j] < 0 && !covered[j]) {
            create_auto_layer(&real[j]);
        }
    }
}

static void load_config(void)
{
    g_loading = 1;
    load_config_file();
    g_loading = 0;
    place_layers(1, NULL);
}

/* ------------------------------------------------------------------ */
/* protocol handling (server side)                                     */
/* ------------------------------------------------------------------ */

/* Switching LAZY on drops every hidden layer's own image right away;
 * switching it off decodes them all again so each is ready to show. */
static void set_lazy(int on)
{
    g_lazy = on;
    for (int i = 0; i < MAX_LAYERS; i++) {
        Layer *l = &g_layers[i];
        if (!l->in_use || l->mapped) {
            continue;
        }
        if (on) {
            layer_finish_fade(l);
            if (!layer_kept(l)) {
                layer_unload(l);
            }
        } else if (l->unloaded || l->render_on_map) {
            layer_render(l, 0);
        }
    }
    malloc_trim(0);
    XFlush(g_dpy);
}

static void handle_line(char *line, FILE *out)
{
    size_t len = strlen(line);
    while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
        line[--len] = 0;
    }

    char *fields[9];
    int nf = 0;
    char *p = line;
    fields[nf++] = p;
    while (nf < 9 && (p = strchr(p, '\t'))) {
        *p = 0;
        p++;
        fields[nf++] = p;
    }

    if (strcmp(fields[0], "PING") == 0) {
        fprintf(out, "PONG\n");
        return;
    }
    if (strcmp(fields[0], "QUIT") == 0) {
        fprintf(out, "OK\n");
        g_quit = 1;
        return;
    }
    if (strcmp(fields[0], "LIST") == 0) {
        for (int i = 0; i < MAX_LAYERS; i++) {
            if (!g_layers[i].in_use || g_layers[i].auto_default) {
                continue;
            }
            Layer *l = &g_layers[i];
            char dstr[16];
            if (l->desktop < 0) {
                snprintf(dstr, sizeof(dstr), "*");
            } else {
                snprintf(dstr, sizeof(dstr), "%d", l->desktop);
            }
            fprintf(out, "%s\t%s\t%s\t%d\t%d\t%d\t%s\t%s\n", l->output, dstr, l->mode == MODE_STRETCH ? "stretch" : "fill", l->interval, l->shuffle, l->fade_ms, l->source, l->color);
        }
        return;
    }
    if (strcmp(fields[0], "CLEARALL") == 0) {
        for (int i = 0; i < MAX_LAYERS; i++) {
            if (g_layers[i].in_use) {
                destroy_layer(&g_layers[i]);
            }
        }
        place_layers(0, NULL);
        save_config();
        fprintf(out, "OK\n");
        return;
    }
    if (strcmp(fields[0], "CLEAR") == 0) {
        if (nf < 3) {
            fprintf(out, "ERR usage: CLEAR output desktop\n");
            return;
        }
        int idx = find_layer(fields[1], parse_desktop(fields[2]));
        if (idx < 0) {
            fprintf(out, "ERR layer not found\n");
            return;
        }
        destroy_layer(&g_layers[idx]);
        place_layers(0, NULL);
        save_config();
        fprintf(out, "OK\n");
        return;
    }
    if (strcmp(fields[0], "NEXT") == 0) {
        if (nf < 3) {
            fprintf(out, "ERR usage: NEXT output desktop\n");
            return;
        }
        int idx = find_layer(fields[1], parse_desktop(fields[2]));
        if (idx < 0) {
            fprintf(out, "ERR layer not found\n");
            return;
        }
        /* No-op (but still OK) for a single image or interval=0: there's
         * nothing to advance to, same as the automatic slideshow timer
         * would find. */
        layer_advance(&g_layers[idx], time(NULL));
        XFlush(g_dpy);
        fprintf(out, "OK\n");
        return;
    }
    if (strcmp(fields[0], "ACTIONS") == 0) {
        fprintf(out, "%s\t%s\t%s\t%s\t%s\t%s\n", g_action_left, g_action_right, g_action_middle, g_action_double, g_action_scroll_up, g_action_scroll_down);
        return;
    }
    if (strcmp(fields[0], "LAZY") == 0) {
        fprintf(out, "%d\n", g_lazy);
        return;
    }
    if (strcmp(fields[0], "SETLAZY") == 0) {
        if (nf < 2) {
            fprintf(out, "ERR usage: SETLAZY 0|1\n");
            return;
        }
        set_lazy(atoi(fields[1]) != 0);
        save_config();
        fprintf(out, "OK\n");
        return;
    }
    if (strcmp(fields[0], "SETACTIONS") == 0) {
        if (nf < 5) {
            fprintf(out, "ERR usage: SETACTIONS left right middle double [scroll_up scroll_down]\n");
            return;
        }
        snprintf(g_action_left, sizeof(g_action_left), "%s", fields[1]);
        snprintf(g_action_right, sizeof(g_action_right), "%s", fields[2]);
        snprintf(g_action_middle, sizeof(g_action_middle), "%s", fields[3]);
        snprintf(g_action_double, sizeof(g_action_double), "%s", fields[4]);
        sanitize_action_cmd(g_action_left);
        sanitize_action_cmd(g_action_right);
        sanitize_action_cmd(g_action_middle);
        sanitize_action_cmd(g_action_double);
        /* Older clients may still send only the first four -- keep the
         * scroll bindings as they were rather than wipe them to empty. */
        if (nf >= 7) {
            snprintf(g_action_scroll_up, sizeof(g_action_scroll_up), "%s", fields[5]);
            snprintf(g_action_scroll_down, sizeof(g_action_scroll_down), "%s", fields[6]);
            sanitize_action_cmd(g_action_scroll_up);
            sanitize_action_cmd(g_action_scroll_down);
        }
        save_config();
        fprintf(out, "OK\n");
        return;
    }
    if (strcmp(fields[0], "SET") == 0) {
        if (nf < 8) {
            fprintf(out, "ERR usage: SET output desktop mode interval shuffle fade_ms path [color]\n");
            return;
        }
        const char *output = fields[1];
        int desktop = parse_desktop(fields[2]);
        enum mode mode = (strcmp(fields[3], "stretch") == 0) ? MODE_STRETCH : MODE_FILL;
        int interval = atoi(fields[4]);
        int shuffle = atoi(fields[5]);
        int fade_ms = atoi(fields[6]);
        const char *path = fields[7];
        const char *color = (nf >= 9) ? fields[8] : "";

        char errbuf[256];
        if (layer_apply_set(output, desktop, mode, interval, shuffle, fade_ms, path, color, errbuf, sizeof(errbuf)) != 0) {
            fprintf(out, "ERR %s\n", errbuf);
            return;
        }
        XFlush(g_dpy);
        save_config();
        fprintf(out, "OK\n");
        return;
    }

    fprintf(out, "ERR unknown command: %s\n", fields[0]);
}

/* ------------------------------------------------------------------ */
/* client / daemon entry points                                        */
/* ------------------------------------------------------------------ */

static void handle_signal(int sig)
{
    (void)sig;
    g_quit = 1;
}

/* Fetches the daemon's current click-action bindings over a short-lived
 * connection. Used by run_as_client() to merge a partial `--on-*-click`
 * invocation on top of whatever is already configured, instead of the
 * single flag the caller passed wiping out the other three. Returns -1 (and
 * leaves the outputs untouched) on any failure -- callers treat that as
 * "assume unset/empty", same as a fresh daemon with no bindings yet. */
static int fetch_actions(const char *sockpath, char *left, size_t leftsz, char *right, size_t rightsz, char *middle, size_t middlesz, char *dbl, size_t dblsz,
                          char *scroll_up, size_t scroll_up_sz, char *scroll_down, size_t scroll_down_sz)
{
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    struct sockaddr_un addr;
    if (!xis_sun_path(&addr, sockpath)) {
        close(fd);
        return -1;
    }
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    static const char query[] = "ACTIONS\n";
    if (write(fd, query, strlen(query)) < 0) {
        close(fd);
        return -1;
    }
    shutdown(fd, SHUT_WR);

    char buf[6 * ACTION_CMD_LEN];
    size_t total = 0;
    ssize_t n;
    while (total < sizeof(buf) - 1 && (n = read(fd, buf + total, sizeof(buf) - 1 - total)) > 0) {
        total += (size_t)n;
    }
    buf[total] = 0;
    close(fd);

    size_t len = strlen(buf);
    while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r')) {
        buf[--len] = 0;
    }

    char *fields[6];
    int nf = 0;
    char *p = buf;
    fields[nf++] = p;
    while (nf < 6 && (p = strchr(p, '\t'))) {
        *p = 0;
        p++;
        fields[nf++] = p;
    }
    if (nf < 4) {
        return -1;
    }
    snprintf(left, leftsz, "%s", fields[0]);
    snprintf(right, rightsz, "%s", fields[1]);
    snprintf(middle, middlesz, "%s", fields[2]);
    snprintf(dbl, dblsz, "%s", fields[3]);
    /* An older daemon's ACTIONS reply only has these first four -- leave
     * the scroll outputs untouched (caller passes in "" already) rather
     * than fail the whole fetch over a field it predates. */
    if (nf >= 6) {
        snprintf(scroll_up, scroll_up_sz, "%s", fields[4]);
        snprintf(scroll_down, scroll_down_sz, "%s", fields[5]);
    }
    return 0;
}

static int run_as_client(const char *sockpath, const Command *cmd_in)
{
    if (cmd_in->type == CMD_NONE) {
        fprintf(stderr, "xisback: daemon is already running; no command given.\n");
        return 0;
    }

    Command cmd_buf = *cmd_in;
    Command *cmd = &cmd_buf;

    if (cmd->type == CMD_SETACTIONS &&
        !(cmd->action_left_set && cmd->action_right_set && cmd->action_middle_set && cmd->action_double_set &&
          cmd->action_scroll_up_set && cmd->action_scroll_down_set)) {
        char cur_left[ACTION_CMD_LEN] = "", cur_right[ACTION_CMD_LEN] = "";
        char cur_middle[ACTION_CMD_LEN] = "", cur_double[ACTION_CMD_LEN] = "";
        char cur_scroll_up[ACTION_CMD_LEN] = "", cur_scroll_down[ACTION_CMD_LEN] = "";
        if (fetch_actions(sockpath, cur_left, sizeof(cur_left), cur_right, sizeof(cur_right), cur_middle, sizeof(cur_middle), cur_double, sizeof(cur_double),
                           cur_scroll_up, sizeof(cur_scroll_up), cur_scroll_down, sizeof(cur_scroll_down)) == 0) {
            if (!cmd->action_left_set) {
                snprintf(cmd->action_left, sizeof(cmd->action_left), "%s", cur_left);
            }
            if (!cmd->action_right_set) {
                snprintf(cmd->action_right, sizeof(cmd->action_right), "%s", cur_right);
            }
            if (!cmd->action_middle_set) {
                snprintf(cmd->action_middle, sizeof(cmd->action_middle), "%s", cur_middle);
            }
            if (!cmd->action_double_set) {
                snprintf(cmd->action_double, sizeof(cmd->action_double), "%s", cur_double);
            }
            if (!cmd->action_scroll_up_set) {
                snprintf(cmd->action_scroll_up, sizeof(cmd->action_scroll_up), "%s", cur_scroll_up);
            }
            if (!cmd->action_scroll_down_set) {
                snprintf(cmd->action_scroll_down, sizeof(cmd->action_scroll_down), "%s", cur_scroll_down);
            }
        }
    }

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        perror("xisback: socket");
        return 1;
    }
    struct sockaddr_un addr;
    if (!xis_sun_path(&addr, sockpath)) {
        fprintf(stderr, "xisback: socket path too long: %s\n", sockpath);
        close(fd);
        return 1;
    }

    int connected = -1;
    for (int i = 0; i < 50; i++) {
        if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
            connected = 0;
            break;
        }
        usleep(100000);
    }
    if (connected != 0) {
        fprintf(stderr, "xisback: could not connect to daemon (%s)\n", sockpath);
        close(fd);
        return 1;
    }

    char line[LINE_MAX_LEN];
    build_line(cmd, line, sizeof(line));
    if (write(fd, line, strlen(line)) < 0) {
        perror("xisback: write");
    }
    shutdown(fd, SHUT_WR);

    char buf[4096];
    ssize_t n;
    int ok = 1;
    int first = 1;
    while ((n = read(fd, buf, sizeof(buf) - 1)) > 0) {
        buf[n] = 0;
        fputs(buf, stdout);
        if (first && strncmp(buf, "ERR", 3) == 0) {
            ok = 0;
        }
        first = 0;
    }
    close(fd);
    return ok ? 0 : 1;
}

static int run_as_daemon(const char *sockpath, const char *configpath, const Command *initial_cmd)
{
    srand((unsigned)(time(NULL) ^ getpid()));

    g_dpy = XOpenDisplay(NULL);
    if (!g_dpy) {
        fprintf(stderr, "xisback: could not open the X display\n");
        return 1;
    }
    g_screen = DefaultScreen(g_dpy);
    g_root = RootWindow(g_dpy, g_screen);
    g_visual = DefaultVisual(g_dpy, g_screen);
    g_depth = DefaultDepth(g_dpy, g_screen);
    g_cmap = DefaultColormap(g_dpy, g_screen);
    g_gc = XCreateGC(g_dpy, g_root, 0, NULL);
    XSetForeground(g_dpy, g_gc, BlackPixel(g_dpy, g_screen));

    imlib_context_set_display(g_dpy);
    imlib_context_set_visual(g_visual);
    imlib_context_set_colormap(g_cmap);
    imlib_context_set_anti_alias(1);
    imlib_context_set_dither(1);
    /* This is a wallpaper daemon: images are (re)rendered rarely (slideshow
     * interval or output change), so Imlib2's decode cache just holds onto
     * memory between switches for no benefit here. Keep footprint minimal. */
    imlib_set_cache_size(0);

    int render_ev, render_err;
    if (XRenderQueryExtension(g_dpy, &render_ev, &render_err)) {
        g_render_fmt = XRenderFindVisualFormat(g_dpy, g_visual);
        g_render_ok = g_render_fmt != NULL;
    }
    g_atom_stowed_pixmap = XInternAtom(g_dpy, "_KICOMP_STOWED_PIXMAP", False);

    int rr_error_base;
    if (!XRRQueryExtension(g_dpy, &g_rr_event_base, &rr_error_base)) {
        fprintf(stderr, "xisback: RandR extension unavailable, named outputs won't work\n");
        g_rr_event_base = -1;
    } else {
        XRRSelectInput(g_dpy, g_root, RRScreenChangeNotifyMask | RRCrtcChangeNotifyMask | RROutputChangeNotifyMask);
    }

    int xfixes_error_base;
    g_xfixes_available = XFixesQueryExtension(g_dpy, &g_xfixes_event_base, &xfixes_error_base);
    if (!g_xfixes_available) {
        fprintf(stderr, "xisback: XFixes extension unavailable, won't notice WM/compositor restarts\n");
    } else {
        char sn_name[32];
        snprintf(sn_name, sizeof(sn_name), "WM_S%d", g_screen);
        g_atom_wm_sn = XInternAtom(g_dpy, sn_name, False);
        snprintf(sn_name, sizeof(sn_name), "_NET_WM_CM_S%d", g_screen);
        g_atom_cm_sn = XInternAtom(g_dpy, sn_name, False);
        XFixesSelectSelectionInput(g_dpy, g_root, g_atom_wm_sn, XFixesSetSelectionOwnerNotifyMask);
        XFixesSelectSelectionInput(g_dpy, g_root, g_atom_cm_sn, XFixesSetSelectionOwnerNotifyMask);

        snprintf(sn_name, sizeof(sn_name), "_X_DENSITY_MANAGER_S%d", g_screen);
        g_atom_density_manager = XInternAtom(g_dpy, sn_name, False);
        g_atom_density_scale = XInternAtom(g_dpy, "_X_DENSITY_SCALE", False);
        g_atom_density_pixmap = XInternAtom(g_dpy, "_X_DENSITY_PIXMAP", False);
        XFixesSelectSelectionInput(g_dpy, g_root, g_atom_density_manager,
                                   XFixesSetSelectionOwnerNotifyMask | XFixesSelectionWindowDestroyNotifyMask |
                                       XFixesSelectionClientCloseNotifyMask);
        g_density_manager = XGetSelectionOwner(g_dpy, g_atom_density_manager) != None;
        if (g_density_manager) {
            fprintf(stderr, "xisback: X-DENSITY manager present\n");
        }
    }

    unlink(sockpath);
    int listenfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_un addr;
    if (!xis_sun_path(&addr, sockpath)) {
        fprintf(stderr, "xisback: socket path too long: %s\n", sockpath);
        return 1;
    }
    if (bind(listenfd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(listenfd, 16) != 0) {
        perror("xisback: bind/listen");
        return 1;
    }

    signal(SIGINT, handle_signal);
    signal(SIGTERM, handle_signal);
    signal(SIGPIPE, SIG_IGN);
    /* Click actions are fire-and-forget children (run_action() never
     * waitpid()s them); ignoring SIGCHLD makes the kernel reap them itself
     * instead of leaving zombies behind. */
    signal(SIGCHLD, SIG_IGN);

    /* Keep the listening socket and X connection out of any command a
     * click action execs -- they'd otherwise inherit them across fork(). */
    fcntl(listenfd, F_SETFD, FD_CLOEXEC);
    fcntl(ConnectionNumber(g_dpy), F_SETFD, FD_CLOEXEC);

    snprintf(g_configpath, sizeof(g_configpath), "%s", configpath);
    load_config();
    XFlush(g_dpy);

    if (initial_cmd->type != CMD_NONE) {
        char line[LINE_MAX_LEN];
        build_line(initial_cmd, line, sizeof(line));
        handle_line(line, stdout);
    }

    int xfd = ConnectionNumber(g_dpy);
    time_t next_overlap_check = time(NULL) + OVERLAP_CHECK_INTERVAL_SEC;
    while (!g_quit) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(listenfd, &rfds);
        FD_SET(xfd, &rfds);
        int maxfd = listenfd > xfd ? listenfd : xfd;

        time_t now = time(NULL);
        time_t soonest = 0;
        int any_fading = 0;
        for (int i = 0; i < MAX_LAYERS; i++) {
            if (g_layers[i].in_use) {
                if (g_layers[i].next_switch > 0 && (soonest == 0 || g_layers[i].next_switch < soonest)) {
                    soonest = g_layers[i].next_switch;
                }
                if (g_layers[i].fading) {
                    any_fading = 1;
                }
            }
        }
        /* -1 = block indefinitely; otherwise the soonest of: a fade
         * animation tick, a pending click's double-click window expiring,
         * or the next slideshow switch. */
        long timeout_ms = -1;
        if (any_fading) {
            timeout_ms = FADE_TICK_USEC / 1000;
        }
        if (g_click_pending_button) {
            struct timespec mono_now;
            clock_gettime(CLOCK_MONOTONIC, &mono_now);
            double elapsed_ms = (double)(mono_now.tv_sec - g_click_pending_time.tv_sec) * 1000.0 +
                                 (double)(mono_now.tv_nsec - g_click_pending_time.tv_nsec) / 1e6;
            long remaining = (long)(xis_double_click_ms() - elapsed_ms);
            if (remaining < 0) {
                remaining = 0;
            }
            if (timeout_ms < 0 || remaining < timeout_ms) {
                timeout_ms = remaining;
            }
        }
        if (g_rr_settle_pending) {
            struct timespec mono_now;
            clock_gettime(CLOCK_MONOTONIC, &mono_now);
            long remaining = (long)(g_rr_settle.tv_sec - mono_now.tv_sec) * 1000 +
                             (g_rr_settle.tv_nsec - mono_now.tv_nsec) / 1000000L;
            if (remaining < 0) {
                remaining = 0;
            }
            if (timeout_ms < 0 || remaining < timeout_ms) {
                timeout_ms = remaining;
            }
        }
        if (soonest > 0) {
            long delta = (long)(soonest - now) * 1000;
            if (delta < 0) {
                delta = 0;
            }
            if (timeout_ms < 0 || delta < timeout_ms) {
                timeout_ms = delta;
            }
        }
        {
            run_retired();
            long t = retired_timeout_ms();
            if (t >= 0 && (timeout_ms < 0 || t < timeout_ms)) {
                timeout_ms = t;
            }
            double mnow = mono_ms();
            for (int i = 0; i < MAX_LAYERS; i++) {
                Layer *l = &g_layers[i];
                if (!l->in_use || l->unload_due <= 0) {
                    continue;
                }
                if (l->unload_due <= mnow) {
                    l->unload_due = 0;
                    if (g_lazy && !l->mapped && !layer_kept(l)) {
                        layer_unload(l);
                        malloc_trim(0);
                        XFlush(g_dpy); /* select() below would sit on it */
                    }
                } else {
                    long d = (long)(l->unload_due - mnow) + 1;
                    if (timeout_ms < 0 || d < timeout_ms) {
                        timeout_ms = d;
                    }
                }
            }
        }
        {
            long overlap_delta = (long)(next_overlap_check - now) * 1000;
            if (overlap_delta < 0) {
                overlap_delta = 0;
            }
            if (timeout_ms < 0 || overlap_delta < timeout_ms) {
                timeout_ms = overlap_delta;
            }
        }

        /* Events Xlib already read off the socket (during any round trip
         * since the last drain) are in its queue, not on the fd: select()
         * would sleep on them until something else arrived. */
        int x_queued = XEventsQueued(g_dpy, QueuedAlready) > 0;
        if (x_queued) {
            timeout_ms = 0;
        }

        struct timeval tv;
        struct timeval *tvp = NULL;
        if (timeout_ms >= 0) {
            tv.tv_sec = timeout_ms / 1000;
            tv.tv_usec = (timeout_ms % 1000) * 1000;
            tvp = &tv;
        }

        int r = select(maxfd + 1, &rfds, NULL, NULL, tvp);
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }

        if (r > 0 && FD_ISSET(listenfd, &rfds)) {
            int cfd = accept(listenfd, NULL, NULL);
            if (cfd >= 0) {
                struct timeval tvto = {5, 0};
                setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tvto, sizeof(tvto));
                setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tvto, sizeof(tvto));

                char linebuf[LINE_MAX_LEN];
                ssize_t n = read(cfd, linebuf, sizeof(linebuf) - 1);
                if (n > 0) {
                    linebuf[n] = 0;
                    FILE *wf = fdopen(dup(cfd), "w");
                    if (wf) {
                        handle_line(linebuf, wf);
                        fclose(wf);
                    }
                }
                close(cfd);
            }
        }

        if (g_rr_settle_pending && !x_queued) {
            struct timespec mono_now;
            clock_gettime(CLOCK_MONOTONIC, &mono_now);
            if (mono_now.tv_sec > g_rr_settle.tv_sec ||
                (mono_now.tv_sec == g_rr_settle.tv_sec && mono_now.tv_nsec >= g_rr_settle.tv_nsec)) {
                g_rr_settle_pending = 0;
                place_layers(1, NULL);
                refresh_all_layer_geometries(1);
            }
        }

        if (x_queued || (r > 0 && FD_ISSET(xfd, &rfds))) {
            while (XPending(g_dpy)) {
                XEvent ev;
                XNextEvent(g_dpy, &ev);
                if (g_rr_event_base >= 0 && ev.type == g_rr_event_base + RRScreenChangeNotify) {
                    XRRUpdateConfiguration(&ev);
                    rr_changed();
                } else if (g_rr_event_base >= 0 && ev.type == g_rr_event_base + RRNotify) {
                    rr_changed();
                } else if (g_xfixes_available && ev.type == g_xfixes_event_base + XFixesSelectionNotify) {
                    XFixesSelectionNotifyEvent *sn = (XFixesSelectionNotifyEvent *)&ev;
                    if (sn->selection == g_atom_density_manager) {
                        int now_present = sn->subtype == XFixesSetSelectionOwnerNotify && sn->owner != None;
                        if (now_present != g_density_manager) {
                            g_density_manager = now_present;
                            fprintf(stderr, "xisback: X-DENSITY manager %s\n", now_present ? "appeared" : "gone");
                            /* Only the layers whose density changes are redrawn. */
                            refresh_all_layer_geometries(0);
                        }
                    } else if (sn->selection == g_atom_wm_sn || sn->selection == g_atom_cm_sn) {
                        fprintf(stderr, "xisback: %s changed, re-checking layers\n",
                                sn->selection == g_atom_wm_sn ? "window manager" : "compositor");
                        place_layers(1, NULL);
                        refresh_all_layer_geometries(0);
                        check_layer_overlap();
                    }
                } else if (ev.type == MapNotify || ev.type == UnmapNotify) {
                    int idx = find_layer_by_window(ev.xany.window);
                    if (idx >= 0 && g_layers[idx].win == ev.xany.window) {
                        Layer *l = &g_layers[idx];
                        l->mapped = ev.type == MapNotify;
                        if (l->mapped) {
                            /* Mapping repaints from the background: what
                             * shows now is the current image again. */
                            l->content_stale = 0;
                            l->unload_due = 0;
                            if (l->unloaded || l->render_on_map) {
                                layer_render(l, 0);
                                malloc_trim(0);
                            }
                        } else {
                            /* nobody sees the rest of it; and the lazy
                             * unload below would free what it blends from */
                            layer_finish_fade(l);
                            if (g_lazy) {
                                if (layer_dense(l)) {
                                    layer_schedule_unload(l);
                                } else {
                                    layer_unload(l);
                                }
                            }
                            layer_try_borrow(l); /* the picture may already be published */
                        }
                    }
                } else if (ev.type == PropertyNotify) {
                    if (ev.xproperty.atom == g_atom_stowed_pixmap) {
                        int idx = find_layer_by_window(ev.xproperty.window);
                        if (idx >= 0 && g_layers[idx].win == ev.xproperty.window) {
                            Layer *l = &g_layers[idx];
                            if (ev.xproperty.state == PropertyNewValue) {
                                layer_try_borrow(l);
                            } else if (g_lazy && layer_dense(l) && !l->mapped) {
                                /* the compositor let go of it */
                                layer_schedule_unload(l);
                            }
                        }
                    }
                } else if (ev.type == ButtonPress) {
                    /* Button2 is the middle button in X11's numbering (not
                     * Button3 -- that's right). Button4/5 are the scroll
                     * wheel (up/down); handled separately below since they
                     * have no double-click concept and don't take focus. */
                    int idx = find_layer_by_window(ev.xbutton.window);
                    if (idx >= 0 && (ev.xbutton.button == Button4 || ev.xbutton.button == Button5)) {
                        Layer *l = &g_layers[idx];
                        const char *image = (l->n_images > 0) ? l->images[l->img_idx] : "";
                        const char *scroll = (ev.xbutton.button == Button4) ? g_action_scroll_up : g_action_scroll_down;
                        run_action(scroll, l->output, l->desktop, image, ev.xbutton.x_root, ev.xbutton.y_root);
                    } else if (idx >= 0 && (ev.xbutton.button == Button1 || ev.xbutton.button == Button2 || ev.xbutton.button == Button3)) {
                        Layer *l = &g_layers[idx];
                        int button = (int)ev.xbutton.button;
                        const char *image = (l->n_images > 0) ? l->images[l->img_idx] : "";

                        /* Only a left click takes the keyboard focus; the
                         * middle/right menus (and their actions) leave it
                         * wherever it was. We do this ourselves rather than
                         * leaving it to the WM's click-to-focus, which has
                         * no notion of "this button but not that one". */
                        if (button == Button1 && l->win != None) {
                            XSetInputFocus(g_dpy, l->win, RevertToPointerRoot, ev.xbutton.time);
                        }

                        if (!g_action_double[0]) {
                            /* Nobody bound a double-click action, so there's
                             * nothing to disambiguate against: fire the
                             * single-click action immediately, no delay. */
                            const char *single = (button == Button1) ? g_action_left : (button == Button2) ? g_action_middle : g_action_right;
                            run_action(single, l->output, l->desktop, image, ev.xbutton.x_root, ev.xbutton.y_root);
                        } else if (g_click_pending_button == button) {
                            struct timespec mono_now;
                            clock_gettime(CLOCK_MONOTONIC, &mono_now);
                            double elapsed_ms = (double)(mono_now.tv_sec - g_click_pending_time.tv_sec) * 1000.0 +
                                                 (double)(mono_now.tv_nsec - g_click_pending_time.tv_nsec) / 1e6;
                            g_click_pending_button = 0;
                            if (elapsed_ms <= xis_double_click_ms()) {
                                run_action(g_action_double, l->output, l->desktop, image, ev.xbutton.x_root, ev.xbutton.y_root);
                            } else {
                                /* Second click arrived too late to count as
                                 * a double: treat the first one as a single
                                 * (already timed out) and this one starts a
                                 * fresh pending click. */
                                const char *single = (button == Button1) ? g_action_left : (button == Button2) ? g_action_middle : g_action_right;
                                run_action(single, l->output, l->desktop, image, ev.xbutton.x_root, ev.xbutton.y_root);
                            }
                        } else {
                            /* A different button was already pending (rare:
                             * only happens if both clicks landed in the same
                             * XPending() batch) -- flush it as a single click
                             * before starting to track this one. */
                            if (g_click_pending_button) {
                                const char *pending_single = (g_click_pending_button == Button1) ? g_action_left
                                                            : (g_click_pending_button == Button2) ? g_action_middle
                                                            : g_action_right;
                                run_action(pending_single, g_click_pending_output, g_click_pending_desktop, g_click_pending_image, g_click_pending_x, g_click_pending_y);
                            }
                            g_click_pending_button = button;
                            clock_gettime(CLOCK_MONOTONIC, &g_click_pending_time);
                            snprintf(g_click_pending_output, sizeof(g_click_pending_output), "%s", l->output);
                            g_click_pending_desktop = l->desktop;
                            snprintf(g_click_pending_image, sizeof(g_click_pending_image), "%s", image);
                            g_click_pending_x = ev.xbutton.x_root;
                            g_click_pending_y = ev.xbutton.y_root;
                        }
                    }
                }
            }
        }

        if (g_click_pending_button) {
            struct timespec mono_now;
            clock_gettime(CLOCK_MONOTONIC, &mono_now);
            double elapsed_ms = (double)(mono_now.tv_sec - g_click_pending_time.tv_sec) * 1000.0 +
                                 (double)(mono_now.tv_nsec - g_click_pending_time.tv_nsec) / 1e6;
            if (elapsed_ms >= xis_double_click_ms()) {
                const char *single = (g_click_pending_button == Button1) ? g_action_left
                                    : (g_click_pending_button == Button2) ? g_action_middle
                                    : g_action_right;
                run_action(single, g_click_pending_output, g_click_pending_desktop, g_click_pending_image, g_click_pending_x, g_click_pending_y);
                g_click_pending_button = 0;
            }
        }

        int still_fading = 0;
        for (int i = 0; i < MAX_LAYERS; i++) {
            if (g_layers[i].in_use && g_layers[i].fading) {
                still_fading = 1;
                break;
            }
        }
        if (still_fading) {
            struct timespec tick_now;
            clock_gettime(CLOCK_MONOTONIC, &tick_now);
            for (int i = 0; i < MAX_LAYERS; i++) {
                if (g_layers[i].in_use) {
                    layer_fade_tick(&g_layers[i], &tick_now);
                }
            }
            XFlush(g_dpy);
        }

        now = time(NULL);
        for (int i = 0; i < MAX_LAYERS; i++) {
            if (g_layers[i].in_use && g_layers[i].next_switch > 0 && now >= g_layers[i].next_switch) {
                layer_advance(&g_layers[i], now);
                XFlush(g_dpy);
            }
        }

        if (now >= next_overlap_check) {
            check_layer_overlap();
            next_overlap_check = now + OVERLAP_CHECK_INTERVAL_SEC;
        }
    }

    for (int i = 0; i < MAX_LAYERS; i++) {
        if (g_layers[i].in_use) {
            destroy_layer(&g_layers[i]);
        }
    }
    close(listenfd);
    unlink(sockpath);
    XFreeGC(g_dpy, g_gc);
    XCloseDisplay(g_dpy);
    return 0;
}

int main(int argc, char **argv)
{
    Command cmd;
    if (parse_argv(argc, argv, &cmd) != 0) {
        usage(argv[0]);
        return 1;
    }

    const char *rundir = getenv("XDG_RUNTIME_DIR");
    if (!rundir || !*rundir) {
        rundir = "/tmp";
    }
    char sockpath[PATH_MAX];
    char lockpath[PATH_MAX];
    snprintf(sockpath, sizeof(sockpath), "%s/xisback.sock", rundir);
    snprintf(lockpath, sizeof(lockpath), "%s/xisback.lock", rundir);

    char configpath[PATH_MAX];
    const char *xdg_config = getenv("XDG_CONFIG_HOME");
    if (xdg_config && *xdg_config) {
        mkdir(xdg_config, 0700);
        snprintf(configpath, sizeof(configpath), "%s/xisback.conf", xdg_config);
    } else {
        const char *home = getenv("HOME");
        if (!home || !*home) {
            home = "/tmp";
        }
        char configdir[PATH_MAX - 64]; /* room for "/<name>.conf" after it */
        snprintf(configdir, sizeof(configdir), "%s/.config", home);
        mkdir(configdir, 0700);
        snprintf(configpath, sizeof(configpath), "%s/xisback.conf", configdir);
    }

    int lockfd = open(lockpath, O_CREAT | O_RDWR, 0600);
    if (lockfd < 0) {
        perror("xisback: open lock");
        return 1;
    }

    if (flock(lockfd, LOCK_EX | LOCK_NB) != 0) {
        close(lockfd);
        return run_as_client(sockpath, &cmd);
    }

    return run_as_daemon(sockpath, configpath, &cmd);
}
