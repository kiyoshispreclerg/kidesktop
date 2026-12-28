/* $XDG_CONFIG_HOME/kiwm.conf (fallback ~/.config/kiwm.conf) -- flat
 * key=value lines, '#' comments, same spirit as xisback/xispanel's config
 * files but simpler since kiwm has no nested panel/widget-style objects
 * to describe, just a handful of scalar settings. */
#include <limits.h>
#include "config.h"
#include "wm.h"
#include "keybind.h"
#include "../shared/xis_direction.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <errno.h>
#include <unistd.h>
#include <sys/stat.h>
#include "../shared/xis_safefile.h"

static void config_path(char *out, size_t outsz)
{
    const char *xdg_config = getenv("XDG_CONFIG_HOME");
    if (xdg_config && *xdg_config) {
        mkdir(xdg_config, 0700);
        snprintf(out, outsz, "%s/kiwm.conf", xdg_config);
        return;
    }

    const char *home = getenv("HOME");
    if (!home || !*home)
        home = "/tmp";
    char configdir[480];
    snprintf(configdir, sizeof(configdir), "%s/.config", home);
    mkdir(configdir, 0700);
    snprintf(out, outsz, "%s/kiwm.conf", configdir);
}

static void apply_builtin_defaults(void)
{
    wm.deco_bg_r = 0.0; wm.deco_bg_g = 0.0; wm.deco_bg_b = 0.0; wm.deco_bg_a = 1.0;
    wm.deco_fg_r = 1.0; wm.deco_fg_g = 1.0; wm.deco_fg_b = 1.0; wm.deco_fg_a = 1.0;
    /* No button fill by default: the glyphs sit straight on the titlebar.
     * A theme's colors file can still override these. */
    wm.btn_bg_active_r = wm.btn_bg_active_g = wm.btn_bg_active_b = wm.btn_bg_active_a = 0.0;
    wm.btn_bg_inactive_r = wm.btn_bg_inactive_g = wm.btn_bg_inactive_b = wm.btn_bg_inactive_a = 0.0;
    wm.hide_deco_on_maximize = false;
    wm.num_desktops = DEFAULT_NUM_DESKTOPS;
    wm.desktop_columns = 0;
    wm.desktop_rows = 1;
    wm.mod_key = MOD_META;
    wm.auto_switch_argb = true;
    wm.border_thickness = 0;
    wm.border_r = 0.0; wm.border_g = 0.0; wm.border_b = 0.0; wm.border_a = 1.0;
    wm.snap_threshold = 20;
    wm.side_zones = 1;
    wm.vertical_snap_by = 2;
    wm.snap_mod = 0;
    wm.side_zones_mod = 1;
    wm.vertical_snap_by_mod = 2;
    wm.live_snap_resize = false;
    wm.outline_width = 16;
    wm.outline_alpha = 0.3;
    wm.resize_grip = 12;
    wm.live_resize = true;
    wm.magnet_threshold = 10;
    wm.window_gap = 0;
    wm.capture_exclude_classes[0] = '\0';
    wm.gap_off_when_maximized = false;
    wm.link_resize_neighbors = false;
    wm.focus_follows_mouse = false;
    wm.shade_peek = false;
    wm.shade_peek_delay = 400;
    wm.focus_raise_on_release = false;
    wm.focus_fallback_global = true;
    wm.focus_stealing_prevention = FSP_NONE;
    wm.force_unflip = FORCE_UNFLIP_AUTO;
    wm.appmenu_command[0] = '\0';
    snprintf(wm.clipboard_command, sizeof(wm.clipboard_command), "%s",
             "xisserve --clipboard --for-window=%w --filter=auto --anchor-x=%x --anchor-y=%y --anchor-w=1 --anchor-h=0 --edge=top");
    wm.osd_enabled = true;
    wm.osd_live_preview_windows = false;
    wm.osd_live_preview_desktops = false;
    wm.osd_output_follows_pointer = false;
    wm.new_window_output = NEW_WINDOW_POINTER;
    wm.osd_mru_order = false;
    wm.osd_cover_switch = true;
    wm.osd_other_desktops = true;
    wm.osd_desktop_windows = true;
    wm.theme_path[0] = '\0'; /* no own theme: central theme, else built-in look */

    static const DecoElemKind default_layout[] = {
        DECO_ICON, DECO_TITLE, DECO_SHADE, DECO_MINIMIZE, DECO_MAXIMIZE, DECO_CLOSE
    };
    memcpy(wm.deco_layout, default_layout, sizeof(default_layout));
    wm.deco_layout_count = sizeof(default_layout) / sizeof(default_layout[0]);
}

/* "icon,title,shade,minimize,maximize,close,keep_above,keep_all_desktops"
 * (any subset, any order, kiwm.conf's titlebar_layout=) -> wm.deco_layout.
 * Unknown tokens are skipped with a warning rather than rejecting the
 * whole line, same spirit as the rest of this parser -- one bad token
 * shouldn't cost the reordering of everything else. Leaves the built-in
 * default in place (already applied by apply_builtin_defaults()) if the
 * key is missing or every token turns out invalid. */
