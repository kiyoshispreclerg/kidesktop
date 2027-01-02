/*
 * tasklist widget - one button per top-level window from
 * _NET_CLIENT_LIST, refreshed by polling every ~800ms (on_tick) --
 * simple and reliably correct, and at this rate cheap enough that
 * reacting to PropertyNotify instead wouldn't be a meaningful resource
 * win, just more plumbing.
 *
 * "wide" mode draws icon+title (Windows XP style); "compact" draws icon
 * only (Windows 7 style). Both share the same btn_x/btn_w geometry array,
 * computed once per measure() (called from panel_layout() right before
 * every repaint) and reused by paint() and on_button() so hit-testing and
 * drawing can never disagree about where a button actually is.
 *
 * Right-click opens a per-window context menu (minimize/maximize/move/
 * close/pin) via the generic panel_menu_open(). "Pin" (Fixar) keeps an
 * app in the tasklist independent of whether it's currently running --
 * see PinnedApp/TaskEntry::is_placeholder below for how a pinned-but-not-
 * running app is shown/launched, and tasklist_persist_pinned() for how
 * the pinned list survives a restart (a `fixed_list=<file>` sidecar next
 * to xispanel.conf, auto-created on first pin -- see that function's doc
 * comment).
 */
#include "../xispanel.h"
#include "../../shared/xis_desktop_actions.h"
#include "../../shared/xis_namespace.h"
#include "../../shared/xis_spawn.h"

#include <X11/Xlib.h>
#include <X11/Xatom.h>

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "../../shared/xis_safefile.h"

#define MAX_TASKS 64
/* Mid-drag autoscroll over an arrow: delay before the first step (so
 * passing over an arrow does nothing), then the step period. */
#define TASKLIST_DRAG_SCROLL_DELAY_MS 350
#define TASKLIST_DRAG_SCROLL_MS 250
/* Cap on how many members a grouped button's Button1 pick-list or Button3
 * per-window-submenu tree actually lists -- see tasklist_on_button()'s
 * grouped handling. TASKLIST_GROUP_MENU_ITEM_CAP sizes the flat items[]/
 * depth[] arrays the Button3 tree needs: one title row per member plus
 * its own action/jumplist/container rows (TASKLIST_ACTION_ITEMS_CAP --
 * see tasklist_build_action_items()). */
#define TASKLIST_GROUP_MENU_MAX_MEMBERS 20
/* Container targets listed in a context menu's "Abrir em container"
 * submenu (anon + existing namespaces + one per configured type, from
 * xis_spawn_ns_targets()). */
#define TASKLIST_MAX_NS_TARGETS 48
/* Flat rows one real window's action menu can take: 8 fixed + mute +
 * jumplist section (2 separators + 6 actions + 6 recents) + container
 * section (separator + parent + targets + separator before the types). */
#define TASKLIST_ACTION_ITEMS_CAP (8 + 1 + 14 + 2 + TASKLIST_MAX_NS_TARGETS + 1)
#define TASKLIST_GROUP_MENU_ITEM_CAP (TASKLIST_GROUP_MENU_MAX_MEMBERS * (1 + TASKLIST_ACTION_ITEMS_CAP))
#define TASKLIST_BTN_GAP 3
#define TASKLIST_WIDE_MAXW 180
/* Floor a wide-mode (title-showing) button can be shrunk down to when
 * tasklist_layout_visible() squeezes the visible set to fit one more task
 * instead of leaving unused space -- see tasklist_slot_min_w(). Icon-only
 * (compact=yes) and placeholder buttons never shrink below their own
 * fixed square size (the panel's own thickness) regardless of this. */
#define TASKLIST_SHRINK_MIN_WIDE 120
#define TASKLIST_ARROW_W 14
#define TASKLIST_ARROW_GAP 4
/* Urgent-task hover-blink: half-period (2fps = 500ms on, 500ms off) and how
 * often on_tick() re-runs while any task is urgent, fast enough for the
 * blink transitions to actually land visibly (the normal 5000ms fallback
 * poll below is far too coarse for that). */
#define TASKLIST_URGENT_BLINK_PERIOD_MS 500
#define TASKLIST_URGENT_TICK_MS 150
/* Mirrors tooltip.c's own DEFAULT_THUMB_W/H -- used when only one of
 * thumb_w=/thumb_h= is configured, so the other axis still gets
 * tooltip.c's normal default instead of silently becoming 0. */
#define DEFAULT_TASKLIST_THUMB_W 200
#define DEFAULT_TASKLIST_THUMB_H 130

typedef struct {
    Window win;
    char title[128];
    char wm_class[64];
    int desktop;
    int minimized;
    int maximized;
    int pinned;
    /* 1 = this slot isn't a real window at all -- a pinned app with no
     * currently-running match (see PinnedApp/tasklist_pin_class() below).
     * win is None, minimized/maximized/desktop are meaningless, and icon
     * is *borrowed* from the owning PinnedApp (not freed by the normal
     * per-tick icon cleanup in tasklist_on_tick() -- see that loop's
     * is_placeholder check). */
    int is_placeholder;
    /* 1 if the window is demanding attention (_NET_WM_STATE_DEMANDS_
     * ATTENTION or the legacy ICCCM XUrgencyHint -- see
     * ewmh_get_urgent()). Drives tasklist_paint()'s bold title + 2fps
     * hover-blink; never set on a placeholder (no real window to ask). */
    int urgent;
    /* audio_streams_state_for_pid(): 0 silent, 1 playing, 2 playing but muted.
     * Draws the speaker badge; never set on a placeholder. */
    int audio;
    cairo_surface_t *icon;
    /* 1 once a .desktop-entry icon fallback lookup has been attempted for
     * this window (see tasklist_on_tick()'s icon fallback) -- carried
     * forward by win alongside `icon` itself, so a window whose icon
     * never resolves (no matching .desktop file) doesn't get its
     * directory scan repeated every tick/property-event forever. */
    int icon_lookup_tried;
} TaskEntry;

/* One app pinned via the tasklist's own "Fixar" context-menu item (or the
 * `pinned=` config key, for pins that should survive a restart without
 * needing the running app to have been open at boot) -- stays in this
 * list independent of whether a matching window is currently open.
 * tasklist_on_tick() shows either the real running window's own button
 * (if wm_class matches one) or, if none is running right now, a
 * launcher-style placeholder button built from this entry -- see
 * TaskEntry::is_placeholder. name/exec/icon are resolved once, at pin
 * time (tasklist_pin_class()), via desktop_entry_find_by_wm_class() --
 * not re-resolved every tick, since a directory scan of every .desktop
 * file on the system is too expensive to repeat on a timer. */
typedef struct {
    char wm_class[64];
    char name[128];
    char exec[512]; /* empty if no .desktop entry was found -- the placeholder button then shows
                      * but does nothing on click (nothing to launch), same as a plain icon-less
                      * fallback rather than silently pretending it can relaunch the app. */
    cairo_surface_t *icon; /* owned by this struct; NULL if nothing resolved (draw_fallback_icon() covers it) */
} PinnedApp;

#define MAX_PINNED 24

/* The application a grouped button (display_count > 1) stands for -- its
 * .desktop Name= and Icon=, resolved once per WM_CLASS the first time a
 * group of it forms (see tasklist_group_app()), so the collapsed button
 * shows "Firefox" and Firefox's icon rather than whichever member window
 * happens to represent the group. icon is owned here; NULL means no
 * .desktop icon resolved, and the representative window's own icon is
 * drawn instead. */
typedef struct {
    char wm_class[64];
    char name[128];
    cairo_surface_t *icon;
} GroupApp;

#define MAX_GROUP_APPS 32

enum { RUNNING_INDICATOR_NONE = 0, RUNNING_INDICATOR_DOT, RUNNING_INDICATOR_LINE };

typedef struct {
    int compact; /* 0 = wide (icon+label), 1 = compact (icon only) */
    int auto_compact; /* auto_compact= (default 1): a wide row that doesn't fit even with its titles
                       * shrunk turns icon-only before resorting to scroll arrows */
    int compact_now; /* what is drawn right now: compact, or auto-compacted -- see tasklist_layout_visible() */
    int same_desktop_only; /* 1 = only list tasks on the current _NET_CURRENT_DESKTOP */
    int same_output_only; /* 1 = only list tasks kiwm places on this panel's own output (ewmh_window_on_output()) */
    int minimized_only; /* 1 = only list minimized tasks */
    int icon_padding; /* px of empty space around the icon on every side; 0 (default) = icon fills the
                        * whole button height. See icon_size_for(). */
    int show_thumbs; /* 1 = tooltip includes a live thumbnail of the hovered task's window (see thumb.c);
                       * no-op if xispanel was built without libXcomposite or no compositor is running. */
    /* live_thumbs=yes | no (default) -- only ever decides what happens
     * for a window that is *not on screen* (minimized, or away with its
     * desktop), since one that is has live contents either way:
     *
     *   yes  ask kiwm to hold the window up for a moment so a live
     *        picture can be taken (_KIWM_HOLD_WINDOW). Right for a window
     *        on another desktop, where the application never learns
     *        anything happened and repaints at once -- but breaks on a
     *        *minimized* one for any application that stops drawing
     *        while iconified (confirmed on Firefox/librewolf: the frame
     *        comes back mapped, marked and completely black, measured at
     *        zero CPU across every one of its processes for three
     *        seconds of continuous hold), and the hold destroys the
     *        compositor's own kept picture on its way, since mapping the
     *        window names a fresh pixmap for it.
     *   no   (default) draw the last picture kicomp kept of it instead
     *        (_KICOMP_STOWED_PIXMAP), and never ask for a hold. Frozen at
     *        the moment the window went away, but that is what every
     *        task manager has always shown for a minimized window, and
     *        it works the same for every application -- no per-client
     *        guessing, no hold, no flash.
     *
     * See thumb.c's paint_stowed() and kicomp's README. */
    int live_thumbs;
    /* thumb_w=/thumb_h= (show_thumbs=yes only): overrides tooltip.c's
     * default thumbnail bounding box (200x130) -- see
     * tasklist_get_tooltip_thumb_size(). 0 (the default for both) means
     * "use tooltip.c's own default", not "zero-size". The window's own
     * aspect ratio still picks which axis of the box actually constrains
     * the drawn size (thumb.c's paint_scaled() never upscales and always
     * fits within the box), so a wide box alone already handles both a
     * landscape and a portrait window -- there's no separate "orientation"
     * setting needed, just how big the box itself is allowed to get. */
    int thumb_w, thumb_h;
    int show_desktop_badge; /* 1 = draw the task's virtual-desktop number on its icon; 0 (default) = don't. */
    /* running_indicator=none (default) |dot|line: a small permanent mark
     * on every *real, running* task's icon -- is_placeholder ones never
     * get one. Needed mainly in compact/icon-only mode: a running-but-
     * unfocused-and-unminimized window and a pinned-not-running launcher
     * otherwise draw completely identically there, since the active-task
     * tint only shows while focused (tasklist_paint()'s is_active rect)
     * and the alpha dim only shows while minimized (cairo_paint_with_alpha
     * below) -- neither cue fires for the plain "running, unfocused, not
     * minimized" case. Drawn after cairo_paint_with_alpha(), not inside
     * the dimmed group, so it stays fully visible (if drawn at all) even
     * on a minimized task -- it answers "is this running", which stays
     * true either way. */
    int running_indicator;
    int running_indicator_size; /* px thickness (line) or diameter (dot); running_indicator_size= (default 3) */
    int running_indicator_near; /* running_indicator_side= near (default) | far -- see
                                  * tasklist_indicator_at_start()'s doc comment for what "near" means per edge. */
    int launch_feedback; /* 1 = a clicked launcher icon (pinned placeholder) zooms+fades via launchfx.c;
                           * 0 (default) = don't. Purely cosmetic -- never gates whether the launch itself
                           * happens. */
    int group_apps; /* 1 = collapse same-app windows (matched by WM_CLASS) into one button; 0 (default) = don't. */
    int fixed_first; /* 1 (default) = pinned block always before the regular-windows block; 0 = regular block
                       * first, pinned block after -- see tasklist_on_tick()'s block-merge doc comment. */
    int recent_max; /* how many of the app's own recently-used.xbel entries the jumplist section of its
                      * right-click menu lists (see tasklist_on_button()); 0 disables the section entirely. */
    PinnedApp pinned[MAX_PINNED];
    int n_pinned;
    /* Absolute path of the pinned-apps sidecar file (fixed_list=), empty
     * if not configured yet -- see tasklist_persist_pinned(). */
    char fixed_list_path[PATH_MAX];
    TaskEntry tasks[MAX_TASKS];
    int n_tasks;
    int n_desktops;
    int btn_w[MAX_TASKS]; /* natural (unclipped) width of each *display slot*'s button -- see display_repr[] */
    int nat_w[MAX_TASKS]; /* the same in the configured mode, as measured; btn_w[] is this or, auto-compacted,
                           * the icon-only square */

    /* One display slot per taskbar button actually drawn: with group_apps
     * off, this is a 1:1 mirror of tasks[] (n_display == n_tasks,
     * display_repr[d] == d); with it on, tasks[] sharing a WM_CLASS
     * collapse into a single slot. Built fresh by tasklist_build_display()
     * every tasklist_measure() call (tasks[] itself only actually changes
     * once per ~800ms tick, same staleness tradeoff btn_w[] already makes
     * between ticks). */
    int display_repr[MAX_TASKS]; /* tasks[] index of the slot's representative window */
    int display_count[MAX_TASKS]; /* how many tasks[] windows this slot represents (>=1) */
    int display_app[MAX_TASKS]; /* group_apps_cache[] index for a grouped slot, -1 for a single window */
    int n_display;
    GroupApp group_apps_cache[MAX_GROUP_APPS];
    int n_group_apps_cache;

    /* Visible window into `tasks`, recomputed by tasklist_layout_visible()
     * from the widget's *actual* allotted w->len (which panel_layout() may
     * have shrunk below the natural total width computed above) every
     * paint/on_button call -- cheap enough not to bother caching across
     * calls, and guarantees paint() and on_button() can never disagree
     * about where a button is. */
    int scroll_offset; /* index into tasks[] of the first visible button */
    int vis_idx[MAX_TASKS]; /* tasks[] index for each visible slot */
    int vis_x[MAX_TASKS];
    int vis_w[MAX_TASKS];
    int n_visible;
    /* 1 if not everything fits -- both end arrow slots (TASKLIST_ARROW_W
     * each, see tasklist_layout_visible()) are then always reserved on
     * either side of the button row, so the row's own position/width
     * never jumps as scroll_offset changes; can_left/can_right (which
     * arrow, if either, is actually usable right now) decide only
     * whether each one gets drawn and responds to a click, not whether
     * its space is reserved. */
    int scrollable;
    int can_left;  /* scroll_offset > 0 -- earlier tasks exist to scroll back to */
    int can_right; /* the last visible button isn't tasks[]'s last -- later tasks exist */

    /* Per-flat-item (menu.c index space) target window and, for the
     * Button3 grouped tree, which of tasklist_build_action_items()'s
     * local action indices that item is -- filled by tasklist_on_button()
     * right before opening a grouped button's menu, read back by
     * tasklist_menu_select() (see TASKLIST_GROUP_PICK_CTX_TAG/
     * TASKLIST_GROUP_ACTIONS_CTX_TAG). Lives here (not malloc'd per-open)
     * since menu.c only ever has one menu open at a time and this widget
     * instance already outlives any menu it opens -- no separate
     * allocation/on_close teardown needed. -1 for a title row (not itself
     * actionable -- has children instead). */
    Window menu_group_win[TASKLIST_GROUP_MENU_ITEM_CAP];
    int menu_group_local_idx[TASKLIST_GROUP_MENU_ITEM_CAP];
    int menu_group_n;
    /* Snapshot of the container targets the open context menu lists,
     * probed fresh at menu-open time (xis_spawn_ns_targets()) and read
     * back at selection time -- a namespace appearing/disappearing while
     * the menu is up must not shift which target a row means. Same
     * one-menu-at-a-time reasoning as menu_group_* above. */
    XisSpawnNsTarget menu_ns[TASKLIST_MAX_NS_TARGETS];
    int menu_ns_n;

    /* Signature of everything tasklist_paint() draws that can change on
     * its own between ticks (the task set, the active-window highlight,
     * the desktop count) -- compared each tick so on_tick only asks for a
     * repaint when it actually differs, instead of repainting every
     * ~800ms unconditionally. Scroll offset / pinned toggles change only
     * on user interaction, which repaints through the button path, so
     * they don't need to drive this. */
    unsigned long last_sig;

    /* Drag reordering (tasklist_drag_*). user_order is the RAM-only order
     * of every _NET_CLIENT_LIST window, empty (and never consulted, at no
     * cost) until the first drag; pinned classes keep their order in
     * pinned[] instead, which the drag rewrites and persists. The dragged
     * item is followed by identity (drag_win, or drag_class for a pinned
     * placeholder), since slots are rebuilt as it moves. */
    Window user_order[MAX_TASKS];
    int n_user_order;
    Window drag_win;
    char drag_class[64];
    int drag_pins_moved;
    /* Held over a scroll arrow mid-drag: -1/+1, scrolled (carrying the
     * dragged button along) every TASKLIST_DRAG_SCROLL_MS from on_tick
     * while the pointer stays there; 0 otherwise. */
    int drag_scroll;
    uint64_t drag_scroll_due;
    int drag_scrolled; /* a step skipped a tick's rebuild: redo it at the drag's end */
    /* Main-axis position of the last Xdnd hover/accept probe. The drop
     * itself arrives later carrying only the physical local_x (the
     * cross axis on a vertical bar) and with hover already cleared, so
     * dnd_drop_files() reuses this -- see tasklist_main_from_local_x(). */
    int dnd_main_pos;
} TasklistPriv;

/* ---- rotation (handles_rotation) ----
 * Buttons run along the panel's main axis in fixed physical order
 * (first task at the left/top end, pinned block where fixed_first=
 * puts it) whatever rotate= says: the row is a user-managed sequence
 * (drag reorder, scroll arrows, pinned-first), not text, so it does
 * not flip with the reading direction the way winctl's button group
 * does. Icons and badges always draw upright; only the title turns,
 * by rotate_hint, and only when the turned text runs along the main
 * axis -- rotate 0/180 on a horizontal bar, 90/270 on a vertical one
 * (the launcher/winctl rule). In the other combinations the title
 * would run across the thickness, so the widget is icon-only there,
 * exactly its compact form. All internal geometry (vis_x/vis_w,
 * btn_w, arrow zones, anchors, key_item, drag local_x) stays
 * main/cross-axis; conversion to/from the physical space paint() and
 * on_button()/hover/tooltip/dnd deliver happens at those edges. */
static int tasklist_vertical(const PanelWidget *w)
{
    return w->panel->edge == EDGE_LEFT || w->panel->edge == EDGE_RIGHT;
}

static int tasklist_shows_title(const PanelWidget *w)
{
    int sideways = w->rotate_hint == 90 || w->rotate_hint == 270;
    return tasklist_vertical(w) == sideways;
}

