/*
 * xispanel.h - shared types and the API the core exposes to widgets.
 *
 * xispanel.c owns the panel/window/layout/config/IPC machinery. Each
 * widget type lives in its own file under widgets/ and only sees this
 * header: the Panel/PanelWidget struct layout, a handful of core helpers
 * (now_ms, kv_get, widget_get_rect), the EWMH/ICCCM helpers from ewmh.c,
 * and the context-menu API from menu.c. A widget file never needs to
 * touch xispanel.c's internals directly.
 */
#ifndef XISPANEL_H
#define XISPANEL_H

#include "../shared/xis_fmt.h"
#include "../shared/xis_i18n.h"
#include "../shared/xis_icon.h" /* themed-icon resolution/loading, shared with xisdesk */

#include <X11/Xlib.h>
#include <cairo/cairo.h>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/select.h> /* fd_set, for asyncmd_fds()'s main-loop plumbing */

#define MAX_WIDGETS 32

enum edge { EDGE_TOP, EDGE_BOTTOM, EDGE_LEFT, EDGE_RIGHT };
/* MODE_CONTAINER: not a screen-edge bar at all but the popup a `container`
 * widget on some other panel opens -- see "Container popups" in
 * PROTOCOL.md. Same Panel struct, same widget/layout/paint/event
 * machinery, just sized by its content, positioned beside its owner
 * widget, and mapped only while open. */
enum panel_mode { MODE_DOCK, MODE_OVERLAY, MODE_AUTOHIDE, MODE_CONTAINER };
enum autohide_state { AH_HIDDEN, AH_SHOWING, AH_SHOWN, AH_HIDING };

typedef struct PanelWidget PanelWidget;
typedef struct Panel Panel;

/* A theme's bitmap skin: one PNG whose rows are each a 9-slice frame of
 * `cell_w` x `cell_h`, all sharing the same l/t/r/b insets, plus how many
 * rows it actually has. See Panel's own doc comment for which file means
 * which states. `surface` NULL = not themed. */
typedef struct {
    cairo_surface_t *surface;
    int cell_w, cell_h, rows;
    int l, t, r, b;
} PanelSkin;

/* How many (name, size) theme icons one panel keeps decoded at once --
 * the widget set has nowhere near this many distinct glyphs, so it never
 * actually evicts in practice. */
#define PANEL_ICON_CACHE_MAX 24

/* One entry of a grouped-item tooltip -- see PanelWidgetOps.get_tooltip_group. */
#define TOOLTIP_GROUP_MAX_ITEMS 24
typedef struct {
    Window win;
    char title[128];
} TooltipGroupItem;

typedef struct {
    const char *tab, *label;
} WidgetConfigEntry;
#define WIDGET_CONFIG_MAX 4

typedef struct {
    const char *type_name; /* "spacer", "clock", "tasklist", ... -- used in config */
    size_t priv_size; /* per-instance state, zeroed on creation */
    /* 1 if this type may be placed inside a `container` popup panel
     * (mode=container). Widgets that only make sense on a real screen-
     * edge bar (tasklist, winctl, pager, spacer, ...) and the container
     * type itself (no nesting) leave this 0 -- panel_add_widget() refuses
     * them on a container panel. */
    int embeddable;
    /* 1 if this widget draws window-manager state (tasklist, pager,
     * winctl, globalmenu): only these re-poll on PropertyNotify /
     * geometry events. Everything else keeps its own cadence --
     * waking monitors/clocks/volume on every title change was pure
     * waste. Asyncmd/audio completions still re-poll everyone. */
    int wm_state;
    /* 1 if this widget reads asyncmd snapshots (network, storage,
     * volume, launcher cmd=, external modules): only these re-poll
     * when a command completes. */
    int asyncmd_user;
    /* Optional, NULL-terminated: kiconf tabs (untranslated label, see
     * `kiconf --list-tabs`) that configure this widget type, each with
     * its context-menu text (N_() literal). Every context menu opened
     * over the widget gets these entries ahead of "Configurar paineis"
     * -- see menu.c. */
    const WidgetConfigEntry *config_entries;

    int (*init)(PanelWidget *w);
    void (*destroy)(PanelWidget *w);
    /* Reports desired size along the panel's main axis. out_len < 0 means
     * "greedy": fill whatever space is left after fixed-size widgets,
     * split evenly among every greedy widget in the same panel.
     * out_min_len is the smallest length the widget can still render
     * something useful in -- panel_layout() shrinks fixed-size widgets
     * toward their min (proportionally, never below it) when every
     * widget's desired length doesn't fit the panel. A widget that can't
     * meaningfully shrink (spacer, clock) just reports out_min_len ==
     * out_len. A handles_rotation widget reads w->rotate_hint here
     * (set before measure()) to decide what length its rotated (or
     * not) drawing wants. */
    void (*measure)(PanelWidget *w, int cross_axis, int *out_len, int *out_min_len);
    void (*paint)(PanelWidget *w, cairo_t *cr);
    int (*on_button)(PanelWidget *w, int button, int local_x, int local_y, int root_x, int root_y);
    /* Periodic poll (cadence set by the widget via w->next_tick_ms). Must
     * return 1 only if something the widget *draws* actually changed since
     * last tick (so the panel needs repainting), 0 otherwise -- returning
     * 1 unconditionally forces a full panel repaint on every tick even
     * when nothing changed, which is exactly the idle-CPU cost this
     * contract exists to avoid. A widget with no periodic visible state
     * (or none that changed) still reschedules its next tick and returns
     * 0. */
    int (*on_tick)(PanelWidget *w, uint64_t now);
    /* Optional, embeddable widgets only: 1 while this widget has
     * something worth surfacing on the bar right now (unread
     * notifications, a metric over its high= threshold, a low battery).
     * Drives the WIDGET line's inline=urgent -- see "Container popups"
     * in PROTOCOL.md. Polled every main-loop pass, so keep it a plain
     * read of state the widget's own on_tick already maintains. */
    int (*is_urgent)(PanelWidget *w);
    /* Optional (NULL is fine -- most widgets don't need this): fills buf
     * with tooltip text (lines separated by '\n') to show after the
     * pointer hovers over local_x (widget-local, main-axis) for a bit.
     * Returns 1 if there's something to show, 0 otherwise. Also reports
     * the specific sub-item's own local [*anchor_x, *anchor_x+*anchor_w)
     * span (e.g. one task's button within tasklist) so the popup aligns
     * with that item rather than the whole widget -- widgets without
     * sub-items just report their own full [0, w->len) span. Called
     * repeatedly (on every pointer motion, and periodically while shown,
     * so content like a ticking clock stays current) -- keep it cheap.
     *
     * If the tooltip should also be clickable (e.g. click it to activate
     * the task it describes, like plasmashell's taskbar tooltips), also
     * set *out_closable = 1 and *out_ctx to whatever tooltip_activate()/
     * tooltip_close_item() below need -- both start out 0/NULL, so a
     * widget that doesn't care just never touches them and gets a
     * read-only tooltip with no close icon. Every tooltip (closable or
     * not) uses the same hover-intent popup behavior -- see tooltip.c. */
    int (*get_tooltip)(PanelWidget *w, int local_x, char *buf, size_t bufsz, int *anchor_x, int *anchor_w,
                        int *out_closable, void **out_ctx);
    /* Only called for a tooltip that reported *out_closable = 1: click on
     * the tooltip's body (not its close icon) -- e.g. activate the window
     * it describes. The tooltip closes right after. */
    void (*tooltip_activate)(PanelWidget *w, void *ctx);
    /* Click on the tooltip's small close icon (only drawn when
     * *out_closable = 1) -- e.g. close the window it describes. The
     * tooltip closes right after. */
    void (*tooltip_close_item)(PanelWidget *w, void *ctx);
    /* Optional, called right after a successful get_tooltip(): if
     * whatever the tooltip describes has an active MPRIS player attached
     * (e.g. tasklist matching the hovered window's PID via
     * ewmh_get_pid()/mpris_find_for_pid()), fill *out_busname with its
     * DBus bus name and *out_playing with its current play state, and
     * return 1 -- the tooltip then draws play/pause/next/previous buttons
     * that call mpris_play_pause()/mpris_next()/mpris_previous() with
     * that bus name directly (see tooltip.c). Never called if MPRIS is
     * unavailable (no libdbus-1 at runtime, or no session bus) since
     * mpris_find_for_pid() itself just always reports nothing then.
     * Widgets that don't apply (clock, winctl) simply don't implement
     * this. */
    int (*get_tooltip_mpris)(PanelWidget *w, int local_x, char *out_busname, size_t bufsz, int *out_playing);
    /* Optional: if the hovered item's process is playing audio, fill *out_pid
     * and *out_state (audio_streams_state_for_pid(): 1 playing, 2 muted) and
     * return 1 -- the tooltip adds a speaker button to its media row that
     * calls audio_streams_toggle_mute_for_pid(). */
    int (*get_tooltip_audio)(PanelWidget *w, int local_x, unsigned long *out_pid, int *out_state);
    /* Optional, called right after a successful get_tooltip(): if the
     * widget wants a live thumbnail of a window drawn into the tooltip
     * (tasklist does this when its own show_thumbs=yes and the hovered
     * task's window applies), fill *out_win and return 1 -- see
     * thumb.c's thumb_paint(). The tooltip's existing click-to-activate
     * mechanism (*out_closable/tooltip_activate from get_tooltip() above)
     * already covers clicking the thumbnail itself, no separate handling
     * needed. Never called if window thumbnails are unavailable (xispanel
     * was built without libXcomposite, or the server lacks the extension
     * -- see thumb.c/thumb_stub.c) since thumb_paint() itself just always
     * reports "nothing painted" then. No longer conditioned on an active
     * compositor -- thumb.c self-redirects a window when nothing else has
     * (see its file comment), so this works the same with or without
     * one. */
    int (*get_tooltip_thumb)(PanelWidget *w, int local_x, Window *out_win);
    /* Optional, queried right after a successful get_tooltip() regardless
     * of whether get_tooltip_thumb()/get_tooltip_group() below actually
     * apply to this particular hover: overrides tooltip.c's default
     * thumbnail bounding box (single *and* grouped thumbnails both use
     * it) for as long as this hover is shown. Fill *out_w and *out_h (both >
     * 0) and return 1, or return 0 to keep the default box. Only the axis
     * that actually constrains a given window's own aspect ratio ends up
     * mattering (thumb.c's paint_scaled() fits within the box without
     * ever upscaling) -- so one box comfortably serves both a wide and a
     * tall window without any separate "orientation" concept: whichever
     * axis is tighter for that particular window's shape is the one that
     * bites. tasklist's own thumb_w=/thumb_h= (show_thumbs=yes only) is
     * the only current source of this. */
    int (*get_tooltip_thumb_size)(PanelWidget *w, int *out_w, int *out_h);
    /* Optional, queried alongside get_tooltip_thumb_size() and just as
     * unconditionally (a grouped hover's thumbnails want the same
     * answer): what to do about a hovered window that is *not on
     * screen*. Return 1 to have the window manager hold it up for a live
     * picture, 0 to draw the last picture the compositor kept of it --
     * see thumb_set_live(), which is what this feeds, for what each
     * costs. A widget that doesn't implement it gets 1, which is what
     * this has always done. tasklist's live_thumbs= is the only current
     * source. */
    int (*get_tooltip_thumb_live)(PanelWidget *w);
    /* Optional, called right after a successful get_tooltip(): for a
     * *grouped* item representing more than one window (tasklist's
     * group=yes), fill up to max_items entries of *out_items and set
     * *out_n, return 1. tooltip.c then renders a multi-window layout
     * instead of the normal single-item text/thumb/mpris one -- a row of
     * thumbnails if thumb_available() reports support at all (see its
     * doc comment -- no longer conditioned on an active compositor),
     * otherwise a stacked list of titles -- each entry individually
     * clickable to activate that window, with its own close icon. Return
     * 0 (e.g. the hovered item isn't actually grouped) to fall back to
     * the normal single-item tooltip. */
    int (*get_tooltip_group)(PanelWidget *w, int local_x, TooltipGroupItem *out_items, int max_items, int *out_n);
    /* Optional: the window a drag-and-drop held still over local_x should
     * bring up (xdnd.c activates it after XDND_HOVER_ACTIVATE_MS), so the
     * drop can be finished on it -- tasklist's task buttons. None if
     * nothing there applies. */
    Window (*dnd_hover_window)(PanelWidget *w, int local_x);
    /* Optional, together: whether files dropped at local_x would be
     * taken (called on every drag motion, so keep it cheap), and taking
     * them -- tasklist opens them with the button's app; 1 if it did.
     * paths[] are local file paths decoded from the drop's text/uri-list. */
    int (*dnd_accepts_files)(PanelWidget *w, int local_x);
    int (*dnd_drop_files)(PanelWidget *w, int local_x, const char *const *paths, int n);
    /* Optional: the widget's keyboard-focusable sub-items (keynav.c).
     * Returns how many there are right now; for 0 <= i < that count also
     * fills item i's widget-local rect -- main-axis *x and *len, cross-axis
     * *y and *thick, the same spaces on_button()'s local_x/local_y use (i < 0
     * just counts). Focus sets the panel's hover to the item's center, so
     * the widget's own hover highlight and tooltip show it, and Enter
     * clicks there. NULL = the whole widget is one item; only widgets
     * that hit-test sub-items (tasklist, tray, pager, winctl) need it. */
    int (*key_item)(PanelWidget *w, int i, int *x, int *len, int *y, int *thick);
    /* Optional, with key_item: a name for item i when its tooltip doesn't
     * say what it does (winctl's buttons all show the window title) --
     * what a screen reader announces (a11y.c). Return 0 to fall back to
     * the tooltip. */
    int (*key_item_label)(PanelWidget *w, int i, char *buf, size_t bufsz);
    /* Optional: reordering by dragging inside the widget (tasklist).
     * drag_begin is asked once Button1, pressed at local_x, has moved past
     * a small threshold; 0 leaves the press an ordinary click. After a 1,
     * motion goes to drag_motion (local_x clamped to the widget's own
     * span) and the release to drag_end instead of on_button. No window
     * is created: the press's implicit grab keeps the pointer on the
     * panel, so nothing reaches other clients. */
    int (*drag_begin)(PanelWidget *w, int local_x);
    void (*drag_motion)(PanelWidget *w, int local_x);
    void (*drag_end)(PanelWidget *w);
    /* Rotation opt-in. 0 (default): the panel rotates this widget's
     * content as a rigid whole by rotate= -- paint() gets a turned
     * cairo_t and widget_get_rect() reports the transposed shape, so
     * the widget draws as if unrotated and comes out rotated for free.
     * 1: the panel does NOT rotate it. paint() gets the slot's real
     * physical rectangle (widget_get_rect() untransposed, origin at
     * its physical top-left), and the widget itself decides what
     * w->rotate_hint (0/90/180/270) means for its drawing: draw
     * rotated, draw normally, or draw something else entirely.
     * Declaring this is a promise to handle every rotate_hint value
     * on every edge: measure() still reports main-axis length (use
     * rotate_hint, already set before measure(), to pick the size
     * asked for), and local coordinates (on_button, hover, tooltip,
     * drag, dnd) arrive in the physical rect's space -- x right,
     * y down -- instead of main/cross-axis. key_item(), the tooltip
     * anchor span and drag_begin/drag_motion's local_x (a main-axis
     * position by construction) stay main/cross-axis for everyone. */
    int handles_rotation;
} PanelWidgetOps;