static void parse_titlebar_layout(const char *val)
{
    DecoElemKind parsed[MAX_DECO_ELEMS];
    int n = 0;
    char buf[256];
    snprintf(buf, sizeof(buf), "%s", val);

    char *save = NULL;
    for (char *tok = strtok_r(buf, ",", &save); tok && n < MAX_DECO_ELEMS; tok = strtok_r(NULL, ",", &save)) {
        while (*tok == ' ' || *tok == '\t') tok++;
        size_t len = strlen(tok);
        while (len > 0 && (tok[len - 1] == ' ' || tok[len - 1] == '\t')) tok[--len] = '\0';

        if (strcmp(tok, "title") == 0 || strcmp(tok, "name") == 0) parsed[n++] = DECO_TITLE;
        else if (strcmp(tok, "icon") == 0) parsed[n++] = DECO_ICON;
        else if (strcmp(tok, "shade") == 0) parsed[n++] = DECO_SHADE;
        else if (strcmp(tok, "minimize") == 0) parsed[n++] = DECO_MINIMIZE;
        else if (strcmp(tok, "maximize") == 0) parsed[n++] = DECO_MAXIMIZE;
        else if (strcmp(tok, "close") == 0) parsed[n++] = DECO_CLOSE;
        else if (strcmp(tok, "keep_above") == 0) parsed[n++] = DECO_KEEP_ABOVE;
        else if (strcmp(tok, "keep_all_desktops") == 0) parsed[n++] = DECO_KEEP_ALL_DESKTOPS;
        else if (strcmp(tok, "appmenu") == 0) parsed[n++] = DECO_APPMENU;
        else if (strcmp(tok, "clipboard") == 0) parsed[n++] = DECO_CLIPBOARD;
        else
            fprintf(stderr, "kiwm: config: skipping unknown titlebar_layout element '%s'\n", tok);
    }

    if (n == 0) {
        fprintf(stderr, "kiwm: config: titlebar_layout had no valid elements, keeping default\n");
        return;
    }
    memcpy(wm.deco_layout, parsed, sizeof(DecoElemKind) * (size_t)n);
    wm.deco_layout_count = n;
}

/* "#rrggbb" or "#rrggbbaa" (leading '#' optional) -> 0..1 doubles,
 * Cairo's native range. */
static bool parse_hex_color(const char *s, double *r, double *g, double *b, double *a)
{
    if (s[0] == '#')
        s++;

    /* #rrggbb or #rrggbbaa -- the alpha is optional and defaults to fully
     * opaque, so every color written before it existed keeps meaning
     * exactly what it did. */
    unsigned int ri, gi, bi, ai = 255;
    int n = sscanf(s, "%2x%2x%2x%2x", &ri, &gi, &bi, &ai);
    if (n < 3)
        return false;
    if (n == 3)
        ai = 255;

    *r = ri / 255.0;
    *g = gi / 255.0;
    *b = bi / 255.0;
    if (a)
        *a = ai / 255.0;
    return true;
}

/* parse_hex_color(), plus "none" (or an empty value) for fully
 * transparent. */
static bool parse_color_or_none(const char *s, double *r, double *g, double *b, double *a)
{
    if (!s[0] || strcasecmp(s, "none") == 0) {
        *r = *g = *b = *a = 0.0;
        return true;
    }
    return parse_hex_color(s, r, g, b, a);
}

static uint16_t parse_mod(const char *s, uint16_t fallback)
{
    if (strcasecmp(s, "alt") == 0)
        return MOD_ALT;
    if (strcasecmp(s, "meta") == 0 || strcasecmp(s, "super") == 0)
        return MOD_META;
    fprintf(stderr, "kiwm: config: unknown modifier '%s' (expected alt or meta), keeping current value\n", s);
    return fallback;
}

/* Same as parse_mod(), but empty means "disabled" (0, which never matches
 * a real ev->state) instead of falling back to whatever was there before
 * -- kiwm.conf's snap_mod= is unset by default, and unsetting it back to
 * empty has to actually turn the feature off again, not just leave it
 * however it last was. */
static uint16_t parse_mod_opt(const char *s, uint16_t fallback)
{
    if (s[0] == '\0')
        return 0;
    if (strcasecmp(s, "alt") == 0)
        return MOD_ALT;
    if (strcasecmp(s, "meta") == 0 || strcasecmp(s, "super") == 0)
        return MOD_META;
    fprintf(stderr, "kiwm: config: unknown snap_mod '%s' (expected alt, meta, or empty), keeping current value\n", s);
    return fallback;
}

/* none/low/normal/high/extreme -> FocusStealingPrevention. Named after
 * kwin's own five levels, since that is the vocabulary anyone configuring
 * this already has. */