/* Main-axis position from a callback that only carries the physical
 * local_x (get_tooltip family, dnd_*): on a horizontal bar that IS
 * the main axis; on a vertical one local_x is the cross axis and the
 * main position lives in the hover's physical y (tooltip motion and
 * panel_dnd_hover() both set it before calling). -1 when there is no
 * hover to take it from -- no hit, same as tray's tooltip. */
static int tasklist_main_from_local_x(PanelWidget *w, int local_x)
{
    if (!tasklist_vertical(w)) {
        return local_x;
    }
    int phys_y;
    return panel_widget_hover_local_y(w, &phys_y) ? phys_y : -1;
}

/* FNV-1a over the drawn task state -- see TasklistPriv::last_sig. */
static unsigned long tasklist_display_sig(TasklistPriv *tp, Window active)
{
    unsigned long h = 1469598103934665603UL;
#define SIG_MIX(byte) (h = (h ^ (unsigned char)(byte)) * 1099511628211UL)
#define SIG_MIX_INT(v)                                                                                                \
    do {                                                                                                             \
        unsigned long _v = (unsigned long)(v);                                                                       \
        for (unsigned _k = 0; _k < sizeof(_v); _k++)                                                                 \
            SIG_MIX(_v >> (_k * 8));                                                                                 \
    } while (0)
    SIG_MIX_INT(tp->n_tasks);
    SIG_MIX_INT(tp->n_desktops);
    SIG_MIX_INT(active);
    for (int i = 0; i < tp->n_tasks; i++) {
        TaskEntry *e = &tp->tasks[i];
        SIG_MIX_INT(e->win);
        for (const char *s = e->title; *s; s++) {
            SIG_MIX(*s);
        }
        SIG_MIX(0xff); /* title terminator */
        SIG_MIX_INT(e->desktop);
        SIG_MIX(e->minimized);
        SIG_MIX(e->maximized);
        SIG_MIX(e->pinned);
        SIG_MIX(e->urgent);
        SIG_MIX(e->audio);
        SIG_MIX_INT((uintptr_t)e->icon);
    }
#undef SIG_MIX
#undef SIG_MIX_INT
    return h;
}

static int tasklist_find(TasklistPriv *tp, Window win)
{
    for (int i = 0; i < tp->n_tasks; i++) {
        if (tp->tasks[i].win == win) {
            return i;
        }
    }
    return -1;
}

/* 1 if `name` is a plain command name (no spaces, no shell
 * metacharacters) that $PATH actually resolves to an executable -- the
 * guard on tasklist_launch_class()'s last-resort "just run the class
 * name" attempt, so it can never run something the user doesn't already
 * have installed, nor hand the shell anything needing quoting. */
static int command_exists(const char *name)
{
    if (!name || !name[0]) {
        return 0;
    }
    for (const char *p = name; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (!(isalnum(c) || c == '-' || c == '_' || c == '.' || c == '+')) {
            return 0;
        }
    }
    const char *path = getenv("PATH");
    if (!path || !path[0]) {
        return 0;
    }
    char pathbuf[4096];
    snprintf(pathbuf, sizeof(pathbuf), "%s", path);
    char *save = NULL;
    for (char *dir = strtok_r(pathbuf, ":", &save); dir; dir = strtok_r(NULL, ":", &save)) {
        char full[PATH_MAX];
        snprintf(full, sizeof(full), "%s/%s", dir, name);
        if (access(full, X_OK) == 0) {
            return 1;
        }
    }
    return 0;
}

/* Launches another instance of whatever app owns `wm_class`, for the
 * middle-click (and "Abrir nova instância") gesture -- the same thing
 * plasmashell's task manager does with a middle click. Tries, in order:
 *
 *   1. an already-pinned entry's exec, resolved once at pin time;
 *   2. the .desktop entry matching that WM_CLASS -- what makes this work
 *      on a *non*-pinned, merely-running app, which is the whole point;
 *   3. the same lookup on just the class's first word. A class of several
 *      words ("VirtualBox Manager", "Google Chrome") matches no .desktop
 *      file as a whole, since nothing in one carries the suffix -- but
 *      the first word is the entry/binary name (virtualbox.desktop,
 *      `Exec=VirtualBox`), which desktop_entry_find_by_wm_class()'s own
 *      basename/Exec fallback then matches case-insensitively;
 *   4. the running window's own executable, via _NET_WM_PID and
 *      /proc/<pid>/exe -- covers an app with no .desktop file at all
 *      whose class doesn't resemble its binary name either;
 *   5. the class (or its first word), lowercased, as a command, if $PATH
 *      has an executable by that name -- many apps set WM_CLASS to
 *      exactly their binary name and ship no .desktop file.
 *
 * Returns 1 if a command was actually launched. `win` may be None when
 * there's no running window to ask (a pinned placeholder), which just
 * skips step 4. */
/* run_detached(), or the same command inside container target `ns`
 * when one is given (the context menus' "Abrir em container" rows).
 * A failed container setup launches nothing -- never falls back to
 * running in root, which would silently defeat the point. */
static void tasklist_run(const char *cmd, const XisSpawnNsTarget *ns)
{
    if (!ns) {
        run_detached(cmd);
        return;
    }
    XisSpawnNs target = {ns->kind, ns->name, ns->capabilities};
    int rc = xis_spawn_detached_ns(cmd, NULL, &target);
    if (rc != 0) {
        fprintf(stderr, "xispanel: container launch failed: %s\n", xis_ns_strerror(rc));
    }
}

static int tasklist_launch_class(TasklistPriv *tp, const char *wm_class, Window win, const XisSpawnNsTarget *ns)
{
    if (!wm_class || !wm_class[0]) {
        return 0;
    }
    for (int i = 0; i < tp->n_pinned; i++) {
        if (strcmp(tp->pinned[i].wm_class, wm_class) == 0 && tp->pinned[i].exec[0]) {
            tasklist_run(tp->pinned[i].exec, ns);
            return 1;
        }
    }

    char first_word[128];
    snprintf(first_word, sizeof(first_word), "%s", wm_class);
    char *sp = strpbrk(first_word, " \t");
    if (sp) {
        *sp = 0;
    }

    char exec[512];
    if (desktop_entry_find_by_wm_class(wm_class, NULL, 0, exec, sizeof(exec), NULL, 0, NULL, 0) && exec[0]) {
        tasklist_run(exec, ns);
        return 1;
    }
    if (sp && first_word[0] &&
        desktop_entry_find_by_wm_class(first_word, NULL, 0, exec, sizeof(exec), NULL, 0, NULL, 0) && exec[0]) {
        tasklist_run(exec, ns);
        return 1;
    }

    if (win != None) {
        unsigned long pid = ewmh_get_pid(win);
        if (pid) {
            char link[64], target[PATH_MAX];
            snprintf(link, sizeof(link), "/proc/%lu/exe", pid);
            ssize_t n = readlink(link, target, sizeof(target) - 1);
            if (n > 0) {
                target[n] = 0;
                /* A replaced/deleted binary readlinks to "<path> (deleted)",
                 * and a path with a quote in it can't go through the
                 * single-quoting run_detached() needs -- neither is worth
                 * launching. */
                if (!strstr(target, " (deleted)") && !strchr(target, '\'') && access(target, X_OK) == 0) {
                    char quoted[PATH_MAX + 8];
                    snprintf(quoted, sizeof(quoted), "'%s'", target);
                    tasklist_run(quoted, ns);
                    return 1;
                }
            }
        }
    }

    for (int pass = 0; pass < 2; pass++) {
        const char *src = pass == 0 ? wm_class : first_word;
        char cmd[128];
        size_t len = strlen(src);
        if (len > 0 && len < sizeof(cmd)) {
            for (size_t i = 0; i <= len; i++) {
                cmd[i] = (char)tolower((unsigned char)src[i]);
            }
            if (command_exists(cmd)) {
                tasklist_run(cmd, ns);
                return 1;
            }
        }
        if (!sp) {
            break; /* single-word class: the second pass would be identical */
        }
    }
    return 0;
}

/* Resolves and stores a newly-pinned app's name/exec/icon via
 * desktop_entry_find_by_wm_class() + xis_icon_resolve_theme() -- called
 * once per pin (from tasklist_init()'s `pinned=` parsing, or from the
 * "Fixar" context-menu item), never re-resolved per-tick. No-op if `cls`
 * is already pinned or the list is full. If no .desktop entry (or no
 * Icon=) is found, the placeholder button just falls back to
 * draw_fallback_icon() like any other icon-less entry -- same as a real
 * running window whose _NET_WM_ICON is also missing. */
static void tasklist_pin_class(PanelWidget *w, const char *cls)
{
    TasklistPriv *tp = w->priv;
    if (!cls[0] || tp->n_pinned >= MAX_PINNED) {
        return;
    }
    for (int i = 0; i < tp->n_pinned; i++) {
        if (strcmp(tp->pinned[i].wm_class, cls) == 0) {
            return; /* already pinned */
        }
    }
    PinnedApp *pa = &tp->pinned[tp->n_pinned++];
    memset(pa, 0, sizeof(*pa));
    snprintf(pa->wm_class, sizeof(pa->wm_class), "%s", cls);

    char icon_name[256] = "";
    desktop_entry_find_by_wm_class(cls, pa->name, sizeof(pa->name), pa->exec, sizeof(pa->exec), icon_name,
                                    sizeof(icon_name), NULL, 0);
    if (!pa->name[0]) {
        snprintf(pa->name, sizeof(pa->name), "%s", cls);
    }
    if (icon_name[0]) {
        /* w->thickness isn't resolved yet the first time this runs (from
         * tasklist_init()'s `pinned=`/`fixed_list=` parsing, which happens
         * before panel_resolve_geometry() -- see notif_init()'s doc
         * comment on the same ordering) -- fall back to the panel's
         * *configured* thickness_cfg (already set from this panel's own
         * PANEL line, always parsed before its WIDGET lines) rather than
         * shrinking to icon_size_for(0, ...)'s floor of 4px. A later pin
         * via the right-click "Fixar" menu runs on an already-laid-out
         * panel, where w->thickness is the real thing. */
        int thickness = w->thickness > 0 ? w->thickness : w->panel->thickness_cfg;
        pa->icon = xis_icon_resolve_theme(icon_name,
                                          icon_fetch_size_for(icon_size_for(thickness, tp->icon_padding)),
                                          g_icon_theme);
    }
}

static void tasklist_unpin_class(TasklistPriv *tp, const char *cls)
{
    for (int i = 0; i < tp->n_pinned; i++) {
        if (strcmp(tp->pinned[i].wm_class, cls) == 0) {
            if (tp->pinned[i].icon) {
                cairo_surface_destroy(tp->pinned[i].icon);
            }
            for (int j = i; j < tp->n_pinned - 1; j++) {
                tp->pinned[j] = tp->pinned[j + 1];
            }
            tp->n_pinned--;
            return;
        }
    }
}

/* Loads wm_class entries (one per line, blank/'#'-comment lines skipped)
 * from tp->fixed_list_path, pinning each -- called once at init() after
 * that path is resolved. Silent no-op if the file doesn't exist yet
 * (e.g. fixed_list= was hand-added to the config before ever pinning
 * anything through the UI). */
static void tasklist_load_fixed_list(PanelWidget *w)
{
    TasklistPriv *tp = w->priv;
    FILE *f = xis_fopen_read(tp->fixed_list_path, xis_check_usable);
    if (!f) {
        return;
    }
    char line[128];
    while (fgets(line, sizeof(line), f)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = 0;
        }
        if (line[0] && line[0] != '#') {
            tasklist_pin_class(w, line);
        }
    }
    fclose(f);
}

/* Writes tp->pinned[]'s wm_classes (one per line) to tp->fixed_list_path,
 * so the pinned list survives a restart -- called after every pin/unpin
 * that actually changes tp->pinned[] (see tasklist_menu_select()). If no
 * fixed_list= was configured yet, this is also where one gets set up for
 * the first time: a sidecar filename is picked (deterministic from this
 * widget's own panel name + order, so re-running this on a second widget
 * never collides), the file is created in the same directory as
 * xispanel.conf (config_dir()), and `fixed_list=<name>` is appended to
 * this widget's own WIDGET line on disk (config_widget_set_key()) so the
 * next startup knows to load it -- see that function's doc comment for
 * why this one write-back is safe to do unconditionally. If that config
 * write fails for any reason (unwritable config dir, config not found on
 * disk yet, ...), the pin still works for the running session, it just
 * won't survive a restart -- logged, not fatal. */
static void tasklist_persist_pinned(PanelWidget *w)
{
    TasklistPriv *tp = w->priv;
    if (!tp->fixed_list_path[0]) {
        char dir[PATH_MAX];
        if (!config_dir(dir, sizeof(dir))) {
            return;
        }
        char fname[64];
        snprintf(fname, sizeof(fname), "xispanel-pinned-%s-%d.list", w->panel->name, w->order);
        if (!config_widget_set_key(w->panel->name, w->order, "tasklist", "fixed_list", fname)) {
            fprintf(stderr,
                    "xispanel: tasklist: could not add fixed_list= to config -- pins won't survive a restart\n");
            return;
        }
        if (!xis_fmt_fits(tp->fixed_list_path, sizeof(tp->fixed_list_path), "%s/%s", dir, fname)) {
            tp->fixed_list_path[0] = 0;
            return;
        }
    }
    char sf_tmp[PATH_MAX + 8];
    xis_write_tmpname(tp->fixed_list_path, sf_tmp, sizeof(sf_tmp));
    FILE *f = xis_write_open(sf_tmp, tp->fixed_list_path);
    if (!f) {
        fprintf(stderr, "xispanel: tasklist: could not write %s: %s\n", tp->fixed_list_path, strerror(errno));
        return;
    }
    for (int i = 0; i < tp->n_pinned; i++) {
        fprintf(f, "%s\n", tp->pinned[i].wm_class);
    }
    xis_write_commit(f, sf_tmp, tp->fixed_list_path, xis_check_lines);
}