struct PanelWidget {
    const PanelWidgetOps *ops;
    Panel *panel;
    /* The WIDGET line's own order field, as parsed -- NOT what determines
     * on-panel layout order (that's just file order, see panel_add_
     * widget()'s doc comment in xispanel.c). Kept as an identifier: with
     * `panel->name` and `ops->type_name`, it's the same (panel, order,
     * type) triple that uniquely names this widget's own line in the
     * config file -- see config_widget_set_key(), used by tasklist.c's
     * pinned-apps persistence to find that line again later. */
    int order;
    /* raw "key=value key2=value2 ..." from config -- 768, not some smaller
     * round number, because a widget with many options (tasklist's is the
     * longest: mode/same_desktop/same_output/minimized_only/icon_padding/
     * show_thumbs/thumb_w/thumb_h/group/pinned/fixed_first/launch_feedback
     * (plus its own _zoom/_ms)/recent_max/fixed_list all at once, real-world
     * example seen at 279 bytes and climbing as more keys get added) can
     * exceed a smaller buffer, and did: the previous 256-byte size
     * silently truncated the line via snprintf below, cutting off
     * whichever key(s) happened to sit at the end -- fixed_list= for
     * anyone with show_thumbs=/launch_feedback=/etc. also set, which then
     * looked exactly like "fixed_list isn't being read at all" (no error,
     * just kv_get() never finding a key that was never actually stored).
     * kiconf's own per-widget options field (kiconf/tabs/paineis.c's
     * WidgetRec::options) caps at 512, so this needs to comfortably clear
     * that plus room for hand-added keys on top. */
    char config_kv[1024];
    void *priv;

    /* Filled in by panel_layout(); main-axis position/length, cross-axis
     * thickness (<= panel thickness). `y` is the cross-axis offset of the
     * row this widget landed in -- always 0 on a normal one-row panel,
     * only a container panel with layout=grid ever stacks rows. */
    int x, y, len, thickness;
    /* Also from panel_layout(), for the *next* measure(): the most main-
     * axis length this widget could get -- bar at its full pct= length,
     * spacers squeezed out, every other widget at its desired size. Lets
     * a widget that can pick a shorter form (tasklist's auto_compact)
     * report that form's length, so a min_pct= bar shrinks with it. 0 =
     * not laid out yet; always 0 inside a container popup. */
    int room;

    /* 0 = no pending tick. Folded into the main loop's "soonest timeout"
     * computation so widgets don't need their own timerfd. */
    uint64_t next_tick_ms;

    /* Widgets inside a container popup only: the WIDGET line's inline=
     * (INLINE_NO/URGENT/ALWAYS) and whether the widget is currently
     * surfaced on the owner bar instead of in the popup. While inlined,
     * `panel` points at the owner bar (it's laid out, painted and
     * clicked there, in the bar's own theme) and the popup skips it --
     * see containers_update_inline() in xispanel.c. */
    int inline_mode;
    int inlined;

    /* Rotation hint: the rotate= (0/90/180/270) of the panel this
     * widget is currently drawn on, refreshed by panel_layout()
     * before measure()/paint() -- so a widget can decide for itself
     * how to draw under rotation (draw rotated, draw normally and
     * let the panel's rigid rotation carry it, or draw something
     * else entirely) instead of guessing from geometry. Inlined
     * container widgets get the owner bar's rotation while surfaced
     * there, the popup's (0) while in the popup. */
    int rotate_hint;
};

enum { INLINE_NO = 0, INLINE_URGENT = 1, INLINE_ALWAYS = 2 };
enum { PANEL_ALIGN_CENTER = 0, PANEL_ALIGN_START, PANEL_ALIGN_END };

struct Panel {
    int in_use;
    char name[32];
    char output[64]; /* "*" or an XRandR output name */
    enum edge edge;
    int pct; /* 0-100 */
    /* min_pct=: 0 (default) = fixed at pct. 1..pct-1 = autosize: the bar
     * shrinks to its real widgets' length (spacers squeezed out first),
     * never below min_pct nor above pct -- see panel_autosize_len(). */
    int min_pct;
    /* align=start|center|end: where a pct<100 panel sits along its edge --
     * start is the left end of a top/bottom edge and the top of a
     * left/right one. Center (0) is the default. */
    int align;
    int thickness_cfg;
    /* follow_wm_gap=1: float the bar kiwm's window_gap= away from its
     * screen edge and both ends (kiwm/PROTOCOL.md's _KIWM_WINDOW_GAP), so
     * it gets the same spacing as maximized/tiled windows. 0 (default) =
     * flush, whatever the WM says. gap_now is the gap read for this panel's
     * own output the last time it was (re)placed -- kiwm changes it as
     * windows maximize (gap_off_when_maximized=), see panel_update_gap(). */
    int follow_wm_gap;
    int gap_now;
    enum panel_mode mode;
    /* 0/90/180/270: rotates every widget's content as a rigid whole
     * around the center of its on-panel slot. Works on any edge (not
     * just left/right) -- e.g. 180 on a top panel just flips its content
     * upside down; 90/270 on a top panel turns its (normally wide/short)
     * content sideways to fit the same footprint. See panel_repaint(). */
    int rotate;
    /* ms of hover over a widget before its tooltip appears (0 = instant).
     * See tooltip.c. */
    int tooltip_delay_ms;
    /* ms of grace after the pointer leaves the widget/popup before an
     * open tooltip actually closes (0 = instant close). Defaults to a
     * bit less than tooltip_delay_ms -- see tooltip.c. */
    int tooltip_close_delay_ms;
    /* On by default. When set, show_popup() reuses the existing tooltip
     * window across widgets/content instead of destroying and recreating
     * it each time (XMoveResizeWindow + cairo_xlib_surface_set_size, then
     * a full repaint) -- see tooltip.c's show_popup(). Lets a compositor's
     * "geometry change" animation smooth the move/resize between tooltips
     * instead of a create/destroy flicker. tooltip_reuse=0 opts back out. */
    int tooltip_reuse_window;
    /* Extra padding (px) added only to tooltip/toast popups, on top of
     * their own normal TOOLTIP_PAD_X/Y/TOAST_PAD constants -- separate
     * from the panel's own `spacing`, so a panel can stay packed tight
     * while its tooltips/toasts get more breathing room from their edges.
     * 0 by default (no change from before this existed). See tooltip.c's
     * show_popup_single_layout()/show_popup_group_layout() and toast.c's
     * paint_toast(). */
    int tooltip_toast_padding_extra;

    /* theme */
    double bg_r, bg_g, bg_b, bg_a;
    double fg_r, fg_g, fg_b, fg_a;
    /* THEME's own h_color=<#rrggbbaa> -- the color widget_paint_hover_rect()
     * uses for the generic hover-feedback highlight. has_h_color == 0 (no
     * h_color= set) falls back to fg_r/g/b at a fixed low alpha, same as
     * before this option existed; a configured h_color uses its own alpha
     * as-is instead of forcing one, so a fully-opaque hover highlight is
     * possible if that's what's wanted. */
    double h_r, h_g, h_b, h_a;
    int has_h_color;
    /* 0 = not detected/configured -- callers fall back to their own
     * existing size (usually thickness-proportional for in-panel widget
     * text, or a fixed constant for tooltip/menu popups). >0 = pixel font
     * size to use for task/window/clock labels and this panel's tooltip
     * and context-menu text; set only by THEME's own font_size=<px>. */
    double font_size_px;
    int spacing;
    /* Optional bitmap theme, replacing the solid bg_* color and (for
     * winctl's buttons) the vector button glyphs entirely when it loads
     * successfully -- see THEME's theme= key and panel_load_bg_image()/
     * panel_load_btns_image() in xispanel.c. A theme is a folder shared
     * with kiwm (see kiwm/README.md's "Theming" section -- same file
     * names on purpose, so one theme folder serves both): fixed-named
     * files (bg.png, bg.slice, btns.png, btns.slice, colors) rather than
     * separately-pointed-to files, so more files can be added to a theme
     * later without new config keys. theme_path is the raw config value
     * (kept so reload can retry); bg_image_surface/btns_image_surface are
     * each independently NULL whenever there's no theme or that specific
     * file failed to load, in which case panel_repaint()/winctl.c fall
     * back to bg_r/g/b/a and the vector glyphs as always -- a theme
     * missing one file doesn't take the other down with it. */
    char theme_path[PATH_MAX];
    int bg_slice_l, bg_slice_t, bg_slice_r, bg_slice_b;
    cairo_surface_t *bg_image_surface;
    /* btns.png + btns.slice: a fixed 7-column x 3-row grid, not a
     * 9-slice -- see kiwm/wm.h's BTNCOL_* order (close, maximize,
     * restore, minimize, shade, keep_above, keep_all_desktops; rows
     * normal/hover/clicked). winctl.c only ever draws the first four
     * columns and the first two rows today. btns_cell_w/h default to a
     * reasonable size when btns.slice is missing/incomplete, same
     * degrade-gracefully spirit as bg_slice_*. */
    cairo_surface_t *btns_image_surface;
    int btns_cell_w, btns_cell_h;
    /* Bitmap "skins": a sprite sheet whose rows are each a full 9-slice
     * frame of the same size, one row per state. Every skin file in a
     * theme uses this one format and this one loader (panel_load_skin()),
     * differing only in which states its rows mean:
     *   tasks.png    normal / hover / active / attention (tasklist)
     *   button.png   normal / hover / active (generic widget hover)
     *   menu.png     frame (row 0 only: menus, tooltips, toasts)
     *   menuitem.png normal / hover / disabled
     *   pager.png    normal / hover / current desktop
     *   bar.png      track / fill (monitor widget's bar)
     * Each is optional and independent; `surface` NULL means that skin
     * isn't themed and the Cairo color drawing it replaces stays in
     * charge, so a colors-only theme (or no theme at all) looks exactly
     * as it did before any of these existed. */
    PanelSkin tasks_skin;
    PanelSkin button_skin;
    PanelSkin menu_skin;
    PanelSkin menuitem_skin;
    PanelSkin pager_skin;
    PanelSkin bar_skin;

    /* Theme `colors` file (shared with kiwm, which reads more keys from
     * it): supplies this panel's bg/fg/font size when the THEME line
     * itself doesn't, and border_radius= for the panel's own rounded
     * corners. cfg_has_* records which keys the THEME line set
     * explicitly, since those always win over the file. */
    int cfg_has_bg, cfg_has_fg, cfg_has_font_size;
    int border_radius;
    /* PANEL's own square_when_maximized=yes: while 1, any window on this
     * panel's current output+desktop being maximized forces *only the
     * panel bar's own* corners square (see panel_effective_border_
     * radius()) -- tooltips/toasts/menus keep reading border_radius
     * directly and stay themed as normal. squared_now is the live result
     * of the last panel_update_squared_for_maximized() check, kept
     * separate from the config flag so that check is a no-op fast path
     * when the feature is off. */
    int square_when_maximized;
    int squared_now;
    /* max_when_maximized=yes: an autosize (min_pct=) bar stays at pct= while
     * a window is maximized on its output (same check as squared_now). */
    int max_when_maximized;
    int maxed_now;
    int shaped; /* 1 once a rounded-corner shape mask has been applied */
    /* 1 if the last panel_apply_shape() found an ARGB visual *and* an
     * actual compositor holding _NET_WM_CM_S<screen> -- panel_paint_
     * content() reads this (cheap: no X round trip on every repaint)
     * instead of re-checking live, to decide whether it needs to clip
     * the corners itself (see panel_apply_shape()'s doc comment: SHAPE
     * handles it otherwise). Recomputed whenever panel_apply_shape() runs
     * (resize, activate, theme RELOAD) -- a compositor appearing/
     * disappearing without any of those in between stays stale until the
     * next one, same tradeoff X-DENSITY's own compositor tracking doesn't
     * make (it watches live via XFixes) but a plain corner clip doesn't
     * need to either. */
    int corner_alpha_clip;

    /* title_shadow=/title_shadow_offset= from the same theme file -- the
     * exact keys kiwm's own titlebar text reads, so a theme that shadows
     * window titles shadows panel text the same way, with no separate
     * xispanel-only key to keep in sync. */
    int text_shadow;
    double text_shadow_r, text_shadow_g, text_shadow_b, text_shadow_a;
    double text_shadow_dx, text_shadow_dy;

    /* font_weight= (a PangoWeight, 400 = normal) and title_outline=/
     * title_outline_width= from the same file -- again the exact keys and
     * grammar kiwm's titlebar text reads, so theme text weight/outline
     * stay in sync between the two programs without a xispanel-only key. */
    int font_weight;
    int text_outline;
    double text_outline_r, text_outline_g, text_outline_b, text_outline_a;
    double text_outline_width;

    /* Theme icons/ folder: PNGs replacing widgets' vector glyphs, keyed
     * by name+size and resolved on first use (see panel_theme_icon()). */
    struct {
        char name[32];
        int size;
        cairo_surface_t *surf; /* NULL = looked up and not found */
    } icon_cache[PANEL_ICON_CACHE_MAX];
    int n_icon_cache;

    /* resolved output geometry */
    int out_x, out_y, out_w, out_h;
    /* resolved output refresh rate in Hz, 0 if RandR couldn't report one
     * (e.g. no matching output, or a mode with no timing info) -- see
     * resolve_output_geometry(). Used by tooltip.c to pace the live-
     * thumbnail fallback poll to roughly this output's own frame rate
     * instead of a fixed guess. */
    double out_refresh_hz;
    /* resolved panel geometry when shown */
    int x, y, w, h;
    int thickness;
    /* resolved panel geometry when fully hidden (autohide only) */
    int hidden_x, hidden_y;

    Window win;
    Window sensor_win; /* autohide only: always-mapped 1px edge sensor */
    Window edge_win;   /* follow_wm_gap= margin click catcher, see panel_update_edge_catcher() */
    int edge_x, edge_y, edge_w, edge_h;
    Visual *visual;
    int depth;
    Colormap cmap;
    cairo_surface_t *surface;
    cairo_t *cr;
    /* Offscreen backing buffer: every widget paints here, then a single
     * cairo_paint() blits the whole thing onto `surface` at the end of
     * panel_repaint(). Painting each widget straight onto the on-screen
     * xlib surface sent each fill/stroke as its own X request, which a
     * compositor could pick up mid-repaint -- visible as flicker, worst on
     * tasklist since it repaints on every ~800ms poll tick. */
    cairo_surface_t *buf_surface;
    cairo_t *buf_cr;

    int mapped;
    int dirty;

    enum autohide_state ah_state;
    uint64_t ah_anim_start_ms;
    uint64_t ah_hide_deadline_ms; /* 0 = none pending */

    PanelWidget widgets[MAX_WIDGETS];
    int n_widgets;
    /* Display order of widgets[] as indices into it -- identity as
     * loaded from the config file; edit mode permutes this in memory
     * (panel_build_layout() walks it) without moving the structs
     * themselves, so every PanelWidget* held elsewhere (container
     * owner, hover, inlined widgets) stays valid. */
    int widget_order[MAX_WIDGETS];
    /* What panel_layout() actually lays out and panel_paint_content()/
     * panel_widget_at() walk, rebuilt on every layout: this panel's own
     * widgets, minus any of them currently inlined onto an owner bar
     * (container popups), plus -- right before each `container` widget
     * -- every popup widget currently inlined here. Ticks and destroy
     * still walk widgets[] itself; only where a widget *shows* changes. */
    PanelWidget *layout[MAX_WIDGETS * 2];
    int n_layout;

    /* Container popups (mode=container) only. `owner` is the `container`
     * widget (on some other panel) whose name= names this panel -- NULL
     * until link_containers() resolves it after the config is read. `grid`
     * is layout=grid (wrap widgets into rows aiming for a square) vs the
     * default single row along the owner panel's own axis. `open` is 1
     * while the popup is mapped (and holding the click-outside grab). */
    PanelWidget *owner;
    int grid;
    int open;

    /* Generic per-panel hover-highlight state, updated by the main
     * event loop's MotionNotify/LeaveNotify handling -- see
     * panel_widget_hover_local_x() in xispanel.c. Independent of
     * tooltip.c's own hover tracking (that one drives popup delay
     * timers; this one drives an instant, no-delay paint highlight).
     * NULL = pointer isn't over any widget on this panel right now. */
    PanelWidget *hover_widget;
    int hover_local_x;
    int hover_local_y; /* cross-axis position, same space on_button()'s local_y uses -- see panel_widget_hover_local_y() */
    /* A hover change only needs the widgets it moved between redrawn:
     * panel_mark_hover_dirty() grows this physical rectangle instead of
     * setting `dirty`, and the main loop repaints just that area when
     * nothing else asked for a full repaint (see panel_repaint_clip()).
     * clip_active is set only while such a repaint is running. */
    int hover_dirty;
    int hd_x0, hd_y0, hd_x1, hd_y1;
    int clip_active;