static int parse_focus_prevention(const char *s, int fallback)
{
    if (strcasecmp(s, "none") == 0)    return FSP_NONE;
    if (strcasecmp(s, "low") == 0)     return FSP_LOW;
    if (strcasecmp(s, "normal") == 0)  return FSP_NORMAL;
    if (strcasecmp(s, "high") == 0)    return FSP_HIGH;
    if (strcasecmp(s, "extreme") == 0) return FSP_EXTREME;
    fprintf(stderr, "kiwm: config: unknown focus_stealing_prevention '%s' (expected none, low, "
                    "normal, high or extreme), keeping current value\n", s);
    return fallback;
}

/* never/always/auto -> ForceUnflip. */
static int parse_force_unflip(const char *s, int fallback)
{
    if (strcasecmp(s, "never") == 0)  return FORCE_UNFLIP_NEVER;
    if (strcasecmp(s, "always") == 0) return FORCE_UNFLIP_ALWAYS;
    if (strcasecmp(s, "auto") == 0)   return FORCE_UNFLIP_AUTO;
    fprintf(stderr, "kiwm: config: unknown force_unflip '%s' (expected never, always or auto), "
                    "keeping current value\n", s);
    return fallback;
}

static void write_default_config(const char *path)
{
    char sf_tmp[PATH_MAX + 8];
    xis_write_tmpname(path, sf_tmp, sizeof(sf_tmp));
    FILE *f = xis_write_open(sf_tmp, path);
    if (!f) {
        fprintf(stderr, "kiwm: could not write default config to %s: %s\n", path, strerror(errno));
        return;
    }
    fprintf(f,
        "# kiwm configuration.\n"
        "#\n"
        "# Lines are key=value; '#' starts a comment. Missing keys keep\n"
        "# kiwm's built-in defaults (the values already written below).\n"
        "# See kiwm/PROTOCOL.md for the per-output virtual desktop protocol\n"
        "# this feeds into, and kiwm-kicomp-projeto.md for the overall design.\n"
        "\n"
        "# Fallback decoration colors, used only when the theme PNG\n"
        "# (the theme's bg.png, or $KIWM_DECO_BG) can't be loaded.\n"
        "# Every color here takes #rrggbb or #rrggbbaa; the alpha is real on\n"
        "# an ARGB window, i.e. once a compositor is running.\n"
        "deco_bg=#000000\n"
        "deco_fg=#ffffff\n"
        "\n"
        "# Fill behind the titlebar buttons drawn without a btns.png sprite,\n"
        "# for focused and unfocused windows. none (the default) shows just\n"
        "# the glyphs over the titlebar. A theme's colors file overrides these.\n"
        "button_bg_active=none\n"
        "button_bg_inactive=none\n"
        "\n"
        "# Keep window decoration visible while maximized (0 = hidden, 1 = visible).\n"
        "hide_deco_on_maximize=0\n"
        "\n"
        "# Virtual desktops per output.\n"
        "num_desktops=4\n"
        "\n"
        "# The shape those desktops are arranged in: what the Meta+Tab\n"
        "# desktop switcher draws, what the horizontal/vertical desktop\n"
        "# shortcuts move through, and what kiwm publishes as\n"
        "# _NET_DESKTOP_LAYOUT so a pager (xispanel's, say) draws the same\n"
        "# grid without being configured separately. Numbering is row-major\n"
        "# from the top-left. Either may be 0, meaning \"as many as\n"
        "# num_desktops needs\"; the default (0 columns, 1 row) is the\n"
        "# single row of desktops kiwm has always had.\n"
        "desktop_columns=0\n"
        "desktop_rows=1\n"
        "\n"
        "# The one modifier kiwm claims for its mouse gestures: hold it and\n"
        "# drag anywhere on a window to move it, right-drag to resize it.\n"
        "# Also what \"ModKey\" means in the key_* shortcuts further down, which\n"
        "# is how the window-control defaults follow this setting. alt or meta;\n"
        "# meta by default, so alt stays free for applications.\n"
        "mod_key=meta\n"
        "\n"
        "# Left/right/bottom decoration border thickness in pixels (0 = no\n"
        "# border, just the titlebar). No theming yet, just a flat color.\n"
        "border_thickness=0\n"
        "border_color=#000000\n"
        "\n"
        "# How close (in pixels) the pointer must get to an output's usable-\n"
        "# area edge, while dragging a window by its titlebar or via\n"
        "# mod_key-drag, to snap it there (top = maximize, left/right =\n"
        "# half-width, like Windows 7/kwin). 0 disables snapping.\n"
        "snap_threshold=20\n"
        "\n"
        "# How many stacked rows a left/right edge snap divides the usable\n"
        "# area's height into (default 1: one row, a snapped window fills the\n"
        "# full height). 2 lets two windows stack on the same side, each\n"
        "# taking half the height; 3 divides it three ways, and so on. Which\n"
        "# row a drag lands in follows the pointer's height along the edge.\n"
        "# A keyboard tile (key_tile_left=/key_tile_right=) always uses the\n"
        "# full height, regardless of this.\n"
        "side_zones=1\n"
        "\n"
        "# How many columns a left/right edge snap divides the usable area's\n"
        "# width into (default 2: half-width, like Windows 7/kwin). 3 gives a\n"
        "# third of the width, 4 a quarter, and so on. Only the leftmost and\n"
        "# rightmost column are ever reachable by dragging to an edge -- this\n"
        "# only changes how wide a side snap is, not how many drag positions\n"
        "# exist.\n"
        "vertical_snap_by=2\n"
        "\n"
        "# A second side_zones=/vertical_snap_by= pair, used instead of the\n"
        "# ones above while this modifier is held during a drag towards a\n"
        "# left/right edge (values: alt or meta; empty, the default, disables\n"
        "# this entirely). Lets you keep an everyday grid (say, halves) and\n"
        "# reach a denser one (say, thirds) on demand, without a keyboard\n"
        "# shortcut per size.\n"
        "snap_mod=\n"
        "side_zones_mod=1\n"
        "vertical_snap_by_mod=2\n"
        "\n"
        "# Whether an edge snap resizes the window while you drag it (1), or\n"
        "# just outlines where it will land and applies that size when you\n"
        "# release the button (0, the default).\n"
        "live_snap_resize=0\n"
        "\n"
        "# Thickness, in pixels, of the outline drawn around a window kiwm is\n"
        "# pointing at without moving it yet -- the snap preview above, and\n"
        "# the switcher with osd_live_preview_windows=0. Straddles the edge,\n"
        "# half outside and half in.\n"
        "outline_width=16\n"
        "\n"
        "# With a compositor running the outline is a filled rectangle in the\n"
        "# theme color instead of a band -- this is how opaque it is (0..1).\n"
        "outline_alpha=0.3\n"
        "\n"
        "# Thickness, in pixels, of the invisible resize ring around a\n"
        "# window: a plain click in it resizes instead of going to whatever\n"
        "# is under it -- from a corner where two edges meet, along one axis\n"
        "# on an edge. The ring sits entirely outside the window, so it\n"
        "# costs the application nothing and all four edges are the same\n"
        "# thickness. Works with or without a visible border. 0 disables it\n"
        "# (resizing then needs the modifier drag).\n"
        "resize_grip=12\n"
        "\n"
        "# Whether resizing changes the window as you drag (1, the default),\n"
        "# or just outlines the size it is heading for and resizes for real\n"
        "# when you release the button (0). Applies to every resize: the grip\n"
        "# above, a modifier-drag, or the application asking for one.\n"
        "live_resize=1\n"
        "\n"
        "# How close (in pixels) a dragged window's edge must get to another\n"
        "# window's edge (decoration included) or to the screen edge before it\n"
        "# snaps flush against it, gap-free -- just a position nudge, not a\n"
        "# tiling snap like snap_threshold above. 0 disables it.\n"
        "magnet_threshold=10\n"
        "\n"
        "# Empty space (in pixels) left around maximized and tiled windows:\n"
        "# from the screen edges, from docks/panels and between tiles.\n"
        "# 0 (the default) keeps them flush against everything.\n"
        "window_gap=0\n"
        "\n"
        "# Windows kept out of screen captures from the moment they appear:\n"
        "# comma-separated WM_CLASS names (instance or class, any case). The\n"
        "# mark (_KIWM_CAPTURE_EXCLUDE) is set before the window is mapped, so\n"
        "# it is there for its first frame; its dialogs inherit it. The window\n"
        "# menu's \"Hide from screen capture\" sets and clears the same mark.\n"
        "#capture_exclude_classes=keepassxc,Signal\n"
        "\n"
        "# 1 turns window_gap off (as if it were 0) on an output while a window\n"
        "# is maximized there: tiles, maximized windows and a panel that\n"
        "# floats by it all go flush. 0 (default) keeps the gap regardless.\n"
        "gap_off_when_maximized=0\n"
        "\n"
        "# While resizing a window, also resize whatever's touching the edge\n"
        "# being dragged (within 1px), oppositely, so both stay touching --\n"
        "# shrinking one grows its neighbor and vice versa. Same-output only.\n"
        "# Off by default: a resize behaves exactly like before unless you\n"
        "# turn this on.\n"
        "link_resize_neighbors=0\n"
        "\n"
        "# How much kiwm trusts a window that asks for focus without the user\n"
        "# having asked for it -- a window mapping itself into focus, or an\n"
        "# application sending _NET_ACTIVE_WINDOW for one of its own windows.\n"
        "# Anything you do yourself (clicking a window, the switcher, the\n"
        "# window menu, a taskbar activating a window) is never affected.\n"
        "#   none    - focus whatever asks (the default, kiwm's behavior so far)\n"
        "#   low     - honor only a window's explicit \"don't focus me\"\n"
        "#   normal  - also refuse a window you interacted with less recently\n"
        "#             than the focused one\n"
        "#   high    - also refuse any application other than the one you are in\n"
        "#   extreme - no application ever takes focus on its own\n"
        "# A refused window still appears; it just doesn't take the keyboard,\n"
        "# and is flagged as demanding attention so a taskbar highlights it.\n"
        "focus_stealing_prevention=none\n"
        "\n"
        "# Repainting what a fullscreen window leaves behind when it loses\n"
        "# focus. Without a compositor the X server page-flips a topmost,\n"
        "# unobscured window that covers a whole output straight to the\n"
        "# scanout, and \"unflips\" by copying that last video frame into the\n"
        "# screen pixmap -- which lands *after* the restack and wipes the\n"
        "# repaint kiwm just asked the uncovered windows for, leaving the\n"
        "# panel showing the game's or the video's pixels. kiwm therefore\n"
        "# re-sends the exposes 150ms and 500ms later, once the unflip has\n"
        "# certainly settled.\n"
        "#   auto   = do that only when nothing else is repairing the screen:\n"
        "#            no compositor is running and the server has Present\n"
        "#            (i.e. it can page-flip at all). The default.\n"
        "#   always = always send the two extra rounds.\n"
        "#   never  = immediate round only; trust the server's single unflip.\n"
        "force_unflip=auto\n"
        "\n"
        "# What the titlebar's appmenu button runs (the appmenu element of\n"
        "# titlebar_layout=). kiwm has no DBus of its own on purpose -- it\n"
        "# hands the exported menu to something that already speaks\n"
        "# DBusMenu, passing %%w (the window id, decimal) and %%x/%%y (root\n"
        "# coordinates just under the button). Empty (the default) means no\n"
        "# appmenu button at all, however titlebar_layout= is written; the\n"
        "# button is also hidden on windows that export no menu.\n"
        "#   appmenu_command=xisserve --menu %%w %%x %%y\n"
        "appmenu_command=\n"
        "\n"
        "# What the titlebar's clipboard button runs (the clipboard element of\n"
        "# titlebar_layout=): the window's clipboard history (kimemory), with\n"
        "# the same %%w/%%x/%%y as appmenu_command=. The default opens\n"
        "# xisserve's clipboard page under the button, filtered to that window\n"
        "# (--filter=auto: that window's own items, else its document's, else\n"
        "# its program's; the page's tabs switch between those). Empty hides\n"
        "# the button.\n"
        "clipboard_command=xisserve --clipboard --for-window=%%w --filter=auto --anchor-x=%%x --anchor-y=%%y --anchor-w=1 --anchor-h=0 --edge=top\n"
        "\n"
        "# Raise+focus a window just by moving the pointer into it, instead\n"
        "# of requiring a click (0 = click-to-focus, the default; 1 =\n"
        "# focus-follows-mouse/\"sloppy focus\").\n"
        "focus_follows_mouse=0\n"
        "\n"
        "# A shaded (rolled-up) window unrolls while the pointer rests on its\n"
        "# titlebar and rolls back up the moment the pointer leaves the\n"
        "# window. shade_peek_delay is how long the pointer must rest first\n"
        "# (milliseconds, 0-5000). Shading or unshading it yourself while it\n"
        "# is unrolled this way settles it: the shade button/wheel down keeps\n"
        "# it open, wheel up rolls it up at once.\n"
        "shade_peek=0\n"
        "shade_peek_delay=400\n"
        "\n"
        "# Raise+focus a window clicked on its content only when the button\n"
        "# is released, not when it is pressed -- and not at all if that\n"
        "# press started a drag-and-drop, so something can be dragged out of\n"
        "# a window behind others and dropped on the one in front without\n"
        "# either changing place or focus (0 = raise on press, the default).\n"
        "# Titlebar clicks and ModKey drags always act on press.\n"
        "focus_raise_on_release=0\n"
        "\n"
        "# When the focused window closes or minimizes, where focus goes:\n"
        "# 1 (default) back to the most recently focused window overall,\n"
        "# whichever screen it is on; 0 to the most recently focused\n"
        "# window on the same screen only.\n"
        "focus_fallback_global=1\n"
        "\n"
        "# Show a themed on-screen overlay while holding key_window_next's\n"
        "# shortcut (window list) or key_desktop_next's (per-output desktop\n"
        "# grid) -- Alt+Tab and ModKey+Tab by default -- only switching\n"
        "# once the modifier is released -- like a real Alt+Tab -- instead of\n"
        "# switching immediately on every Tab press. Escape cancels without\n"
        "# switching. 1 = on (default), 0 = the original immediate-switch\n"
        "# behavior, no overlay at all.\n"
        "osd_enabled=1\n"
        "\n"
        "# Whether an overlay applies each step live (raise+focus the\n"
        "# highlighted window, or switch to the highlighted desktop) instead\n"
        "# of only once on release. 0 (default) leaves everything untouched\n"
        "# until you decide, and Escape reverts to nothing having changed;\n"
        "# 1 previews live, and Escape goes back to whatever was active when\n"
        "# the hold started. Separate for the two switchers -- previewing a\n"
        "# window raises and focuses it, which is a lot more disruptive than\n"
        "# previewing a desktop. Ignored when osd_enabled=0.\n"
        "osd_live_preview_windows=0\n"
        "osd_live_preview_desktops=0\n"
        "\n"
        "# Which output an overlay opens on (and lists/cycles the windows or\n"
        "# desktops of) -- 0 (default) uses the currently focused window's\n"
        "# output (falling back to the pointer's output only if nothing is\n"
        "# focused, same as before this existed); 1 always uses whichever\n"
        "# output the pointer is on right when the hold starts. Not the same\n"
        "# as focus_follows_mouse= -- this only picks which screen Alt+Tab/\n"
        "# Meta+Tab themselves act on, never what receives keyboard input.\n"
        "osd_output_follows_pointer=0\n"
        "\n"
        "# Which output a new window opens on when it did not ask for a\n"
        "# position (most windows): 'pointer' (the default: whichever output\n"
        "# the mouse is on when the window appears), 'primary', or 'largest'\n"
        "# (the biggest output by area). Dialogs and other transients always\n"
        "# open on their parent's output regardless.\n"
        "new_window_output=pointer\n"
        "\n"
        "# Order the window switcher lists windows in: 'list' (the default,\n"
        "# kiwm's own client order) or 'mru' (most recently used first, so a\n"
        "# single Tab flips to the previous window).\n"
        "osd_order=list\n"
        "\n"
        "# Draw the windows of each desktop inside its square in the desktop\n"
        "# switcher, as little rectangles at their real (scaled down)\n"
        "# geometry -- the same picture xispanel's pager widget draws with\n"
        "# show_windows=yes. 1 = on (default), 0 = plain numbered squares.\n"
        "osd_desktop_windows=1\n"
        "\n"
        "# Theme folder (bg.png/bg.slice, btns.png/btns.slice, colors -- see\n"
        "# kiwm/README or themes/kiyoshi/ itself for the file formats).\n"
        "# Resolved the same way kiwm looks for its own binary-relative\n"
        "# files: tried as ../<theme>, ./<theme> and plain <theme>.\n"
        "theme=\n"
        "\n"
        "# Titlebar element order, left to right, comma-separated. Available:\n"
        "# icon, title, shade, minimize, maximize (also serves as \"restore\"\n"
        "# once a window is maximized, same slot), close, keep_above,\n"
        "# keep_all_desktops, appmenu (the application's exported menu --\n"
        "# needs appmenu_command=, and only shown on windows that\n"
        "# export one), clipboard (the window's clipboard history, see\n"
        "# clipboard_command=). \"title\" is the only flexible element -- it takes\n"
        "# whatever width the fixed-size ones (everything else, one BUTTON_W\n"
        "# each) don't use, wherever it falls in the order.\n"
        "titlebar_layout=icon,title,shade,minimize,maximize,close\n"
        "\n");
    /* Generated from keybind.c's own table, so the shipped file always
     * lists exactly the shortcuts this build actually has. */
    keybind_write_default_config(f);
    xis_write_commit(f, sf_tmp, path, xis_check_conf_clean);
    fprintf(stderr, "kiwm: no config found, wrote defaults to %s\n", path);
}