static int tasklist_init(PanelWidget *w)
{
    TasklistPriv *tp = w->priv;
    char buf[16];
    tp->compact = kv_get(w->config_kv, "mode", buf, sizeof(buf)) && strcmp(buf, "compact") == 0;
    tp->compact_now = tp->compact;
    tp->auto_compact = !(kv_get(w->config_kv, "auto_compact", buf, sizeof(buf)) &&
                         (strcmp(buf, "0") == 0 || strcmp(buf, "no") == 0 || strcmp(buf, "false") == 0));
    tp->same_desktop_only = kv_get(w->config_kv, "same_desktop", buf, sizeof(buf)) && strcmp(buf, "yes") == 0;
    tp->same_output_only = kv_get(w->config_kv, "same_output", buf, sizeof(buf)) && strcmp(buf, "yes") == 0;
    tp->minimized_only = kv_get(w->config_kv, "minimized_only", buf, sizeof(buf)) && strcmp(buf, "yes") == 0;
    tp->icon_padding = kv_get_int(w->config_kv, "icon_padding", 0);
    if (tp->icon_padding < 0) {
        tp->icon_padding = 0;
    }
    tp->show_thumbs = kv_get(w->config_kv, "show_thumbs", buf, sizeof(buf)) && strcmp(buf, "yes") == 0;
    tp->live_thumbs = kv_get(w->config_kv, "live_thumbs", buf, sizeof(buf)) && strcmp(buf, "yes") == 0;
    tp->thumb_w = kv_get_int(w->config_kv, "thumb_w", 0);
    tp->thumb_h = kv_get_int(w->config_kv, "thumb_h", 0);
    if (tp->thumb_w < 0) {
        tp->thumb_w = 0;
    }
    if (tp->thumb_h < 0) {
        tp->thumb_h = 0;
    }
    tp->show_desktop_badge = kv_get(w->config_kv, "show_desktop_badge", buf, sizeof(buf)) && strcmp(buf, "yes") == 0;
    tp->running_indicator = RUNNING_INDICATOR_NONE;
    if (kv_get(w->config_kv, "running_indicator", buf, sizeof(buf))) {
        if (!strcmp(buf, "dot")) {
            tp->running_indicator = RUNNING_INDICATOR_DOT;
        } else if (!strcmp(buf, "line")) {
            tp->running_indicator = RUNNING_INDICATOR_LINE;
        }
    }
    tp->running_indicator_size = kv_get_int(w->config_kv, "running_indicator_size", 3);
    if (tp->running_indicator_size < 1) {
        tp->running_indicator_size = 1;
    }
    tp->running_indicator_near =
        !(kv_get(w->config_kv, "running_indicator_side", buf, sizeof(buf)) && !strcmp(buf, "far"));
    tp->launch_feedback = kv_get(w->config_kv, "launch_feedback", buf, sizeof(buf)) && strcmp(buf, "yes") == 0;
    tp->group_apps = kv_get(w->config_kv, "group", buf, sizeof(buf)) && strcmp(buf, "yes") == 0;
    tp->fixed_first = !(kv_get(w->config_kv, "fixed_first", buf, sizeof(buf)) && strcmp(buf, "no") == 0);
    tp->recent_max = kv_get_int(w->config_kv, "recent_max", 5);
    if (tp->recent_max < 0) {
        tp->recent_max = 0;
    }
    tp->n_desktops = 1;
    tp->dnd_main_pos = -1;

    /* Optional `pinned=<wm_class1>,<wm_class2>,...` -- pins that should
     * already be there on startup, hand-edited into the config (xispanel
     * doesn't write its own config file -- see the file-level doc
     * comment in xispanel.c). Pins added later via the right-click
     * "Fixar" menu are session-only unless the user adds them here too. */
    char list[512];
    if (kv_get(w->config_kv, "pinned", list, sizeof(list))) {
        char *save = NULL;
        for (char *tok = strtok_r(list, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
            tasklist_pin_class(w, tok);
        }
    }

    /* `fixed_list=<file>` -- the persisted pinned-apps sidecar (see
     * tasklist_persist_pinned()'s doc comment). An absolute path is used
     * as-is; anything else is resolved relative to xispanel.conf's own
     * directory (config_dir()), matching where tasklist_persist_pinned()
     * creates it. Loaded after `pinned=` above so both can coexist
     * (tasklist_pin_class() is a no-op for an already-pinned wm_class). */
    char fixed_list_name[128];
    if (kv_get(w->config_kv, "fixed_list", fixed_list_name, sizeof(fixed_list_name))) {
        if (fixed_list_name[0] == '/') {
            snprintf(tp->fixed_list_path, sizeof(tp->fixed_list_path), "%s", fixed_list_name);
        } else {
            char dir[PATH_MAX];
            if (config_dir(dir, sizeof(dir))) {
                if (!xis_fmt_fits(tp->fixed_list_path, sizeof(tp->fixed_list_path), "%s/%s", dir, fixed_list_name)) {
                    tp->fixed_list_path[0] = 0;
                }
            }
        }
        if (tp->fixed_list_path[0]) {
            tasklist_load_fixed_list(w);
        }
    }

    w->next_tick_ms = now_ms();
    return 0;
}

static void tasklist_destroy(PanelWidget *w)
{
    TasklistPriv *tp = w->priv;
    for (int i = 0; i < tp->n_tasks; i++) {
        if (tp->tasks[i].icon && !tp->tasks[i].is_placeholder) {
            cairo_surface_destroy(tp->tasks[i].icon);
        }
    }
    for (int i = 0; i < tp->n_pinned; i++) {
        if (tp->pinned[i].icon) {
            cairo_surface_destroy(tp->pinned[i].icon);
        }
    }
    for (int i = 0; i < tp->n_group_apps_cache; i++) {
        if (tp->group_apps_cache[i].icon) {
            cairo_surface_destroy(tp->group_apps_cache[i].icon);
        }
    }
}

static int tasklist_user_idx(const TasklistPriv *tp, Window win)
{
    for (int i = 0; i < tp->n_user_order; i++) {
        if (tp->user_order[i] == win) {
            return i;
        }
    }
    return MAX_TASKS;
}

/* Drops closed windows from user_order and appends new ones in client
 * list order. Windows filtered off this panel (another desktop) keep
 * their place, so switching back finds the same order. */
static void tasklist_user_order_sync(TasklistPriv *tp, const Window *list, int n)
{
    int kept = 0;
    for (int i = 0; i < tp->n_user_order; i++) {
        for (int j = 0; j < n; j++) {
            if (list[j] == tp->user_order[i]) {
                tp->user_order[kept++] = tp->user_order[i];
                break;
            }
        }
    }
    tp->n_user_order = kept;
    for (int j = 0; j < n && tp->n_user_order < MAX_TASKS; j++) {
        if (tasklist_user_idx(tp, list[j]) == MAX_TASKS) {
            tp->user_order[tp->n_user_order++] = list[j];
        }
    }
}

static int tasklist_pin_idx(const TasklistPriv *tp, const char *cls)
{
    for (int i = 0; i < tp->n_pinned; i++) {
        if (strcmp(tp->pinned[i].wm_class, cls) == 0) {
            return i;
        }
    }
    return MAX_PINNED;
}

/* Where entry e goes in the row: its block (see tasklist_on_tick()'s
 * block merge), then pin order for a pinned one, then user_order. */
static int tasklist_order_cmp(const TasklistPriv *tp, const TaskEntry *a, const TaskEntry *b)
{
    int ba = a->pinned == tp->fixed_first ? 0 : 1;
    int bb = b->pinned == tp->fixed_first ? 0 : 1;
    if (ba != bb) {
        return ba - bb;
    }
    if (a->pinned) {
        int pa = tasklist_pin_idx(tp, a->wm_class), pb = tasklist_pin_idx(tp, b->wm_class);
        if (pa != pb) {
            return pa - pb;
        }
    }
    return tasklist_user_idx(tp, a->win) - tasklist_user_idx(tp, b->win);
}

/* Stable insertion sort of tasks[0..n) -- at most MAX_TASKS entries. */
static void tasklist_sort(const TasklistPriv *tp, TaskEntry *tasks, int n)
{
    for (int i = 1; i < n; i++) {
        TaskEntry t = tasks[i];
        int j = i - 1;
        while (j >= 0 && tasklist_order_cmp(tp, &tasks[j], &t) > 0) {
            tasks[j + 1] = tasks[j];
            j--;
        }
        tasks[j + 1] = t;
    }
}

static void tasklist_drag_scroll_step(PanelWidget *w);

static int tasklist_on_tick(PanelWidget *w, uint64_t now)
{
    TasklistPriv *tp = w->priv;
    /* Slow fallback only: window open/close/desktop-switch (root props) and
     * per-window title/max/min-state changes now arrive as PropertyNotify
     * events that re-poll this widget immediately (see ewmh_watch_init() +
     * xispanel.c's PropertyNotify handler), so this periodic tick just
     * backstops the event path. */
    w->next_tick_ms = now + 5000;

    if (tp->drag_scroll) {
        if (now >= tp->drag_scroll_due) {
            /* Only the scroll: the task set can wait for the drag's end. */
            tasklist_drag_scroll_step(w);
            tp->drag_scrolled = 1;
            tp->drag_scroll_due = now + TASKLIST_DRAG_SCROLL_MS;
            w->next_tick_ms = tp->drag_scroll ? tp->drag_scroll_due : now;
            return 1;
        }
        w->next_tick_ms = tp->drag_scroll_due;
    }

    Window *list = NULL;
    int n = 0;
    if (!ewmh_get_client_list(&list, &n)) {
        return 0;
    }
    audio_streams_gen();
    int audio_on = audio_streams_any();
    if (n > MAX_TASKS) {
        n = MAX_TASKS;
    }
    /* Suppresses the urgent look for whichever window is already focused,
     * regardless of what its own _NET_WM_STATE_DEMANDS_ATTENTION/
     * XUrgencyHint says -- not every app is diligent about clearing it the
     * instant it's actually focused, and "already looking at it" should
     * always read as attended-to. Under kiwm, "active" here already means
     * "active *and* actually visible on this panel's own current output/
     * desktop" -- see ewmh_resolve_active_for_output()'s doc comment --
     * not just whatever _NET_ACTIVE_WINDOW says globally, which can be a
     * window on a different output or a desktop that isn't current right
     * now. kiwm_output_idx/current_desktop come back from the same call so
     * the same_desktop_only filter below doesn't need a second query. */
    int kiwm_output_idx = -1;
    int current_desktop = -1;
    Window active_now = ewmh_resolve_active_for_output(w->panel->output, &kiwm_output_idx, &current_desktop);
    /* _NET_CURRENT_DESKTOP doesn't exist under kiwm (it mirrors only the
     * primary output, per kiwm/PROTOCOL.md) -- ewmh_get_current_desktop()
     * would return -1 and silently disable this filter entirely. */
    if (tp->same_desktop_only && kiwm_output_idx < 0) {
        current_desktop = ewmh_get_current_desktop();
    }

    TaskEntry real_windows[MAX_TASKS];
    int n_real = 0;
    int icon_px = icon_size_for(w->thickness, tp->icon_padding);
    for (int i = 0; i < n; i++) {
        Window win = list[i];
        if (ewmh_skip_taskbar(win)) {
            continue;
        }
        int desktop = ewmh_get_desktop(win);
        int minimized, maximized;
        ewmh_get_state_flags(win, &minimized, &maximized);
        /* current_desktop == -1 means either the filter is off, or no WM
         * ever set _NET_CURRENT_DESKTOP -- either way, don't filter. Under
         * kiwm (kiwm_output_idx >= 0), _NET_WM_DESKTOP is only unique
         * within a window's own output, so the filter also requires
         * _KIWM_WM_OUTPUT to match this panel's output. */
        if (tp->same_desktop_only && current_desktop >= 0 && desktop >= 0) {
            if (kiwm_output_idx >= 0) {
                if (ewmh_kiwm_get_wm_output(win) != kiwm_output_idx || desktop != current_desktop) {
                    continue;
                }
            } else if (desktop != current_desktop) {
                continue;
            }
        }
        if (tp->same_output_only && !ewmh_window_on_output(win, kiwm_output_idx, w->panel->out_x, w->panel->out_y,
                                                            w->panel->out_w, w->panel->out_h)) {
            continue;
        }
        if (tp->minimized_only && !minimized) {
            continue;
        }
        int old_idx = tasklist_find(tp, win);
        TaskEntry *e = &real_windows[n_real++];
        memset(e, 0, sizeof(*e));
        e->win = win;
        ewmh_get_title(win, e->title, sizeof(e->title));
        ewmh_get_class(win, e->wm_class, sizeof(e->wm_class));
        e->desktop = desktop;
        e->minimized = minimized;
        e->maximized = maximized;
        e->urgent = win != active_now && ewmh_get_urgent(win);
        if (audio_on) {
            e->audio = audio_streams_state_for_pid(ewmh_get_pid(win));
        }
        if (old_idx >= 0) {
            e->icon = tp->tasks[old_idx].icon; /* ownership moves to `real_windows` */
            tp->tasks[old_idx].icon = NULL;
            e->icon_lookup_tried = tp->tasks[old_idx].icon_lookup_tried;
        } else {
            e->icon = ewmh_get_icon_surface(win, icon_fetch_size_for(icon_px));
        }
        if (!e->icon && !e->icon_lookup_tried && e->wm_class[0]) {
            /* _NET_WM_ICON didn't supply one (some GTK/Electron apps
             * only set an icon via the icon theme, keyed by WM_CLASS) --
             * fall back to the same .desktop-entry lookup pinned
             * placeholders use. Only ever attempted once per window (see
             * icon_lookup_tried's doc comment) -- a directory scan of
             * every .desktop file on the system every ~2s for a window
             * that will never resolve one is exactly the kind of idle
             * busywork this widget's on_tick was recently reworked to
             * avoid. */
            e->icon_lookup_tried = 1;
            char icon_name[256] = "";
            if (desktop_entry_find_by_wm_class(e->wm_class, NULL, 0, NULL, 0, icon_name, sizeof(icon_name), NULL,
                                                0) &&
                icon_name[0]) {
                e->icon = xis_icon_resolve_theme(icon_name, icon_fetch_size_for(icon_px), g_icon_theme);
            }
        }
    }
    if (tp->n_user_order > 0) {
        /* Only once something was dragged: pinned stays 0 here, so this
         * sorts purely by user_order -- the blocks below keep it. */
        tasklist_user_order_sync(tp, list, n);
        tasklist_sort(tp, real_windows, n_real);
    }
    XFree(list);

    /* Splits real_windows[] into two ordered blocks -- pinned_block (every
     * window whose wm_class is in tp->pinned[], in pin order, plus a
     * launcher-style placeholder for any pinned class with no running
     * match) and regular_block (every other window, in its original
     * _NET_CLIENT_LIST order) -- then reassembles them according to
     * tp->fixed_first: pinned_block first (the default), or last, so
     * fixed_first=no visually mixes pinned and regular buttons by putting
     * all the regular ones first instead of always leading with pins.
     * Either way, a given pinned app's position *within* pinned_block
     * never depends on whether it's currently running -- pin order alone
     * decides that, so its button doesn't jump around the row as it opens
     * and closes, only swaps between placeholder and real-window look in
     * place (see TaskEntry::is_placeholder). */
    int consumed[MAX_TASKS] = {0};
    TaskEntry pinned_block[MAX_TASKS];
    int n_pinned_block = 0;
    for (int pi = 0; pi < tp->n_pinned && n_pinned_block < MAX_TASKS; pi++) {
        PinnedApp *pa = &tp->pinned[pi];
        int matched = 0;
        for (int i = 0; i < n_real; i++) {
            if (!consumed[i] && real_windows[i].wm_class[0] && strcmp(real_windows[i].wm_class, pa->wm_class) == 0) {
                consumed[i] = 1;
                real_windows[i].pinned = 1;
                if (n_pinned_block < MAX_TASKS) {
                    pinned_block[n_pinned_block++] = real_windows[i];
                }
                matched = 1;
            }
        }
        if (matched || n_pinned_block >= MAX_TASKS) {
            continue;
        }
        TaskEntry *e = &pinned_block[n_pinned_block++];
        memset(e, 0, sizeof(*e));
        e->win = None;
        e->is_placeholder = 1;
        e->pinned = 1;
        snprintf(e->wm_class, sizeof(e->wm_class), "%s", pa->wm_class);
        snprintf(e->title, sizeof(e->title), "%s", pa->name);
        e->icon = pa->icon; /* borrowed -- see TaskEntry::is_placeholder's doc comment */
    }

    TaskEntry fresh[MAX_TASKS];
    int n_fresh = 0;
    if (tp->fixed_first) {
        for (int i = 0; i < n_pinned_block && n_fresh < MAX_TASKS; i++) {
            fresh[n_fresh++] = pinned_block[i];
        }
    }
    for (int i = 0; i < n_real && n_fresh < MAX_TASKS; i++) {
        if (!consumed[i]) {
            fresh[n_fresh++] = real_windows[i];
        }
    }
    if (!tp->fixed_first) {
        for (int i = 0; i < n_pinned_block && n_fresh < MAX_TASKS; i++) {
            fresh[n_fresh++] = pinned_block[i];
        }
    }

    if (getenv("XISPANEL_DEBUG_TASKLIST")) {
        fprintf(stderr, "tasklist[%s] fixed_first=%d n_pinned=%d order:", w->panel->name, tp->fixed_first,
                tp->n_pinned);
        for (int i = 0; i < n_fresh; i++) {
            fprintf(stderr, " [%s%s%s]", fresh[i].pinned ? "P:" : "", fresh[i].wm_class[0] ? fresh[i].wm_class : "?",
                    fresh[i].is_placeholder ? "(ph)" : "");
        }
        fprintf(stderr, "\n");
    }

    /* Anything still owning an icon surface here belonged to a window
     * that's gone from _NET_CLIENT_LIST now -- free it. A placeholder's
     * icon is borrowed from its PinnedApp (owned/freed by
     * tasklist_unpin_class()/tasklist_destroy() instead), so skip those
     * or this would double-free/dangle the very next tick. */
    for (int i = 0; i < tp->n_tasks; i++) {
        if (tp->tasks[i].icon && !tp->tasks[i].is_placeholder) {
            cairo_surface_destroy(tp->tasks[i].icon);
        }
    }
    memcpy(tp->tasks, fresh, sizeof(TaskEntry) * (size_t)n_fresh);
    tp->n_tasks = n_fresh;
    tp->n_desktops = ewmh_get_number_of_desktops();

    int any_urgent = 0;
    for (int i = 0; i < tp->n_tasks; i++) {
        if (tp->tasks[i].urgent) {
            any_urgent = 1;
            break;
        }
    }
    if (any_urgent) {
        /* Force a repaint every fast tick regardless of the signature
         * below -- the blink phase (see tasklist_paint()) changes even
         * when nothing else about the drawn state does. */
        w->next_tick_ms = now + TASKLIST_URGENT_TICK_MS;
    }

    /* Repaint only when the drawn task state actually changed -- reuses
     * the same active_now resolved above so this matches exactly what
     * tasklist_paint() will highlight. */
    unsigned long sig = tasklist_display_sig(tp, active_now);
    if (sig == tp->last_sig && !any_urgent) {
        return 0;
    }
    tp->last_sig = sig;
    return 1;
}

/* Groups tasks[] entries sharing the same WM_CLASS (res_class -- the
 * general "which application" half of WM_CLASS, not the per-instance
 * name) into display slots, applied *after* same_desktop/same_output/
 * minimized_only already narrowed tasks[] down to what this panel would
 * show ungrouped -- grouping only ever collapses buttons that would
 * otherwise already be visible side by side here, never reaches across
 * that filtering. A window with no WM_CLASS at all (rare, but not
 * unheard of) never groups with anything, including other classless
 * windows, since there's no shared identity to group by. This is the
 * same signal simple non-Plasma taskbars (xfce4-panel, tint2) group by;
 * KWin itself doesn't group windows at all -- that's Plasma's Task
 * Manager applet layered on top, and it prefers a window's .desktop-file
 * match (StartupWMClass) over raw WM_CLASS when one's known, falling
 * back to WM_CLASS otherwise. xispanel has no .desktop-matching yet (that's
 * launcher-phase territory), so WM_CLASS is both the fallback and, for
 * now, the whole story.
 *
 * The group's representative (the window a click/drag/thumbnail acts on)
 * is the group's currently-active window if it has one, else simply the
 * first member found. What the collapsed button *shows*, though, is the
 * application itself -- see tasklist_group_app()/tasklist_slot_title(). */

/* The cached GroupApp for wm_class, resolving it on first use. Same
 * two-pass .desktop match tasklist_launch_class() uses (whole class, then
 * its first word -- "VirtualBox Manager"). A full cache first drops every
 * entry no current task still has, which is the only place entries ever
 * leave it, so display_app[] indices (rebuilt right after, every measure)
 * never point at a freed slot. -1 only if even that leaves no room. */
static int tasklist_group_app(PanelWidget *w, const char *wm_class)
{
    TasklistPriv *tp = w->priv;
    for (int i = 0; i < tp->n_group_apps_cache; i++) {
        if (strcmp(tp->group_apps_cache[i].wm_class, wm_class) == 0) {
            return i;
        }
    }
    if (tp->n_group_apps_cache >= MAX_GROUP_APPS) {
        int kept = 0;
        for (int i = 0; i < tp->n_group_apps_cache; i++) {
            GroupApp *ga = &tp->group_apps_cache[i];
            int live = 0;
            for (int t = 0; t < tp->n_tasks && !live; t++) {
                live = strcmp(tp->tasks[t].wm_class, ga->wm_class) == 0;
            }
            if (live) {
                tp->group_apps_cache[kept++] = *ga;
            } else if (ga->icon) {
                cairo_surface_destroy(ga->icon);
            }
        }
        tp->n_group_apps_cache = kept;
        if (kept >= MAX_GROUP_APPS) {
            return -1;
        }
    }
    GroupApp *ga = &tp->group_apps_cache[tp->n_group_apps_cache];
    memset(ga, 0, sizeof(*ga));
    snprintf(ga->wm_class, sizeof(ga->wm_class), "%s", wm_class);

    char icon_name[256] = "";
    if (!desktop_entry_find_by_wm_class(wm_class, ga->name, sizeof(ga->name), NULL, 0, icon_name, sizeof(icon_name),
                                        NULL, 0)) {
        char first_word[64];
        snprintf(first_word, sizeof(first_word), "%s", wm_class);
        char *sp = strchr(first_word, ' ');
        if (sp) {
            *sp = '\0';
            desktop_entry_find_by_wm_class(first_word, ga->name, sizeof(ga->name), NULL, 0, icon_name,
                                            sizeof(icon_name), NULL, 0);
        }
    }
    if (!ga->name[0]) {
        snprintf(ga->name, sizeof(ga->name), "%s", wm_class);
    }
    if (icon_name[0]) {
        int thickness = w->thickness > 0 ? w->thickness : w->panel->thickness_cfg;
        ga->icon = xis_icon_resolve_theme(icon_name,
                                          icon_fetch_size_for(icon_size_for(thickness, tp->icon_padding)),
                                          g_icon_theme);
    }
    return tp->n_group_apps_cache++;
}

/* What display slot d's button shows: the application's name/icon for a
 * group, the window's own title/icon otherwise. */
static const char *tasklist_slot_title(const TasklistPriv *tp, int d)
{
    int a = tp->display_app[d];
    return a >= 0 ? tp->group_apps_cache[a].name : tp->tasks[tp->display_repr[d]].title;
}

static cairo_surface_t *tasklist_slot_icon(const TasklistPriv *tp, int d)
{
    int a = tp->display_app[d];
    if (a >= 0 && tp->group_apps_cache[a].icon) {
        return tp->group_apps_cache[a].icon;
    }
    return tp->tasks[tp->display_repr[d]].icon;
}

static void tasklist_build_display(PanelWidget *w, const char *output_name)
{
    TasklistPriv *tp = w->priv;
    Window active = tp->group_apps ? ewmh_resolve_active_for_output(output_name, NULL, NULL) : None;
    int assigned[MAX_TASKS] = {0};
    tp->n_display = 0;

    for (int i = 0; i < tp->n_tasks && tp->n_display < MAX_TASKS; i++) {
        if (assigned[i]) {
            continue;
        }
        assigned[i] = 1;
        int repr = i;
        int count = 1;
        if (tp->group_apps && tp->tasks[i].wm_class[0]) {
            for (int j = i + 1; j < tp->n_tasks; j++) {
                if (!assigned[j] && strcmp(tp->tasks[i].wm_class, tp->tasks[j].wm_class) == 0) {
                    assigned[j] = 1;
                    count++;
                    if (tp->tasks[j].win == active) {
                        repr = j;
                    }
                }
            }
        }
        tp->display_repr[tp->n_display] = repr;
        tp->display_count[tp->n_display] = count;
        tp->display_app[tp->n_display] = count > 1 ? tasklist_group_app(w, tp->tasks[i].wm_class) : -1;
        tp->n_display++;
    }
}

/* All tasks[] indices belonging to the same group as tasks[repr_idx] --
 * same WM_CLASS-matching rule tasklist_build_display() used to form the
 * group in the first place. Used when opening the group member-list popup
 * and when building a grouped tooltip, both of which need every member,
 * not just the representative tasklist_build_display() picked. */
static int tasklist_group_members(TasklistPriv *tp, int repr_idx, int *out_idx, int max)
{
    int n = 0;
    const char *cls = tp->tasks[repr_idx].wm_class;
    for (int i = 0; i < tp->n_tasks && n < max; i++) {
        if (i == repr_idx || (cls[0] && strcmp(tp->tasks[i].wm_class, cls) == 0)) {
            out_idx[n++] = i;
        }
    }
    return n;
}

static void tasklist_measure(PanelWidget *w, int cross_axis, int *out_len, int *out_min_len)
{
    TasklistPriv *tp = w->priv;
    Panel *p = w->panel;
    tasklist_build_display(w, p->output);
    /* Wide (icon+title) only when the rotated title runs along the
     * panel; across the thickness it is icon-only -- see the rotation
     * comment above TasklistPriv. */
    int wide = !tp->compact && tasklist_shows_title(w);
    int cursor = 0;
    int floor_total = 0; /* same floor tasklist_pick_compact() checks, from nat_w[] */
    for (int d = 0; d < tp->n_display; d++) {
        TaskEntry *e = &tp->tasks[tp->display_repr[d]];
        int bw;
        /* Pinned-not-running placeholders are always icon-only, even in
         * wide mode -- no title to show a title for would either draw
         * nothing in a title-sized gap or (worse) show the app name where
         * every other button shows the actual window title, so icon-only
         * keeps them visually distinct from real task buttons at a glance.
         * Width is forced to exactly cross_axis (the panel's own
         * thickness), not icon_px+8 -- icon_px never exceeds cross_axis
         * (icon_size_for() only ever shrinks it further via icon_padding=),
         * so this always leaves room to center the icon (see
         * tasklist_paint()) while making every compact/placeholder button
         * a true square, matching the panel's own height. */
        if (!wide || e->is_placeholder) {
            bw = cross_axis;
        } else {
            /* Every wide button gets the same width, whatever its title:
             * a title changing (a browser tab, a terminal's cwd) would
             * otherwise resize the button and make the whole row jump.
             * Squeezing to fit still goes through tasklist_slot_min_w(). */
            bw = TASKLIST_WIDE_MAXW;
        }
        tp->nat_w[d] = bw;
        tp->btn_w[d] = bw;
        cursor += bw + TASKLIST_BTN_GAP;
        floor_total += (!wide || e->is_placeholder || bw < TASKLIST_SHRINK_MIN_WIDE ? bw : TASKLIST_SHRINK_MIN_WIDE) +
                       (d > 0 ? TASKLIST_BTN_GAP : 0);
    }
    *out_len = tp->n_display > 0 ? cursor - TASKLIST_BTN_GAP : 0;
    /* Won't fit wide even at the most room the panel could ever give it
     * (w->room, from the last layout): auto_compact will draw it icon-
     * only, so ask for just that -- a min_pct= bar then shrinks to it
     * instead of staying at full length around a short icon row. */
    if (wide && tp->auto_compact && w->room > 0 && floor_total > w->room) {
        *out_len = tp->n_display * (cross_axis + TASKLIST_BTN_GAP) - TASKLIST_BTN_GAP;
    }

    /* Minimum: room for exactly one task button (a square, cross_axis wide,
     * since that's the smallest a button can usefully be) plus both end
     * arrow slots that tasklist_layout_visible() reserves once scrolling
     * kicks in. */
    *out_min_len = tp->n_display > 0 ? (cross_axis + 2 * (TASKLIST_ARROW_W + TASKLIST_ARROW_GAP)) : 0;
}

/* Recomputes which tasks are visible (tp->vis_*) from the widget's actual
 * allotted w->len, which may be less than the natural width tasklist_measure()
 * reported if panel_layout() had to shrink it to fit the panel. Called at
 * the top of both paint() and on_button() so hit-testing and drawing can
 * never disagree about where a button (or the scroll arrows) actually is.
 *
 * Each end's TASKLIST_ARROW_W slot is reserved only while that specific
 * direction actually needs its arrow -- unlike the (always-both-reserved)
 * first cut of this, so scrolled all the way to one end lets the button
 * row use the *other* end's now-unneeded slot too, instead of leaving it
 * permanently blank. The left slot is trivial (scroll_offset > 0 alone
 * decides it, independent of how anything lays out); the right slot
 * isn't knowable until we see whether the visible buttons actually reach
 * the last display slot, which itself depends on how much room was
 * reserved -- so this tries with the right slot reserved first
 * (pessimistic), and only if the layout still reaches the end anyway,
 * retries once without it. Freeing that space can only let *more*
 * buttons fit, never fewer, so a "reaches the end" verdict from the first
 * pass only gets more true on the second, never flips back -- one retry
 * is always enough, no fixed point iteration needed. */
/* Floor tasklist_layout_visible()'s shrink-to-fit-one-more pass may bring
 * display slot `display_idx`'s button width down to -- its own natural
 * (unshrunk) width for an icon-only (compact=yes) or placeholder button,
 * since squeezing a square icon button narrower would just distort it,
 * never below its own natural width either way (a short title has nothing
 * to gain from being padded out towards the floor). */
static int tasklist_slot_min_w(const TasklistPriv *tp, int display_idx)
{
    int natural = tp->btn_w[display_idx];
    if (tp->compact_now || tp->tasks[tp->display_repr[display_idx]].is_placeholder) {
        return natural;
    }
    return natural < TASKLIST_SHRINK_MIN_WIDE ? natural : TASKLIST_SHRINK_MIN_WIDE;
}

/* auto_compact=: whether the row still doesn't fit with every wide button
 * shrunk to its floor, in which case it is drawn icon-only (btn_w[] set
 * to the square) before any scroll arrow shows up. Decided afresh from
 * nat_w[] on every layout, so the titles come back once there is room. */
static void tasklist_pick_compact(PanelWidget *w)
{
    TasklistPriv *tp = w->priv;
    tp->compact_now = tp->compact || !tasklist_shows_title(w);
    for (int i = 0; i < tp->n_display; i++) {
        tp->btn_w[i] = tp->nat_w[i];
    }
    if (tp->compact_now || !tp->auto_compact) {
        return;
    }
    int floor_total = 0;
    for (int i = 0; i < tp->n_display; i++) {
        floor_total += tasklist_slot_min_w(tp, i) + (i > 0 ? TASKLIST_BTN_GAP : 0);
    }
    if (floor_total <= w->len) {
        return;
    }
    tp->compact_now = 1;
    for (int i = 0; i < tp->n_display; i++) {
        tp->btn_w[i] = w->thickness;
    }
}

static void tasklist_layout_visible(PanelWidget *w)
{
    TasklistPriv *tp = w->priv;

    tasklist_pick_compact(w);

    int natural_total = 0;
    for (int i = 0; i < tp->n_display; i++) {
        natural_total += tp->btn_w[i] + (i > 0 ? TASKLIST_BTN_GAP : 0);
    }

    tp->scrollable = natural_total > w->len;

    if (!tp->scrollable) {
        /* Everything fits again (tasks closed since the user last
         * scrolled) -- snap back to the start instead of leaving
         * scroll_offset wherever it was, which would otherwise silently
         * skip however many leading buttons (pinned ones included) that
         * offset used to be scrolled past, with no arrows left to scroll
         * back and reveal them. */
        tp->scroll_offset = 0;
    } else if (tp->scroll_offset >= tp->n_display) {
        tp->scroll_offset = tp->n_display > 0 ? tp->n_display - 1 : 0;
    }
    if (tp->scroll_offset < 0) {
        tp->scroll_offset = 0;
    }

    int left_reserve = (tp->scrollable && tp->scroll_offset > 0) ? (TASKLIST_ARROW_W + TASKLIST_ARROW_GAP) : 0;
    int right_reserve = tp->scrollable ? (TASKLIST_ARROW_W + TASKLIST_ARROW_GAP) : 0;

    for (int pass = 0; pass < 2; pass++) {
        int content_avail = w->len - left_reserve - right_reserve;
        if (content_avail < 0) {
            content_avail = 0;
        }

        int cursor = left_reserve;
        tp->n_visible = 0;
        /* tp->vis_idx[] stores *display-slot* indices (0..n_display-1),
         * not raw tasks[] indices -- resolve via tp->display_repr[]
         * wherever the actual TaskEntry is needed. */
        for (int i = tp->scroll_offset; i < tp->n_display && tp->n_visible < MAX_TASKS; i++) {
            int bw = tp->btn_w[i];
            int gap = tp->n_visible > 0 ? TASKLIST_BTN_GAP : 0;
            if (tp->n_visible > 0 && cursor - left_reserve + gap + bw > content_avail) {
                break;
            }
            if (tp->n_visible == 0 && bw > content_avail) {
                bw = content_avail; /* clip the single button that still fits */
            }
            cursor += gap;
            tp->vis_idx[tp->n_visible] = i;
            tp->vis_x[tp->n_visible] = cursor;
            tp->vis_w[tp->n_visible] = bw;
            cursor += bw;
            tp->n_visible++;
        }

        /* The buttons above are still at their natural width, so whatever
         * content_avail is left over once the next task no longer fits is
         * just dead space -- rather than accept that, see how many more
         * *would* fit if every visible button (this new one included)
         * shrank towards tasklist_slot_min_w()'s floor, and if so, shrink
         * them all proportionally between that floor and each one's own
         * natural width until the whole set exactly fills content_avail.
         * Only ever grows tp->n_visible, never shrinks it below what the
         * natural-width loop above already found. */
        if (tp->scrollable && tp->n_visible > 0 && tp->scroll_offset + tp->n_visible < tp->n_display) {
            int m = tp->n_visible;
            long floor_sum = 0, natural_sum = 0;
            for (int i = 0; i < m; i++) {
                int di = tp->scroll_offset + i;
                floor_sum += tasklist_slot_min_w(tp, di);
                natural_sum += tp->btn_w[di];
                if (i > 0) {
                    floor_sum += TASKLIST_BTN_GAP;
                    natural_sum += TASKLIST_BTN_GAP;
                }
            }
            while (tp->scroll_offset + m < tp->n_display) {
                int di = tp->scroll_offset + m;
                long add = tasklist_slot_min_w(tp, di) + TASKLIST_BTN_GAP;
                if (floor_sum + add > content_avail) {
                    break;
                }
                floor_sum += add;
                natural_sum += tp->btn_w[di] + TASKLIST_BTN_GAP;
                m++;
            }
            if (m > tp->n_visible) {
                int total_gap = TASKLIST_BTN_GAP * (m - 1);
                long floor_content = floor_sum - total_gap;
                long natural_content = natural_sum - total_gap;
                int target_content = content_avail - total_gap;
                if (target_content < floor_content) {
                    target_content = (int)floor_content; /* shouldn't happen, feasibility already checked */
                }
                /* Interpolate every button between its own floor and its
                 * own natural width by the same fraction `t`, chosen so
                 * the whole row sums to exactly target_content -- pixel
                 * rounding may leave a few px of slack, not worth chasing
                 * for a taskbar row. */
                double t = natural_content > floor_content
                               ? (double)(target_content - floor_content) / (double)(natural_content - floor_content)
                               : 0.0;
                if (t < 0.0) {
                    t = 0.0;
                } else if (t > 1.0) {
                    t = 1.0;
                }
                int x = left_reserve;
                for (int i = 0; i < m; i++) {
                    int di = tp->scroll_offset + i;
                    int fl = tasklist_slot_min_w(tp, di);
                    int nat = tp->btn_w[di];
                    int bw = fl + (int)((nat - fl) * t);
                    if (i > 0) {
                        x += TASKLIST_BTN_GAP;
                    }
                    tp->vis_idx[i] = di;
                    tp->vis_x[i] = x;
                    tp->vis_w[i] = bw;
                    x += bw;
                }
                tp->n_visible = m;
            }
        }

        int reaches_end = tp->n_visible > 0 && tp->vis_idx[tp->n_visible - 1] >= tp->n_display - 1;
        if (pass == 0 && right_reserve > 0 && reaches_end) {
            right_reserve = 0; /* the reserved slot went unused -- retry without it */
            continue;
        }
        break;
    }

    tp->can_left = left_reserve > 0;
    tp->can_right = right_reserve > 0;
}

/* 1 if local_x falls inside an end's arrow slot that's actually reserved
 * right now (can_left/can_right -- see tasklist_layout_visible()'s doc
 * comment: a direction with nothing left to scroll to reserves no space
 * at all, so its slot is just ordinary button-row territory here, not an
 * arrow zone). Shared by every hit-test in this file (tooltip variants,
 * on_button's click routing) so none of them can disagree with paint()
 * about where the button row actually starts/ends. */
static int tasklist_in_arrow_zone(const TasklistPriv *tp, int w_len, int local_x)
{
    if (tp->can_left && local_x < TASKLIST_ARROW_W) {
        return 1;
    }
    if (tp->can_right && local_x >= w_len - TASKLIST_ARROW_W) {
        return 1;
    }
    return 0;
}

/* Lists the display slots a scroll arrow hides -- [0, scroll_offset) for
 * the left arrow, [vis_idx[n_visible-1]+1, n_display) for the right one --
 * one title per line, in the same order they'd scroll into view. A slot
 * collapsed into a group (display_count > 1) gets the application's name
 * plus its window count, same as the button itself shows. Returns the number of lines
 * written (0 if the arrow, despite being hovered, currently hides
 * nothing -- shouldn't happen since tasklist_in_arrow_zone() only answers
 * yes for a direction can_left/can_right already say has something). */
static int tasklist_list_overflow(const TasklistPriv *tp, int left, char *buf, size_t bufsz)
{
    int from, to; /* display-slot range, exclusive end */
    if (left) {
        from = 0;
        to = tp->scroll_offset;
    } else {
        from = tp->n_visible > 0 ? tp->vis_idx[tp->n_visible - 1] + 1 : tp->scroll_offset;
        to = tp->n_display;
    }
    size_t used = 0;
    int n = 0;
    for (int d = from; d < to && used < bufsz; d++) {
        int count = tp->display_count[d];
        int wrote;
        if (count > 1) {
            wrote = snprintf(buf + used, bufsz - used, "%s%s (%d)", n > 0 ? "\n" : "", tasklist_slot_title(tp, d), count);
        } else {
            wrote = snprintf(buf + used, bufsz - used, "%s%s", n > 0 ? "\n" : "", tasklist_slot_title(tp, d));
        }
        if (wrote < 0) {
            break;
        }
        used += (size_t)wrote;
        n++;
    }
    trim_to_utf8_boundary(buf); /* a snprintf() above that ran out of room could have cut mid-codepoint */
    return n;
}

/* Full (untruncated) title of whatever task button is under local_x, with
 * the anchor set to that specific button's span -- not the whole widget --
 * so the tooltip lines up with the actual task, same as on_button()'s
 * hit-testing. Over a scroll arrow instead: the titles of every task that
 * arrow would scroll into view, one per line (see tasklist_list_overflow()),
 * anchored on the arrow itself -- not clickable/closable, same as a
 * grouped button's tooltip below. A single (ungrouped, or group of one)
 * task is clickable exactly as before: the window's XID is packed into
 * *out_ctx for tooltip_activate()/tooltip_close_item() below. A grouped
 * button (count > 1) instead lists every member's title, one per line,
 * and isn't clickable -- which member "the click" should mean is
 * ambiguous from a tooltip; click the button itself for the selection
 * popup (see tasklist_on_button()). */
static int tasklist_get_tooltip(PanelWidget *w, int local_x, char *buf, size_t bufsz, int *anchor_x, int *anchor_w,
                                 int *out_closable, void **out_ctx)
{
    TasklistPriv *tp = w->priv;
    local_x = tasklist_main_from_local_x(w, local_x);
    if (local_x < 0) {
        return 0;
    }
    tasklist_layout_visible(w);

    if (tasklist_in_arrow_zone(tp, w->len, local_x)) {
        int left = tp->can_left && local_x < TASKLIST_ARROW_W;
        if (tasklist_list_overflow(tp, left, buf, bufsz) == 0) {
            return 0;
        }
        *out_closable = 0;
        *out_ctx = NULL;
        *anchor_x = left ? 0 : w->len - TASKLIST_ARROW_W;
        *anchor_w = TASKLIST_ARROW_W;
        return 1;
    }
    for (int vi = 0; vi < tp->n_visible; vi++) {
        if (local_x >= tp->vis_x[vi] && local_x < tp->vis_x[vi] + tp->vis_w[vi]) {
            int d = tp->vis_idx[vi];
            int repr = tp->display_repr[d];
            if (tp->display_count[d] > 1) {
                int members[MAX_TASKS];
                int n = tasklist_group_members(tp, repr, members, MAX_TASKS);
                size_t used = 0;
                for (int m = 0; m < n && used < bufsz; m++) {
                    int wrote = snprintf(buf + used, bufsz - used, "%s%s", m > 0 ? "\n" : "", tp->tasks[members[m]].title);
                    if (wrote < 0) {
                        break;
                    }
                    used += (size_t)wrote;
                }
                /* A snprintf() above that ran out of room could have cut
                 * the last title mid-codepoint. */
                trim_to_utf8_boundary(buf);
                *out_closable = 0;
                *out_ctx = NULL;
            } else {
                copy_utf8_truncated(buf, bufsz, tp->tasks[repr].title);
                /* A placeholder (pinned, not running) has no window to
                 * close -- see tasklist_on_button()'s own placeholder
                 * branch for its actual click behavior (launch), which
                 * goes through the button itself, not this tooltip. */
                *out_closable = !tp->tasks[repr].is_placeholder;
                *out_ctx = (void *)(uintptr_t)tp->tasks[repr].win;
            }
            *anchor_x = tp->vis_x[vi];
            *anchor_w = tp->vis_w[vi];
            return 1;
        }
    }
    return 0;
}

static void tasklist_tooltip_activate(PanelWidget *w, void *ctx)
{
    (void)w;
    Window win = (Window)(uintptr_t)ctx;
    ewmh_activate(win);
    XFlush(g_dpy);
}

/* The task button under a main-axis position, running or pinned;
 * NULL over an arrow or a gap. */
static TaskEntry *tasklist_entry_at(PanelWidget *w, int main_pos)
{
    TasklistPriv *tp = w->priv;
    tasklist_layout_visible(w);
    if (main_pos < 0 || tasklist_in_arrow_zone(tp, w->len, main_pos)) {
        return NULL;
    }
    for (int vi = 0; vi < tp->n_visible; vi++) {
        if (main_pos >= tp->vis_x[vi] && main_pos < tp->vis_x[vi] + tp->vis_w[vi]) {
            return &tp->tasks[tp->display_repr[tp->vis_idx[vi]]];
        }
    }
    return NULL;
}

/* dnd_hover_window/dnd_accepts_files probe: convert the physical
 * local_x to the main axis and remember it for the drop, which
 * arrives after hover (and with it the vertical bar's main-axis
 * position) is gone. */
static TaskEntry *tasklist_dnd_entry_at(PanelWidget *w, int local_x)
{
    TasklistPriv *tp = w->priv;
    int main_pos = tasklist_main_from_local_x(w, local_x);
    if (main_pos >= 0) {
        tp->dnd_main_pos = main_pos;
    }
    return tasklist_entry_at(w, main_pos);
}

/* Files dropped on a button open with that button's app -- its .desktop
 * Exec=, looked up only now since that scans the application dirs. Any
 * button with a WM_CLASS says yes while the drag moves; one whose app has
 * no .desktop entry then turns the drop down. */
static int tasklist_dnd_accepts_files(PanelWidget *w, int local_x)
{
    TaskEntry *e = tasklist_dnd_entry_at(w, local_x);
    return e && e->wm_class[0];
}

static int tasklist_dnd_drop_files(PanelWidget *w, int local_x, const char *const *paths, int n)
{
    /* Hover is cleared by now; on a vertical bar the stored local_x
     * is only the cross axis, so fall back to the probed position. */
    int main_pos = tasklist_main_from_local_x(w, local_x);
    if (main_pos < 0) {
        main_pos = ((TasklistPriv *)w->priv)->dnd_main_pos;
    }
    TaskEntry *e = tasklist_entry_at(w, main_pos);
    if (!e || !e->wm_class[0]) {
        return 0;
    }
    char desktop_path[PATH_MAX] = "";
    if (!desktop_entry_find_by_wm_class(e->wm_class, NULL, 0, NULL, 0, NULL, 0, desktop_path, sizeof(desktop_path))) {
        /* Same "first word of the class" retry tasklist_launch_class()
         * makes. */
        char first_word[64];
        snprintf(first_word, sizeof(first_word), "%s", e->wm_class);
        char *sp = strpbrk(first_word, " \t");
        if (!sp) {
            return 0;
        }
        *sp = 0;
        if (!desktop_entry_find_by_wm_class(first_word, NULL, 0, NULL, 0, NULL, 0, desktop_path,
                                            sizeof(desktop_path))) {
            return 0;
        }
    }
    for (int i = 0; i < n;) {
        char cmd[4096];
        int used = xis_desktop_build_exec_with_files(desktop_path, paths + i, n - i, cmd, sizeof(cmd));
        if (used <= 0) {
            return i > 0;
        }
        run_detached(cmd);
        i += used;
    }
    return 1;
}

/* A drag held over a task button raises that window (xdnd.c). A grouped
 * button raises its representative -- the drag can't open the group's
 * pick list the way a click does. */
static Window tasklist_dnd_hover_window(PanelWidget *w, int local_x)
{
    TaskEntry *e = tasklist_dnd_entry_at(w, local_x);
    return e && !e->is_placeholder ? e->win : None;
}

static void tasklist_tooltip_close_item(PanelWidget *w, void *ctx)
{
    (void)w;
    Window win = (Window)(uintptr_t)ctx;
    ewmh_close(win);
    XFlush(g_dpy);
}

/* Matches the hovered task's window to an active MPRIS player by PID
 * (mpris.c polls the bus separately; this is just a cheap lookup against
 * that cache). Re-resolves the task from local_x the same way
 * tasklist_get_tooltip() does rather than trusting it was called
 * first/last -- tooltip.c calls both independently. */
static int tasklist_get_tooltip_mpris(PanelWidget *w, int local_x, char *out_busname, size_t bufsz, int *out_playing)
{
    TasklistPriv *tp = w->priv;
    local_x = tasklist_main_from_local_x(w, local_x);
    if (local_x < 0) {
        return 0;
    }
    tasklist_layout_visible(w);

    if (tasklist_in_arrow_zone(tp, w->len, local_x)) {
        return 0;
    }
    for (int vi = 0; vi < tp->n_visible; vi++) {
        if (local_x >= tp->vis_x[vi] && local_x < tp->vis_x[vi] + tp->vis_w[vi]) {
            int d = tp->vis_idx[vi];
            if (tp->display_count[d] > 1) {
                return 0; /* which member's player? -- ambiguous while grouped */
            }
            if (tp->tasks[tp->display_repr[d]].is_placeholder) {
                return 0; /* pinned, not running -- no window to ask for a pid */
            }
            Window win = tp->tasks[tp->display_repr[d]].win;
            unsigned long pid = ewmh_get_pid(win);
            return mpris_find_for_pid(pid, out_busname, bufsz, out_playing);
        }
    }
    return 0;
}

/* Speaker button of the tooltip's media row: the hovered (ungrouped, running)
 * task's process and whether its audio is muted. */
static int tasklist_get_tooltip_audio(PanelWidget *w, int local_x, unsigned long *out_pid, int *out_state)
{
    TasklistPriv *tp = w->priv;
    local_x = tasklist_main_from_local_x(w, local_x);
    if (local_x < 0) {
        return 0;
    }
    tasklist_layout_visible(w);

    if (tasklist_in_arrow_zone(tp, w->len, local_x)) {
        return 0;
    }
    for (int vi = 0; vi < tp->n_visible; vi++) {
        if (local_x >= tp->vis_x[vi] && local_x < tp->vis_x[vi] + tp->vis_w[vi]) {
            int d = tp->vis_idx[vi];
            if (tp->display_count[d] > 1 || tp->tasks[tp->display_repr[d]].is_placeholder) {
                return 0;
            }
            const TaskEntry *e = &tp->tasks[tp->display_repr[d]];
            if (!e->audio) {
                return 0;
            }
            *out_pid = ewmh_get_pid(e->win);
            *out_state = e->audio;
            return *out_pid != 0;
        }
    }
    return 0;
}

/* thumb_w=/thumb_h= -- see TasklistPriv's own doc comment. Queried by
 * tooltip.c regardless of show_thumbs (a grouped hover's thumbnails go
 * through get_tooltip_group() instead, but still want this same box
 * size), so this doesn't gate on show_thumbs the way tasklist_get_
 * tooltip_thumb() below does. 0 = "not configured" for either axis --
 * report nothing (tooltip.c's own default box) rather than a 0x0 box. */
static int tasklist_get_tooltip_thumb_size(PanelWidget *w, int *out_w, int *out_h)
{
    TasklistPriv *tp = w->priv;
    if (tp->thumb_w <= 0 && tp->thumb_h <= 0) {
        return 0;
    }
    *out_w = tp->thumb_w > 0 ? tp->thumb_w : DEFAULT_TASKLIST_THUMB_W;
    *out_h = tp->thumb_h > 0 ? tp->thumb_h : DEFAULT_TASKLIST_THUMB_H;
    return 1;
}

/* live_thumbs= -- see TasklistPriv's own doc comment. Queried by
 * tooltip.c regardless of show_thumbs, the same way (and for the same
 * reason) as tasklist_get_tooltip_thumb_size() above: a grouped hover
 * draws its thumbnails without going through get_tooltip_thumb() at all,
 * and wants this answer too. */
static int tasklist_get_tooltip_thumb_live(PanelWidget *w)
{
    TasklistPriv *tp = w->priv;
    return tp->live_thumbs;
}

/* Same re-resolve-from-local_x pattern as tasklist_get_tooltip_mpris()
 * above -- only offers a thumbnail when show_thumbs=yes; thumb.c/
 * tooltip.c handle the "no compositor / not built with libXcomposite"
 * case themselves, so this doesn't need to check thumb_available() too. */
static int tasklist_get_tooltip_thumb(PanelWidget *w, int local_x, Window *out_win)
{
    TasklistPriv *tp = w->priv;
    if (!tp->show_thumbs) {
        return 0;
    }
    local_x = tasklist_main_from_local_x(w, local_x);
    if (local_x < 0) {
        return 0;
    }
    tasklist_layout_visible(w);

    if (tasklist_in_arrow_zone(tp, w->len, local_x)) {
        return 0;
    }
    for (int vi = 0; vi < tp->n_visible; vi++) {
        if (local_x >= tp->vis_x[vi] && local_x < tp->vis_x[vi] + tp->vis_w[vi]) {
            int d = tp->vis_idx[vi];
            if (tp->display_count[d] > 1) {
                return 0; /* which member's window to preview? -- ambiguous while grouped */
            }
            if (tp->tasks[tp->display_repr[d]].is_placeholder) {
                return 0; /* pinned, not running -- no window to thumbnail */
            }
            *out_win = tp->tasks[tp->display_repr[d]].win;
            return 1;
        }
    }
    return 0;
}

/* Same re-resolve-from-local_x pattern as the other get_tooltip_* callbacks
 * -- fills every member window of the hovered *grouped* button (count > 1)
 * so tooltip.c can render its multi-window layout; returns 0 for anything
 * else (no button under local_x, or an ungrouped one, which
 * tasklist_get_tooltip_thumb() above already handles on its own). */
static int tasklist_get_tooltip_group(PanelWidget *w, int local_x, TooltipGroupItem *out_items, int max_items,
                                       int *out_n)
{
    TasklistPriv *tp = w->priv;
    local_x = tasklist_main_from_local_x(w, local_x);
    if (local_x < 0) {
        return 0;
    }
    tasklist_layout_visible(w);

    if (tasklist_in_arrow_zone(tp, w->len, local_x)) {
        return 0;
    }
    for (int vi = 0; vi < tp->n_visible; vi++) {
        if (local_x >= tp->vis_x[vi] && local_x < tp->vis_x[vi] + tp->vis_w[vi]) {
            int d = tp->vis_idx[vi];
            if (tp->display_count[d] <= 1) {
                return 0;
            }
            int members[MAX_TASKS];
            int n = tasklist_group_members(tp, tp->display_repr[d], members, MAX_TASKS);
            int n_out = 0;
            for (int m = 0; m < n && n_out < max_items; m++) {
                out_items[n_out].win = tp->tasks[members[m]].win;
                snprintf(out_items[n_out].title, sizeof(out_items[0].title), "%s", tp->tasks[members[m]].title);
                n_out++;
            }
            *out_n = n_out;
            return 1;
        }
    }
    return 0;
}

/* Whether this panel's own cross-axis (thickness) coordinate 0 -- the
 * physical left/top edge of the slot every button paints from, see
 * tasklist_paint() -- is the side that actually touches the output's
 * own screen border, as opposed to the side that faces into the
 * desktop. EDGE_TOP and EDGE_LEFT dock flush against the output's own
 * (x0,y0) corner with no inset (xispanel.c's panel_update_geometry()),
 * so their local 0 *is* that border; EDGE_BOTTOM and EDGE_RIGHT dock
 * at the far corner instead, so it's local 0+thickness that touches
 * it. Used by running_indicator_side= to turn "near"/"far" into an
 * actual cross-axis pixel offset, on any edge: the indicator itself
 * never rotates, only its near/far side follows the edge. */
static int tasklist_indicator_at_start(Panel *p)
{
    return p->edge == EDGE_TOP || p->edge == EDGE_LEFT;
}

/* Speaker badge on the icon's top-right corner (the other three are taken by
 * the desktop number, the group count and nothing yet): a dark disc with a
 * speaker, plus sound waves, or a slash when every stream is muted. Purely
 * visual -- mute lives in the context menu. */
static void tasklist_draw_audio_badge(cairo_t *cr, Panel *p, double right, double top, int icon_px, int muted)
{
    double d = icon_px * 0.5;
    if (d < 10) {
        d = 10;
    }
    double cx = right - d / 2.0 + d * 0.15, cy = top + d / 2.0 - d * 0.15;
    cairo_set_source_rgba(cr, 0, 0, 0, 0.6);
    cairo_arc(cr, cx, cy, d / 2.0, 0, 2 * M_PI);
    cairo_fill(cr);

    double u = d / 10.0;
    cairo_set_source_rgba(cr, p->fg_r, p->fg_g, p->fg_b, 0.95);
    cairo_move_to(cr, cx - 3.2 * u, cy - 1.3 * u);
    cairo_line_to(cr, cx - 1.6 * u, cy - 1.3 * u);
    cairo_line_to(cr, cx + 0.4 * u, cy - 3.0 * u);
    cairo_line_to(cr, cx + 0.4 * u, cy + 3.0 * u);
    cairo_line_to(cr, cx - 1.6 * u, cy + 1.3 * u);
    cairo_line_to(cr, cx - 3.2 * u, cy + 1.3 * u);
    cairo_close_path(cr);
    cairo_fill(cr);

    cairo_set_line_width(cr, u > 1.0 ? u * 0.8 : 1.0);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    if (muted) {
        cairo_move_to(cr, cx + 1.6 * u, cy - 1.6 * u);
        cairo_line_to(cr, cx + 4.2 * u, cy + 1.6 * u);
        cairo_move_to(cr, cx + 4.2 * u, cy - 1.6 * u);
        cairo_line_to(cr, cx + 1.6 * u, cy + 1.6 * u);
        cairo_stroke(cr);
    } else {
        cairo_arc(cr, cx + 0.4 * u, cy, 2.4 * u, -M_PI / 3, M_PI / 3);
        cairo_stroke(cr);
        cairo_arc(cr, cx + 0.4 * u, cy, 4.0 * u, -M_PI / 3, M_PI / 3);
        cairo_stroke(cr);
    }
}

/* One end's scroll arrow, filling its TASKLIST_ARROW_W (main axis) x
 * thickness (cross axis) slot at main-axis `slot_main` -- `dir` -1
 * points back along the bar (earlier tasks: left, or up on a vertical
 * bar), +1 forward (later tasks: right, or down); only called while
 * that direction actually has something to scroll to (see
 * tasklist_paint()), so there's no "exhausted" look to draw any more.
 * icons/scroll-back.png / scroll-forward.png replace the vector
 * triangle when the theme ships them, turned to point along the bar
 * on a vertical panel. */
static void tasklist_draw_arrow(cairo_t *cr, Panel *p, int slot_main, int thickness, int dir, int vertical)
{
    double cmain = slot_main + TASKLIST_ARROW_W / 2.0;
    double ccross = thickness / 2.0;
    double cx = vertical ? ccross : cmain;
    double cy = vertical ? cmain : ccross;
    int arrow_px = thickness - 10 > 6 ? thickness - 10 : 6;
    if (arrow_px > TASKLIST_ARROW_W) {
        arrow_px = TASKLIST_ARROW_W;
    }
    cairo_surface_t *icon = panel_theme_icon(p, dir < 0 ? "scroll-back" : "scroll-forward", arrow_px);
    if (icon) {
        if (vertical) {
            /* The themed glyph points left/right; a quarter turn
             * points it up/down the bar. */
            cairo_save(cr);
            cairo_translate(cr, cx, cy);
            cairo_rotate(cr, M_PI / 2.0);
            xis_icon_draw_scaled(cr, icon, -arrow_px / 2.0, -arrow_px / 2.0, arrow_px);
            cairo_restore(cr);
        } else {
            xis_icon_draw_scaled(cr, icon, cx - arrow_px / 2.0, cy - arrow_px / 2.0, arrow_px);
        }
        return;
    }
    double half = thickness * 0.21;
    /* Tip toward the scroll direction, flat edge behind it, in
     * main/cross coordinates mapped to physical x/y. */
    const double pts[3][2] = {{cmain - dir * half * 0.7, ccross - half},
                              {cmain - dir * half * 0.7, ccross + half},
                              {cmain + dir * half * 0.7, ccross}};
    cairo_set_source_rgba(cr, p->fg_r, p->fg_g, p->fg_b, 0.85);
    for (int i = 0; i < 3; i++) {
        double px = vertical ? pts[i][1] : pts[i][0];
        double py = vertical ? pts[i][0] : pts[i][1];
        if (i == 0) {
            cairo_move_to(cr, px, py);
        } else {
            cairo_line_to(cr, px, py);
        }
    }
    cairo_close_path(cr);
    cairo_fill(cr);
}

static void tasklist_paint(PanelWidget *w, cairo_t *cr)
{
    TasklistPriv *tp = w->priv;
    Panel *p = w->panel;
    int ox, oy, owidth, oheight;
    widget_get_rect(w, &ox, &oy, &owidth, &oheight);
    (void)owidth;
    (void)oheight;

    tasklist_layout_visible(w);

    Window active = ewmh_resolve_active_for_output(p->output, NULL, NULL);
    int icon_px = icon_size_for(w->thickness, tp->icon_padding);
    /* Buttons are laid out on the main axis (vis_x/vis_w) and mapped
     * to the slot's physical rect here: x=main/y=cross on a horizontal
     * bar, x=cross/y=main on a vertical one. Icons and badges draw
     * upright in that physical space; only the title turns. */
    int vertical = tasklist_vertical(w);
    int hover_phys_x = -1, hover_phys_y = -1;
    int has_hover = panel_widget_hover_local_x(w, &hover_phys_x) && panel_widget_hover_local_y(w, &hover_phys_y);
    int hover_main = vertical ? hover_phys_y : hover_phys_x;

    for (int vi = 0; vi < tp->n_visible; vi++) {
        int d = tp->vis_idx[vi];
        int group_count = tp->display_count[d];
        TaskEntry *e = &tp->tasks[tp->display_repr[d]];
        int bw = tp->vis_w[vi];
        /* This button's physical rect. */
        int bx = ox + (vertical ? 0 : tp->vis_x[vi]);
        int by = oy + (vertical ? tp->vis_x[vi] : 0);
        int btn_pw = vertical ? w->thickness : bw;
        int btn_ph = vertical ? bw : w->thickness;

        if (!e->is_placeholder) {
            if (!vertical) {
                ewmh_set_icon_geometry(e->win, p->x + w->x + tp->vis_x[vi], p->y, bw, w->thickness);
            } else {
                ewmh_set_icon_geometry(e->win, p->x, p->y + w->x + tp->vis_x[vi], w->thickness, bw);
            }
        }

        /* Hover feedback drawn first, active-window highlight on top of
         * it -- both are the same fg-colored translucent rect, layering
         * just makes an active *and* hovered button a bit more opaque
         * rather than fighting for the same pixels. An urgent task blinks
         * the same hover look at 2fps regardless of the real pointer
         * position -- see ewmh_get_urgent()/TASKLIST_URGENT_BLINK_PERIOD_MS. */
        int real_hover = has_hover && hover_main >= tp->vis_x[vi] && hover_main < tp->vis_x[vi] + bw;
        int urgent_blink_on = e->urgent && (now_ms() / TASKLIST_URGENT_BLINK_PERIOD_MS) % 2 == 0;
        /* active != None guards against every placeholder (pinned-but-
         * not-running app, win == None) matching at once whenever nothing
         * actually has focus -- e.g. right after switching to an empty
         * desktop -- which would otherwise paint this same highlight on
         * every one of them simultaneously. */
        int is_active = active != None && e->win == active;

        /* A theme with tasks.png draws a real button per state instead
         * (see panel_draw_task_button()); one state per button, highest
         * priority wins, rather than the color path's layering. */
        int state = SKIN_NORMAL;
        if (is_active) {
            state = SKIN_ACTIVE;
        }
        if (real_hover) {
            state = SKIN_HOVER;
        }
        if (urgent_blink_on) {
            state = SKIN_ATTENTION;
        }
        if (!panel_draw_skin(&p->tasks_skin, cr, state, bx, by, btn_pw, btn_ph)) {
            if (real_hover || urgent_blink_on) {
                widget_paint_hover_cell(w, cr, bx, by, btn_pw, btn_ph);
            }
            if (is_active) {
                cairo_set_source_rgba(cr, p->fg_r, p->fg_g, p->fg_b, 0.18);
                cairo_rectangle(cr, bx, by, btn_pw, btn_ph);
                cairo_fill(cr);
            }
        }

        /* Icon's left margin: centered within the square button in
         * compact/placeholder mode (bw == w->thickness there, which can be
         * wider than icon_px+8 whenever icon_padding= is in play), the
         * usual fixed 4px in wide mode (bw already sized around exactly
         * that in tasklist_measure()). */
        int icon_x_off = (tp->compact_now || e->is_placeholder) ? (bw - icon_px) / 2 : 4;
        /* Icon's physical top-left: main-axis offset as above, centred
         * across the thickness, upright whatever rotate= says. */
        int icon_cross_off = (w->thickness - icon_px) / 2;
        int icon_x = bx + (vertical ? icon_cross_off : icon_x_off);
        int icon_y = by + (vertical ? icon_x_off : icon_cross_off);
        /* Clipped to the button first: an unclipped group is as big as the
         * whole panel, so every button, every repaint, composited a full
         * panel-width strip just to dim (or not) its own few pixels --
         * most of the CPU a hover sweep across the taskbar cost. */
        cairo_save(cr);
        cairo_rectangle(cr, bx, by, btn_pw, btn_ph);
        cairo_clip(cr);
        cairo_push_group(cr);
        const char *slot_title = tasklist_slot_title(tp, d);
        cairo_surface_t *slot_icon = tasklist_slot_icon(tp, d);
        if (slot_icon) {
            xis_icon_draw_scaled(cr, slot_icon, icon_x, icon_y, icon_px);
        } else {
            draw_fallback_icon(cr, icon_x, icon_y, icon_px, slot_title, p->fg_r, p->fg_g, p->fg_b,
                                panel_text_size(p));
        }
        if (!tp->compact_now && !e->is_placeholder) {
            /* Pango draws e->title directly -- no manual truncation
             * buffer needed, it ellipsizes to fit on its own, and (unlike
             * the plain cairo_show_text() this replaced) does per-glyph
             * font fallback, so a title in a script the configured UI
             * font doesn't cover still renders instead of showing tofu
             * boxes. See pango_text.c. The title area is the button past
             * the icon square; the text turns by rotate_hint inside it
             * (compact_now already covers the combinations where that
             * run would cross the thickness). */
            cairo_set_source_rgba(cr, p->fg_r, p->fg_g, p->fg_b, 0.95);
            int t0 = tp->vis_x[vi] + icon_px + 10;
            int t1 = tp->vis_x[vi] + bw - 6;
            if (w->rotate_hint == 0) {
                pango_show_text_boxed_bold(cr, ox + t0, oy, w->thickness, t1 - t0, panel_text_size(p), slot_title,
                                            e->urgent, NULL, p);
            } else if (t1 > t0) {
                cairo_save(cr);
                cairo_translate(cr, ox + (vertical ? w->thickness / 2.0 : (t0 + t1) / 2.0),
                                oy + (vertical ? (t0 + t1) / 2.0 : w->thickness / 2.0));
                cairo_rotate(cr, w->rotate_hint * M_PI / 180.0);
                pango_show_text_boxed_bold(cr, -(t1 - t0) / 2.0, -w->thickness / 2.0, w->thickness, t1 - t0,
                                            panel_text_size(p), slot_title, e->urgent, NULL, p);
                cairo_restore(cr);
            }
        }
        if (tp->show_desktop_badge && tp->n_desktops > 1 && e->desktop >= 0) {
            char badge[16];
            snprintf(badge, sizeof(badge), "%d", e->desktop + 1);
            double badge_fs = w->thickness * 0.28;
            cairo_set_font_size(cr, badge_fs);
            cairo_text_extents_t bext;
            cairo_text_extents(cr, badge, &bext);
            double bx2 = icon_x + icon_px - bext.width;
            double by2 = icon_y + icon_px;
            cairo_set_source_rgba(cr, 0, 0, 0, 0.55);
            cairo_rectangle(cr, bx2 - 2, by2 - bext.height - 1, bext.width + 4, bext.height + 3);
            cairo_fill(cr);
            cairo_set_source_rgba(cr, p->fg_r, p->fg_g, p->fg_b, 0.95);
            cairo_move_to(cr, bx2, by2);
            cairo_show_text(cr, badge);
            cairo_set_font_size(cr, panel_text_size(p));
        }
        if (e->audio) {
            tasklist_draw_audio_badge(cr, p, icon_x + icon_px, icon_y, icon_px, e->audio == 2);
        }
        if (group_count > 1) {
            /* Bottom-left of the icon -- deliberately the corner the
             * desktop badge (bottom-right) never uses, so both can be
             * shown at once without overlapping. */
            char badge[16];
            snprintf(badge, sizeof(badge), "%d", group_count);
            double badge_fs = w->thickness * 0.28;
            cairo_set_font_size(cr, badge_fs);
            cairo_text_extents_t bext;
            cairo_text_extents(cr, badge, &bext);
            double bx2 = icon_x;
            double by2 = icon_y + icon_px;
            cairo_set_source_rgba(cr, 0, 0, 0, 0.55);
            cairo_rectangle(cr, bx2 - 2, by2 - bext.height - 1, bext.width + 4, bext.height + 3);
            cairo_fill(cr);
            cairo_set_source_rgba(cr, p->fg_r, p->fg_g, p->fg_b, 0.95);
            cairo_move_to(cr, bx2, by2);
            cairo_show_text(cr, badge);
            cairo_set_font_size(cr, panel_text_size(p));
        }
        cairo_pop_group_to_source(cr);
        cairo_paint_with_alpha(cr, e->minimized ? 0.55 : 1.0);
        if (tp->running_indicator != RUNNING_INDICATOR_NONE && !e->is_placeholder) {
            int at_start = tasklist_indicator_at_start(p);
            if (!tp->running_indicator_near) {
                at_start = !at_start;
            }
            int sz = tp->running_indicator_size;
            /* Cross-axis centre of the mark: near/far screen edge,
             * whichever physical side that is on this panel. */
            double mid = at_start ? (sz / 2.0) : (w->thickness - sz / 2.0);
            cairo_set_source_rgba(cr, p->fg_r, p->fg_g, p->fg_b, 0.9);
            if (tp->running_indicator == RUNNING_INDICATOR_DOT) {
                int max_dots = icon_px / (2 * sz);
                if (max_dots < 1) {
                    max_dots = 1;
                }
                int n_dots = group_count < max_dots ? group_count : max_dots;
                if (n_dots < 1) {
                    n_dots = 1;
                }
                /* Dots spread along the main axis, centred on the
                 * icon, at the near/far cross-axis edge. */
                double cmain = tp->vis_x[vi] + icon_x_off + icon_px / 2.0;
                for (int di = 0; di < n_dots; di++) {
                    double dmain = cmain + (di - (n_dots - 1) / 2.0) * 2 * sz;
                    cairo_arc(cr, ox + (vertical ? mid : dmain), oy + (vertical ? dmain : mid), sz / 2.0, 0,
                              2 * M_PI);
                    cairo_fill(cr);
                }
            } else if (vertical) {
                cairo_rectangle(cr, ox + mid - sz / 2.0, icon_y, sz, icon_px);
                cairo_fill(cr);
            } else {
                cairo_rectangle(cr, icon_x, oy + mid - sz / 2.0, icon_px, sz);
                cairo_fill(cr);
            }
        }
        cairo_restore(cr);
    }

    /* Each end's arrow only occupies (and is only drawn into) its own
     * reserved TASKLIST_ARROW_W slot -- see tasklist_layout_visible()'s
     * doc comment -- and only appears at all while that direction
     * actually has something to scroll to; there's no "exhausted, dimmed"
     * state to show any more since an unusable arrow simply isn't drawn,
     * leaving its slot as plain background instead. */
    if (tp->can_left) {
        tasklist_draw_arrow(cr, p, 0, w->thickness, -1, vertical);
    }
    if (tp->can_right) {
        tasklist_draw_arrow(cr, p, w->len - TASKLIST_ARROW_W, w->thickness, 1, vertical);
    }
}

/* Tags a placeholder's context-menu ctx (see tasklist_on_button()'s
 * Button3 handling) so tasklist_menu_select() can tell it apart from a
 * real window's XID -- a real Window is always a server-assigned CARD32
 * resource ID (< 2^32 by the X11 protocol itself), so any ctx at or
 * above 2^32 unambiguously means "not a real window". The low bits carry
 * the pinned app's index into tp->pinned[] directly (not its wm_class or
 * anything heap-allocated) -- safe because pinned[] can only ever be
 * mutated by this same menu's own "Desafixar" selection, and menu.c only
 * ever has one menu open at a time, so nothing else can reorder it while
 * this ctx is outstanding. */
#define TASKLIST_PLACEHOLDER_CTX_TAG (1ULL << 32)

/* ctx tags for a grouped button's menu (see tasklist_on_button()'s
 * display_count > 1 handling): distinct bits from TASKLIST_PLACEHOLDER_
 * CTX_TAG above and carrying no extra data of their own (unlike that one,
 * which ORs a pinned[] index into its low bits) -- the actual per-item
 * target window/action live in tp->menu_group_win[]/menu_group_local_idx[]
 * instead, indexed by tasklist_menu_select()'s `index` (the flat item
 * position menu.c always passes, regardless of tree nesting). PICK is the
 * plain Button1 "which task?" list (selecting activates that window
 * directly); ACTIONS is the Button3 tree (each member's title has the
 * usual per-window action set as its submenu). */
#define TASKLIST_GROUP_PICK_CTX_TAG (1ULL << 33)
#define TASKLIST_GROUP_ACTIONS_CTX_TAG (1ULL << 34)

/* Jumplist entries appended to a task's context menu after its own
 * fixed items -- see tasklist_on_button()'s Button3 handling and
 * tasklist_menu_select()'s index >= its own fixed-item-count case.
 * Small on purpose: this is a right-click menu, not a submenu, and no
 * real app's Actions= list runs anywhere near this many entries. */
#define MAX_JUMPLIST_ACTIONS 6

/* Recent-files entries appended after the jumplist actions, same menu
 * -- see MAX_JUMPLIST_ACTIONS above and TasklistJumplist below. Capped
 * independent of TasklistPriv::recent_max (the user-configured count),
 * which this clamps down to if larger. */
#define MAX_RECENT_ITEMS 6

/* Everything a task's right-click menu's jumplist section (actions +
 * recent files) needs, re-derived from wm_class alone at both build
 * time (tasklist_on_button()) and selection time (tasklist_menu_
 * select()) via tasklist_resolve_jumplist() -- see its doc comment for
 * why nothing here is kept around between the two. */
typedef struct {
    char desktop_path[PATH_MAX];
    char action_names[MAX_JUMPLIST_ACTIONS][128];
    char action_execs[MAX_JUMPLIST_ACTIONS][512];
    int n_actions;
    char recent_paths[MAX_RECENT_ITEMS][PATH_MAX];
    int n_recent;
} TasklistJumplist;

/* Resolves wm_class to its .desktop file (if any) and, from that, its
 * jumplist actions and up to recent_max (clamped to MAX_RECENT_ITEMS)
 * of its own recently-used.xbel entries. Called both when building a
 * task's context menu and, again, when tasklist_menu_select() resolves
 * which item was picked -- re-read rather than kept around from the
 * menu-build call, the same "re-read at click/select time" call
 * xisserve's own launcher makes for this identical feature (a fresh
 * .desktop-file directory scan per right-click is cheap enough, and
 * avoids threading extra state through panel_menu_open()'s single
 * opaque ctx pointer, which tasklist.c already uses for the window/
 * placeholder identity). */
static void tasklist_resolve_jumplist(const char *wm_class, int recent_max, TasklistJumplist *jl)
{
    memset(jl, 0, sizeof(*jl));
    if (!wm_class || !wm_class[0]) {
        return;
    }
    desktop_entry_find_by_wm_class(wm_class, NULL, 0, NULL, 0, NULL, 0, jl->desktop_path, sizeof(jl->desktop_path));
    if (!jl->desktop_path[0]) {
        return;
    }
    jl->n_actions = xis_desktop_load_actions(jl->desktop_path, jl->action_names, jl->action_execs,
                                                MAX_JUMPLIST_ACTIONS);
    int cap = recent_max < MAX_RECENT_ITEMS ? recent_max : MAX_RECENT_ITEMS;
    if (cap > 0) {
        jl->n_recent = desktop_recent_files_for_app(wm_class, jl->recent_paths, cap);
    }
}

/* Appends jl's actions then its recent files to items[] (each of its
 * own section preceded by a separator), advancing *n -- shared by both
 * places tasklist_on_button() builds a context menu (real window,
 * placeholder). Caller's items[] must have room for up to 2 +
 * MAX_JUMPLIST_ACTIONS + MAX_RECENT_ITEMS more slots. */
static void tasklist_jumplist_append_items(const TasklistJumplist *jl, MenuItem *items, int *n)
{
    if (jl->n_actions > 0) {
        items[*n].label[0] = 0;
        items[*n].enabled = 0;
        items[*n].is_separator = 1;
        (*n)++;
        for (int i = 0; i < jl->n_actions; i++) {
            snprintf(items[*n].label, sizeof(items[*n].label), "%s", jl->action_names[i]);
            items[*n].enabled = 1;
            items[*n].is_separator = 0;
            (*n)++;
        }
    }
    if (jl->n_recent > 0) {
        items[*n].label[0] = 0;
        items[*n].enabled = 0;
        items[*n].is_separator = 1;
        (*n)++;
        for (int i = 0; i < jl->n_recent; i++) {
            const char *base = strrchr(jl->recent_paths[i], '/');
            base = base ? base + 1 : jl->recent_paths[i];
            snprintf(items[*n].label, sizeof(items[*n].label), "%s", base);
            items[*n].enabled = 1;
            items[*n].is_separator = 0;
            (*n)++;
        }
    }
}

/* Maps an absolute `index` into the items[] tasklist_jumplist_append_
 * items() built back to which jumplist-or-recent entry it is --
 * `fixed_count` is how many ordinary (non-jumplist) items came before
 * it in that same menu (8 for a real window, 2 for a placeholder).
 * Returns 0 for a separator or out-of-range index (nothing to do),
 * 1 with *is_recent and *item_i set otherwise. */
static int tasklist_jumplist_index_lookup(const TasklistJumplist *jl, int fixed_count, int index, int *is_recent,
                                           int *item_i)
{
    int i = fixed_count;
    if (jl->n_actions > 0) {
        i++; /* separator */
        if (index >= i && index < i + jl->n_actions) {
            *is_recent = 0;
            *item_i = index - i;
            return 1;
        }
        i += jl->n_actions;
    }
    if (jl->n_recent > 0) {
        i++; /* separator */
        if (index >= i && index < i + jl->n_recent) {
            *is_recent = 1;
            *item_i = index - i;
            return 1;
        }
        i += jl->n_recent;
    }
    return 0;
}


/* Local action numbers for the container rows, offset by the target's
 * index into tp->menu_ns[] -- far above the fixed/jumplist numbering
 * and TASKLIST_ACTION_MUTE so tasklist_apply_action() and the
 * placeholder branch can tell them apart by range alone. */
#define TASKLIST_ACTION_CONTAINER_BASE 2000

/* Probes the server for container targets into tp->menu_ns[] -- called
 * at every context-menu open, never cached across opens (namespaces
 * come and go with the programs in them, and the type list is a file
 * kiconf may have just rewritten). 0 targets (no X-NAMESPACE protocol
 * visible) means the menus simply have no container section. */
static void tasklist_ns_snapshot(TasklistPriv *tp)
{
    tp->menu_ns_n = xis_spawn_ns_targets(tp->menu_ns, TASKLIST_MAX_NS_TARGETS);
}

/* Appends the "Abrir em container" section (separator, parent row at
 * `base_depth`, one child per snapshot target at base_depth+1, with a
 * separator before the first new-container type) to items[]/depth[]/
 * local_idx[], advancing *n. No-op when the snapshot is empty. Caller
 * sized the arrays for TASKLIST_MAX_NS_TARGETS + 3 more rows. */
static void tasklist_container_append_items(TasklistPriv *tp, MenuItem *items, int *depth, int *local_idx,
                                              int base_depth, int *n)
{
    if (tp->menu_ns_n <= 0) {
        return;
    }
    items[*n].is_separator = 1;
    depth[*n] = base_depth;
    local_idx[*n] = -1;
    (*n)++;
    snprintf(items[*n].label, sizeof(items[*n].label), _("Abrir em container"));
    items[*n].enabled = 1;
    depth[*n] = base_depth;
    local_idx[*n] = -1; /* has children -- its click never selects */
    (*n)++;
    int seen_new = 0;
    for (int i = 0; i < tp->menu_ns_n; i++) {
        const XisSpawnNsTarget *t = &tp->menu_ns[i];
        if (t->kind == XIS_SPAWN_NS_NEW && !seen_new) {
            seen_new = 1;
            if (i > 0) {
                items[*n].is_separator = 1;
                depth[*n] = base_depth + 1;
                local_idx[*n] = -1;
                (*n)++;
            }
        }
        if (t->kind == XIS_SPAWN_NS_ANON) {
            snprintf(items[*n].label, sizeof(items[*n].label), _("Anônimo (anon)"));
        } else if (t->kind == XIS_SPAWN_NS_NEW) {
            snprintf(items[*n].label, sizeof(items[*n].label), _("Novo container: %s"), t->name);
        } else {
            snprintf(items[*n].label, sizeof(items[*n].label), "%s", t->name);
        }
        items[*n].enabled = 1;
        depth[*n] = base_depth + 1;
        local_idx[*n] = TASKLIST_ACTION_CONTAINER_BASE + i;
        (*n)++;
    }
}

/* Action number tasklist_apply_action() knows the mute row by -- far
 * above the fixed/jumplist numbering, like the container rows below. */
#define TASKLIST_ACTION_MUTE 1000

/* Number of fixed items before the jumplist section of a real window's menu. */
#define TASKLIST_FIXED_ITEMS 8

/* _KIWM_CAPTURE_EXCLUDE on the client window (kiwm/PROTOCOL.md): present
 * means "keep this window out of screen captures". The menu entry sets or
 * deletes it and its check mark just asks whether it exists -- nothing is
 * cached here. */
static Atom tasklist_capture_atom(void)
{
    static Atom a;
    if (!a) {
        a = XInternAtom(g_dpy, "_KIWM_CAPTURE_EXCLUDE", False);
    }
    return a;
}

static int tasklist_capture_excluded(Window win)
{
    Atom type;
    int fmt;
    unsigned long n, after;
    unsigned char *data = NULL;
    int set = 0;
    if (XGetWindowProperty(g_dpy, win, tasklist_capture_atom(), 0, 1, False, XA_CARDINAL, &type, &fmt, &n, &after,
                           &data) == Success) {
        set = (type == XA_CARDINAL && fmt == 32 && n > 0);
        if (data) {
            XFree(data);
        }
    }
    return set;
}

static void tasklist_toggle_capture_excluded(Window win)
{
    if (tasklist_capture_excluded(win)) {
        XDeleteProperty(g_dpy, win, tasklist_capture_atom());
    } else {
        unsigned long one = 1;
        XChangeProperty(g_dpy, win, tasklist_capture_atom(), XA_CARDINAL, 32, PropModeReplace,
                        (unsigned char *)&one, 1);
    }
}

/* Builds the standard real-window context-menu items (0=minimize/restore,
 * 1=maximize/restore, 2=move, 3=close, [4]=separator, 5=pin/unpin,
 * 6=open another instance, 7=hide from screen capture, mute (only while
 * `e` plays audio, TASKLIST_ACTION_MUTE), then jumplist actions/recent
 * files, then the "Abrir em container" submenu when the server has
 * X-NAMESPACE) for `e` into items[]/depth[]/local_idx[] (caller-zeroed,
 * sized >= TASKLIST_ACTION_ITEMS_CAP). depth[] is relative to this menu
 * (0, or 1 for the container children) -- a grouped button's caller
 * adds its own title level on top. local_idx[] carries each row's
 * action number for tasklist_apply_action() (-1 for separators and the
 * container parent), so selection never has to re-derive numbering
 * from positions the mute/container sections shift around. Shared by
 * the plain per-window Button3 menu and, per group member, a grouped
 * button's Button3 submenu (see tasklist_on_button()). */
static int tasklist_build_action_items(TasklistPriv *tp, const TaskEntry *e, MenuItem *items, int *depth,
                                         int *local_idx)
{
    int n = 0;
    snprintf(items[n].label, sizeof(items[n].label), "%s", e->minimized ? _("Restaurar") : _("Minimizar"));
    items[n].enabled = 1;
    local_idx[n] = n;
    n++;
    snprintf(items[n].label, sizeof(items[n].label), "%s", e->maximized ? _("Restaurar tamanho") : _("Maximizar"));
    items[n].enabled = 1;
    local_idx[n] = n;
    n++;
    snprintf(items[n].label, sizeof(items[n].label), _("Mover"));
    items[n].enabled = 1;
    local_idx[n] = n;
    n++;
    snprintf(items[n].label, sizeof(items[n].label), _("Fechar"));
    items[n].enabled = 1;
    local_idx[n] = n;
    n++;
    items[n].is_separator = 1;
    local_idx[n] = -1;
    n++;
    snprintf(items[n].label, sizeof(items[n].label), "%s", e->pinned ? _("Desafixar") : _("Fixar"));
    items[n].enabled = 1;
    local_idx[n] = n;
    n++;
    snprintf(items[n].label, sizeof(items[n].label), _("Abrir nova instância"));
    items[n].enabled = 1;
    local_idx[n] = n;
    n++;
    snprintf(items[n].label, sizeof(items[n].label), _("Ocultar da captura de tela"));
    items[n].enabled = 1;
    items[n].checked = tasklist_capture_excluded(e->win);
    local_idx[n] = n;
    n++;
    if (e->audio) {
        snprintf(items[n].label, sizeof(items[n].label), "%s", e->audio == 2 ? _("Reativar o som") : _("Silenciar"));
        items[n].enabled = 1;
        local_idx[n] = TASKLIST_ACTION_MUTE;
        n++;
    }

    TasklistJumplist jl;
    tasklist_resolve_jumplist(e->wm_class, tp->recent_max, &jl);
    int jl_start = n;
    tasklist_jumplist_append_items(&jl, items, &n);
    for (int i = jl_start; i < n; i++) {
        /* Jumplist numbering is anchored at TASKLIST_FIXED_ITEMS (see
         * tasklist_jumplist_index_lookup()), whatever the mute row did
         * to the flat positions. */
        local_idx[i] = items[i].is_separator ? -1 : TASKLIST_FIXED_ITEMS + (i - jl_start);
    }
    tasklist_container_append_items(tp, items, depth, local_idx, 0, &n);
    return n;
}

/* Applies tasklist_build_action_items()'s action `local_idx` to `win` (a
 * real window, never a placeholder -- see tasklist_menu_select()'s own
 * placeholder branch for that separate, shorter menu), then refreshes
 * state the same way every menu selection here always has. `win` is
 * re-resolved to a tasks[] index fresh rather than trusting anything
 * cached from when the menu was built, same "re-read at select time" the
 * rest of this file already does for the jumplist. Shared by the plain
 * per-window Button3 menu and each group member's own submenu selection
 * (see tasklist_menu_select()). */
static void tasklist_apply_action(PanelWidget *w, Window win, int local_idx)
{
    TasklistPriv *tp = w->priv;
    int idx = tasklist_find(tp, win);

    if (local_idx >= TASKLIST_ACTION_CONTAINER_BASE) {
        int ti = local_idx - TASKLIST_ACTION_CONTAINER_BASE;
        if (idx >= 0 && ti < tp->menu_ns_n) {
            tasklist_launch_class(tp, tp->tasks[idx].wm_class, tp->tasks[idx].win, &tp->menu_ns[ti]);
        }
        XFlush(g_dpy);
        tasklist_on_tick(w, now_ms());
        w->panel->dirty = 1;
        return;
    }

    if (local_idx >= TASKLIST_FIXED_ITEMS && local_idx != TASKLIST_ACTION_MUTE) {
        /* index TASKLIST_FIXED_ITEMS.. is the jumplist section (actions, then recent files)
         * -- re-resolved from wm_class rather than kept around from when
         * the menu was built, same "re-read rather than cache" call
         * xisserve's own launcher makes for this identical feature. */
        if (idx >= 0) {
            TasklistJumplist jl;
            tasklist_resolve_jumplist(tp->tasks[idx].wm_class, tp->recent_max, &jl);
            int is_recent = 0, item_i = 0;
            if (tasklist_jumplist_index_lookup(&jl, TASKLIST_FIXED_ITEMS, local_idx, &is_recent, &item_i)) {
                if (is_recent) {
                    char exec_cmd[600];
                    if (xis_desktop_build_exec_with_file(jl.desktop_path, jl.recent_paths[item_i], exec_cmd,
                                                            sizeof(exec_cmd))) {
                        run_detached(exec_cmd);
                    }
                } else {
                    run_detached(jl.action_execs[item_i]);
                }
            }
        }
        XFlush(g_dpy);
        tasklist_on_tick(w, now_ms());
        w->panel->dirty = 1;
        return;
    }

    switch (local_idx) {
    case 0:
        if (idx >= 0) {
            ewmh_toggle_minimize(win, tp->tasks[idx].minimized);
        }
        break;
    case 1:
        ewmh_toggle_maximize(win);
        break;
    case 2: {
        Window root_ret, child_ret;
        int rx, ry, wx, wy;
        unsigned mask;
        XQueryPointer(g_dpy, g_root, &root_ret, &child_ret, &rx, &ry, &wx, &wy, &mask);
        ewmh_move_interactive(win, rx, ry);
        break;
    }
    case 3:
        ewmh_close(win);
        break;
    case 6: /* Abrir nova instância -- same action as a middle click */
        if (idx >= 0) {
            tasklist_launch_class(tp, tp->tasks[idx].wm_class, tp->tasks[idx].win, NULL);
        }
        break;
    case 7: /* Ocultar da captura de tela -- the property is the state */
        tasklist_toggle_capture_excluded(win);
        break;
    case TASKLIST_ACTION_MUTE:
        audio_streams_toggle_mute_for_pid(ewmh_get_pid(win));
        break;
    case 5:
        if (idx >= 0) {
            if (tp->tasks[idx].pinned) {
                tasklist_unpin_class(tp, tp->tasks[idx].wm_class);
                tasklist_persist_pinned(w);
            } else if (tp->tasks[idx].wm_class[0]) {
                tasklist_pin_class(w, tp->tasks[idx].wm_class);
                tasklist_persist_pinned(w);
            }
        }
        break;
    default:
        break;
    }
    XFlush(g_dpy);
    tasklist_on_tick(w, now_ms()); /* re-derive TaskEntry::pinned from tp->pinned[] immediately -- see its doc comment */
    w->panel->dirty = 1;
}

/* Context menu item order for a real window: see tasklist_build_action_
 * items()'s doc comment. ctx is the clicked window's XID, packed directly
 * into the void* (Window fits in a pointer-sized integer on every
 * platform this targets -- no heap allocation needed for something this
 * small and short-lived). For a placeholder (pinned, not running), it's a
 * much shorter menu: 0=Abrir, 1=Desafixar -- see tasklist_on_button()'s
 * Button3 handling. For a *grouped* button's menu (Button1's plain pick
 * list, or Button3's per-member submenu tree), ctx is one of the
 * TASKLIST_GROUP_*_CTX_TAG sentinels instead and the real per-item target
 * comes from tp->menu_group_win[]/menu_group_local_idx[] -- see
 * tasklist_on_button()'s display_count > 1 handling. */
static void tasklist_menu_select(Panel *panel, PanelWidget *w, void *ctx, int index)
{
    (void)panel;
    TasklistPriv *tp = w->priv;
    uint64_t raw = (uint64_t)(uintptr_t)ctx;

    if (raw & TASKLIST_PLACEHOLDER_CTX_TAG) {
        int pi = (int)(raw & (TASKLIST_PLACEHOLDER_CTX_TAG - 1));
        if (pi < 0 || pi >= tp->n_pinned) {
            return;
        }
        int local_idx = (index >= 0 && index < tp->menu_group_n) ? tp->menu_group_local_idx[index] : -1;
        if (local_idx >= TASKLIST_ACTION_CONTAINER_BASE) {
            int ti = local_idx - TASKLIST_ACTION_CONTAINER_BASE;
            if (ti < tp->menu_ns_n && tp->pinned[pi].exec[0]) {
                tasklist_run(tp->pinned[pi].exec, &tp->menu_ns[ti]);
            }
        } else if (index >= 2) {
            /* index 2.. is the jumplist section (actions, then recent
             * files) -- re-resolved from wm_class rather than kept around
             * from when the menu was built, same "re-read rather than
             * cache" call xisserve's own launcher makes for this identical
             * feature. */
            TasklistJumplist jl;
            tasklist_resolve_jumplist(tp->pinned[pi].wm_class, tp->recent_max, &jl);
            int is_recent = 0, item_i = 0;
            if (tasklist_jumplist_index_lookup(&jl, 2, index, &is_recent, &item_i)) {
                if (is_recent) {
                    char exec_cmd[600];
                    if (xis_desktop_build_exec_with_file(jl.desktop_path, jl.recent_paths[item_i], exec_cmd,
                                                            sizeof(exec_cmd))) {
                        run_detached(exec_cmd);
                    }
                } else {
                    run_detached(jl.action_execs[item_i]);
                }
            }
        } else {
            switch (index) {
            case 0: /* Abrir */
                if (tp->pinned[pi].exec[0]) {
                    run_detached(tp->pinned[pi].exec);
                }
                break;
            case 1: /* Desafixar */
                tasklist_unpin_class(tp, tp->pinned[pi].wm_class);
                tasklist_persist_pinned(w);
                break;
            default:
                break;
            }
        }
        tasklist_on_tick(w, now_ms()); /* rebuild tasks[]/pinned[] state immediately, don't wait ~2s */
        w->panel->dirty = 1;
        return;
    }

    if (raw == TASKLIST_GROUP_PICK_CTX_TAG) {
        /* Button1's plain "which task?" list -- selecting one just
         * activates it directly, no action switch involved. */
        if (index < 0 || index >= tp->menu_group_n) {
            return;
        }
        Window win = tp->menu_group_win[index];
        if (win == None) {
            return;
        }
        int idx = tasklist_find(tp, win);
        if (idx >= 0 && tp->tasks[idx].minimized) {
            ewmh_toggle_minimize(win, 1);
        }
        ewmh_activate(win);
        XFlush(g_dpy);
        w->panel->dirty = 1;
        return;
    }

    if (raw == TASKLIST_GROUP_ACTIONS_CTX_TAG) {
        /* Button3's per-member submenu tree -- a title row itself has no
         * local_idx (it only ever opens its own submenu, see menu.c: a
         * has-children item's click never reaches on_select), so this is
         * only ever hit for an actual leaf action. */
        if (index < 0 || index >= tp->menu_group_n) {
            return;
        }
        Window win = tp->menu_group_win[index];
        int local_idx = tp->menu_group_local_idx[index];
        if (win != None && local_idx >= 0) {
            tasklist_apply_action(w, win, local_idx);
        }
        return;
    }

    Window win = (Window)(uintptr_t)ctx;
    int local_idx = (index >= 0 && index < tp->menu_group_n) ? tp->menu_group_local_idx[index] : -1;
    if (local_idx >= 0) {
        tasklist_apply_action(w, win, local_idx);
    }
}

static int tasklist_on_button(PanelWidget *w, int button, int local_x, int local_y, int root_x, int root_y)
{
    (void)root_x;
    (void)root_y;
    TasklistPriv *tp = w->priv;
    tasklist_layout_visible(w);

    /* Physical coordinates in; everything below speaks main-axis. */
    if (tasklist_vertical(w)) {
        local_x = local_y;
    }

    /* Mouse wheel pages the tasklist from anywhere over the widget --
     * including straight over the task buttons between the two end
     * arrows, not just over an arrow itself -- same direction convention
     * as the arrows (wheel up = earlier tasks/left arrow, wheel down =
     * later tasks/right arrow). */
    if (tp->scrollable && (button == Button4 || button == Button5)) {
        if (button == Button4) {
            if (tp->can_left) {
                tp->scroll_offset--;
            }
        } else {
            if (tp->can_right) {
                tp->scroll_offset++;
            }
        }
        w->panel->dirty = 1;
        return 1;
    }

    if (button == Button1 && tasklist_in_arrow_zone(tp, w->len, local_x)) {
        keynav_keep(); /* scrolling only moves this widget's own view */
        if (local_x < TASKLIST_ARROW_W) {
            if (tp->can_left) {
                tp->scroll_offset--;
            }
        } else {
            if (tp->can_right) {
                tp->scroll_offset++;
            }
        }
        w->panel->dirty = 1;
        return 1;
    }

    int idx = -1, di = -1;
    int anchor_x = 0, anchor_w = w->len;
    for (int vi = 0; vi < tp->n_visible; vi++) {
        if (local_x >= tp->vis_x[vi] && local_x < tp->vis_x[vi] + tp->vis_w[vi]) {
            di = tp->vis_idx[vi];
            idx = tp->display_repr[di];
            anchor_x = tp->vis_x[vi];
            anchor_w = tp->vis_w[vi];
            break;
        }
    }
    if (idx < 0) {
        return 0;
    }
    TaskEntry *e = &tp->tasks[idx];

    /* Middle-click always means "launch another instance of this
     * program", whether the button is a running window or a pinned
     * placeholder -- see tasklist_launch_class(). */
    if (button == Button2) {
        return tasklist_launch_class(tp, e->wm_class, e->is_placeholder ? None : e->win, NULL);
    }

    /* A grouped button (display_count > 1, group=yes collapsing same-app
     * windows together) can't act on "the" window for Button1/Button3 --
     * there isn't a single one, e is just whichever member happens to be
     * the representative. Button1 instead opens a plain list of the
     * group's own task names (selecting one activates that task, so
     * nothing opens "randomly"); Button3 opens the usual action menu but
     * with the group's task names as its top level, each one's own
     * per-window actions as its submenu -- see the two TASKLIST_GROUP_*_
     * CTX_TAG branches in tasklist_menu_select(). A placeholder is never
     * grouped (each is its own single pinned entry), so this only ever
     * applies to real running windows. */
    if (!e->is_placeholder && tp->display_count[di] > 1 && (button == Button1 || button == Button3)) {
        int members[MAX_TASKS];
        int nm = tasklist_group_members(tp, idx, members, MAX_TASKS);
        if (nm > TASKLIST_GROUP_MENU_MAX_MEMBERS) {
            nm = TASKLIST_GROUP_MENU_MAX_MEMBERS;
        }

        if (button == Button1) {
            MenuItem items[TASKLIST_GROUP_MENU_MAX_MEMBERS];
            memset(items, 0, sizeof(items));
            tp->menu_group_n = nm;
            for (int i = 0; i < nm; i++) {
                TaskEntry *me = &tp->tasks[members[i]];
                snprintf(items[i].label, sizeof(items[i].label), "%s", me->title);
                items[i].enabled = 1;
                tp->menu_group_win[i] = me->win;
                tp->menu_group_local_idx[i] = -1;
            }
            panel_menu_open(w->panel, w, anchor_x, anchor_w, items, nm,
                             (void *)(uintptr_t)TASKLIST_GROUP_PICK_CTX_TAG, tasklist_menu_select);
            return 1;
        }

        tasklist_ns_snapshot(tp);
        /* Button3: a title row (depth 0) per member, followed immediately
         * by its own action_items() block (depth 1) -- see
         * panel_menu_open_tree()'s items[]/depth[] doc comment in
         * xispanel.h for how that flat pair encodes the tree. */
        MenuItem items[TASKLIST_GROUP_MENU_ITEM_CAP];
        int depth[TASKLIST_GROUP_MENU_ITEM_CAP] = { 0 };
        memset(items, 0, sizeof(items));
        int n = 0;
        for (int i = 0; i < nm && n < TASKLIST_GROUP_MENU_ITEM_CAP; i++) {
            TaskEntry *me = &tp->tasks[members[i]];
            snprintf(items[n].label, sizeof(items[n].label), "%s", me->title);
            items[n].enabled = 1;
            depth[n] = 0;
            tp->menu_group_win[n] = me->win;
            tp->menu_group_local_idx[n] = -1;
            n++;

            MenuItem sub[TASKLIST_ACTION_ITEMS_CAP];
            int sub_depth[TASKLIST_ACTION_ITEMS_CAP] = { 0 };
            int sub_local[TASKLIST_ACTION_ITEMS_CAP] = { 0 };
            memset(sub, 0, sizeof(sub));
            int sn = tasklist_build_action_items(tp, me, sub, sub_depth, sub_local);
            for (int k = 0; k < sn && n < TASKLIST_GROUP_MENU_ITEM_CAP; k++) {
                items[n] = sub[k];
                depth[n] = 1 + sub_depth[k];
                tp->menu_group_win[n] = me->win;
                tp->menu_group_local_idx[n] = sub_local[k];
                n++;
            }
        }
        tp->menu_group_n = n;
        panel_menu_open_tree(w->panel, w, anchor_x, anchor_w, items, depth, n,
                              (void *)(uintptr_t)TASKLIST_GROUP_ACTIONS_CTX_TAG, tasklist_menu_select, NULL, NULL);
        return 1;
    }

    if (e->is_placeholder) {
        /* A pinned app with no window currently open -- click launches it
         * instead of any of the real-window actions below (nothing to
         * minimize/maximize/move/close). */
        if (button == Button1) {
            for (int pi = 0; pi < tp->n_pinned; pi++) {
                if (strcmp(tp->pinned[pi].wm_class, e->wm_class) == 0) {
                    if (tp->pinned[pi].exec[0]) {
                        run_detached(tp->pinned[pi].exec);
                        if (tp->launch_feedback) {
                            /* Icon's on-screen center, not just wherever
                             * inside the button the pointer happened to
                             * land -- same root-space formula (panel->x/y +
                             * w->x + this button's own local offset) as the
                             * _NET_WM_ICON_GEOMETRY mapping above in
                             * tasklist_paint(). icon_x_off mirrors
                             * that same paint-time centering (bw==anchor_w
                             * here is always the compact/placeholder case,
                             * since only a placeholder reaches this code
                             * path). */
                            Panel *p = w->panel;
                            int icon_px = icon_size_for(w->thickness, tp->icon_padding);
                            int icon_x_off = (anchor_w - icon_px) / 2;
                            int horiz = (p->edge == EDGE_TOP || p->edge == EDGE_BOTTOM);
                            int icon_cx, icon_cy;
                            if (horiz) {
                                icon_cx = p->x + w->x + anchor_x + icon_x_off + icon_px / 2;
                                icon_cy = p->y + w->thickness / 2;
                            } else {
                                icon_cx = p->x + w->thickness / 2;
                                icon_cy = p->y + w->x + anchor_x + icon_x_off + icon_px / 2;
                            }
                            launchfx_trigger(tp->pinned[pi].icon, icon_cx, icon_cy, icon_px);
                        }
                    }
                    break;
                }
            }
            return 1;
        }
        if (button == Button3) {
            tasklist_ns_snapshot(tp);
            MenuItem items[2 + 2 + MAX_JUMPLIST_ACTIONS + MAX_RECENT_ITEMS + 3 + TASKLIST_MAX_NS_TARGETS];
            int depth[2 + 2 + MAX_JUMPLIST_ACTIONS + MAX_RECENT_ITEMS + 3 + TASKLIST_MAX_NS_TARGETS] = { 0 };
            memset(items, 0, sizeof(items));
            snprintf(items[0].label, sizeof(items[0].label), _("Abrir"));
            items[0].enabled = 1;
            items[0].is_separator = 0;
            tp->menu_group_local_idx[0] = 0;
            snprintf(items[1].label, sizeof(items[1].label), _("Desafixar"));
            items[1].enabled = 1;
            items[1].is_separator = 0;
            tp->menu_group_local_idx[1] = 1;
            int n = 2;

            TasklistJumplist jl;
            tasklist_resolve_jumplist(e->wm_class, tp->recent_max, &jl);
            tasklist_jumplist_append_items(&jl, items, &n);
            for (int i = 2; i < n; i++) {
                tp->menu_group_local_idx[i] = items[i].is_separator ? -1 : i;
            }
            tasklist_container_append_items(tp, items, depth, tp->menu_group_local_idx, 0, &n);
            tp->menu_group_n = n;

            int pi = -1;
            for (int i = 0; i < tp->n_pinned; i++) {
                if (strcmp(tp->pinned[i].wm_class, e->wm_class) == 0) {
                    pi = i;
                    break;
                }
            }
            if (pi < 0) {
                return 1;
            }
            void *ctx = (void *)(uintptr_t)(TASKLIST_PLACEHOLDER_CTX_TAG | (unsigned)pi);
            panel_menu_open_tree(w->panel, w, anchor_x, anchor_w, items, depth, n, ctx, tasklist_menu_select,
                                   NULL, NULL);
            return 1;
        }
        return 0;
    }

    if (button == Button1) {
        Window active = ewmh_get_active_window();
        if (e->win == active && !e->minimized) {
            /* Click on the already-active window's button minimizes it,
             * same convention as the Windows taskbar -- click again to
             * restore. */
            ewmh_toggle_minimize(e->win, 0);
        } else {
            if (e->minimized) {
                ewmh_toggle_minimize(e->win, 1);
            }
            ewmh_activate(e->win);
        }
        XFlush(g_dpy);
        w->panel->dirty = 1;
        return 1;
    }

    if (button == Button3) {
        tasklist_ns_snapshot(tp);
        MenuItem items[TASKLIST_ACTION_ITEMS_CAP];
        int depth[TASKLIST_ACTION_ITEMS_CAP] = { 0 };
        memset(items, 0, sizeof(items));
        int n = tasklist_build_action_items(tp, e, items, depth, tp->menu_group_local_idx);
        tp->menu_group_n = n;
        panel_menu_open_tree(w->panel, w, anchor_x, anchor_w, items, depth, n, (void *)(uintptr_t)e->win,
                               tasklist_menu_select, NULL, NULL);
        return 1;
    }

    return 0;
}

/* Keyboard items: the scroll arrows (when shown) and every visible
 * button, in screen order -- Enter on an arrow scrolls like a click. */
static int tasklist_key_item(PanelWidget *w, int i, int *x, int *len, int *y, int *thick)
{
    TasklistPriv *tp = w->priv;
    tasklist_layout_visible(w);
    int left = tp->scrollable && tp->can_left, right = tp->scrollable && tp->can_right;
    int n = left + tp->n_visible + right;
    if (i < 0 || i >= n) {
        return n;
    }
    *y = 0;
    *thick = w->thickness;
    if (left && i == 0) {
        *x = 0;
        *len = TASKLIST_ARROW_W;
    } else if (right && i == n - 1) {
        *x = w->len - TASKLIST_ARROW_W;
        *len = TASKLIST_ARROW_W;
    } else {
        int vi = i - left;
        *x = tp->vis_x[vi];
        *len = tp->vis_w[vi];
    }
    return n;
}

static int tasklist_key_item_label(PanelWidget *w, int i, char *buf, size_t bufsz)
{
    TasklistPriv *tp = w->priv;
    int x, len, y, thick;
    int n = tasklist_key_item(w, -1, &x, &len, &y, &thick);
    int left = tp->scrollable && tp->can_left, right = tp->scrollable && tp->can_right;
    if (left && i == 0) {
        snprintf(buf, bufsz, "%s", tasklist_vertical(w) ? _("Rolar para cima") : _("Rolar para a esquerda"));
        return 1;
    }
    if (right && i == n - 1) {
        snprintf(buf, bufsz, "%s", tasklist_vertical(w) ? _("Rolar para baixo") : _("Rolar para a direita"));
        return 1;
    }
    return 0;
}

/* ---- drag reordering (PanelWidgetOps::drag_*) ---- */

/* The tasks[] windows display slot d stands for, in user_order order. */
static int tasklist_slot_windows(TasklistPriv *tp, int d, Window *out, int max)
{
    int repr = tp->display_repr[d];
    if (tp->tasks[repr].is_placeholder) {
        return 0;
    }
    int idx[MAX_TASKS];
    int n = tp->display_count[d] > 1 ? tasklist_group_members(tp, repr, idx, MAX_TASKS) : 1;
    if (n == 1) {
        idx[0] = repr;
    }
    int k = 0;
    for (int i = 0; i < n && k < max; i++) {
        out[k++] = tp->tasks[idx[i]].win;
    }
    for (int i = 1; i < k; i++) {
        Window t = out[i];
        int j = i - 1;
        while (j >= 0 && tasklist_user_idx(tp, out[j]) > tasklist_user_idx(tp, t)) {
            out[j + 1] = out[j];
            j--;
        }
        out[j + 1] = t;
    }
    return k;
}

/* The display slot the dragged item is in now, -1 if it is gone (closed,
 * unpinned) mid-drag. */
static int tasklist_drag_slot(TasklistPriv *tp)
{
    for (int d = 0; d < tp->n_display; d++) {
        TaskEntry *e = &tp->tasks[tp->display_repr[d]];
        if (tp->drag_win == None) {
            if (e->is_placeholder && strcmp(e->wm_class, tp->drag_class) == 0) {
                return d;
            }
            continue;
        }
        if (e->win == tp->drag_win) {
            return d;
        }
        if (tp->display_count[d] > 1 && strcmp(e->wm_class, tp->drag_class) == 0) {
            return d; /* grouped: the representative may have changed */
        }
    }
    return -1;
}

static int tasklist_slot_at(const TasklistPriv *tp, int local_x, int *vi_out)
{
    for (int vi = 0; vi < tp->n_visible; vi++) {
        if (local_x >= tp->vis_x[vi] && local_x < tp->vis_x[vi] + tp->vis_w[vi]) {
            *vi_out = vi;
            return tp->vis_idx[vi];
        }
    }
    return -1;
}

static int tasklist_drag_begin(PanelWidget *w, int local_x)
{
    TasklistPriv *tp = w->priv;
    tasklist_layout_visible(w);
    if (tp->n_display < 2 || tasklist_in_arrow_zone(tp, w->len, local_x)) {
        return 0;
    }
    int vi;
    int d = tasklist_slot_at(tp, local_x, &vi);
    if (d < 0) {
        return 0;
    }
    TaskEntry *e = &tp->tasks[tp->display_repr[d]];
    tp->drag_win = e->is_placeholder ? None : e->win;
    snprintf(tp->drag_class, sizeof(tp->drag_class), "%s", e->wm_class);
    tp->drag_pins_moved = 0;
    if (tp->n_user_order == 0) {
        /* First drag ever: start from the row as shown; the next tick's
         * sync adds whatever this panel filters out. */
        for (int i = 0; i < tp->n_tasks && tp->n_user_order < MAX_TASKS; i++) {
            if (!tp->tasks[i].is_placeholder) {
                tp->user_order[tp->n_user_order++] = tp->tasks[i].win;
            }
        }
    }
    return 1;
}

/* Moves windows m[0..nm) in user_order to just before (or after) the
 * target windows t[0..nt). */
static void tasklist_user_move(TasklistPriv *tp, const Window *m, int nm, const Window *t, int nt, int after)
{
    Window rest[MAX_TASKS] = { 0 };
    int nr = 0;
    for (int i = 0; i < tp->n_user_order; i++) {
        int moving = 0;
        for (int j = 0; j < nm && !moving; j++) {
            moving = tp->user_order[i] == m[j];
        }
        if (!moving) {
            rest[nr++] = tp->user_order[i];
        }
    }
    int at = after ? 0 : nr;
    for (int i = 0; i < nr; i++) {
        for (int j = 0; j < nt; j++) {
            if (rest[i] == t[j]) {
                if (after) {
                    at = i + 1;
                } else if (i < at) {
                    at = i;
                }
            }
        }
    }
    int k = 0;
    for (int i = 0; i < at; i++) {
        tp->user_order[k++] = rest[i];
    }
    for (int j = 0; j < nm && k < MAX_TASKS; j++) {
        tp->user_order[k++] = m[j];
    }
    for (int i = at; i < nr && k < MAX_TASKS; i++) {
        tp->user_order[k++] = rest[i];
    }
    tp->n_user_order = k;
}

/* Moves pinned class `from` to just before (or after) class `to`. */
static void tasklist_pin_move(TasklistPriv *tp, int from, int to, int after)
{
    PinnedApp moved = tp->pinned[from];
    for (int i = from; i < tp->n_pinned - 1; i++) {
        tp->pinned[i] = tp->pinned[i + 1];
    }
    if (to > from) {
        to--;
    }
    int at = after ? to + 1 : to;
    for (int i = tp->n_pinned - 1; i > at; i--) {
        tp->pinned[i] = tp->pinned[i - 1];
    }
    tp->pinned[at] = moved;
}

/* Moves the dragged button (display slot src) next to slot dst, before or
 * after it, and rebuilds the row from memory (no X round trip) so the
 * next hit-test sees the new layout. Only within its own block (pinned or
 * not). 1 if anything moved. */
static int tasklist_drag_move(PanelWidget *w, int src, int dst, int after)
{
    TasklistPriv *tp = w->priv;
    TaskEntry *se = &tp->tasks[tp->display_repr[src]];
    TaskEntry *de = &tp->tasks[tp->display_repr[dst]];
    if (se->pinned != de->pinned) {
        return 0; /* the other block */
    }
    if (se->pinned && strcmp(se->wm_class, de->wm_class) != 0) {
        int from = tasklist_pin_idx(tp, se->wm_class), to = tasklist_pin_idx(tp, de->wm_class);
        if (from >= tp->n_pinned || to >= tp->n_pinned) {
            return 0;
        }
        tasklist_pin_move(tp, from, to, after);
        tp->drag_pins_moved = 1;
    } else {
        Window m[MAX_TASKS], t[MAX_TASKS];
        int nm = tasklist_slot_windows(tp, src, m, MAX_TASKS);
        int nt = tasklist_slot_windows(tp, dst, t, MAX_TASKS);
        if (nm == 0 || nt == 0) {
            return 0;
        }
        tasklist_user_move(tp, m, nm, t, nt, after);
    }

    tasklist_sort(tp, tp->tasks, tp->n_tasks);
    int len, min;
    tasklist_measure(w, w->panel->thickness, &len, &min);
    tasklist_layout_visible(w);
    tp->last_sig = 0;
    w->panel->dirty = 1;
    return 1;
}

/* One autoscroll step (see TasklistPriv::drag_scroll): scroll one slot,
 * then put the dragged button at the edge just revealed, so it travels
 * with the view. Stops at the end of the row. */
static void tasklist_drag_scroll_step(PanelWidget *w)
{
    TasklistPriv *tp = w->priv;
    tasklist_layout_visible(w);
    int dir = tp->drag_scroll;
    if (dir < 0 ? !tp->can_left : !tp->can_right) {
        tp->drag_scroll = 0;
        return;
    }
    tp->scroll_offset += dir;
    tasklist_layout_visible(w);
    w->panel->dirty = 1;
    int src = tasklist_drag_slot(tp);
    if (src < 0 || tp->n_visible == 0) {
        return;
    }
    int dst = tp->vis_idx[dir < 0 ? 0 : tp->n_visible - 1];
    if (dst != src && (dir < 0 ? dst < src : dst > src)) {
        tasklist_drag_move(w, src, dst, dir > 0);
    }
}

/* Live reordering: the dragged button takes the place of the one under
 * the pointer, as browser tabs do -- but only once the pointer is where
 * the dragged button would then be: with buttons of different widths,
 * swapping as soon as the pointer enters a wider neighbour would leave
 * it over that neighbour again and swap straight back. Over a scroll
 * arrow it scrolls instead, after a short hold. */
static void tasklist_drag_motion(PanelWidget *w, int local_x)
{
    TasklistPriv *tp = w->priv;
    tasklist_layout_visible(w);

    int dir = 0;
    if (tp->can_left && local_x < TASKLIST_ARROW_W) {
        dir = -1;
    } else if (tp->can_right && local_x >= w->len - TASKLIST_ARROW_W) {
        dir = 1;
    }
    if (dir != tp->drag_scroll) {
        tp->drag_scroll = dir;
        if (dir) {
            tp->drag_scroll_due = now_ms() + TASKLIST_DRAG_SCROLL_DELAY_MS;
            if (w->next_tick_ms == 0 || w->next_tick_ms > tp->drag_scroll_due) {
                w->next_tick_ms = tp->drag_scroll_due;
            }
        }
    }
    if (dir) {
        return;
    }

    int src = tasklist_drag_slot(tp);
    int vi;
    int dst = tasklist_slot_at(tp, local_x, &vi);
    if (src < 0 || dst < 0 || dst == src) {
        return;
    }
    int src_w = tp->btn_w[src];
    for (int i = 0; i < tp->n_visible; i++) {
        if (tp->vis_idx[i] == src) {
            src_w = tp->vis_w[i];
        }
    }
    int after = dst > src;
    if (after ? local_x < tp->vis_x[vi] + tp->vis_w[vi] - src_w : local_x >= tp->vis_x[vi] + src_w) {
        return;
    }
    tasklist_drag_move(w, src, dst, after);
}

static void tasklist_drag_end(PanelWidget *w)
{
    TasklistPriv *tp = w->priv;
    if (tp->drag_pins_moved) {
        tasklist_persist_pinned(w);
    }
    tp->drag_win = None;
    tp->drag_class[0] = 0;
    tp->drag_pins_moved = 0;
    tp->drag_scroll = 0;
    if (tp->drag_scrolled) {
        tp->drag_scrolled = 0;
        w->next_tick_ms = now_ms(); /* catch up on the task set the scroll steps skipped */
    }
}

static const WidgetConfigEntry tasklist_config[] = {
    {"Gerenciamento de janelas", N_("Configurações de janelas…")},
    {NULL, NULL},
};

const PanelWidgetOps tasklist_ops = {
    .type_name = "tasklist",
    .wm_state = 1,
    .config_entries = tasklist_config,
    .priv_size = sizeof(TasklistPriv),
    .init = tasklist_init,
    .destroy = tasklist_destroy,
    .measure = tasklist_measure,
    .paint = tasklist_paint,
    .on_button = tasklist_on_button,
    .on_tick = tasklist_on_tick,
    .get_tooltip = tasklist_get_tooltip,
    .get_tooltip_mpris = tasklist_get_tooltip_mpris,
    .get_tooltip_audio = tasklist_get_tooltip_audio,
    .get_tooltip_thumb = tasklist_get_tooltip_thumb,
    .get_tooltip_thumb_size = tasklist_get_tooltip_thumb_size,
    .get_tooltip_thumb_live = tasklist_get_tooltip_thumb_live,
    .get_tooltip_group = tasklist_get_tooltip_group,
    .tooltip_activate = tasklist_tooltip_activate,
    .tooltip_close_item = tasklist_tooltip_close_item,
    .dnd_hover_window = tasklist_dnd_hover_window,
    .dnd_accepts_files = tasklist_dnd_accepts_files,
    .dnd_drop_files = tasklist_dnd_drop_files,
    .key_item = tasklist_key_item,
    .key_item_label = tasklist_key_item_label,
    .drag_begin = tasklist_drag_begin,
    .drag_motion = tasklist_drag_motion,
    .drag_end = tasklist_drag_end,
    /* Buttons along the main axis in fixed physical order, icons and
     * badges upright, only the title turns -- see the rotation
     * comment above TasklistPriv. */
    .handles_rotation = 1,
};