    /* X-DENSITY (see TESTS/X-DENSITY.md and density.c): the density
     * currently applied to this panel's own auxiliary pixmap, 1/1 when
     * inactive (the default/vastly-common case -- no compositor has ever
     * asked). density_pixmap/surface/cr are None/NULL whenever den == 1,
     * created on demand the first time a compositor actually requests
     * something else, and destroyed again the moment it drops back to
     * 1/1 -- never kept around "just in case". */
    int density_num, density_den;
    int density_1x_stale; /* the 1x buffer was skipped while dense: next 1x paint is a full one */
    int density_pixmap_w, density_pixmap_h; /* size the pixmap/surface were last (re)created at */
    Pixmap density_pixmap;
    cairo_surface_t *density_surface;
    cairo_t *density_cr;
    /* Offscreen CPU buffer the actual widget paint() calls draw into --
     * only the single final blit below touches density_surface/pixmap
     * itself, same "draw off-screen, one atomic blit" shape buf_surface/
     * buf_cr uses for the real window and for the same reason: a Pixmap
     * generates Damage per X request written to it (see density.c's doc
     * comment), so drawing widgets directly onto it let a Damage-tracking
     * compositor resample mid-frame -- visible as flicker. */
    cairo_surface_t *density_img_surface;
    cairo_t *density_img_cr;
};

/* ---- shared X connection state (defined in xispanel.c) ---- */
extern Display *g_dpy;
extern Window g_root;
extern int g_screen;
extern cairo_font_face_t *g_font_face;
/* UI font family name, read once at startup from THEME's font= key in
 * xispanel.conf (see config_scan_globals() in xispanel.c) -- "" if the
 * config doesn't set one and fontconfig's generic default is in use
 * instead. Exposed as a plain string (not just the cairo_font_face_t
 * above) for widgets that need to hand the font name to an external
 * process, e.g. xisserve's widget passing it through so the launcher
 * popup can match. */
extern char g_font_family[128];
/* Icon theme name, from THEME's icon_theme= key, read the same way and
 * at the same time, and passed as xis_icon_resolve_theme()'s theme
 * argument (shared/xis_icon.c) -- "" means it only searches its
 * hardcoded breeze/Adwaita/hicolor roots. Like the font,
 * this is deliberately *not* sniffed out of kdeglobals/gtk settings:
 * xispanel.conf is xispanel's only source of truth. */
extern char g_icon_theme[128];

/* ---- Pango-backed text drawing (pango_text.c, exploratory) ----
 *
 * See pango_text.c's file comment -- xispanel-plus-pango branch only. */
void pango_text_init(const char *family); /* call once at startup, after g_font_family is resolved */
/* Measures `text` (ellipsized to max_width_px first if positive) without
 * drawing -- use ahead of a pango_show_text_boxed() call when the final
 * pixel size is needed to position the text itself (e.g. centering). */
void pango_text_extents_ellipsized(cairo_t *cr, const char *text, double size_px, double max_width_px, double *out_w,
                                    double *out_h);
/* The same at `p`'s theme font_weight= (NULL = normal weight). */
void pango_text_extents_panel(cairo_t *cr, const char *text, double size_px, double max_width_px, double *out_w,
                               double *out_h, const Panel *p);
/* pango_text_extents_panel(), measuring what pango_show_text_boxed_bold()
 * draws when `bold` is set. */
void pango_text_extents_panel_bold(cairo_t *cr, const char *text, double size_px, double max_width_px, int bold,
                                    double *out_w, double *out_h, const Panel *p);
/* `p` supplies the theme's font_weight=, title_shadow=/title_shadow_offset=
 * and title_outline=/title_outline_width= (NULL is fine -- just the plain
 * weight and no shadow/outline, e.g. notif.c's little unread-count badge,
 * which has no owning Panel handy at that call site). */
void pango_show_text_boxed(cairo_t *cr, double x, double top_y, double box_h, double max_width_px, double size_px,
                            const char *text, double *out_w, const Panel *p);
/* pango_show_text_boxed(), with `bold` drawn bold -- see pango_text.c's doc
 * comment. */
void pango_show_text_boxed_bold(cairo_t *cr, double x, double top_y, double box_h, double max_width_px,
                                 double size_px, const char *text, int bold, double *out_w, const Panel *p);

/* ---- small helpers widgets rely on (xispanel.c) ---- */
uint64_t now_ms(void);
int kv_get(const char *kvline, const char *key, char *out, size_t outsz);
int kv_get_int(const char *kvline, const char *key, int defval);
/* "#RRGGBB" or "#RRGGBBAA" -> 0..1 components. Leaves *r/g/b/a untouched
 * (pre-seed them with the default) and returns 0 if `hex` is empty or
 * malformed; 1 when all four were written. */
int parse_hex_color(const char *hex, double *r, double *g, double *b, double *a);
/* Real window-space rectangle for a widget, accounting for panel
 * orientation (horizontal panels lay widgets out along x, vertical panels
 * along y). */
void widget_get_rect(const PanelWidget *w, int *x, int *y, int *width, int *height);
/* Widget-local coordinates for a panel-space (axis_pos, cross_pos)
 * point, in the space that widget's callbacks expect: main/cross-axis
 * normally, the physical rect's x/y for a handles_rotation widget. */
void widget_local_coords(const PanelWidget *w, int axis_pos, int cross_pos, int *local_x, int *local_y);
/* The widget under (axis_pos, cross_pos) on p, in the panel's own
 * physical window coordinates split into main/cross axis -- the one
 * hit-test every click/hover/tooltip lookup shares. cross_pos only
 * matters on a layout=grid container panel, where widgets stack in
 * rows; a one-row panel matches on axis_pos alone. NULL if nothing is
 * there. */
PanelWidget *panel_widget_at(Panel *p, int axis_pos, int cross_pos);
/* True (and fills *out_local_x, if not NULL) if the pointer is currently
 * hovering `w` -- generic hover-highlight support any widget can opt
 * into from its own paint(). *out_local_x is in the same local-axis
 * coordinate space on_button()'s local_x already uses (0 at the
 * widget's own leading edge), so a widget with several sub-items
 * (tasklist's task buttons, tray's icons) can tell exactly which one is
 * hovered the same way it already hit-tests clicks. See
 * widget_paint_hover_bg()/widget_paint_hover_rect() for the actual
 * paint step most widgets want. */
int panel_widget_hover_local_x(const PanelWidget *w, int *out_local_x);
/* Cross-axis counterpart of panel_widget_hover_local_x() -- *out_local_y
 * is in the same space on_button()'s local_y already uses (0 at the
 * widget's own thickness-axis start). Only widgets with a genuinely 2D
 * layout of sub-items (pager's grid) need this; everything else only
 * varies along the length axis and uses local_x alone. */
int panel_widget_hover_local_y(const PanelWidget *w, int *out_local_y);
/* Fills the sub-rect [x, x+width) x [0, w->thickness) of `w`'s own
 * content (natural, un-rotated local coordinates -- same space every
 * paint() already draws in) with a very transparent fg-colored
 * highlight -- the shared hover-feedback look every opted-in widget
 * uses. Draws unconditionally; callers that only want it while actually
 * hovered should gate on panel_widget_hover_local_x() themselves (see
 * widget_paint_hover_bg() for the common whole-widget case). */
void widget_paint_hover_rect(PanelWidget *w, cairo_t *cr, int x, int width);
/* Same fill as widget_paint_hover_rect(), but over an arbitrary [x,
 * x+width) x [y, y+height) sub-rect instead of the full thickness --
 * for widgets whose sub-items aren't full-height (pager's grid cells). */
void widget_paint_hover_cell(PanelWidget *w, cairo_t *cr, int x, int y, int width, int height);
/* widget_paint_hover_rect() over the whole widget (0..w->len), only
 * while panel_widget_hover_local_x() is true -- what a widget with no
 * sub-items of its own (launcher, clock, globalmenu, xisserve) wants:
 * one call near the top of paint(), no state of its own to track. */
void widget_paint_hover_bg(PanelWidget *w, cairo_t *cr);
/* Resolved text size for `p`'s own in-panel widget text (task/window/clock
 * labels): p->font_size_px if set (system-detected or THEME's font_size=),
 * else the historical thickness-proportional size. Widgets that draw their
 * *own* independently-sized text (badges, pin dots, fallback icon letters)
 * intentionally don't use this -- only the shared "ambient" label size set
 * once per repaint and any widget code that needs to restore it after a
 * temporary override (see tasklist.c's badges). */
double panel_text_size(const Panel *p);
/* RandR real pixel size of a connected output by name (pager.c's
 * proportional-square mode) -- 0 if that output isn't currently
 * connected. */
int panel_lookup_output_size(const char *name, int *out_w, int *out_h);
/* Same plus the output's root-coordinate origin -- pager.c's
 * show_windows= mode maps window positions into an output's miniature. */
int panel_lookup_output_rect(const char *name, int *out_x, int *out_y, int *out_w, int *out_h);
/* Resolves `name` -- a plain RandR connector name, an "edid:..." stable
 * id (see shared/xis_outputs.h; kiconf's own output combo box saves one
 * by default, precisely so a panel keeps following the right physical
 * monitor across a reconnect/rename), or "*" -- to the plain connector
 * name it currently refers to. A thin wrapper around shared/xis_outputs.
 * h's own xis_resolve_output() (the one canonical resolver every other
 * kidesktop program -- xisback, kiconfd -- already uses for this),
 * exposed here so widget/ewmh code can compare a panel's configured
 * output against some *other* list of plain connector names in the same
 * terms without needing to know or duplicate the edid: step itself.
 * ewmh_kiwm_current_desktop_for_output() (and everything built on it --
 * ewmh_resolve_active_for_output(), used by tasklist.c/winctl.c, and
 * globalmenu.c's own same_output_only filter) and pager.c's
 * same_output_only=yes (the default) are the current uses: kiwm's own
 * _KIWM_OUTPUTS is always plain connector names, never edid: ids, so
 * comparing it against an unresolved output= that happens to be an
 * edid: id (the common case once a panel's output has ever been set via
 * kiconf) would silently never match anything -- every one of those
 * "restrict to this panel's own output" features would then fall back to
 * treating every output as this one's own, looking exactly as if the
 * feature were off despite the config asking for it. Returns 0 (leaving
 * *out untouched) for "*", or any name (edid: or plain) that doesn't
 * currently resolve to a connected output; 1 otherwise. Not the right
 * choice for a hot per-frame path (a real XRRGetScreenResourcesCurrent()
 * round trip every call) -- resolve_output_geometry() (xispanel.c) and
 * ewmh_kiwm_current_desktop_for_output() (ewmh.c) special-case only the
 * edid: prefix internally instead, for exactly that reason. */
int panel_full_len(const Panel *p);
int panel_resolve_output_name(const char *name, char *out, size_t outsz);
/* panel_resolve_output_name(p->output, ...) -- convenience for a caller
 * that already has the Panel* in hand (pager.c) rather than just the
 * bare string (ewmh_kiwm_current_desktop_for_output() and its own
 * callers, which only ever see w->panel->output as a string). */
int panel_resolve_own_output(const Panel *p, char *out, size_t outsz);
/* Draws `src` (sw x sh) into cr's current (0,0)-(dw,dh) rect as a 9-slice
 * (see panel_load_bg_image()'s doc comment in xispanel.c for the technique).
 * Exported so tooltip.c/toast.c can paint their popups with the same panel
 * bitmap theme instead of always falling back to a flat color. */
void panel_draw_9slice(cairo_t *cr, cairo_surface_t *src, int sw, int sh, int l, int t, int r, int b, double dw,
                        double dh);
/* Blits one source sub-rectangle [sx,sy,sw,sh] of `src` into one
 * destination rectangle [dx,dy,dw,dh] of `cr`, scaling to fit -- the
 * building block panel_draw_9slice() itself is made of. Exported so
 * winctl.c can pull one cell out of a theme's btns.png grid (see Panel's
 * btns_image_surface doc comment) without duplicating this. */
void draw_slice_region(cairo_t *cr, cairo_surface_t *src, int sx, int sy, int sw, int sh, double dx, double dy,
                        double dw, double dh);
/* panel_draw_9slice() on a sub-rectangle of `src` starting at (sx, sy)
 * instead of the whole image -- for a sprite sheet whose rows are each
 * their own 9-slice frame (a theme's tasks.png). Draws into cr's current
 * (0,0)-(dw,dh) rect, same as panel_draw_9slice(), which is just this
 * with sx = sy = 0. */
void panel_draw_9slice_at(cairo_t *cr, cairo_surface_t *src, int sx, int sy, int sw, int sh, int l, int t, int r,
                           int b, double dw, double dh);

/* Row order inside a theme's skin files. Fixed, not configurable: it's
 * about where a frame lives in the image file. A skin may ship fewer rows
 * -- panel_draw_skin() falls back to the last row present, so a one-row
 * file just draws that frame for every state. */
enum {
    SKIN_NORMAL = 0,
    SKIN_HOVER = 1,
    SKIN_ACTIVE = 2,    /* focused task / current desktop / pressed */
    SKIN_ATTENTION = 3, /* _NET_WM_STATE_DEMANDS_ATTENTION (tasks.png only) */
};
/* menuitem.png's third row means "disabled" rather than "active", and
 * bar.png's two rows are track and fill -- same mechanism, clearer names
 * at the call sites. */
#define SKIN_DISABLED SKIN_ACTIVE
#define SKIN_BAR_TRACK SKIN_NORMAL
#define SKIN_BAR_FILL SKIN_HOVER

/* Draws one row of `skin` stretched over [x,y,w,h]. Returns 0 (drawing
 * nothing) when that skin isn't loaded, which is the signal for the
 * caller to paint its own color-based look instead -- every skin is
 * purely additive, never a prerequisite. */
int panel_draw_skin(const PanelSkin *skin, cairo_t *cr, int state, double x, double y, double w, double h);
/* A PNG from the theme's icons/ folder by bare name ("bell", "volume-
 * high", ...), decoded once per (name, size) and cached on the panel.
 * NULL when there's no theme, no such file, or it failed to decode -- the
 * caller then draws its own Cairo glyph exactly as before. */
cairo_surface_t *panel_theme_icon(Panel *p, const char *name, int size);
/* Same lookup, but for code that has no Panel* of its own to ask (the
 * OSD control-socket command, audio_events.c) -- resolves against
 * whichever live panel happens to be first, since there's only one
 * toast stack regardless of how many panels/themes exist anyway (see
 * toast_show_osd()'s own doc comment). NULL if no panel is up yet. */
cairo_surface_t *xispanel_first_panel_icon(const char *name, int size);
/* Paints `p`'s full content (background + every widget, in logical panel-
 * local coordinates) into `cr` with an extra cairo_scale(scale, scale)
 * pushed first -- the actual drawing code neither knows nor cares about
 * `scale`, since it's just a transform on top of the same logical-unit
 * calls panel_repaint() always made. Used for the normal on-screen buffer
 * (scale=1) and by density.c's auxiliary-pixmap render (scale=density) --
 * see TESTS/X-DENSITY.md. Vector/text content redraws crisp at any scale
 * this way; pre-rendered icon bitmaps don't (see density.c's doc comment). */
void panel_paint_content(Panel *p, cairo_t *cr, double scale);
/* Traces a rounded-rectangle path (kiwm's same 1/2/4-number border_radius=
 * corner curve) into `cr`'s current path, [0,0]-[w,h] -- shared by the
 * panel bar's own corner clip (see panel_apply_shape()'s doc comment for
 * why it's alpha-clipped content, not a SHAPE mask, on an ARGB visual) and
 * menu.c's popup frames, which round the same way for the same reason. */
void panel_trace_rounded_rect(cairo_t *cr, int w, int h, int r);
/* SHAPE-masks `win` (any size w x h) to that same rounded rect, or clears
 * the mask back to a plain rectangle when r <= 0 -- see its doc comment in
 * xispanel.c for the cost (the rounded-off corner pixels lose their
 * clickability for good) that makes this the fallback rather than the
 * first choice; panel_round_corners() below is what everything -- the
 * panel bar and every ephemeral popup alike -- actually calls. */
void panel_shape_round_corners(Window win, int w, int h, int r);
/* True if an actual compositor holds _NET_WM_CM_S<screen> right now -- a
 * live, uncached round trip (see xispanel.c's doc comment on why an ARGB
 * *visual* existing isn't the same question). */