static void load_config_file(void)
{
    apply_builtin_defaults();

    char path[512];
    config_path(path, sizeof(path));

    if (!xis_file_or_backup_exists(path))
        write_default_config(path);

    FILE *f = xis_fopen_read(path, xis_check_usable);
    if (!f) {
        fprintf(stderr, "kiwm: could not read config %s: %s (using built-in defaults)\n", path, strerror(errno));
        return;
    }

    char line[256];
    while (fgets(line, sizeof(line), f)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r'))
            line[--len] = 0;

        char *p = line;
        while (*p == ' ' || *p == '\t')
            p++;
        if (*p == '\0' || *p == '#')
            continue;

        char *eq = strchr(p, '=');
        if (!eq) {
            fprintf(stderr, "kiwm: config: skipping malformed line: '%s'\n", line);
            continue;
        }
        *eq = '\0';
        char *key = p;
        char *val = eq + 1;

        size_t klen = strlen(key);
        while (klen > 0 && (key[klen - 1] == ' ' || key[klen - 1] == '\t'))
            key[--klen] = '\0';
        while (*val == ' ' || *val == '\t')
            val++;

        if (strcmp(key, "deco_bg") == 0) {
            if (*val && !parse_hex_color(val, &wm.deco_bg_r, &wm.deco_bg_g, &wm.deco_bg_b, &wm.deco_bg_a))
                fprintf(stderr, "kiwm: config: invalid deco_bg '%s' (expected #rrggbb or #rrggbbaa)\n", val);
        } else if (strcmp(key, "deco_fg") == 0) {
            if (*val && !parse_hex_color(val, &wm.deco_fg_r, &wm.deco_fg_g, &wm.deco_fg_b, &wm.deco_fg_a))
                fprintf(stderr, "kiwm: config: invalid deco_fg '%s' (expected #rrggbb or #rrggbbaa)\n", val);
        } else if (strcmp(key, "button_bg_active") == 0) {
            if (!parse_color_or_none(val, &wm.btn_bg_active_r, &wm.btn_bg_active_g,
                                     &wm.btn_bg_active_b, &wm.btn_bg_active_a))
                fprintf(stderr, "kiwm: config: invalid button_bg_active '%s' (expected #rrggbb, #rrggbbaa or none)\n", val);
        } else if (strcmp(key, "button_bg_inactive") == 0) {
            if (!parse_color_or_none(val, &wm.btn_bg_inactive_r, &wm.btn_bg_inactive_g,
                                     &wm.btn_bg_inactive_b, &wm.btn_bg_inactive_a))
                fprintf(stderr, "kiwm: config: invalid button_bg_inactive '%s' (expected #rrggbb, #rrggbbaa or none)\n", val);
        } else if (strcmp(key, "hide_deco_on_maximize") == 0) {
            wm.hide_deco_on_maximize = atoi(val) != 0;
        } else if (strcmp(key, "num_desktops") == 0) {
            int n = atoi(val);
            if (n < 1) n = 1;
            if (n > MAX_DESKTOPS) n = MAX_DESKTOPS;
            wm.num_desktops = n;
        } else if (strcmp(key, "desktop_columns") == 0) {
            int n = atoi(val);
            if (n < 0) n = 0;
            if (n > MAX_DESKTOPS) n = MAX_DESKTOPS;
            wm.desktop_columns = n;
        } else if (strcmp(key, "desktop_rows") == 0) {
            int n = atoi(val);
            if (n < 0) n = 0;
            if (n > MAX_DESKTOPS) n = MAX_DESKTOPS;
            wm.desktop_rows = n;
        } else if (strcmp(key, "mod_key") == 0) {
            wm.mod_key = parse_mod(val, wm.mod_key);
        } else if (strcmp(key, "mod_cycle") == 0 || strcmp(key, "mod_control") == 0) {
            /* Pre-merge spelling: kiwm had two gesture modifiers that were
             * only ever tested together, and one config file could set
             * both. Whichever line comes last wins, which is the best a
             * two-into-one migration can do -- so say what happened rather
             * than silently keeping half of it. */
            fprintf(stderr, "kiwm: config: %s= is obsolete, use mod_key= (taking '%s' as mod_key)\n",
                    key, val);
            wm.mod_key = parse_mod(val, wm.mod_key);
        } else if (strcmp(key, "border_thickness") == 0) {
            int n = atoi(val);
            wm.border_thickness = n < 0 ? 0 : n;
        } else if (strcmp(key, "border_color") == 0) {
            if (*val && !parse_hex_color(val, &wm.border_r, &wm.border_g, &wm.border_b, &wm.border_a))
                fprintf(stderr, "kiwm: config: invalid border_color '%s' (expected #rrggbb or #rrggbbaa)\n", val);
        } else if (strcmp(key, "snap_threshold") == 0) {
            int n = atoi(val);
            wm.snap_threshold = n < 0 ? 0 : n;
        } else if (strcmp(key, "side_zones") == 0) {
            int n = atoi(val);
            wm.side_zones = n < 1 ? 1 : n;
        } else if (strcmp(key, "vertical_snap_by") == 0) {
            int n = atoi(val);
            wm.vertical_snap_by = n < 1 ? 1 : n;
        } else if (strcmp(key, "snap_mod") == 0) {
            wm.snap_mod = parse_mod_opt(val, wm.snap_mod);
        } else if (strcmp(key, "side_zones_mod") == 0) {
            int n = atoi(val);
            wm.side_zones_mod = n < 1 ? 1 : n;
        } else if (strcmp(key, "vertical_snap_by_mod") == 0) {
            int n = atoi(val);
            wm.vertical_snap_by_mod = n < 1 ? 1 : n;
        } else if (strcmp(key, "live_snap_resize") == 0) {
            wm.live_snap_resize = atoi(val) != 0;
        } else if (strcmp(key, "outline_width") == 0) {
            int n = atoi(val);
            if (n < 1) n = 1;
            if (n > MAX_OUTLINE_WIDTH) n = MAX_OUTLINE_WIDTH;
            wm.outline_width = n;
        } else if (strcmp(key, "outline_alpha") == 0) {
            double a = atof(val);
            if (a < 0.0) a = 0.0;
            if (a > 1.0) a = 1.0;
            wm.outline_alpha = a;
        } else if (strcmp(key, "resize_grip") == 0) {
            int n = atoi(val);
            if (n < 0) n = 0;
            if (n > MAX_RESIZE_GRIP) n = MAX_RESIZE_GRIP;
            wm.resize_grip = n;
        } else if (strcmp(key, "live_resize") == 0) {
            wm.live_resize = atoi(val) != 0;
        } else if (strcmp(key, "magnet_threshold") == 0) {
            int n = atoi(val);
            wm.magnet_threshold = n < 0 ? 0 : n;
        } else if (strcmp(key, "window_gap") == 0) {
            int n = atoi(val);
            if (n < 0) n = 0;
            if (n > MAX_WINDOW_GAP) n = MAX_WINDOW_GAP;
            wm.window_gap = n;
        } else if (strcmp(key, "capture_exclude_classes") == 0) {
            snprintf(wm.capture_exclude_classes, sizeof(wm.capture_exclude_classes), "%s", val);
        } else if (strcmp(key, "gap_off_when_maximized") == 0) {
            wm.gap_off_when_maximized = atoi(val) != 0;
        } else if (strcmp(key, "link_resize_neighbors") == 0) {
            wm.link_resize_neighbors = atoi(val) != 0;
        } else if (strcmp(key, "auto_switch_argb") == 0) {
            wm.auto_switch_argb = atoi(val) != 0;
        } else if (strcmp(key, "focus_follows_mouse") == 0) {
            wm.focus_follows_mouse = atoi(val) != 0;
        } else if (strcmp(key, "shade_peek") == 0) {
            wm.shade_peek = atoi(val) != 0;
        } else if (strcmp(key, "shade_peek_delay") == 0) {
            int n = atoi(val);
            wm.shade_peek_delay = n < 0 ? 0 : n > 5000 ? 5000 : n;
        } else if (strcmp(key, "focus_raise_on_release") == 0) {
            wm.focus_raise_on_release = atoi(val) != 0;
        } else if (strcmp(key, "focus_fallback_global") == 0) {
            wm.focus_fallback_global = atoi(val) != 0;
        } else if (strcmp(key, "appmenu_command") == 0) {
            snprintf(wm.appmenu_command, sizeof(wm.appmenu_command), "%s", val);
        } else if (strcmp(key, "clipboard_command") == 0) {
            snprintf(wm.clipboard_command, sizeof(wm.clipboard_command), "%s", val);
        } else if (strcmp(key, "focus_stealing_prevention") == 0) {
            wm.focus_stealing_prevention = parse_focus_prevention(val, wm.focus_stealing_prevention);
        } else if (strcmp(key, "force_unflip") == 0) {
            wm.force_unflip = parse_force_unflip(val, wm.force_unflip);
        } else if (strcmp(key, "osd_enabled") == 0) {
            wm.osd_enabled = atoi(val) != 0;
        } else if (strcmp(key, "osd_live_preview") == 0) {
            /* Pre-split spelling: sets both. */
            wm.osd_live_preview_windows = wm.osd_live_preview_desktops = atoi(val) != 0;
        } else if (strcmp(key, "osd_live_preview_windows") == 0) {
            wm.osd_live_preview_windows = atoi(val) != 0;
        } else if (strcmp(key, "osd_live_preview_desktops") == 0) {
            wm.osd_live_preview_desktops = atoi(val) != 0;
        } else if (strcmp(key, "osd_cover_switch") == 0) {
            wm.osd_cover_switch = atoi(val) != 0;
        } else if (strcmp(key, "osd_other_desktops") == 0) {
            wm.osd_other_desktops = atoi(val) != 0;
        } else if (strcmp(key, "osd_order") == 0) {
            if (strcasecmp(val, "mru") == 0)
                wm.osd_mru_order = true;
            else if (strcasecmp(val, "list") == 0)
                wm.osd_mru_order = false;
            else
                fprintf(stderr, "kiwm: config: unknown osd_order '%s' (expected list or mru)\n", val);
        } else if (strcmp(key, "osd_desktop_windows") == 0) {
            wm.osd_desktop_windows = atoi(val) != 0;
        } else if (strcmp(key, "osd_output_follows_pointer") == 0) {
            wm.osd_output_follows_pointer = atoi(val) != 0;
        } else if (strcmp(key, "new_window_output") == 0) {
            if (strcasecmp(val, "pointer") == 0)
                wm.new_window_output = NEW_WINDOW_POINTER;
            else if (strcasecmp(val, "largest") == 0)
                wm.new_window_output = NEW_WINDOW_LARGEST;
            else
                wm.new_window_output = NEW_WINDOW_POINTER;
        } else if (strcmp(key, "theme") == 0) {
            snprintf(wm.theme_path, sizeof(wm.theme_path), "%s", val);
        } else if (strcmp(key, "titlebar_layout") == 0) {
            parse_titlebar_layout(val);
        } else if (keybind_config_set(key, val)) {
            /* key_* shortcut: recorded by keybind.c, resolved to an actual
             * keycode later in keybind_init() (needs the X connection,
             * which doesn't exist yet at config_load() time). */
        } else {
            fprintf(stderr, "kiwm: config: skipping unknown key '%s'\n", key);
        }
    }
    fclose(f);
}

/* RTL (see shared/xis_direction.h): the titlebar reads from the right, so
 * titlebar_layout= is mirrored as it's read -- what the config lists
 * first lands on the right edge, the left-hand buttons move to the right
 * and vice versa. kiwm.conf stays written in the user's own reading
 * order; nothing downstream (compute_deco_layout(), hit-testing) needs to
 * know, it all just walks wm.deco_layout left to right. */
void config_load(void)
{
    load_config_file();

    if (xis_direction_is_rtl()) {
        for (int i = 0, j = wm.deco_layout_count - 1; i < j; i++, j--) {
            DecoElemKind t = wm.deco_layout[i];
            wm.deco_layout[i] = wm.deco_layout[j];
            wm.deco_layout[j] = t;
        }
    }
}