int panel_compositor_present(void);
/* depth == 32 && panel_compositor_present() -- the condition under which
 * a rounded corner can be real per-pixel alpha instead of an XShape mask
 * (panel_round_corners() below). Exposed on its own for a caller that
 * only needs the yes/no, not the XShape bookkeeping that comes with it. */
int panel_wants_alpha_clip(int depth);
/* Generic form of the panel bar's own panel_apply_shape(): rounds win
 * (w x h) to radius, picking XShape or (the return value) a real alpha
 * clip the caller applies itself in its paint code, by panel_wants_
 * alpha_clip()'s rule. *shaped is the caller's own "does win currently
 * carry an XShape mask" flag, read and updated across calls the same
 * way Panel::shaped is -- start it at 0. See xispanel.c for the full
 * reasoning. */
int panel_round_corners(Window win, int w, int h, int radius, int depth, int *shaped);
/* Calls cb(p, ctx) for every in-use panel -- lets density.c react to a
 * compositor disappearing (reset every panel's density to 1/1) without
 * needing xispanel.c's own g_panels[]/MAX_PANELS storage details exposed. */
void panel_foreach(void (*cb)(Panel *p, void *ctx), void *ctx);
/* Launches `cmd` as an independent user application: double-forked,
 * setsid()'d, never waited on (SIGCHLD is SIG_IGN in main(), so nothing
 * becomes a zombie), and -- on a systemd session -- inside its own
 * transient scope, so the app is neither attributed to xispanel nor
 * killed along with it. shared/xis_spawn.h has the full reasoning and is
 * the one implementation xisback/xiskeys/xisserve share. No-op if `cmd`
 * is NULL/empty. Use asyncmd.c instead for the panel's *own*
 * subprocesses, the ones whose output it reads. */
void run_detached(const char *cmd);
/* Directory containing xispanel.conf -- see xispanel.c's doc comment on
 * config_dir()/config_widget_set_key() for why these two exist (a single
 * narrow exception to "xispanel doesn't write its own config", used by
 * tasklist.c's pinned-apps persistence). Returns 0 on failure, leaving
 * `out` untouched. */
int config_dir(char *out, size_t outsz);
/* Appends " key=value" to one WIDGET line's own kv tail, identified by
 * (panel_name, order, type_name). Returns 1 on success, 0 if the config
 * couldn't be read/rewritten or no matching line was found. */
int config_widget_set_key(const char *panel_name, int order, const char *type_name, const char *key,
                           const char *value);

/* ---- WM-type / strut atoms widgets/menu may need (ewmh.c) ---- */
extern Atom g_atom_wm_window_type;
extern Atom g_atom_wm_window_type_dock;
extern Atom g_atom_wm_window_type_popup_menu;
extern Atom g_atom_wm_window_type_tooltip;
extern Atom g_atom_wm_strut;
extern Atom g_atom_wm_strut_partial;

/* Interns every atom this file (and menu.c/widgets) needs. Call once at
 * startup, after XOpenDisplay(). */
void ewmh_init_atoms(void);

/* ---- EWMH/ICCCM client-list + window-control helpers (ewmh.c) ---- */
int ewmh_get_client_list(Window **out_list, int *out_n); /* caller XFree()s *out_list */
void ewmh_get_title(Window w, char *buf, size_t bufsz);
void ewmh_get_class(Window w, char *buf, size_t bufsz);
int ewmh_get_desktop(Window w); /* -1 = sticky/not set */
void ewmh_get_state_flags(Window w, int *minimized, int *maximized);
int ewmh_get_urgent(Window w); /* 1 if demanding attention -- see ewmh.c's doc comment */
Window ewmh_get_active_window(void);
int ewmh_get_number_of_desktops(void);
int ewmh_get_current_desktop(void); /* -1 if unavailable */
/* Reads _NET_DESKTOP_LAYOUT: 0 if unset (caller should fall back to a
 * single row of n_desktops), else 1 with *out_cols/rows as published (one
 * may be 0, meaning "derive from desktop count"), *out_orientation 0=horz/
 * 1=vert, *out_starting_corner 0..3 (TOPLEFT/TOPRIGHT/BOTTOMRIGHT/
 * BOTTOMLEFT). See ewmh.c's doc comment. */
int ewmh_get_desktop_layout(int *out_cols, int *out_rows, int *out_orientation, int *out_starting_corner);
/* ---- event-driven property watching (ewmh.c) ----
 *
 * Lets the polling widgets (tasklist/winctl/globalmenu) react the instant
 * a relevant window-manager property changes, instead of only on their
 * slow fallback tick. ewmh_watch_init() (call once at startup, after
 * ewmh_init_atoms()) selects PropertyChangeMask on the root window and on
 * every current client-list window. ewmh_property_event_is_relevant()
 * classifies an incoming PropertyNotify: returns 1 if a widget re-poll is
 * warranted, and sets *out_client_list_changed when it was specifically
 * _NET_CLIENT_LIST (the caller should then re-run ewmh_watch_windows() to
 * start watching any newly-mapped windows). Root properties cover
 * active-window/client-list/current-desktop/desktop-count; per-window
 * properties (watched on each client window) cover title and
 * maximize/minimize state, which live on the windows themselves, not the
 * root. */
void ewmh_watch_init(void);
void ewmh_watch_windows(void);
int ewmh_property_event_is_relevant(const XPropertyEvent *ev, int *out_client_list_changed);
void ewmh_cache_invalidate(Window win, Atom atom); /* atom None = every property of win */
int ewmh_skip_taskbar(Window w); /* 1 if a taskbar should never list this window */
int ewmh_window_in_rect(Window w, int rx, int ry, int rw, int rh); /* 1 if w's center is inside the rect */
/* 1 if w belongs to the output a panel is bound to: kiwm's _KIWM_WM_OUTPUT
 * when kiwm_output_idx >= 0 and kiwm has labelled the window, else the
 * center-in-rect test above. Every same_output filter should use this --
 * see ewmh.c for the dead-space case that makes the difference. */
int ewmh_window_on_output(Window w, int kiwm_output_idx, int rx, int ry, int rw, int rh);
/* Position/size in root coordinates (pager.c's show_windows= outlines) --
 * 0 if the window isn't currently viewable or the query failed. */
int ewmh_get_window_rect(Window w, int *out_x, int *out_y, int *out_w, int *out_h);
int ewmh_window_has_input_focus(Window w); /* 1 if w (or a descendant) holds real X input focus */
/* Sets _NET_WM_ICON_GEOMETRY(x,y,w,h) in root coordinates -- tells the WM/
 * compositor where this window's taskbar button is, so minimize/unminimize
 * animations target it instead of the pointer position. */
void ewmh_set_icon_geometry(Window win, int x, int y, int w, int h);
unsigned long ewmh_get_pid(Window w); /* 0 if the window never set _NET_WM_PID */
void ewmh_activate(Window w);
void ewmh_close(Window w);
void ewmh_toggle_maximize(Window w);
void ewmh_toggle_minimize(Window w, int minimized);
int ewmh_get_sticky(Window w); /* _NET_WM_STATE_STICKY: shown on every virtual desktop */
void ewmh_toggle_sticky(Window w);
void ewmh_move_interactive(Window w, int root_x, int root_y);
cairo_surface_t *ewmh_get_icon_surface(Window w, int target_size); /* NULL if no icon */
/* Plain-EWMH global desktop switch (_NET_CURRENT_DESKTOP client message)
 * -- the pager widget's fallback when kiwm's per-output extension isn't
 * detected (see ewmh_kiwm_get_outputs()). */
void ewmh_set_current_desktop(int desktop);

/* ---- kiwm's per-output virtual-desktop extension (see kiwm/PROTOCOL.md
 * and ewmh_kiwm_get_outputs()'s own doc comment in ewmh.c for why this
 * exists -- standard EWMH has no concept of "this output is on desktop 2
 * while that one is on desktop 0"). Every read here returns a
 * count/failure the pager widget can use to detect "not running under
 * kiwm" and fall back to the plain global functions above instead. ---- */
int ewmh_kiwm_get_outputs(char out_names[][64], int max, int *out_n); /* 1 if kiwm detected, out_n set either way */
int ewmh_kiwm_get_output_desktops(int *out, int max); /* returns count read, one CARDINAL per output */
int ewmh_kiwm_get_num_output_desktops(void);          /* -1 if absent */
int ewmh_kiwm_get_window_gap(int output_idx);         /* 0 if absent */
int ewmh_is_kiwm_window_gap_event(const XPropertyEvent *ev);
int ewmh_kiwm_get_wm_output(Window w);                /* -1 if unset */
void ewmh_kiwm_set_output_desktop(int output_idx, int desktop_idx);
/* Per-output same_desktop_only filter helper (tasklist.c) -- -1 (leaving
 * *out_output_idx at -1) if kiwm isn't running or output_name matches no
 * known output, else that output's current desktop index. */
int ewmh_kiwm_current_desktop_for_output(const char *output_name, int *out_output_idx);
/* Kiwm-aware "active window, for this panel's own current view" -- see
 * ewmh.c's doc comment. Also exposes the output/desktop lookup so a caller
 * doing its own per-window kiwm filtering doesn't need a second query. */
Window ewmh_resolve_active_for_output(const char *output_name, int *out_kiwm_output_idx, int *out_current_desktop);

/* ---- X-DENSITY: per-window transient optical zoom (density.c) ----
 *
 * See TESTS/X-DENSITY.md for the full protocol spec. Client-side only --
 * xispanel's panel windows are the ones that might get zoomed by a
 * compositor, never the other way around. Opt-in entirely by the
 * compositor: with no _X_DENSITY_MANAGER_S<screen> selection owner, none
 * of this does anything (zero atoms touched beyond the one-time interns,
 * zero pixmaps allocated) -- exactly the "identical to a plain X11 app"
 * behavior the spec requires of a conforming client. */
void density_init(void);                                 /* call once at startup, after ewmh_init_atoms() */
int density_handle_xfixes_event(const XEvent *ev);        /* 1 if consumed (a manager-selection change) */
int density_handle_property(Panel *p, const XPropertyEvent *ev); /* 1 if consumed (_X_DENSITY_REQUESTED on p->win) */
/* call at the start of panel_repaint() -- no-op unless density != 1/1.
 * clip: only p->hd_* (the hover-dirty rectangle) changed. Returns 1 when
 * the compositor shows the (already announced) dense pixmap instead of the
 * window, so the 1x paint can be skipped; the window is repainted when the
 * density goes back to 1/1. */
int density_render(Panel *p, int clip);
void density_panel_destroyed(Panel *p); /* frees the aux pixmap/surface/cr, if any -- call from panel_deactivate() */

/* Same mechanism as the four functions above, packaged generically for
 * xispanel's other top-level windows (tooltip/toast/menu/launchfx) so
 * each one can opt in without copying the pixmap/atom plumbing. Panel
 * keeps its own dedicated fields/functions above rather than being
 * rerouted through this -- proven code, no reason to touch it for this.
 *
 * One DensityLayer per window, for as long as that window (its XID) is
 * alive: register right after XCreateWindow (needs PropertyChangeMask in
 * its own attrs.event_mask, same as Panel's own window), unregister right
 * before XDestroyWindow. A window that's reused at a new size across
 * repaints (tooltip.c's, notably) keeps the same DensityLayer the whole
 * time -- density_layer_render()'s logical_w/logical_h are read fresh on
 * every call, exactly like density_render(Panel*)'s own p->w/p->h. */
typedef struct DensityLayer DensityLayer;
DensityLayer *density_layer_register(Window win, Visual *visual, int depth,
                                      void (*paint)(cairo_t *cr, double scale, void *ctx), void *ctx);
void density_layer_unregister(DensityLayer *dl); /* NULL is a no-op */
int density_layer_handle_property(DensityLayer *dl, const XPropertyEvent *ev); /* 1 if consumed */
/* Partial repaint of a layer already rendered at this size -- see density.c. begin returns NULL when
 * there is nothing dense to update; otherwise draw in logical coordinates and call end with the same rect. */
cairo_t *density_layer_partial_begin(DensityLayer *dl, int logical_w, int logical_h, int x, int y, int w, int h);
void density_layer_partial_end(DensityLayer *dl, int x, int y, int w, int h);
/* `logical_w`/`logical_h` are the window's own current on-screen size (not
 * scaled); `base_font_size`, if > 0, is set as the offscreen cr's default
 * font size before `paint` runs, the same seed density_render(Panel*)
 * gives its own img_cr via panel_text_size() -- pass 0 when `paint` always
 * sets its own size before drawing any text. */
/* Call before painting the 1x window: returns 1 when the window is not seen
 * (same as density_render()), so its paint can be skipped. Owners must
 * repaint in full on Expose and after density_layer_handle_property(). */
int density_layer_render(DensityLayer *dl, int logical_w, int logical_h, double base_font_size);

/* ---- small drawing helpers built on top of the above (ewmh.c) ---- */
int icon_size_for(int thickness, int padding); /* shared by tasklist/tray's icon_padding= */
/* Wraps a logical icon draw size for icon *fetch/cache* calls specifically
 * (ewmh_get_icon_surface()/xis_icon_resolve_theme()) -- see ewmh.c's doc
 * comment. Never use this for layout/positioning math, only for the
 * target_size argument passed to a fetch. */
int icon_fetch_size_for(int logical_px);
void draw_fallback_icon(cairo_t *cr, double x, double y, double size, const char *title, double fg_r, double fg_g,
                         double fg_b, double font_size_px);
/* The KiDesktop mark (a stylized katakana ki, white, no background) for
 * widgets/xisserve.c's launcher button when no icon= is configured --
 * see its doc comment in ewmh.c. The same glyph ships as the installable
 * kidesktop-ki-white/black/green.svg icons. */
void draw_start_badge_icon(cairo_t *cr, double x, double y, double size);
void trim_to_width(cairo_t *cr, char *text, size_t bufsz, double max_width);
/* Trims `s` in place back to its last complete UTF-8 codepoint boundary
 * -- call after assembling a string by hand (repeated snprintf() calls
 * into a running offset) in case a write that ran out of room cut the
 * final multi-byte character in half. */
void trim_to_utf8_boundary(char *s);
/* snprintf(dst, dst_sz, "%s", src), but truncates at a UTF-8 codepoint
 * boundary instead of a raw byte offset if src doesn't fit -- use this
 * instead of a plain snprintf("%s", ...) whenever copying already-
 * sanitized UTF-8 text (e.g. a window title) into a *smaller* fixed-size
 * buffer, so cairo_show_text()/cairo_text_extents() never gets handed a
 * string cut mid-codepoint (which permanently poisons the cairo_t --
 * see trim_to_width()'s doc comment in ewmh.c for the real bug this
 * fixes). */
void copy_utf8_truncated(char *dst, size_t dst_sz, const char *src);
/* Finds the .desktop entry that best matches a window's WM_CLASS
 * res_class -- see ewmh.c's doc comment for the match rules and scope.
 * Used by tasklist.c both to name/launch/icon a pinned-but-not-running
 * app and to fill in a real running window's icon when _NET_WM_ICON
 * didn't supply one, and (via out_path) to re-read that same .desktop
 * file for its jumplist actions and per-app recent files, the same way
 * xisserve's own launcher does for its results (see xisserve.c's
 * find_desktop_file_path()/load_desktop_actions()). Each out_* pointer
 * is optional (pass NULL/0 to skip it). Returns 1 on a match, 0 if
 * nothing matched. */
int desktop_entry_find_by_wm_class(const char *wm_class, char *out_name, size_t name_sz, char *out_exec,
                                    size_t exec_sz, char *out_icon_name, size_t icon_sz, char *out_path,
                                    size_t path_sz);

/* This app's own recently-used.xbel entries (XDG "recent files" list,
 * the same file GTK/Qt apps already read/write), newest first, only
 * ones whose file still exists -- see ewmh.c's own doc comment. Used by
 * tasklist.c's right-click menu, appended after its jumplist section.
 * app_stem is matched the same loose way desktop_entry_find_by_wm_class()
 * matches a WM_CLASS against a .desktop basename. */
int desktop_recent_files_for_app(const char *app_stem, char out_paths[][PATH_MAX], int max);

/* Jumplist actions ([Desktop Action ...] groups) and the recent-files
 * "open with this app" Exec substitution are both in
 * shared/xis_desktop_actions.h now (xis_desktop_load_actions(),
 * xis_desktop_build_exec_with_file()) -- xisserve.c's launcher grew the
 * exact same two functions independently before this was pulled out.
 * tasklist.c includes that header directly. */

/* ---- context menu (menu.c) ----
 *
 * Generic popup: any widget can open one with its own item list, an
 * opaque ctx pointer, and a selection callback -- the menu code itself
 * doesn't know or care what the items mean. Supports real cascading
 * submenus (separate popup frames, one beside the previous, classic-menu
 * style) via an implicit tree encoded as a flat items[]/depth[] pair --
 * see panel_menu_open_tree() below and menu.c's own header comment for
 * the dismissal (click-outside / Escape / hover-away) design notes. Any
 * frame with more items than fit the output vertically pages instead of
 * overflowing off-screen: up/down arrow rows at its top/bottom edges (dim
 * when there's no previous/next page) jump a whole page at a time, not a
 * continuous scroll -- see menu.c's paint_frame()/frame_row_to_pos(). */
/* Generous on purpose: a whole-tree DBusMenu fetch (globalmenu's
 * mode=closed, or a big app's tray menu) flattens *every* item across
 * *every* level into one array, so a handful of top-level menus with
 * dynamic contents (Recent Documents, a long Bookmarks list, ...) adds up
 * fast even though any single displayed dropdown stays small -- plain
 * ints, so the extra array size costs nothing that matters. 512 wasn't
 * generous enough in practice: real menu-heavy apps (LibreOffice, GIMP,
 * Blender) sum well past it once every submenu is counted, and
 * dbusmenu_parse_node() silently stops recursing once max_items is hit --
 * no error, just a menu quietly missing its later entries. */
#define MENU_TREE_MAX_ITEMS 4096
typedef struct {
    char label[64];
    int enabled; /* 0 = greyed out, not selectable */
    int is_separator;
    /* NULL = no icon (most callers never set this -- folder/notif's plain
     * text menus, etc.). menu.c only ever *paints* this, never destroys
     * it -- MenuItem is copied by value (menu.c memcpy()s the whole array
     * at open time), so whoever fills in an icon here still owns its
     * lifetime and must keep it valid for as long as the menu might still
     * be open, then free it once done (see dbusmenu_free_item_icons() for
     * the DBusMenu-backed case, which is the only current source of these). */
    cairo_surface_t *icon;
    /* 1 = draw a check mark in the icon column (a checkbox-style entry).
     * Zero for every caller that doesn't know about it. */
    int checked;
} MenuItem;

typedef void (*MenuSelectFn)(Panel *panel, PanelWidget *widget, void *ctx, int index);
/* Called on every pointer motion while any menu frame is grabbing input,
 * with the raw root-relative pointer position -- lets an opener notice
 * "the pointer moved over one of *my* other on-panel buttons" (e.g.
 * globalmenu's open-mode top-level bar, switching which top-level menu
 * is shown without requiring a click) despite the grab routing every
 * event to the first frame's window regardless of what's physically
 * under the pointer. Optional (NULL is fine -- most callers don't need
 * this). */
typedef void (*MenuHoverRootFn)(void *ctx, int root_x, int root_y);
/* Called once, right after the whole menu (every open frame) has closed
 * for any reason (leaf selected, Escape, click/hover-away outside) --
 * g_menu is already gone by the time this fires. Optional (NULL is fine):
 * lets an opener that tracks "which of my own buttons is this menu open
 * for" (e.g. globalmenu's open-mode top-level bar highlight) clear that
 * state instead of it going stale once the menu closes on its own. */
typedef void (*MenuCloseFn)(void *ctx);
/* Called the first time a lazily-marked item (see panel_menu_open_tree_
 * lazy()'s `lazy` array) is actually expanded (hover-delay or click) --
 * `parent_index` is that item's position in the *original* flat `items`
 * array passed to open, same index space `on_select` uses. Fills
 * out_items[]/out_lazy[] (parallel arrays, both sized max_items) with its
 * *immediate* children only (out_lazy[i] = 1 if that child is itself an
 * expand-on-demand container, e.g. a subdirectory) and returns how many,
 * or <=0 if it turns out to have none after all (its arrow disappears).
 * Only called once per item per menu session -- the result is cached in
 * the menu's own item pool for the rest of that session. */
typedef int (*MenuLazyFn)(void *ctx, int parent_index, MenuItem *out_items, int *out_lazy, int max_items);

/* anchor_x/anchor_w: the triggering item's own widget-local [anchor_x,
 * anchor_x+anchor_w) span (e.g. one task's button within tasklist -- a
 * widget with no sub-items just passes its own [0, w->len)). The menu's
 * first (root) frame is positioned glued to the panel's outer edge with
 * its leading edge aligned to the anchor, like plasmashell's taskbar
 * context menus -- *not* at the raw click coordinates. */
void panel_menu_open(Panel *owner_panel, PanelWidget *owner_widget, int anchor_x, int anchor_w, const MenuItem *items,
                      int n_items, void *ctx, MenuSelectFn on_select);
/* Same as panel_menu_open(), but `items`/`depth` together encode an
 * implicit tree instead of one flat level: `depth[i]` is item i's nesting
 * depth (0 = top level), and item i's children are whichever immediately
 * following items have depth[i]+1, up to (not including) the next item
 * at depth <= depth[i] -- the same shape dbusmenu_fetch()'s optional
 * out_depth produces. Hovering an item with children opens its own
 * subtree as a *new* popup frame beside the current one (after
 * owner_panel->tooltip_delay_ms, same open-delay as tooltips); clicking
 * it opens immediately. `on_select`'s index is always the item's position
 * in the original flat `items` array, regardless of which frame it was
 * clicked in. `on_hover_root`/`on_close` are optional, see MenuHoverRootFn/
 * MenuCloseFn above. */
void panel_menu_open_tree(Panel *owner_panel, PanelWidget *owner_widget, int anchor_x, int anchor_w,
                           const MenuItem *items, const int *depth, int n_items, void *ctx, MenuSelectFn on_select,
                           MenuHoverRootFn on_hover_root, MenuCloseFn on_close);
/* Same as panel_menu_open_tree(), plus a `lazy` array (parallel to
 * `items`/`depth`, same length): `lazy[i] = 1` marks item i as having
 * children that aren't in `items` yet and should instead be fetched via
 * `on_lazy` (see MenuLazyFn above) the first time it's actually expanded
 * -- for a tree with no natural bound the way a filesystem has (unlike a
 * DBusMenu tree, which is safely fetched whole in one GetLayout(-1) call
 * -- see dbusmenu.c), eagerly walking the *entire* thing up front is
 * both slow and unbounded. `folder` (widgets/folder.c) uses this to only
 * ever read a directory's contents when its submenu is actually opened,
 * not the whole subtree on the initial click. `on_lazy` may be NULL if
 * every `lazy[i]` is 0 (equivalent to plain panel_menu_open_tree()). */
void panel_menu_open_tree_lazy(Panel *owner_panel, PanelWidget *owner_widget, int anchor_x, int anchor_w,
                                const MenuItem *items, const int *depth, const int *lazy, int n_items, void *ctx,
                                MenuSelectFn on_select, MenuLazyFn on_lazy, MenuHoverRootFn on_hover_root,
                                MenuCloseFn on_close);
void panel_menu_close(void);
/* Edit mode (xispanel.c): "Configurar paineis" enters it instead of
 * opening kiconf; origin is the panel whose menu asked. */
void panel_edit_mode_enter(Panel *origin);
/* 1 if any menu (root or submenu, from any widget) is currently open --
 * tooltip.c uses this to suppress tooltips while a menu is up, so the menu
 * stays open until the user explicitly clicks elsewhere instead of a
 * tooltip popping up and stealing attention/screen space over it. */
int panel_menu_is_open(void);
/* 1 only during the panel_menu_close() an item selection triggers. */
int panel_menu_closing_by_selection(void);
/* Returns 1 if `ev` belonged to the open menu (and was fully handled),
 * 0 otherwise -- xispanel.c's event loop dispatches to this first without
 * needing to know anything about the menu's internals. */
int panel_menu_handle_event(const XEvent *ev);

/* ---- container popups (xispanel.c) ----
 *
 * A `container` widget is a single icon on a normal panel that opens a
 * whole second panel (a PANEL line with mode=container, named by the
 * widget's name=) as a popup beside it -- no strut, mapped only while
 * open, dismissed by a click anywhere outside it or Escape. The popup is
 * a real Panel: its own WIDGET/THEME lines, the same layout/paint/hover/
 * tooltip/menu code paths, just sized by its content and positioned like
 * a menu frame. Only embeddable widget types may live in one (see
 * PanelWidgetOps.embeddable). */
/* The container panel whose name= link resolved to `w`, or NULL if the
 * widget's name= matched no mode=container PANEL line (logged once at
 * load; the icon then does nothing). */
Panel *panel_container_popup(PanelWidget *w);
void panel_container_toggle(Panel *popup);
void panel_container_close_all(void);
/* menu.c calls this from panel_menu_close(): a child widget's own menu
 * took over the pointer/keyboard grab the open popup was holding for its
 * click-outside dismissal, and releasing the menu's grab released ours
 * too -- re-take it if a popup is still open. No-op otherwise. */
void panel_container_menu_closed(void);
/* The container popup currently open, or NULL. */
Panel *panel_open_container(void);

/* containerwatch.c (XInput2 raw presses; a stub without libxi) */
int cwatch_init(Display *dpy);
void cwatch_select(Display *dpy, Window root, int on);
int cwatch_is_press(Display *dpy, XEvent *ev);

/* ---- core hooks for keyboard navigation (xispanel.c, used by keynav.c) ---- */
/* Points p's hover state at (local_x, local_y) inside w, as if the
 * pointer were there; w NULL clears it. */
void panel_hover_set(Panel *p, PanelWidget *w, int local_x, int local_y);
/* A click of `button` at a panel-relative main/cross-axis position, with
 * the same fallbacks (blank-space context menu) a real click gets. */
void panel_click_at(Panel *p, int button, int axis_pos, int cross_pos);
/* Keeps an autohide panel shown while held (no-op for other modes). */
void panel_autohide_hold(Panel *p, int hold);
/* Every in-use panel, in config order; n written to *out_n. */
int panel_list(Panel **out, int max);

/* ---- keyboard navigation (keynav.c) ----
 *
 * A focus_key= hotkey (or `xispanel --focus`) grabs the keyboard on the
 * panel under the pointer and walks its widgets' items with the arrow
 * keys; Enter clicks, Menu/Shift+F10 right-clicks, Escape leaves. See
 * PROTOCOL.md's "Keyboard navigation". */
/* One keyboard-focusable item: a widget, or one of its key_item()s. */
typedef struct {
    PanelWidget *w;
    int x, len, y, thick; /* widget-local, see PanelWidgetOps.key_item */
} KeyNavItem;
/* p's items in screen order -- what the arrow keys walk. */
int keynav_list_items(Panel *p, KeyNavItem *out, int max);
/* Name for an item (index_in_widget = its key_item index, 0 for a whole
 * widget): key_item_label, else the tooltip, else the widget kind. */
void keynav_item_name(const KeyNavItem *it, int index_in_widget, char *buf, size_t bufsz);
/* Which of items[] has keyboard focus on p, or -1. */
int keynav_focus_index(const Panel *p, const KeyNavItem *items, int n);
void keynav_configure(const char *spec); /* (re)binds the hotkey; NULL/"" = default, "none" = off */
void keynav_start(Panel *p); /* NULL = the bar on the output under the pointer */
void keynav_stop(void);
int keynav_active(void);
int keynav_handle_event(const XEvent *ev); /* 1 if consumed */
/* A menu closed while navigating: by_selection = an item was chosen
 * (navigation ends, the action may have opened a window that needs the
 * keyboard), else (Escape) focus returns to the panel. */
void keynav_menu_closed(int by_selection);
void keynav_panel_gone(Panel *p); /* p is about to be freed */
/* Called from an on_button() whose click only changed the widget's own
 * view (tasklist's scroll arrows): a keyboard click there keeps
 * navigating instead of ending it. No-op outside keyboard navigation. */
void keynav_keep(void);
/* 1 (and the item's widget-local rect, as PanelWidgetOps.key_item) if
 * keyboard focus is on one of w's items -- for the focus ring. */
int keynav_focus_item(const PanelWidget *w, int *x, int *len, int *y, int *thick);

/* The part of the output `p` sits on that no bar covers: the output
 * rect minus every mode=dock panel's edge strip on that same output
 * (not just p's own -- a second dock on the opposite edge counts too)
 * and, while one is open, minus the container popup hanging off any of
 * those bars (the strip on its owner's edge grows to the popup's far
 * edge). For a container popup `p` itself this is its owner bar's
 * output. What the toast stack confines itself to -- see notif.c. */
void panel_free_area(const Panel *p, int *out_x, int *out_y, int *out_w, int *out_h);
/* Call periodically from the main loop (like tooltip_tick()/
 * tooltip_next_wake_ms()) -- drives the hover-open-submenu and
 * hover-away-closes-everything delays, which are time-based and not
 * necessarily tied to an incoming X event. */
void panel_menu_tick(uint64_t now);
uint64_t panel_menu_next_wake_ms(void);

/* ---- global hotkeys (hotkey.c) ----
 *
 * Lets a widget bind one of its own config_kv options (e.g. folder's
 * `hotkey=<spec>`) to a fixed, code-defined action -- there's no generic
 * "run this shell command" binding, only "which built-in action this
 * particular hotkey triggers" is configurable. `spec` is parsed as
 * `<Mod>+<Mod>+...+<Key>` (any order, case-insensitive modifier names --
 * Ctrl/Control, Alt, Shift, Meta/Super/Win -- last token is a plain X
 * keysym name, e.g. "d", "F5", "space", passed straight to
 * XStringToKeysym()). Call from a widget's ops->init(); the underlying
 * XGrabKey() happens immediately (g_dpy/g_root are already set up by the
 * time any widget's init() runs).
 *
 * `spec` may also be a *bare* modifier name with no '+' and no trailing
 * key (e.g. "Meta") -- fires when that modifier is pressed and released
 * with no other key pressed in between (tap-to-open, like plasmashell's
 * "press Meta to open the launcher"), transparently routed to modtap.c
 * instead of a plain XGrabKey -- see modtap.c's own file comment for why
 * a bare-modifier grab can't just use XGrabKey directly. Falls back to
 * "unavailable, logged, spec ignored" if xispanel was built without the
 * X Record extension (see modtap_stub.c). */
typedef void (*HotkeyFn)(PanelWidget *w);
/* Returns 1 on success, 0 if the spec couldn't be parsed or the grab
 * table is full (logs why either way) -- callers can ignore the return
 * value if a bad hotkey= shouldn't be fatal to the rest of the widget. */
int hotkey_register(PanelWidget *w, const char *spec, HotkeyFn fn);
/* Ungrabs and forgets every hotkey registered for `w` -- call from a
 * widget's ops->destroy() so panel reloads (RELOAD IPC command, RandR
 * hotplug) don't leak grabs or leave stale PanelWidget pointers around. */
void hotkey_unregister_widget(PanelWidget *w);
/* Returns 1 if `ev` was a KeyPress matching a registered hotkey (and its
 * HotkeyFn was invoked), 0 otherwise -- xispanel.c's event loop dispatches
 * to this the same way it does panel_menu_handle_event()/tooltip_handle_
 * event(). */
int hotkey_handle_event(const XEvent *ev);

/* ---- modifier-tap-alone global hotkeys (modtap.c) ----
 *
 * Only called by hotkey.c (widgets never touch this directly -- see
 * hotkey_register()'s doc comment above for the widget-facing bare-
 * modifier hotkey= syntax). Detects "this modifier was pressed and
 * released with no other key press or mouse click in between" --
 * something plain XGrabKey has no way to express (it can only match a
 * fixed keycode+modifier-state combination on press; there's no "and
 * nothing else happened before the matching release" condition).
 * Implemented via the X Record extension: a passive, non-exclusive,
 * whole-display keyboard+button event monitor (a second, dedicated
 * Display connection, since enabling a RECORD context takes over that
 * connection's protocol stream) -- unlike XGrabKey this doesn't claim
 * the modifier's keycode exclusively, so it coexists cleanly with an
 * existing combo using the same modifier (e.g. folder's
 * hotkey=Meta+D): pressing D while the tap-candidate Meta press is
 * pending marks it interrupted, so only the Meta+D grab fires, not the
 * bare-Meta tap; a mouse click while the modifier is held interrupts it
 * the same way. Optional at build time (needs libXtst's
 * Record extension headers) -- modtap_stub.c is the always-unavailable
 * fallback. */
int modtap_init(void); /* call once at startup, right after XOpenDisplay(); returns 1 if available */
int modtap_available(void);
int modtap_register(unsigned int modmask, PanelWidget *w, HotkeyFn fn); /* modmask: Control/Mod1/Shift/Mod4Mask */
void modtap_unregister_widget(PanelWidget *w);
int modtap_fd(void); /* -1 if unavailable -- fold into the main loop's select() readset */
void modtap_process(void); /* call when modtap_fd() is readable */

/* ---- screen reader support (a11y.c; a11y_stub.c without atk-bridge) ----
 *
 * Exposes the panels to AT-SPI as an ATK tree (application -> one window
 * per panel -> one push button per keyboard-navigation item) and turns
 * keynav focus into focus events, which is what Orca speaks. Only
 * started when the session asks for accessibility (see a11y_init()). */
void a11y_init(void);
int a11y_fds(fd_set *rfds, int maxfd, long *timeout_ms); /* fold into select() */
void a11y_dispatch(const fd_set *rfds); /* after select() */
void a11y_focus_changed(Panel *p, int item_index); /* keynav moved focus */
void a11y_focus_cleared(void);                     /* keynav ended */
void a11y_reset(void); /* panels are about to be reloaded */

/* ---- hover tooltip (tooltip.c) ----
 *
 * Purely informational, no pointer/keyboard grab: positioned just outside
 * the panel's own rectangle (below a top panel, above a bottom one, etc.,
 * same convention plasmashell's tooltips use) so it never overlaps a
 * panel widget and doesn't need to handle clicks itself -- the pointer
 * leaving the panel window is all it needs to know to hide. See tooltip.c
 * for the delay/positioning details. */
void tooltip_notice_motion(Panel *p, int axis_pos, int cross_pos); /* call on MotionNotify over a panel window */
void tooltip_notice_leave(Panel *p); /* call on LeaveNotify from a panel window */
void tooltip_tick(uint64_t now); /* advance the show-delay timer / refresh shown content */
uint64_t tooltip_next_wake_ms(void); /* 0 = no pending timer, else fold into the main loop's timeout */
void tooltip_close(void); /* hide immediately -- call before invalidating any Panel/PanelWidget */
/* Shows the tooltip for whatever sits at (axis_pos, cross_pos) right now,
 * with no hover delay and no pointer check -- keyboard focus. Closes any
 * open tooltip when that spot has none. */
void tooltip_show_at(Panel *p, int axis_pos, int cross_pos);
int tooltip_handle_event(const XEvent *ev); /* 1 if `ev` belonged to the tooltip popup */

/* ---- window peek (peek.c) ----
 *
 * Publishes _KICOMP_PEEK on the root while the pointer is on a window's
 * thumbnail, so the compositor can fade everything else out.
 * peek_set(None) is the pointer between thumbnails, still in the popup
 * (a short grace holds the peek); peek_end() is the hover over for
 * real. peek_tick()/peek_next_wake_ms() drive the first-peek delay,
 * the grace and the once-a-second renewal; tooltip_tick()/
 * tooltip_next_wake_ms() call them, so the main loop needs nothing of
 * its own. */
void peek_set(Window win);
void peek_end(void);
void peek_tick(uint64_t now);
uint64_t peek_next_wake_ms(void); /* 0 = nothing pending */

/* ---- MPRIS2 media control client (mpris.c) ----
 *
 * Best-effort and entirely optional: libdbus-1 is dlopen()'d at runtime,
 * never linked, so every function here is always safe to call and simply
 * acts as if no player is ever found when the library (or a session bus)
 * isn't available. See mpris.c for why this polls instead of integrating
 * DBus watches into the select() loop. */
void mpris_poll(uint64_t now); /* call periodically from the main loop, e.g. alongside tooltip_tick() */
/* 1 if a player with this PID is currently known, filling *out_busname
 * and *out_playing. */
int mpris_find_for_pid(unsigned long pid, char *out_busname, size_t bufsz, int *out_playing);
void mpris_play_pause(const char *busname);
void mpris_next(const char *busname);
void mpris_previous(const char *busname);

/* ---- system tray: StatusNotifierItem/Watcher client+host (sni.c) ----
 *
 * Same optional-dlopen'd-libdbus-1 philosophy as mpris.c above -- every
 * function here is always safe to call and just reports zero items if
 * libdbus-1 (or a session bus) isn't available. Unlike mpris.c, xispanel
 * also acts as the StatusNotifierWatcher/Host service other processes'
 * tray icons register with (falling back to just reading another
 * process's watcher if one already exists) -- see sni.c for how that's
 * done without pulling DBus watch/timeout objects into the select() loop. */
/* call periodically from the main loop; returns 1 if the tray's drawn
 * appearance changed (so a panel with a tray widget needs repainting),
 * 0 otherwise -- lets the loop avoid a repaint when nothing changed. */
int sni_poll(uint64_t now);
/* Session bus fd for the main loop's select() set (-1 until the lazy
 * connection exists), and the "it's readable, drop the poll throttle"
 * companion. Together they make a tray registration land within a
 * select() wake instead of within a widget-tick interval. */
int sni_fd(void);
void sni_wake(void);
uint64_t sni_next_wake_ms(void); /* retry wake while the bus fd is -1, else 0 */
/* Pixel size tray icons are actually drawn at -- IconPixmap/icon-theme
 * lookups are shrunk to this size right after resolving (see
 * xis_icon_shrink()) instead of keeping whatever resolution the
 * source happened to offer (some apps publish IconPixmap up to 512x512).
 * Call whenever it might have changed (tray.c's on_tick re-syncs it every
 * ~1s, same pattern notif.c uses for toast.c's theme sync) -- takes
 * effect the next time an icon is (re)fetched, doesn't retroactively
 * shrink icons already cached. */
void sni_set_icon_target_size(int px);
int sni_count(void);
/* Per-item shown/hidden state and display order, from
 * xispanel-tray.conf (shared/xis_tray_conf.h, edited in kiconf's
 * Paineis tab): tray.c lays out the visible items in configured
 * order via sni_visible_item(). Icons the config doesn't name show
 * after the configured ones, in registration order. */
int sni_item_visible(int idx);
void sni_set_item_visible(int idx, int visible);
int sni_visible_count(void);
int sni_visible_item(int pos); /* display position -> item index, -1 if none */
int sni_hidden_count(void);
int sni_display_item(int pos, int include_hidden); /* as above, optionally counting hidden */
const char *sni_title(int idx); /* "" if idx out of range */
cairo_surface_t *sni_icon(int idx); /* NULL if unknown/idx out of range */
void sni_activate(int idx, int x, int y); /* left click */
void sni_secondary_activate(int idx, int x, int y); /* middle click */
void sni_scroll(int idx, int delta, int horizontal); /* wheel */
void sni_context_menu(int idx, int x, int y); /* right click */
/* If the item has a Menu (DBusMenu) property, fetches+flattens its layout
 * and opens it via panel_menu_open(), returning 1 -- the item's own
 * process didn't necessarily implement ContextMenu() at all (many don't,
 * once they set Menu -- see sni.c's DBusMenu client section), so the
 * caller shouldn't fall back to sni_context_menu()/sni_activate() when
 * this returns 1, only when it returns 0 (no Menu property set). */
int sni_menu_open(int idx, Panel *panel, PanelWidget *widget, int anchor_x, int anchor_w);

/* ---- generic com.canonical.dbusmenu client (dbusmenu.c) ----
 *
 * Shared by sni.c (a tray item's Menu property) and, later, the
 * globalmenu widget (_KDE_NET_WM_APPMENU_SERVICE_NAME/_OBJECT_PATH) --
 * this file only knows "a busname+objectpath pointing at a dbusmenu
 * object", not where that pair came from. Same optional-dlopen'd-
 * libdbus-1 philosophy as mpris.c/sni.c, with its own independent
 * session-bus connection (not shared with sni.c's). */
/* Same cap as MENU_TREE_MAX_ITEMS (menu.c's whole-tree fetch buffer) --
 * sni.c's own tray-Menu fetch can hit a large real menu just as easily
 * as globalmenu's whole-tree mode=closed fetch does. */
#define DBUSMENU_MAX_ITEMS MENU_TREE_MAX_ITEMS
/* Fetches GetLayout(parent_id, depth, []) and flattens the returned
 * subtree into out_items[]/out_ids[]/out_depth[] (parallel arrays, all
 * sized max_items) -- out_depth[i] is item i's nesting depth *relative to
 * parent_id* (0 = parent_id's immediate children), the same shape
 * panel_menu_open_tree() (menu.c) consumes to build real cascading
 * submenu popups; out_items[i].label is always the raw, un-indented
 * label (callers that want a single flat display with visual indentation
 * -- e.g. sni.c's tray Menu popup -- add that themselves from out_depth).
 * parent_id=0 means the menu's root; depth=-1 means unlimited (the whole
 * subtree in one call), depth=1 means only parent_id's immediate children
 * (their own children, if any, won't be included -- useful for just
 * listing a menu bar's top-level item labels without pulling in every
 * submenu up front). Returns the number of items flattened (>= 0,
 * possibly 0 for an empty menu), or -1 if libdbus-1/the session bus/the
 * call itself failed. */
int dbusmenu_fetch(const char *busname, const char *path, int32_t parent_id, int32_t depth, MenuItem *out_items,
                    int *out_ids, int *out_depth, int max_items);
/* Fire-and-forget Event(id, "clicked", ...) for one of the ids returned by
 * a prior dbusmenu_fetch() at the same busname/path. */
void dbusmenu_send_event(const char *busname, const char *path, int32_t id);
/* Destroys every non-NULL MenuItem::icon in items[0..n), then NULLs them
 * (safe to call again on the same array). dbusmenu_fetch() resolves a
 * fresh icon per item (see its doc comment) but never frees whatever was
 * already sitting in out_items[] from a previous fetch into the same
 * buffer -- callers that reuse a fixed MenuItem array across calls (every
 * current caller: sni.c's tray-Menu popup, globalmenu.c's top-level/
 * subtree buffers) must call this on the old contents before the next
 * dbusmenu_fetch() overwrites them, and again at teardown for whatever
 * the last fetch left behind. */
void dbusmenu_free_item_icons(MenuItem *items, int n);

/* ---- desktop notifications: org.freedesktop.Notifications server (notifd.c) ----
 *
 * Same optional dlopen'd-libdbus-1 philosophy as mpris.c/sni.c. Unlike
 * SNI (which has a real Watcher/Host model letting xispanel attach as a
 * "second host" alongside an existing tray), only one process can ever
 * own org.freedesktop.Notifications at a time -- if something else
 * already does (checked once at startup via NameHasOwner, same check
 * sni.c does for its watcher names), xispanel just stays permanently
 * dormant rather than fighting for it; sni.c's compromise (own more than
 * one, or add together the union of watchers) has no equivalent here.
 *
 * Storage is owned here, not by the widget: a capped in-memory ring
 * buffer (NOTIFD_MAX, oldest evicted) of whatever arrived this session --
 * lost on restart, no on-disk log. A widget only ever reads through the
 * accessors below; it never stores anything of its own. */
#define NOTIFD_SUMMARY_MAX 128
#define NOTIFD_BODY_MAX 256
#define NOTIFD_APP_NAME_MAX 64
/* Notify()'s actions[] (key, label) pairs, past the first
 * NOTIFD_ACTIONS_MAX dropped. Key "default" is the click on the toast
 * body itself, never drawn as a button. */
#define NOTIFD_ACTIONS_MAX 4
typedef struct {
    char key[48];
    char label[48];
} NotifAction;
typedef struct {
    unsigned int id;
    char app_name[NOTIFD_APP_NAME_MAX];
    char summary[NOTIFD_SUMMARY_MAX];
    char body[NOTIFD_BODY_MAX];
    cairo_surface_t *icon; /* NULL if none/unresolved -- never freed by the caller, owned by notifd.c */
    NotifAction actions[NOTIFD_ACTIONS_MAX];
    int n_actions;
    int closed; /* NotificationClosed already emitted for it -- see notifd_closed() */
    int resident; /* "resident" hint: invoking an action doesn't close it */
    int transient; /* "transient" hint: its actions don't outlive the toast */
    int read; /* 0 = unread, counts toward notifd_unread_count() */
    uint64_t received_ms; /* wall-clock (CLOCK_REALTIME) ms since epoch -- NOT now_ms()'s
                            * CLOCK_MONOTONIC, which is meaningless once turned back into a
                            * calendar date/time (see xisserve's --notifications page). */
} NotifEntry;
void notifd_poll(uint64_t now); /* call periodically from the main loop, e.g. alongside sni_poll() */
int notifd_fd(void);   /* bus fd for select(), -1 until owning the name */
void notifd_wake(void);
uint64_t notifd_next_wake_ms(void); /* retry wake while the bus fd is -1, else 0 */ /* lifts the poll throttle; call when notifd_fd() is readable */
int notifd_count(void); /* currently held, oldest first */
const NotifEntry *notifd_get(int idx); /* NULL if idx out of range */
int notifd_unread_count(void);
void notifd_mark_read(unsigned int id); /* no-op if id isn't currently held */
/* Removes one entry (no-op if id isn't currently held) or every entry --
 * xisserve's --notifications page's per-row "remover" and "Limpar tudo",
 * reached over the control socket (see xispanel.c's DELETE_NOTIFICATION/
 * CLEAR_NOTIFICATIONS). */
void notifd_remove(unsigned int id);
void notifd_clear(void);
/* Optional: called once, right when a new Notify() call is parsed and
 * appended -- lets a toast-popup mechanism react to genuinely new
 * arrivals without polling notifd_count() for changes itself.
 * expire_timeout_ms is the sender's requested display time, already
 * resolved from the protocol's raw -1/0/N semantics (< 0 = server
 * picks a default, 0 = never auto-expire) into a concrete value. */
typedef void (*NotifArrivedFn)(const NotifEntry *e, int expire_timeout_ms);
void notifd_set_arrived_callback(NotifArrivedFn fn);
/* Overrides the ms substituted for a Notify() call that didn't request its
 * own expire_timeout (protocol's "< 0 = server picks a default" case) --
 * widgets/notif.c's timeout= config key. No-op for ms <= 0. Never affects
 * a sender's own explicit expire_timeout request. */
void notifd_set_default_expire_ms(int ms);
/* NotificationClosed reasons, per the spec. */
enum { NOTIF_CLOSED_EXPIRED = 1, NOTIF_CLOSED_DISMISSED = 2, NOTIF_CLOSED_BY_CALL = 3, NOTIF_CLOSED_UNDEFINED = 4 };
/* The toast for `id` went away on its own (expired, clicked, pushed out):
 * emits NotificationClosed once. The entry stays in the history. An
 * EXPIRED one with actions (and not transient) stays *open* instead --
 * no signal yet, so its actions still work from the history. */
void notifd_closed(unsigned int id, int reason);
/* Emits ActionInvoked for `id`, unconditionally -- the low-level half of
 * notifd_invoke_action(). */
void notifd_action_invoked(unsigned int id, const char *key);
/* An action button (toast or xisserve's history page) or a body click
 * ("default") was used: ActionInvoked, then -- unless resident -- the
 * entry closes (NotificationClosed, popup taken down). 0 if `id` isn't
 * open or has no action `key`. */
int notifd_invoke_action(unsigned int id, const char *key);
/* On exit: NotificationClosed for every entry still open, so no sender
 * keeps waiting on one that can no longer be acted on. */
void notifd_shutdown(void);
/* The other direction: notifd asks the popup for `id` to go away without
 * reporting back (CloseNotification(), a removed/evicted entry) --
 * notifd emits the signal itself. toast.c's toast_init() sets it. */
typedef void (*NotifCloseFn)(unsigned int id);
void notifd_set_close_callback(NotifCloseFn fn);
/* A notification from xispanel itself (a finished job, say): goes into the
 * history and shows a toast exactly like a Notify() call would. */
void notifd_post(const char *app_name, const char *app_icon, const char *summary, const char *body);

/* ---- job progress: org.kde.JobViewServerV2 server (jobviewd.c) ----
 *
 * Long operations an app hands to the desktop (kifiles/KIO copies) instead
 * of showing its own progress dialog. Same single-owner rule as notifd.c:
 * dormant if something else already owns org.kde.JobViewServer. Jobs are
 * live state, separate from the notification history; one disappears when
 * its app calls terminate(), leaves the bus, or ignores a cancel, leaving a
 * notifd_post() behind unless the user cancelled it. */
#define JOBVIEWD_MAX 16
typedef struct {
    unsigned int id;
    char desktop_entry[96];
    char app_name[NOTIFD_APP_NAME_MAX];
    char app_icon[128];
    char title[NOTIFD_SUMMARY_MAX];  /* "Copying", ... */
    char info[NOTIFD_SUMMARY_MAX];   /* what it is doing right now */
    char label1[64], value1[256];    /* usually source ... */
    char label2[64], value2[256];    /* ... and destination */
    int percent;                     /* -1 until the app sends one */
    uint64_t speed;                  /* bytes per second, 0 = unknown */
    uint64_t processed_bytes, total_bytes, processed_files, total_files;
    int killable, suspendable, suspended;
    uint64_t created_ms;             /* now_ms() when the app asked for it */
    unsigned int serial;             /* bumped on every change, for cheap "did it change" checks */
} JobEntry;
void jobviewd_poll(uint64_t now); /* call periodically from the main loop, like notifd_poll() */
int jobviewd_fd(void);   /* bus fd for select(), -1 until owning the name */
void jobviewd_wake(void);
uint64_t jobviewd_next_wake_ms(void); /* retry wake while the bus fd is -1, else 0 */ /* lifts the poll throttle; call when jobviewd_fd() is readable */
int jobviewd_count(void);
const JobEntry *jobviewd_get(int idx); /* NULL if idx out of range; order is not meaningful */
/* "cancel", "suspend" or "resume": asks the app via the job's signal. 0 if
 * there's no such job or it doesn't support that. */
int jobviewd_action(unsigned int id, const char *action);

/* ---- notification toast popups (toast.c) ----
 *
 * Own floating override-redirect windows, one per visible toast, stacked
 * in a fixed corner of the (default-screen) desktop -- deliberately not
 * built on tooltip.c (informational, no click) or menu.c (takes a pointer
 * grab, single popup at a time): a toast needs neither hover-intent timing
 * nor an input grab, and several can be visible at once. Two independent
 * ways a toast gets shown:
 *
 *  - A DBus org.freedesktop.Notifications.Notify() call, via
 *    notifd_set_arrived_callback() -- toast.c never polls notifd_count()
 *    itself, only ever reacts to genuinely new arrivals. Clicking such a
 *    toast dismisses it early and marks the underlying notification read
 *    (notifd_mark_read()); otherwise it auto-dismisses after its own
 *    expire_timeout_ms (0 = never auto-expire, per the Notify() spec).
 *  - toast_show_osd() below, called directly in-process (no DBus, no
 *    notifd involved at all) for one-off feedback a widget wants to show
 *    about its own state changing -- volume/brightness/night-light/low-
 *    battery, say. A toast shown this way isn't tied to any notifd.c
 *    entry (notif_id stays 0) and always auto-expires. */
void toast_init(void); /* call once at startup, after ewmh_init_atoms() (needs g_atom_wm_window_type*) */
void toast_tick(uint64_t now); /* dismiss expired toasts -- call alongside tooltip_tick()/panel_menu_tick() */
uint64_t toast_next_wake_ms(void); /* 0 = no toast pending expiry, else fold into the main loop's timeout */
int toast_handle_event(const XEvent *ev); /* 1 if `ev` belonged to a toast popup (click-to-dismiss, Expose) */
/* Reserved for a later pass that gives CRITICAL (at least) a visibly
 * different toast color, and possibly a sound -- toast_show_osd() stores
 * whichever value it's given today, but every level renders identically
 * for now. Mirrors the three-way urgency hint DBus notifications already
 * have (freedesktop's Notify() "urgency" byte hint, 0/1/2), so a future
 * pass can treat both paths the same way instead of inventing a second
 * scheme for OSDs specifically. */
typedef enum {
    TOAST_URGENCY_LOW,
    TOAST_URGENCY_NORMAL,
    TOAST_URGENCY_CRITICAL,
} ToastUrgency;
/* Shows a toast directly -- see this section's own doc comment above for
 * how this differs from a DBus-arrived one. `icon` is borrowed exactly
 * like a DBus notification's own icon (not freed here) -- resolve it
 * with panel_theme_icon() (a widget already has its own Panel*) or
 * xispanel_first_panel_icon() (code that doesn't), or pass NULL for
 * none. `level` is -1 for no bar, or 0-100 to draw one under the text (a
 * volume/brightness-style OSD) -- see toast.c's paint_toast(). `urgency`
 * is stored only, see ToastUrgency above. `timeout_ms` <= 0 uses
 * toast.c's own OSD default (shorter than a DBus notification's, since
 * this is meant to confirm something the user just did); an OSD toast
 * always auto-expires, unlike a DBus one's "0 = never" option.
 *
 * `tag` (may be NULL/"") opts into coalescing: if a toast with this
 * exact tag is already showing, its content is updated *in place*
 * (same window, same stack position, no restacking) and its countdown
 * restarts, instead of stacking a second toast -- audio_events.c passes
 * "volume" for this, so a volume scrolled up and down repeatedly
 * updates one popup rather than piling several up. "" never matches
 * anything (including another "" toast), so every untagged call keeps
 * the plain "always a new toast" behavior -- existing callers that
 * don't care about coalescing can just pass NULL. */
void toast_show_osd(cairo_surface_t *icon, const char *summary, const char *body, int level, ToastUrgency urgency,
                     int timeout_ms, const char *tag);

/* A toast with one button: clicking it calls action_fn(action_ctx) and
 * dismisses the toast; the body and the X just dismiss. Not a D-Bus
 * notification (no notifd entry, no history), for a widget that offers a
 * follow-up to something it just showed. timeout_ms <= 0 uses the OSD
 * default. icon is borrowed, as in toast_show_osd(). `tag` (may be NULL)
 * works as in toast_show_osd(): a toast already up with it is rewritten in
 * place (text, button, countdown) instead of stacking a second one. */
void toast_show_action(cairo_surface_t *icon, const char *summary, const char *body, int timeout_ms,
                        const char *action_label, void (*action_fn)(void *ctx), void *action_ctx, const char *tag);
/* 1 if a toast with this tag (toast_show_osd()/toast_show_action()) is up. */
int toast_has_tag(const char *tag);

/* launchfx.c: optional zoom+fade "launch feedback" popup over a clicked
 * launcher icon -- compositor-only, see that file's comment for why
 * there's no no-compositor fallback (no-ops silently if none is
 * registered). (cx, cy) is the icon's on-screen center in root
 * coordinates (not just the click point -- see the tasklist.c call site
 * for how it derives that). icon_px is the icon's normal on-panel size.
 * Zoom and duration are global (launchfx.conf). No-op if icon is NULL.
 * Only one animation plays at a time. */
void launchfx_trigger(cairo_surface_t *icon, int cx, int cy, int icon_px);
void launchfx_tick(uint64_t now); /* advance/retire the active animation, if any */
uint64_t launchfx_next_wake_ms(void); /* 0 = nothing active, else fold into the main loop's timeout */

/* xdnd.c: panels as XDND targets -- a drag held still over a task button
 * raises that window, and files are taken only where a widget accepts
 * them (see PanelWidgetOps::dnd_hover_window/dnd_accepts_files).
 * xdnd_set_aware() on every panel and sensor window; xdnd_handle_event()
 * takes the XDND ClientMessages and the dropped data's SelectionNotify. */
void xdnd_init(void);
void xdnd_set_aware(Window win);
int xdnd_handle_event(const XEvent *ev);
void xdnd_panel_gone(Panel *p);
void xdnd_tick(uint64_t now);
uint64_t xdnd_next_wake_ms(void); /* 0 = no pending timer */
/* xispanel.c's own panel plumbing, exported for xdnd.c. */
Panel *panel_find_by_window(Window win, int *is_sensor);
void panel_dnd_enter(Panel *p);
void panel_dnd_hover(Panel *p, int axis_pos, int cross_pos);
void panel_dnd_leave(Panel *p);
int launchfx_handle_event(const XEvent *ev); /* 1 if `ev` (an Expose) belonged to the launchfx popup */
/* Which anchor toasts stack from -- one global setting (not per-panel:
 * there's only ever one toast stack, regardless of how many `notif`
 * widgets/panels exist), set by widgets/notif.c's corner= config key
 * from whichever panel/instance last touched it. Default is
 * TOAST_CORNER_BOTTOM_RIGHT. The three CENTER variants stack downward
 * from the anchor point, same direction as TOP -- see toast.c's
 * toast_screen_pos() doc comment. */
typedef enum {
    TOAST_CORNER_BOTTOM_RIGHT,
    TOAST_CORNER_BOTTOM_LEFT,
    TOAST_CORNER_BOTTOM_CENTER,
    TOAST_CORNER_TOP_RIGHT,
    TOAST_CORNER_TOP_LEFT,
    TOAST_CORNER_TOP_CENTER,
    TOAST_CORNER_CENTER_LEFT,
    TOAST_CORNER_CENTER_RIGHT,
} ToastCorner;
void toast_set_corner(ToastCorner corner);
/* Confines the toast stack to this rect (screen coordinates) instead of
 * the whole default screen -- widgets/notif.c calls this from its own
 * init() with its panel's *output* geometry (out_x/out_y/out_w/out_h),
 * shrunk by that panel's own dock strip if it reserves one, so toasts
 * only ever appear on the monitor that actually hosts the notif widget
 * and never sit under its own panel. One global rect, same "last
 * `notif` widget to init() wins" rule as toast_set_corner(). */
void toast_set_output_rect(int x, int y, int w, int h);
/* kiwm's window_gap on the notif widget's output (panel_read_wm_gap()):
 * toasts keep at least this far from the free area's edges and from each
 * other, whether or not that panel follows the gap itself. */
void toast_set_wm_gap(int gap);

/* How far p floats off its screen edge (follow_wm_gap=), 0 when it
 * doesn't; kiwm's window_gap on p's output, whatever follow_wm_gap= says. */
int panel_edge_margin(const Panel *p);
int panel_read_wm_gap(const Panel *p);

/* Re-checks where the xisserve window is (toasts keep out of its way);
 * no-op, and no X traffic, while no toast is showing. Called from the
 * notif widget's event-driven tick. */
void toast_avoid_refresh(void);
/* Mirrors a panel's own theme (bg/fg, including alpha) onto the toast
 * popups -- widgets/notif.c calls this from its own init() with its
 * panel's bg_r/g/b/a and fg_r/g/b/a (see struct Panel in this header).
 * Repaints every currently-shown toast immediately so a config RELOAD
 * that changes the panel's theme is reflected without waiting for the
 * next arrival/expiry. */
void toast_set_colors(double bg_r, double bg_g, double bg_b, double bg_a, double fg_r, double fg_g, double fg_b,
                       double fg_a);
/* Mirrors a panel's bitmap theme (bg_image_surface + 9-slice insets) onto
 * the toast popups, same "widgets/notif.c re-syncs from on_tick" pattern
 * as toast_set_colors() above. `surface` NULL means the panel has no
 * bitmap theme -- toasts fall back to the flat color from
 * toast_set_colors(). */
void toast_set_bg_image(cairo_surface_t *surface, int slice_l, int slice_t, int slice_r, int slice_b);
/* Same borrowing rules, for a theme's menu.png popup frame -- preferred
 * over the panel background image when the theme ships one. */
void toast_set_skin(const PanelSkin *skin);
/* Same borrowing rules, for the panel's theme text look (font_weight=,
 * title_shadow=, title_outline=) on the toast's summary/body. */
void toast_set_text_panel(const Panel *p);
/* Mirrors a panel's tooltip_toast_padding_extra onto the toast popups --
 * same on_tick re-sync pattern as toast_set_colors() above. */
void toast_set_padding_extra(int extra);
void toast_set_border_radius(int r);

/* ---- volume control: shells out to `pactl`, no libpulse linked (pulse.c) ----
 *
 * Unconditionally compiled (no headers/library needed to build this file
 * at all) -- pulse_available() is a runtime-only check for whether the
 * `pactl` binary exists in $PATH. Nothing here ever waits on pactl:
 * queries read asyncmd.c's last completed snapshot (0/failure until
 * the first background run lands, e.g. while the sound server is
 * still coming up at login) and setters are detached. */
int pulse_available(void);
/* 1 when a snapshot exists, filling *out_pct (0-100ish, PulseAudio allows
 * >100 with boosted volume) and *out_muted. `sink`/`source` are pactl
 * device names/indices, or "@DEFAULT_SINK@"/"@DEFAULT_SOURCE@". */
int pulse_get_sink_state(const char *sink, int *out_pct, int *out_muted);
int pulse_get_source_state(const char *source, int *out_pct, int *out_muted);
void pulse_set_sink_volume_relative(const char *sink, int delta_pct); /* delta_pct may be negative */
void pulse_toggle_sink_mute(const char *sink);
/* 1 on success, filling `out` with the default sink/source's technical
 * name (`pactl get-default-sink`/`get-default-source`'s own reply) --
 * audio_events.c's way of noticing the default device changed. */
int pulse_get_default_sink_name(char *out, size_t outsz);
int pulse_get_default_source_name(char *out, size_t outsz);
/* Event-driven refresh: pulse_refresh_*() marks the snapshot stale and
 * spawns the background re-query; the *_gen() queries return its
 * generation so the caller can tell when the fresh answer landed
 * (audio_events.c's toast checks). */
void pulse_refresh_sink_state(void);
uint64_t pulse_sink_state_gen(int *out_pct, int *out_muted, int *out_ok);
void pulse_refresh_default_names(void);
uint64_t pulse_default_names_gen(char *sink_out, size_t sink_sz, char *source_out, size_t source_sz, int *out_ok);

/* ---- audio device/volume change notifications (audio_events.c) ----
 *
 * Runs `pactl subscribe` as a long-lived child process (started lazily,
 * respawned with a backoff if it ever dies -- pactl_available() being
 * false, or the sound server not running yet at xispanel's own startup,
 * are both normal, not fatal) and reacts to its event stream instead of
 * polling: a toast_show_osd() when the default sink's volume/mute
 * changes, or when the default sink/source itself switches to a
 * different device. Deliberately narrower than every event `subscribe`
 * emits -- device hotplug (new/remove) isn't handled yet, only `change`
 * on sink/server.
 *
 * xispanel.c's main loop calls audio_events_fd() every iteration (like
 * sni_fd(), re-read rather than cached: it starts at -1 until the first
 * successful spawn, and goes back to -1 whenever the child dies) and, if
 * that fd comes back readable, audio_events_poll() -- which is also safe
 * to call at any other time (e.g. every loop iteration) since it's a
 * non-blocking drain, not a blocking read. */
int audio_events_fd(void);
void audio_events_poll(void);

/* ---- xisguard state/report stream (xisguard_events.c) ----
 *
 * One SUBSCRIBE connection to xisguard's control socket (see xisguard/
 * README.md -- the contract any other desktop's tray can use too). Same
 * main-loop plumbing as audio_events_fd()/audio_events_poll(). Toasts when
 * the protection is switched off/on, and when a program keeps using the same
 * thing (a burst of REPORTs, once per program+action per few minutes); the `xisguard` widget reads the state.
 * `generation` changes whenever anything in it does. */
#define XISGUARD_HISTORY_MAX 8
typedef struct {
    char ev[16];     /* "REPORT" or "REQUEST" */
    char action[16]; /* "SCREEN", "RECORD", ... */
    char exe[96];
    time_t ts;
} XisguardHistoryEntry;
typedef struct {
    int connected; /* the guard is running and we are subscribed */
    int enabled;   /* Xnotify enforcement is on (1 while the guard is absent: the server re-enables itself) */
    int permissive; /* runtime permissive mode: everything allowed, REPORTs still flow (0 while the guard is absent) */
    uint64_t generation;
    XisguardHistoryEntry history[XISGUARD_HISTORY_MAX]; /* ring, newest at history_head - 1 */
    int history_head;
    int history_count;
} XisguardEvents;
/* A report/request seen "recently" (dot on the icon, urgent hint, ignored count) is one this young. */
#define XISGUARD_ACTIVE_S 30
/* Programs from the guard's ignore.conf that did something in the last XISGUARD_ACTIVE_S. */
int xisguard_events_ignored_active(void);
/* Verb phrase for a guard action name ("SCREEN" -> "captura a tela"). */
const char *xisguard_action_text(const char *action);
/* The `xisguard` widget holds the connection (and the toasts) open: with no
 * widget on any panel there is none. */
void xisguard_events_acquire(void);
void xisguard_events_release(void);
int xisguard_events_fd(void);
void xisguard_events_poll(void);
const XisguardEvents *xisguard_events_get(void);
/* "DISABLE" or "ENABLE" (one short connection; the answer arrives as a STATE event). */
void xisguard_send_command(const char *cmd);
/* Turns the guard's permissive mode on/off (one short connection; the answer arrives as a PERMISSIVE event). */
void xisguard_set_permissive(int on);
/* {"cmd":cmd,"pattern":pattern}, e.g. ADD_IGNORED (fire and forget). */
void xisguard_send_json_arg(const char *cmd, const char *pattern);

/* ---- per-application audio playback state (audio_streams.c) ----
 *
 * Which processes have an uncorked PulseAudio sink-input, from `pactl list
 * sink-inputs` via asyncmd.c, refreshed on sink-input events (audio_events.c)
 * instead of a timer. audio_streams_gen() returns a counter that changes with
 * the table (0 = no audio backend); a stream matches a window's _NET_WM_PID if
 * that is the stream's process or an ancestor of it. */
uint64_t audio_streams_gen(void);
int audio_streams_state_for_pid(unsigned long pid); /* 0 silent, 1 playing, 2 playing but muted */
void audio_streams_toggle_mute_for_pid(unsigned long pid); /* mute if audible, else unmute */
int audio_streams_any(void); /* at least one sink-input exists (cheap pre-check before a per-window pid lookup) */
void audio_streams_invalidate(void);

/* ---- non-blocking external commands (asyncmd.c) ----
 *
 * The one way anything in xispanel may read a shell command's output. A
 * plain popen()/pclose() from a widget's on_tick blocks the entire panel
 * for as long as the command runs -- see asyncmd.c's own doc comment for
 * the 6.3-second `nmcli dev wifi list` that forced this -- so widgets ask
 * here instead and get back the last *completed* run's stdout, never
 * waiting for a child process.
 *
 * asyncmd_get() returns a generation counter: 0 until the first run of
 * `cmd` has finished, then +1 per completed run whose output changed, so a caller re-parses
 * only when it differs from the generation it last saw. `*out_text` is
 * that run's stdout, valid until the next asyncmd_poll(). The call also
 * schedules: if the cached output is older than `refresh_ms`, the next
 * run is spawned in the background (never more than one at a time per
 * command) and the old output returned meanwhile. Callers sharing a
 * command string share its child and its snapshot, and the shared slot
 * refreshes at the shortest interval any of them asked for. */
uint64_t asyncmd_get(const char *cmd, unsigned refresh_ms, const char **out_text);

/* Main-loop plumbing, same shape as audio_events_fd()/audio_events_poll():
 * asyncmd_fds() adds every running child's pipe to `rfds` and returns the
 * updated maxfd, so a finishing command wakes select() immediately rather
 * than waiting out the next widget tick. asyncmd_poll() drains them and
 * returns 1 if any run completed -- xispanel.c turns that into a
 * schedule_widget_repoll() so fresh data paints right away. It's a
 * non-blocking drain, safe to call every iteration regardless of
 * readiness. */
/* Marks `cmd`'s cached snapshot stale (still returned meanwhile), so the next
 * asyncmd_get() for it spawns a run whatever its refresh_ms. For commands
 * refreshed by an event rather than a timer. Returns 1 when a run is
 * already in flight -- that run may predate the event, so its snapshot
 * cannot be trusted as post-event data. */
int asyncmd_invalidate(const char *cmd);

/* asyncmd_get()'s generation for `cmd` with none of its side effects:
 * no slot claimed, no run spawned. 0 when no run has completed (or the
 * command was never asked for). */
uint64_t asyncmd_generation(const char *cmd);

int asyncmd_fds(fd_set *rfds, int maxfd);
int asyncmd_poll(uint64_t now);

/* Walks a snapshot line by line: copies the line at *pp into `out`
 * (newline and any trailing CR stripped), advances *pp past it, and
 * returns 0 once the snapshot is exhausted -- the replacement for the
 * fgets() loop each consumer used to run against its own popen()ed
 * FILE*. A line longer than `outsz` is truncated, not split. */
int asyncmd_next_line(const char **pp, char *out, size_t outsz);

/* ---- connectivity summary: shells out to `nmcli` (network.c) ----
 *
 * Small on purpose: just enough for widgets/network.c's icon/tooltip
 * (is something connected, what kind, its name, wifi signal). The full
 * device list and wifi scan/connect UI is xisserve's own --network page,
 * a separate binary/codebase -- nothing here is shared with it. */
/* Reads the last completed `nmcli` snapshot, refreshing it in the
 * background (asyncmd.c) once it is older than `refresh_ms` -- never
 * waits on nmcli, which is the whole point: see network.c's doc comment
 * on the 6.3-second wifi rescan this used to block the panel for.
 *
 * Returns that snapshot's generation, 0 while the first run is still in
 * flight -- and at 0 nothing else is filled in, so a caller must treat it
 * as "ask again later", NOT as "nothing is connected". Otherwise
 * `*out_connected` is 1/0, with `type` ("wifi"/"ethernet"), `name` (the
 * connection's name) and `*signal_pct` (0-100, wifi only; -1 for
 * ethernet, when not connected, or while the signal's own slower-
 * refreshing snapshot is still empty) filled accordingly. */
uint64_t network_get_summary(unsigned refresh_ms, char *type, size_t type_sz, char *name, size_t name_sz,
                              int *signal_pct, int *out_connected);

/* ---- removable storage snapshot: shells out to `lsblk` (storage.c) ----
 *
 * Used by both widgets/storage.c (its own tooltip) and storage_events.c
 * (hotplug/mount toasts) -- see storage_events.c's own doc comment for
 * why this is driven off /dev + mount-table events rather than
 * `udisksctl monitor`. */

/* How old the shared `lsblk` snapshot may get before a plain
 * storage_list() ask refreshes it on age alone. Real refreshes are
 * event-driven (storage_refresh(), from storage_events.c); this is
 * only the safety net for changes no event source reports (media
 * swapped in a reader whose device node never disappears), so it is
 * deliberately slow: at the old 2s poll cadence an idle panel forked
 * `sh -c lsblk` 1800 times an hour to learn nothing had changed. */
#define STORAGE_SNAPSHOT_SAFETY_MS 60000
typedef struct {
    char name[64];        /* e.g. "sdb1" */
    char pkname[64];       /* parent disk, e.g. "sdb"; "" if this row IS a disk */
    char type[16];          /* "disk" or "part" */
    char size[32];
    char fstype[32];
    char label[128];
    char mountpoint[PATH_MAX];
} StorageDevice;

/* Fills `out` (up to `max` entries) with every currently-attached
 * removable/hotplug block device (partitions of a partitioned disk
 * individually, or a disk itself when it carries a filesystem directly
 * with no partition table), setting `*out_count`.
 *
 * Reads the last completed `lsblk` snapshot and refreshes it in the
 * background (asyncmd.c) once it is older than `refresh_ms` -- it never
 * waits on lsblk. Returns that snapshot's generation, which is 0 while
 * the first run is still in flight: at 0 `*out_count` is 0 too, and a
 * caller must NOT read that as "no removable media attached" -- that
 * distinction is exactly what keeps storage_events.c from seeding an
 * empty baseline at startup and then toasting every already-plugged
 * device as newly arrived. Callers that only re-diff on change can
 * compare the generation against the last one they parsed. */
uint64_t storage_list(unsigned refresh_ms, StorageDevice *out, int max, int *out_count);

/* The current snapshot's generation, with no spawn and no parse -- for
 * checking whether a new snapshot landed before paying to parse it. */
uint64_t storage_generation(void);

/* Forces a fresh `lsblk` run in the background now. Returns 1 when a
 * run was already in flight, whose snapshot may predate the caller's
 * event (see asyncmd_invalidate()). */
int storage_refresh(void);

/* ---- removable-device hotplug/mount toasts (storage_events.c) ----
 *
 * Diffs each new storage_list() snapshot against the previous one: a
 * toast for a newly-appeared device, and one when a device's
 * mountpoint clears *and* no sibling partition of the same disk is
 * still mounted (i.e. it's now safe to physically unplug). Refreshes
 * are event-driven: storage_events_fds() folds an inotify watch on
 * /dev (hotplug nodes) into the main loop's read set and
 * /proc/self/mountinfo into its exceptional set (mount/unmount), and
 * storage_events_poll() -- called every iteration, like notifd_poll()
 * -- is handed the select() result sets (NULL on a timeout) so it can
 * tell which of the two fired. A slow safety refresh
 * (STORAGE_SNAPSHOT_SAFETY_MS) covers changes neither source reports;
 * if neither source could be opened at all, it falls back to the old
 * 2-second poll so toasts keep working. */
int storage_events_fds(fd_set *rfds, fd_set *efds, int maxfd);
uint64_t storage_events_next_wake_ms(void);
void storage_events_poll(uint64_t now, const fd_set *rfds, const fd_set *efds);
extern unsigned long g_dbg_prop_reads; /* XISPANEL_DEBUG_WAKES counter, ewmh.c */

/* ---- live window thumbnails: XComposite, no libpulse-style dlopen (thumb.c) ----
 *
 * Unlike mpris.c/sni.c's runtime dlopen(), there's no equivalent trick for
 * an X extension (it's used over the already-open X connection, not a
 * separate shared library) -- so this is a normal build-time-optional
 * dependency instead: if libXcomposite wasn't found via pkg-config,
 * thumb_stub.c is linked and thumb_available() always reports false. */
int thumb_available(void); /* 1 if libXcomposite/libXdamage were built in and the server has the extension --
                             * no longer requires an active compositor, see thumb.c's file comment */
/* Draws win's live contents scaled to fit within [x,y,max_w,max_h]
 * (preserving aspect ratio, never upscaled past the window's real size,
 * centered in any leftover space), returns 1 if it painted anything. */
int thumb_paint(cairo_t *cr, Window win, double x, double y, double max_w, double max_h);
/* Whether thumb_paint() would draw anything for `win` right now, without
 * reading any pixels: excluded windows draw their placeholder, viewable
 * windows draw live, an off-screen window draws if a hold can bring it
 * up (live mode with a compositor) or the compositor kept its picture
 * (stowed mode). A few property/attribute round trips, no pixmap read.
 * tooltip.c asks before reserving thumbnail space, so a window with no
 * picture gets a title-only tooltip instead of a blank box. */
int thumb_has_picture(Window win);
/* What to do about a window that is *not on screen* -- minimized, or
 * away with its desktop -- whose contents X has therefore thrown away.
 * tasklist's `live_thumbs=` (see PROTOCOL.md), passed on by tooltip.c
 * for as long as a hover from that widget is shown:
 *
 *   1 (the default) ask the window manager to hold the window up for a
 *     moment so a *live* picture can be taken (kiwm's _KIWM_HOLD_WINDOW).
 *     What this has always done.
 *   0 draw the last picture the compositor kept of it instead
 *     (kicomp's _KICOMP_STOWED_PIXMAP), and never ask for a hold. Still,
 *     frozen at the moment the window went away -- and the only thing
 *     that works for an application which stops drawing while minimized,
 *     Firefox being the one that does.
 *
 * Only ever consulted for a window that isn't on screen: a window that
 * is has live contents of its own either way. */
void thumb_set_live(int live);
/* Whether a shown thumbnail can still change by itself -- 1 for a window
 * on screen (or one being held up for a live picture), 0 for a picture
 * the compositor merely kept, which is frozen until the window comes
 * back. tooltip.c's backstop repaint poll asks before running: polling a
 * frozen picture is X round trips a second for the same bytes. */
int thumb_needs_poll(void);
/* Live-thumbnail change tracking via XDamage -- see thumb.c's file
 * comment. tooltip.c calls thumb_watch() for every window a shown
 * tooltip currently displays a thumbnail of (idempotent -- a window
 * already being watched is a no-op), and thumb_unwatch_all() once that
 * set changes or the tooltip closes. */
void thumb_watch(Window win);
void thumb_unwatch_all(void);
/* Returns 1 if `ev` was an XDamage notification (for a watched window or
 * a just-unwatched one -- consumed either way, to keep the server from
 * queuing more), same dispatch-chain pattern as panel_menu_handle_event()/
 * tooltip_handle_event(). */
int thumb_handle_event(const XEvent *ev);
/* Returns 1 (and clears) if any watched window has been damaged since
 * the last call -- tooltip_tick() polls this once per main-loop
 * iteration to decide whether to repaint a shown thumbnail. */
int thumb_take_dirty(void);

/* ---- widget registry: each file under widgets/ defines one of these --- */
extern const PanelWidgetOps spacer_ops;
extern const PanelWidgetOps clock_ops;
extern const PanelWidgetOps tasklist_ops;
extern const PanelWidgetOps winctl_ops;
extern const PanelWidgetOps tray_ops;
extern const PanelWidgetOps launcher_ops;
extern const PanelWidgetOps volume_ops;
extern const PanelWidgetOps globalmenu_ops;
extern const PanelWidgetOps folder_ops;
extern const PanelWidgetOps xisserve_ops;
/* Launches xisserve anchored to `w`'s own on-screen rectangle, carrying
 * the owning panel's edge/output geometry and theme -- the xisserve
 * widget's click action, exported so any widget can open xisserve as if
 * it popped out of itself (clock.c's calendar). `cmd_name` is the binary
 * to run (NULL/"" = "xisserve"), `extra_args` is appended verbatim after
 * the standard flags (NULL for none) to pick which mode it opens in.
 * Defined in widgets/xisserve.c; see xisserve/PROTOCOL.md for the flags. */
void xisserve_spawn_for_widget(PanelWidget *w, const char *cmd_name, const char *extra_args);
extern const PanelWidgetOps notif_ops;
extern const PanelWidgetOps pager_ops;
extern const PanelWidgetOps monitor_ops;
extern const PanelWidgetOps energy_ops;
extern const PanelWidgetOps container_ops;
extern const PanelWidgetOps network_ops;
extern const PanelWidgetOps storage_ops;
extern const PanelWidgetOps clipboard_ops;
extern const PanelWidgetOps lockkeys_ops;
extern const PanelWidgetOps xisguard_ops;

/* ---- installable widget modules (modules.c, xispanel_widget.h) ---- */

/* The ops for a widget type provided by an installed <type>.so, loaded on
 * first use; NULL when there is no such module (or it can't be loaded --
 * logged once). Tried after the built-in registry. */
const PanelWidgetOps *widget_module_find(const char *type_name);

/* One installed module type as the edit-mode add-widget list offers it:
 * discovered from <type>.widget next to <type>.so, the contract kiconf
 * reads (see modules.c). label is the .widget's [Widget] Name when it
 * has one, else the type name; kv is the defaults line kiconf's dialog
 * would write untouched ("" when the type takes no options). */
typedef struct {
    char *type;
    char *label;
    char *kv;
} WidgetModuleInfo;

/* Scans the module directories fresh; returns the count and a malloc'd
 * array sorted by type (free with widget_modules_discover_free()).
 * Types in the NULL-terminated `builtin` list are skipped -- a module
 * can't shadow those -- and the first directory to provide a type wins. */
int widget_modules_discover(const char *const *builtin, WidgetModuleInfo **out);
void widget_modules_discover_free(WidgetModuleInfo *list, int n);

#endif
