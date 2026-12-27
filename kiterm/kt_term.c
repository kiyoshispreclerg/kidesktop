/* kt_term.c - kiterm's own terminal widget, replacing VTE 0.28.
 *
 * GtkDrawingArea + the vendored libvterm screen layer + its own PTY.
 * Rendering is cairo/pango with damage rectangles from libvterm;
 * scrollback is a compact circular ring of trimmed cell lines fed
 * by sb_pushline; mouse selection works over it in absolute line
 * coordinates;
 * sixel images arrive through the unrecognised-DCS fallback, are
 * decoded by kt_sixel.c and anchored to absolute scrollback lines.
 * libvterm answers DA1 without sixel, so the reply is rewritten on
 * its way to the PTY (see on_vterm_output).
 *
 * Grown from the 2026-12-26 spike that proved the approach.  Input
 * goes through a GtkIMMulticontext per terminal, so dead keys,
 * compose and real IMs (ibus/fcitx) work like they did in VTE,
 * with the preedit string drawn underlined at the cursor.
 *
 * Opacity (the old vte_terminal_set_opacity semantics): the alpha
 * applies to the default background only.  Text, cells with an
 * explicit background, reversed cells and the cursor stay opaque,
 * and sixel images keep their own alpha.  Without an ARGB visual
 * (no compositor) the background is painted opaque, as before. */
#define _GNU_SOURCE
#include "kt_term.h"
#include <gdk/gdkkeysyms.h>
#include "kt_sixel.h"
#include "libvterm/include/vterm.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pty.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

typedef struct {
    int cols;           /* stream width of this segment: grid
                         * width when pushed, less for a short
                         * rewrapped head/final segment; joining a
                         * logical line pads non-final segments
                         * back to this width */
    int len;            /* cells actually stored: trailing blank
                         * default cells are trimmed, so a short
                         * line costs its real width, not the grid's
                         * (the full-width copy cost ~3.2 KiB/line) */
    int reverse_video;  /* DEC ?5 state when the line was pushed:
                         * libvterm folds it into attrs.reverse, so
                         * view_cell() re-folds against the current
                         * state before drawing */
    int wraps;          /* this line flows into the next one (wrap,
                         * not a newline): extraction joins them */
    VTermScreenCell *cells;
} SbLine;

/* Selection position in absolute line coordinates: line counts
 * scrollback lines ever pushed (sb_total) plus the screen row, so
 * a selection stays put while output scrolls under it.  col is a
 * cell boundary, 0..cols of that line; the selection end is
 * exclusive. */
typedef struct {
    long line;
    int col;
} SelPos;

/* An OSC 8 hyperlink span in absolute line coordinates (the
 * same coordinates selection uses, so it survives scrolling into
 * the scrollback; a resize/reflow or a rewrite over it can stale
 * it, so spans are dropped on resize and alt-screen switch). */
typedef struct {
    SelPos start, end;          /* end exclusive */
    char *uri;
    int altscreen;
} KtLink;

typedef struct {
    cairo_surface_t *surf;
    long anchor_abs;    /* absolute line index of the image top */
    int rows_h;         /* image height in cell rows */
    int col;
    int w, h;
    int altscreen;
} KtImage;

struct _KtTerm {
    GtkDrawingArea parent;

    VTerm *vt;
    VTermScreen *screen;
    VTermState *state;
    int pty_fd;
    GPid child_pid;
    guint pty_watch;
    guint blink_id;
    int cols, rows;
    int cell_w, cell_h, ascent;
    PangoFontDescription *fonts[4]; /* normal, bold, italic, bold+italic */

    /* settings from kt_tab_apply_config */
    GdkColor fg, bg, cursor_color;
    GdkColor palette[16];
    guint16 opacity;            /* default-background alpha, 0..65535 */
    int cursor_shape_cfg;       /* KT_CURSOR_SHAPE_* */
    gboolean cursor_blink_cfg;
    int scrollback_max;
    gboolean scroll_on_output;
    gboolean scroll_on_keystroke;
    char *word_chars;           /* for the selection stage */
    gboolean mouse_autohide;
    gboolean mouse_hidden;

    /* terminal state mirrored from libvterm props */
    int cursor_visible;
    int cursor_blink_prop;      /* -1 = program never said */
    int cursor_shape_prop;      /* -1 = program never said, else VTERM_PROP_CURSORSHAPE_* */
    int mouse_mode;
    int altscreen, reverse_video, focused, blink_on;
    GString *title_buf;         /* accumulates fragmented OSC title */
    char *title;

    /* scrollback: circular ring, sb_head is the oldest line;
     * evicting is O(1), no memmove of the whole array per line */
    SbLine *sb;
    int sb_cap;
    int sb_head;
    int sb_count;
    long sb_total;              /* lines ever pushed (minus popped) */
    int scroll_off;             /* lines scrolled back from the bottom */
    GtkAdjustment *adjustment;
    gboolean syncing_adjustment;
    int pushes_since_damage;    /* wrap-flag batch detection, below */
    SbLine *pop_queue;          /* rewrapped backfill segments not
                                 * yet consumed by a resize; served
                                 * last-first, leftover flushed back
                                 * onto the scrollback afterwards */
    int pop_queue_count;
    guint sb_rewrap_id;         /* debounce for sb_rewrap_all */
    guint winsize_id;           /* debounce for TIOCSWINSZ */
    int redraw_scan;            /* SIGWINCH redraw classifier state,
                                 * -1 = not awaiting a redraw */

    /* selection (see SelPos) */
    gboolean sel_active;
    gboolean sel_dragging;
    int sel_mode;               /* 0 char, 1 word, 2 logical line */
    SelPos sel_anchor_start;    /* range the drag started from: a
                                 * point in char mode, the word/line
                                 * range in the other modes */
    SelPos sel_anchor_end;
    SelPos sel_start;           /* normalised, end exclusive */
    SelPos sel_end;
    guint sel_autoscroll_id;
    int sel_autoscroll_dir;     /* +1 back (above top), -1 forward */
    double sel_last_x, sel_last_y;

    /* sixel */
    GString *dcs_buf;
    char dcs_cmd[64];
    GList *images;
    int pending_advance;        /* rows to move cursor after a sixel image */
    int scan_state;             /* stream splitter, see feed_bytes */

    /* OSC 52 accumulation */
    GString *sel_buf;

    /* IME: one multicontext per terminal (per tab), so a dead key
     * or composition in one tab never leaks into another.  The
     * preedit string is drawn at the cursor, underlined, and is
     * not part of the grid or the selection. */
    GtkIMContext *im;
    char *preedit;              /* NULL when not composing */
    PangoAttrList *preedit_attrs;
    int preedit_cursor;         /* byte offset into preedit */
    gboolean im_committed;      /* set by on_im_commit, per key */

    /* search: current match in absolute line coordinates, kept
     * across pattern changes so incremental typing stays near the
     * match it already found instead of jumping to the oldest */
    GRegex *search_regex;
    gboolean search_wrap;
    gboolean search_valid;
    gboolean search_pattern_changed;
    SelPos search_start, search_end;
    /* URL match: the regex kt_tab.c registers (the old VTE match),
     * checked over the logical line under the pointer; the hovered
     * match is underlined with a hand cursor, Ctrl+click opens it
     * (kt_tab.c).  OSC 8 spans win over the regex. */
    GRegex *match_regex;
    GdkCursorType match_cursor;
    gboolean hover_valid;
    SelPos hover_start, hover_end;
    GString *osc8_buf;          /* params;URI being accumulated */
    char *osc8_uri;             /* open hyperlink, NULL when none */
    SelPos osc8_start;
    GList *links;               /* KtLink spans, newest first */
};

G_DEFINE_TYPE(KtTerm, kt_term, GTK_TYPE_DRAWING_AREA)

enum { SIG_TITLE_CHANGED, SIG_CHILD_EXITED, SIG_BEEP, N_SIGNALS };
static guint signals[N_SIGNALS];

static void clear_selection(KtTerm *t);
static void match_clear_hover(KtTerm *t);
static void match_hover_update(KtTerm *t, double x, double y);
static void sel_clamp_after_evict(KtTerm *t);
static void hide_mouse(KtTerm *t);
static void im_update_cursor_location(KtTerm *t);

/* ---------- small helpers ---------- */

static void pty_write(KtTerm *t, const char *buf, size_t len)
{
    if (t->pty_fd < 0)
        return;
    while (len > 0) {
        ssize_t n = write(t->pty_fd, buf, len);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return;
        }
        buf += n;
        len -= (size_t)n;
    }
}

static void queue_cell(KtTerm *t, int row, int col)
{
    if (t->scroll_off > 0) {
        gtk_widget_queue_draw(GTK_WIDGET(t));
        return;
    }
    /* One pixel of slack: the unfocused cursor outline strokes
     * just outside its cell and must be erased too. */
    gtk_widget_queue_draw_area(GTK_WIDGET(t), col * t->cell_w - 1,
                               row * t->cell_h - 1,
                               t->cell_w + 2, t->cell_h + 2);
}

static void queue_cursor(KtTerm *t)
{
    VTermPos pos;
    vterm_state_get_cursorpos(t->state, &pos);
    queue_cell(t, pos.row, pos.col);
}

/* Alpha for the default background.  Only an ARGB visual (depth 32,
 * chosen by kiterm.c when a compositor is running) can carry it;
 * on a plain visual painting with alpha < 1 would blend against
 * whatever pixels were there before, so degrade to opaque. */
static double bg_alpha(KtTerm *t)
{
    GdkWindow *win = gtk_widget_get_window(GTK_WIDGET(t));
    if (!win || gdk_drawable_get_depth(win) != 32)
        return 1.0;
    return t->opacity / 65535.0;
}

/* The window background the X server paints into newly exposed
 * areas before our expose handler runs: the default background at
 * the configured alpha, so a resize does not flash opaque (or
 * undefined) pixels.  A 1x1 pixmap tiles. */
static void update_backing(KtTerm *t)
{
    GdkWindow *win = gtk_widget_get_window(GTK_WIDGET(t));
    if (!win)
        return;
    const GdkColor *bg = t->reverse_video ? &t->fg : &t->bg;
    GdkPixmap *pm = gdk_pixmap_new(win, 1, 1, gdk_drawable_get_depth(win));
    cairo_t *cr = gdk_cairo_create(pm);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_rgba(cr, bg->red / 65535.0, bg->green / 65535.0,
                          bg->blue / 65535.0, bg_alpha(t));
    cairo_paint(cr);
    cairo_destroy(cr);
    gdk_window_set_back_pixmap(win, pm, FALSE);
    g_object_unref(pm);
}

static void on_realize(GtkWidget *widget, gpointer user)
{
    KtTerm *t = user;
    update_backing(t);
    if (t->im) {
        gtk_im_context_set_client_window(t->im,
                                         gtk_widget_get_window(widget));
        im_update_cursor_location(t);
    }
}

static void on_unrealize(GtkWidget *widget, gpointer user)
{
    (void)widget;
    KtTerm *t = user;
    if (t->im)
        gtk_im_context_set_client_window(t->im, NULL);
}

static gboolean on_blink(gpointer user);

/* Cursor on, and the blink timer restarted so the on phase lasts a
 * full interval: after leaving the alternate screen, typing, or a
 * preferences change the cursor must not vanish at the next tick. */
static void reset_blink(KtTerm *t)
{
    t->blink_on = TRUE;
    if (t->blink_id) {
        g_source_remove(t->blink_id);
        t->blink_id = g_timeout_add(530, on_blink, t);
    }
}

static void sync_adjustment(KtTerm *t)
{
    t->syncing_adjustment = TRUE;
    gtk_adjustment_configure(t->adjustment,
                             t->sb_count - t->scroll_off,
                             0, t->sb_count + t->rows,
                             1, t->rows > 2 ? t->rows - 2 : 1, t->rows);
    t->syncing_adjustment = FALSE;
}

static void set_scroll_off(KtTerm *t, int off)
{
    off = CLAMP(off, 0, t->sb_count);
    if (off == t->scroll_off)
        return;
    t->scroll_off = off;
    sync_adjustment(t);
    gtk_widget_queue_draw(GTK_WIDGET(t));
}

static void snap_to_bottom(KtTerm *t)
{
    set_scroll_off(t, 0);
}

/* ---------- IME (dead keys, compose, ibus/fcitx) ----------
 * Keys go to the IM context first (on_key_press); what it does not
 * consume falls through to the terminal's own handling, and what
 * it commits is typed as UTF-8.  Window shortcuts (Ctrl+Shift+C
 * and friends) never reach here: kiterm.c's window handler runs
 * before propagation to the focused terminal. */

/* Side effects of typing, shared by plain keys, IM commits and
 * the start of a composition: deselect, snap to the bottom, hide
 * the pointer, show the cursor now. */
static void note_typing(KtTerm *t)
{
    clear_selection(t); /* typing deselects, like VTE */
    if (t->scroll_on_keystroke)
        snap_to_bottom(t);
    if (t->mouse_autohide)
        hide_mouse(t);
    reset_blink(t);
    queue_cursor(t); /* typing shows the cursor now, not next tick */
}

/* Tell the IM where the cursor is, so its candidate/preedit
 * window opens next to the text being composed. */
static void im_update_cursor_location(KtTerm *t)
{
    if (!t->im)
        return;
    VTermPos pos;
    vterm_state_get_cursorpos(t->state, &pos);
    GdkRectangle rect = { pos.col * t->cell_w, pos.row * t->cell_h,
                          t->cell_w, t->cell_h };
    gtk_im_context_set_cursor_location(t->im, &rect);
}

static void on_im_commit(GtkIMContext *im, const char *str, gpointer user)
{
    (void)im;
    KtTerm *t = user;
    if (!str || !*str)
        return;
    t->im_committed = TRUE;
    note_typing(t);
    pty_write(t, str, strlen(str));
}

static void on_im_preedit_changed(GtkIMContext *im, gpointer user)
{
    KtTerm *t = user;
    char *str = NULL;
    PangoAttrList *attrs = NULL;
    int cursor = 0;
    gtk_im_context_get_preedit_string(im, &str, &attrs, &cursor);
    g_free(t->preedit);
    if (t->preedit_attrs)
        pango_attr_list_unref(t->preedit_attrs);
    t->preedit = str && *str ? str : NULL;
    if (!t->preedit)
        g_free(str);
    t->preedit_attrs = attrs;
    t->preedit_cursor = cursor;
    if (t->preedit)
        note_typing(t); /* a dead key is typing, too */
    im_update_cursor_location(t);
    gtk_widget_queue_draw(GTK_WIDGET(t));
}

static void on_im_preedit_start_end(GtkIMContext *im, gpointer user)
{
    (void)im;
    gtk_widget_queue_draw(GTK_WIDGET(user));
}

/* Cell width of one preedit character.  Combining marks get a
 * cell of their own here (they are rare in preedit and the
 * underline keeps them readable); wide chars get two. */
static int preedit_char_cells(gunichar uc)
{
    return g_unichar_iswide(uc) ? 2 : 1;
}

/* Where the cursor sits inside the preedit string, in grid
 * coordinates, wrapping at the right edge like the drawing. */
static void preedit_cursor_pos(KtTerm *t, int *row_out, int *col_out)
{
    VTermPos pos;
    vterm_state_get_cursorpos(t->state, &pos);
    int row = pos.row, col = pos.col;
    const char *p = t->preedit;
    while (p && *p && p - t->preedit < t->preedit_cursor) {
        gunichar uc = g_utf8_get_char(p);
        int w = preedit_char_cells(uc);
        if (col + w > t->cols) {
            col = 0;
            row++;
        }
        col += w;
        p = g_utf8_next_char(p);
    }
    if (col >= t->cols) {
        col = 0;
        row++;
    }
    *row_out = MIN(row, t->rows - 1);
    *col_out = col;
}

/* The composition string at the cursor, underlined, over the
 * grid: it is not terminal content, so it is painted last (over
 * cells and sixel) and never enters selection or scrollback. */
static void draw_preedit(KtTerm *t, cairo_t *cr)
{
    if (!t->preedit || t->scroll_off > 0)
        return;
    VTermPos pos;
    vterm_state_get_cursorpos(t->state, &pos);
    int row = pos.row, col = pos.col;
    const GdkColor *fg = t->reverse_video ? &t->bg : &t->fg;
    const GdkColor *bg = t->reverse_video ? &t->fg : &t->bg;
    for (const char *p = t->preedit; *p; p = g_utf8_next_char(p)) {
        gunichar uc = g_utf8_get_char(p);
        int w = preedit_char_cells(uc);
        if (col + w > t->cols) {
            col = 0;
            if (++row >= t->rows)
                return;
        }
        int x = col * t->cell_w, y = row * t->cell_h;
        cairo_set_source_rgb(cr, bg->red / 65535.0, bg->green / 65535.0,
                             bg->blue / 65535.0);
        cairo_rectangle(cr, x, y, w * t->cell_w, t->cell_h);
        cairo_fill(cr);
        PangoLayout *layout = pango_cairo_create_layout(cr);
        pango_layout_set_font_description(layout, t->fonts[0]);
        pango_layout_set_text(layout, p,
                              (int)(g_utf8_next_char(p) - p));
        cairo_save(cr);
        cairo_rectangle(cr, x, y, w * t->cell_w, t->cell_h);
        cairo_clip(cr);
        cairo_set_source_rgb(cr, fg->red / 65535.0, fg->green / 65535.0,
                             fg->blue / 65535.0);
        cairo_move_to(cr, x, y);
        pango_cairo_show_layout(cr, layout);
        cairo_restore(cr);
        g_object_unref(layout);
        cairo_set_source_rgb(cr, fg->red / 65535.0, fg->green / 65535.0,
                             fg->blue / 65535.0);
        cairo_rectangle(cr, x, y + t->ascent + 2, w * t->cell_w, 1);
        cairo_fill(cr);
        col += w;
    }
}

static void drop_images_above(KtTerm *t, long oldest_kept)
{
    GList *l = t->images;
    while (l) {
        KtImage *im = l->data;
        GList *next = l->next;
        if (!im->altscreen && im->anchor_abs + im->rows_h <= oldest_kept) {
            cairo_surface_destroy(im->surf);
            g_free(im);
            t->images = g_list_delete_link(t->images, l);
        }
        l = next;
    }
}

/* ---------- libvterm output: replies to the child ----------
 * libvterm answers DA1 with ESC[?1;2c (VT100 + AVO, no sixel).
 * There is no API to change that, but every reply passes through
 * this callback on its way to the PTY, so rewrite it to
 * ESC[?62;4c (VT220-class, sixel) - that is what makes sixel
 * applications (img2sixel, lsix, chafa) willing to emit images. */
static void on_vterm_output(const char *buf, size_t len, void *user)
{
    KtTerm *t = user;
    static const char da1[] = "\033[?1;2c";
    static const char da1_sixel[] = "\033[?62;4c";
    size_t da1_len = sizeof(da1) - 1;
    size_t i = 0;
    while (i < len) {
        if (i + da1_len <= len && memcmp(buf + i, da1, da1_len) == 0) {
            pty_write(t, da1_sixel, sizeof(da1_sixel) - 1);
            i += da1_len;
        } else {
            size_t j = i + 1;
            while (j < len &&
                   !(j + da1_len <= len && memcmp(buf + j, da1, da1_len) == 0))
                j++;
            pty_write(t, buf + i, j - i);
            i = j;
        }
    }
}

/* ---------- scrollback ---------- */

static SbLine *sb_at(KtTerm *t, int i)
{
    return &t->sb[(t->sb_head + i) % t->sb_cap];
}

static void sb_evict_oldest(KtTerm *t)
{
    free(sb_at(t, 0)->cells);
    t->sb_head = (t->sb_head + 1) % t->sb_cap;
    t->sb_count--;
    sel_clamp_after_evict(t);
}

static void sb_blank_cell(KtTerm *t, VTermScreenCell *cell)
{
    (void)t;
    memset(cell, 0, sizeof(*cell));
    cell->width = 1;
    /* Default colours, not explicit RGB: an explicit background
     * would make the blank pad count as content when the segment
     * is later trimmed or reflowed, inventing spaces. */
    cell->fg.type = VTERM_COLOR_DEFAULT_FG;
    cell->bg.type = VTERM_COLOR_DEFAULT_BG;
}

/* Store only up to the last cell that carries something: a glyph,
 * an explicit background, or reverse video.  Trailing blank
 * default cells are padding. */
static int sb_trim_len(int cols, const VTermScreenCell *cells)
{
    int len = cols;
    while (len > 0) {
        const VTermScreenCell *c = &cells[len - 1];
        if (c->chars[0] || c->attrs.reverse ||
            !VTERM_COLOR_IS_DEFAULT_BG(&c->bg))
            break;
        len--;
    }
    return len;
}

/* Append one segment to the scrollback ring.  Does not touch
 * sb_total: callers account for absolute line movement.  The
 * stored variant takes an already-trimmed len (cells may hold
 * fewer than cols entries). */
static void sb_append_stored(KtTerm *t, int cols, int len,
                             const VTermScreenCell *cells, int wraps,
                             int reverse_video)
{
    if (t->scrollback_max <= 0)
        return;
    if (t->sb_count == t->scrollback_max)
        sb_evict_oldest(t);
    if (t->sb_count == t->sb_cap) {
        int cap = t->sb_cap ? t->sb_cap * 2 : 256;
        if (cap > t->scrollback_max)
            cap = t->scrollback_max;
        SbLine *nsb = g_new(SbLine, cap);
        for (int i = 0; i < t->sb_count; i++)
            nsb[i] = *sb_at(t, i);
        g_free(t->sb);
        t->sb = nsb;
        t->sb_cap = cap;
        t->sb_head = 0;
    }
    SbLine *line = &t->sb[(t->sb_head + t->sb_count) % t->sb_cap];
    t->sb_count++;
    line->cols = cols;
    line->len = len;
    line->reverse_video = reverse_video;
    line->wraps = wraps;
    line->cells = len > 0
        ? g_memdup2(cells, (size_t)len * sizeof(VTermScreenCell))
        : NULL;
}

static void sb_append_line(KtTerm *t, int cols,
                           const VTermScreenCell *cells, int wraps,
                           int reverse_video)
{
    sb_append_stored(t, cols, sb_trim_len(cols, cells), cells, wraps,
                     reverse_video);
}

/* Drop the bottom scrollback logical line when it is the stale
 * head of the screen-top line: the program rewrote the visible
 * part (readline redrawing the prompt after a resize pushed the
 * head), so backfilling the head on a later grow would resurrect
 * a copy of the prompt above the live one, cycle after cycle. */
static void sb_drop_stale_head(KtTerm *t)
{
    if (!vterm_screen_sb_head_stale(t->screen) || t->sb_count == 0)
        return;
    int first = t->sb_count - 1;
    while (first > 0 && sb_at(t, first - 1)->wraps)
        first--;
    int dropped = t->sb_count - first;
    for (int i = first; i < t->sb_count; i++) {
        free(sb_at(t, i)->cells);
        sb_at(t, i)->cells = NULL;
    }
    t->sb_count = first;
    t->sb_total -= dropped;
    if (t->scroll_off > t->sb_count)
        t->scroll_off = t->sb_count;
    if (t->sel_active && t->sel_start.line < t->sb_total + dropped)
        clear_selection(t);
    vterm_screen_sb_head_dropped(t->screen);
}

static int sb_push_common(KtTerm *t, int cols,
                          const VTermScreenCell *cells, int wraps,
                          int exact_wraps)
{
    sb_drop_stale_head(t);
    t->sb_total++;
    if (t->scrollback_max > 0) {
        if (!exact_wraps) {
            /* Legacy callback: libvterm does not say whether this
             * line flows into the next, but it has already shifted
             * its line infos when we are called, so row 0's
             * continuation flag describes the line after the pushed
             * batch -- exactly the pushed line's wrap flag for the
             * common one-line scroll.  In a multi-line batch every
             * pushed line would get that same flag, so when a
             * second push arrives with no damage in between, the
             * previous line falls back to the full-width heuristic
             * (a wrapped line fills the grid).  sb_pushline2 makes
             * this exact; kept only as a fallback. */
            const VTermLineInfo *info =
                vterm_state_get_lineinfo(t->state, 0);
            wraps = info && info->continuation;
            if (t->pushes_since_damage > 0 && t->sb_count >= 1) {
                SbLine *prev = sb_at(t, t->sb_count - 1);
                prev->wraps = prev->len >= prev->cols;
            }
            t->pushes_since_damage++;
        }
        sb_append_line(t, cols, cells, wraps, t->reverse_video);
    }
    /* Keep the view stable while reading back, unless the setting
     * says output pulls it to the bottom (handled in feed_bytes). */
    if (t->scroll_off > 0 && t->scroll_off < t->sb_count)
        t->scroll_off++;
    if (t->scroll_off > t->sb_count)
        t->scroll_off = t->sb_count;
    drop_images_above(t, t->sb_total - t->sb_count);
    sync_adjustment(t);
    return 1;
}

static int cb_sb_pushline(int cols, const VTermScreenCell *cells, void *user)
{
    return sb_push_common(user, cols, cells, 0, 0);
}

static int cb_sb_pushline2(int cols, const VTermScreenCell *cells,
                           int wraps, void *user)
{
    return sb_push_common(user, cols, cells, wraps, 1);
}

/* Join the segments of one logical line (sb indices first..first+
 * nseg-1) into a flat cell array, segment by segment at their
 * stored lengths.  No padding back to the grid width: typed
 * spaces are glyphs and are already in len, while blank cells at
 * a wrap point (erased, tab, short backfilled head segment) must
 * not turn into invented spaces -- the same rule the vendored
 * libvterm now uses for screen segments. */
static VTermScreenCell *sb_logical_cells(KtTerm *t, int first, int nseg,
                                         int *width_out)
{
    int width = 0;
    for (int i = 0; i < nseg; i++)
        width += sb_at(t, first + i)->len;
    VTermScreenCell *cells = g_new(VTermScreenCell, width > 0 ? width : 1);
    int pos = 0;
    for (int i = 0; i < nseg; i++) {
        SbLine *seg = sb_at(t, first + i);
        memcpy(cells + pos, seg->cells,
               (size_t)seg->len * sizeof(VTermScreenCell));
        pos += seg->len;
    }
    *width_out = width;
    return cells;
}

/* Rewrap a flat logical line into segments of cols cells, never
 * splitting a double-width char (it moves to the next segment,
 * leaving a blank pad).  Returns a g_new array of SbLine with
 * owned cells; wraps is set on every segment but the last, whose
 * wraps is tail_wraps (the line may flow on into the screen). */
static SbLine *sb_chunk_cells(const VTermScreenCell *cells,
                              int width, int cols, int reverse_video,
                              int tail_wraps, int *count_out)
{
    /* A wide char at a segment end wastes a cell, so segments can
     * be as short as cols - 1. */
    int cap = width / (cols > 1 ? cols - 1 : 1) + 2, count = 0;
    SbLine *segs = g_new(SbLine, cap);
    int idx = 0;
    if (width == 0) {
        segs[0] = (SbLine){ .cols = cols, .len = 0,
                            .reverse_video = reverse_video,
                            .wraps = tail_wraps, .cells = NULL };
        *count_out = 1;
        return segs;
    }
    while (idx < width) {
        int start = idx, col = 0;
        while (idx < width && col < cols) {
            if (col > 0 && col == cols - 1 && cells[idx].width == 2)
                break;
            idx++;
            col++;
        }
        int seg_width = idx - start;
        VTermScreenCell *copy =
            g_new(VTermScreenCell, seg_width > 0 ? seg_width : 1);
        memcpy(copy, cells + start,
               (size_t)seg_width * sizeof(VTermScreenCell));
        if (seg_width > 0 && copy[0].chars[0] == 0xffffffffu)
            copy[0].chars[0] = 0; /* orphan wide continuation */
        int len = sb_trim_len(seg_width, copy);
        /* cols is the segment's stream width, not the grid width:
         * a short final/head segment padded back to the grid when
         * rejoined would invent blank cells mid-line. */
        segs[count] = (SbLine){
            .cols = seg_width, .len = len,
            .reverse_video = reverse_video,
            .wraps = idx < width ? 1 : tail_wraps,
            .cells = len > 0 ? copy : NULL,
        };
        if (len == 0)
            g_free(copy);
        count++;
    }
    *count_out = count;
    return segs;
}

/* Backfill pop for resize: serve segments of the bottom logical
 * scrollback line, rewrapped to the new width, last segment
 * first (libvterm fills the top rows bottom-up).  Segments the
 * resize does not consume stay in pop_queue and are flushed back
 * onto the scrollback by term_set_size.  sb_total only moves for
 * segments actually served onto the screen, so the absolute line
 * of the screen top stays exact. */
static int cb_sb_popline2(int cols, VTermScreenCell *cells,
                          int *continuation, void *user)
{
    KtTerm *t = user;
    if (t->pop_queue_count == 0)
        sb_drop_stale_head(t);
    if (t->pop_queue_count == 0) {
        if (t->sb_count == 0)
            return 0;
        int first = t->sb_count - 1;
        while (first > 0 && sb_at(t, first - 1)->wraps)
            first--;
        int nseg = t->sb_count - first;
        int width;
        VTermScreenCell *logical =
            sb_logical_cells(t, first, nseg, &width);
        int reverse_video = sb_at(t, first)->reverse_video;
        for (int i = first; i < t->sb_count; i++) {
            free(sb_at(t, i)->cells);
            sb_at(t, i)->cells = NULL;
        }
        t->sb_count = first;
        t->pop_queue = sb_chunk_cells(logical, width, cols,
                                      reverse_video, 0,
                                      &t->pop_queue_count);
        g_free(logical);
    }
    SbLine *seg = &t->pop_queue[--t->pop_queue_count];
    *continuation = t->pop_queue_count > 0;
    int n = cols < seg->len ? cols : seg->len;
    memcpy(cells, seg->cells, (size_t)n * sizeof(VTermScreenCell));
    for (int i = n; i < cols; i++)
        sb_blank_cell(t, &cells[i]);
    free(seg->cells);
    seg->cells = NULL;
    if (t->pop_queue_count == 0) {
        g_free(t->pop_queue);
        t->pop_queue = NULL;
    }
    t->sb_total--;
    if (t->scroll_off > t->sb_count)
        t->scroll_off = t->sb_count;
    sync_adjustment(t);
    return 1;
}

static int cb_sb_popline(int cols, VTermScreenCell *cells, void *user)
{
    int continuation;
    return cb_sb_popline2(cols, cells, &continuation, user);
}

/* Return unconsumed backfill segments to the top of the
 * scrollback, in order.  Every leftover segment wraps into the
 * next line: the last one into the segment now on screen. */
static void sb_flush_pop_queue(KtTerm *t)
{
    for (int i = 0; i < t->pop_queue_count; i++) {
        SbLine *seg = &t->pop_queue[i];
        sb_append_stored(t, seg->cols, seg->len, seg->cells, 1,
                         seg->reverse_video);
        free(seg->cells);
    }
    g_free(t->pop_queue);
    t->pop_queue = NULL;
    t->pop_queue_count = 0;
    if (t->scroll_off > t->sb_count)
        t->scroll_off = t->sb_count;
}

/* Rewrap every scrollback logical line to the current width.
 * Segments pushed at an older width otherwise stay broken at the
 * old wrap points forever -- clipped on the right after a shrink,
 * short after a grow.  Runs debounced after a resize settles, so
 * dragging does not pay O(scrollback) per motion event; the
 * screen itself reflows immediately in libvterm. */
static void sb_rewrap_all(KtTerm *t)
{
    if (t->sb_count == 0 || t->cols < 1)
        return;
    int need = 0;
    for (int i = 0; i < t->sb_count; i++)
        if (sb_at(t, i)->cols != t->cols)
            need = 1;
    if (!need)
        return;

    int cap = t->sb_count + 256, count = 0;
    SbLine *nsb = g_new(SbLine, cap);
    for (int first = 0; first < t->sb_count; ) {
        int nseg = 1;
        while (first + nseg < t->sb_count &&
               sb_at(t, first + nseg - 1)->wraps)
            nseg++;
        int width, seg_count;
        VTermScreenCell *logical =
            sb_logical_cells(t, first, nseg, &width);
        SbLine *segs = sb_chunk_cells(logical, width, t->cols,
                                      sb_at(t, first)->reverse_video,
                                      sb_at(t, first + nseg - 1)->wraps,
                                      &seg_count);
        g_free(logical);
        if (count + seg_count > cap) {
            cap = (count + seg_count) * 2;
            nsb = g_renew(SbLine, nsb, cap);
        }
        memcpy(nsb + count, segs, (size_t)seg_count * sizeof(SbLine));
        g_free(segs);
        count += seg_count;
        first += nseg;
    }

    /* A narrower width means more segments; respect the cap by
     * dropping whole logical lines from the oldest end. */
    int drop = 0;
    if (t->scrollback_max > 0) {
        while (count - drop > t->scrollback_max) {
            int nseg = 1;
            while (drop + nseg < count && nsb[drop + nseg - 1].wraps)
                nseg++;
            for (int i = 0; i < nseg; i++)
                free(nsb[drop + i].cells);
            drop += nseg;
        }
    }
    if (drop > 0) {
        memmove(nsb, nsb + drop,
                (size_t)(count - drop) * sizeof(SbLine));
        count -= drop;
    }

    for (int i = 0; i < t->sb_count; i++)
        free(sb_at(t, i)->cells);
    g_free(t->sb);
    for (int i = 0; i < t->pop_queue_count; i++)
        free(t->pop_queue[i].cells);
    g_free(t->pop_queue);
    t->sb = nsb;
    t->sb_cap = cap;
    t->sb_head = 0;
    t->sb_count = count;
    /* sb_total (screen top absolute line) does not move; older
     * absolute lines shift when the segment count changes, so a
     * selection touching the scrollback cannot be kept exact. */
    if (t->scroll_off > t->sb_count)
        t->scroll_off = t->sb_count;
    if (t->sel_active && t->sel_start.line < t->sb_total)
        clear_selection(t);
    if (t->search_valid && t->search_start.line < t->sb_total)
        t->search_valid = FALSE;
    drop_images_above(t, t->sb_total - t->sb_count);
    sync_adjustment(t);
    gtk_widget_queue_draw(GTK_WIDGET(t));
}

static gboolean sb_rewrap_timeout(gpointer user)
{
    KtTerm *t = user;
    t->sb_rewrap_id = 0;
    sb_rewrap_all(t);
    return FALSE;
}

static void sb_schedule_rewrap(KtTerm *t)
{
    if (t->sb_count == 0)
        return;
    if (t->sb_rewrap_id)
        g_source_remove(t->sb_rewrap_id);
    t->sb_rewrap_id = g_timeout_add(150, sb_rewrap_timeout, t);
}

static void clear_scrollback(KtTerm *t)
{
    for (int i = 0; i < t->pop_queue_count; i++)
        free(t->pop_queue[i].cells);
    g_free(t->pop_queue);
    t->pop_queue = NULL;
    t->pop_queue_count = 0;
    for (int i = 0; i < t->sb_count; i++)
        free(sb_at(t, i)->cells);
    t->sb_count = 0;
    t->sb_head = 0;
    t->scroll_off = 0;
    vterm_screen_sb_head_dropped(t->screen);
    t->search_valid = FALSE;
    clear_selection(t);
    /* Images anchored in the scrollback go with it; ones still on
     * the screen (anchor at or below the screen top) stay. */
    drop_images_above(t, t->sb_total);
    sync_adjustment(t);
}

static int cb_sb_clear(void *user)
{
    clear_scrollback(user);
    return 1;
}

/* ---------- screen callbacks ---------- */

static int cb_damage(VTermRect rect, void *user)
{
    KtTerm *t = user;
    t->pushes_since_damage = 0;
    if (t->scroll_off > 0) {
        gtk_widget_queue_draw(GTK_WIDGET(t));
        return 1;
    }
    gtk_widget_queue_draw_area(GTK_WIDGET(t),
                               rect.start_col * t->cell_w,
                               rect.start_row * t->cell_h,
                               (rect.end_col - rect.start_col) * t->cell_w,
                               (rect.end_row - rect.start_row) * t->cell_h);
    return 1;
}

static int cb_movecursor(VTermPos pos, VTermPos oldpos, int visible, void *user)
{
    KtTerm *t = user;
    /* libvterm's word on visibility is authoritative; keep ours in
     * sync even if a prop callback was somehow missed. */
    t->cursor_visible = visible;
    queue_cell(t, oldpos.row, oldpos.col);
    queue_cell(t, pos.row, pos.col);
    im_update_cursor_location(t);
    return 1;
}

static int cb_settermprop(VTermProp prop, VTermValue *val, void *user)
{
    KtTerm *t = user;
    switch (prop) {
    case VTERM_PROP_CURSORVISIBLE:
        t->cursor_visible = val->boolean;
        if (val->boolean)
            reset_blink(t); /* show now, not at the next blink tick */
        queue_cursor(t);
        break;
    case VTERM_PROP_CURSORBLINK:
        t->cursor_blink_prop = val->boolean;
        reset_blink(t);
        queue_cursor(t);
        break;
    case VTERM_PROP_CURSORSHAPE:
        t->cursor_shape_prop = val->number;
        queue_cursor(t);
        break;
    case VTERM_PROP_ALTSCREEN:
        t->altscreen = val->boolean;
        t->search_valid = FALSE;
        match_clear_hover(t);
        clear_selection(t); /* abs lines mean the other screen now */
        /* Leaving the alternate screen (nano, vi, ...) must not land
         * in the blink-off phase with the cursor apparently gone. */
        reset_blink(t);
        gtk_widget_queue_draw(GTK_WIDGET(t));
        break;
    case VTERM_PROP_MOUSE:
        t->mouse_mode = val->number;
        break;
    case VTERM_PROP_REVERSE:
        t->reverse_video = val->boolean;
        update_backing(t);
        gtk_widget_queue_draw(GTK_WIDGET(t));
        break;
    case VTERM_PROP_TITLE:
        if (val->string.initial)
            g_string_truncate(t->title_buf, 0);
        g_string_append_len(t->title_buf, val->string.str, val->string.len);
        if (val->string.final) {
            g_free(t->title);
            t->title = g_strdup(t->title_buf->str);
            g_signal_emit(t, signals[SIG_TITLE_CHANGED], 0);
        }
        break;
    default:
        break;
    }
    return 1;
}

static int cb_bell(void *user)
{
    g_signal_emit(user, signals[SIG_BEEP], 0);
    return 1;
}

static int cb_resize(int rows, int cols, void *user)
{
    (void)rows; (void)cols; (void)user;
    return 1;
}

/* ---------- sixel ---------- */

static cairo_surface_t *sixel_to_surface(const KtSixelImage *img)
{
    cairo_surface_t *surf =
        cairo_image_surface_create(CAIRO_FORMAT_ARGB32, img->w, img->h);
    if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(surf);
        return NULL;
    }
    unsigned char *dst = cairo_image_surface_get_data(surf);
    int stride = cairo_image_surface_get_stride(surf);
    for (int y = 0; y < img->h; y++) {
        uint32_t *row = (uint32_t *)(dst + y * stride);
        const uint8_t *src = img->rgba + (size_t)y * img->w * 4;
        for (int x = 0; x < img->w; x++) {
            uint32_t a = src[x * 4 + 3];
            uint32_t r = src[x * 4 + 0] * a / 255;
            uint32_t g = src[x * 4 + 1] * a / 255;
            uint32_t b = src[x * 4 + 2] * a / 255;
            row[x] = (a << 24) | (r << 16) | (g << 8) | b;
        }
    }
    cairo_surface_mark_dirty(surf);
    return surf;
}

static void handle_sixel(KtTerm *t, const char *data, size_t len)
{
    KtSixelImage img;
    if (kt_sixel_decode(data, len, &img) != 0)
        return;
    cairo_surface_t *surf = sixel_to_surface(&img);
    if (!surf) {
        kt_sixel_image_free(&img);
        return;
    }
    VTermPos pos;
    vterm_state_get_cursorpos(t->state, &pos);
    KtImage *im = g_new0(KtImage, 1);
    im->surf = surf;
    im->anchor_abs = t->sb_total + pos.row;
    im->rows_h = (img.h + t->cell_h - 1) / t->cell_h;
    im->col = pos.col;
    im->w = img.w;
    im->h = img.h;
    im->altscreen = t->altscreen;
    t->images = g_list_append(t->images, im);
    /* xterm semantics: the cursor ends up below the image.  We cannot
     * feed the newlines from inside this callback - re-entering
     * vterm_input_write() from a fallback recurses until it crashes
     * (verified in the spike).  Defer: feed_bytes() splits the stream
     * after the DCS terminator and applies the advance between
     * segments. */
    t->pending_advance = im->rows_h;
    kt_sixel_image_free(&img);
    gtk_widget_queue_draw(GTK_WIDGET(t));
}

/* ---------- unrecognised-sequence fallbacks ----------
 * Everything libvterm does not implement lands here: sixel (DCS),
 * XTWINOPS size reports, and (for later stages) OSC 8 hyperlinks,
 * OSC 10/11 colour queries and kitty keyboard. */
static int fb_dcs(const char *command, size_t commandlen,
                  VTermStringFragment frag, void *user)
{
    KtTerm *t = user;
    if (frag.initial) {
        g_string_truncate(t->dcs_buf, 0);
        size_t n = commandlen < sizeof(t->dcs_cmd) - 1
                       ? commandlen
                       : sizeof(t->dcs_cmd) - 1;
        memcpy(t->dcs_cmd, command, n);
        t->dcs_cmd[n] = 0;
    }
    g_string_append_len(t->dcs_buf, frag.str, frag.len);
    if (frag.final) {
        size_t clen = strlen(t->dcs_cmd);
        if (clen > 0 && t->dcs_cmd[clen - 1] == 'q')
            handle_sixel(t, t->dcs_buf->str, t->dcs_buf->len);
    }
    return 1;
}

static int fb_csi(const char *leader, const long args[], int argcount,
                  const char *intermed, char command, void *user)
{
    KtTerm *t = user;
    /* XTWINOPS size reports: sixel apps ask for the cell pixel size
     * (CSI 16 t) to scale images.  libvterm does not answer these. */
    if (!leader && !intermed && command == 't' && argcount >= 1) {
        char reply[64];
        int n = 0;
        if (args[0] == 14)
            n = snprintf(reply, sizeof(reply), "\033[4;%d;%dt",
                         t->rows * t->cell_h, t->cols * t->cell_w);
        else if (args[0] == 16)
            n = snprintf(reply, sizeof(reply), "\033[6;%d;%dt",
                         t->cell_h, t->cell_w);
        else if (args[0] == 18)
            n = snprintf(reply, sizeof(reply), "\033[8;%d;%dt",
                         t->rows, t->cols);
        if (n > 0)
            pty_write(t, reply, (size_t)n);
    }
    /* Kitty keyboard / modifyOtherKeys also land here; not answered,
     * so applications fall back to legacy key encoding. */
    return 1;
}

/* OSC 8 hyperlinks: ESC ] 8 ; params ; URI ST ... ESC ] 8 ; ; ST.
 * libvterm does not implement them, so they land here; the parser
 * has consumed "8;", the fragment is "params;URI".  Record the
 * span between the cursor positions at open and close; the text
 * in between is the link.  A new open closes the previous span. */
static SelPos osc8_cursor(KtTerm *t)
{
    VTermPos pos;
    vterm_state_get_cursorpos(t->state, &pos);
    return (SelPos){ t->sb_total + pos.row, pos.col };
}

static void osc8_close_span(KtTerm *t)
{
    if (!t->osc8_uri)
        return;
    SelPos end = osc8_cursor(t);
    if (end.line > t->osc8_start.line ||
        (end.line == t->osc8_start.line && end.col > t->osc8_start.col)) {
        KtLink *link = g_new0(KtLink, 1);
        link->start = t->osc8_start;
        link->end = end;
        link->uri = t->osc8_uri;
        link->altscreen = t->altscreen;
        t->links = g_list_prepend(t->links, link);
    } else {
        g_free(t->osc8_uri);
    }
    t->osc8_uri = NULL;
}

static int fb_osc(int command, VTermStringFragment frag, void *user)
{
    KtTerm *t = user;
    if (command != 8)
        return 1;
    if (frag.initial)
        g_string_truncate(t->osc8_buf, 0);
    g_string_append_len(t->osc8_buf, frag.str, frag.len);
    if (!frag.final)
        return 1;
    osc8_close_span(t);
    const char *semi = strchr(t->osc8_buf->str, ';');
    const char *uri = semi ? semi + 1 : "";
    if (*uri) {
        t->osc8_uri = g_strdup(uri);
        t->osc8_start = osc8_cursor(t);
    }
    return 1;
}

static int fb_apc(VTermStringFragment frag, void *user)
{
    (void)frag; (void)user;
    return 1;
}

/* OSC 52: libvterm decodes the base64 and hands us the selection. */
static int sel_set(VTermSelectionMask mask, VTermStringFragment frag,
                   void *user)
{
    KtTerm *t = user;
    if (frag.initial)
        g_string_truncate(t->sel_buf, 0);
    g_string_append_len(t->sel_buf, frag.str, frag.len);
    if (frag.final) {
        GdkAtom sel = (mask & VTERM_SELECTION_PRIMARY)
                          ? GDK_SELECTION_PRIMARY
                          : GDK_SELECTION_CLIPBOARD;
        gtk_clipboard_set_text(gtk_clipboard_get(sel), t->sel_buf->str, -1);
    }
    return 1;
}

static int sel_query(VTermSelectionMask mask, void *user)
{
    KtTerm *t = user;
    GdkAtom sel = (mask & VTERM_SELECTION_PRIMARY)
                      ? GDK_SELECTION_PRIMARY
                      : GDK_SELECTION_CLIPBOARD;
    char *text = gtk_clipboard_wait_for_text(gtk_clipboard_get(sel));
    VTermStringFragment frag;
    frag.str = text ? text : "";
    frag.len = text ? strlen(text) : 0;
    frag.initial = 1;
    frag.final = 1;
    vterm_state_send_selection(t->state, mask, frag);
    g_free(text);
    return 1;
}

/* ---------- PTY -> libvterm, with stream splitting ----------
 * After a sixel DCS the cursor must move below the image, but
 * feeding those newlines from inside the DCS fallback re-enters
 * vterm_input_write() and crashes.  So scan the byte stream, cut it
 * right after each DCS terminator (ST), and apply any pending
 * cursor advance between segments.  The scanner only needs to
 * track string sequences (DCS/OSC/APC/PM/SOS) well enough not to
 * mistake their payload for a terminator. */
enum { SCAN_NORM, SCAN_ESC, SCAN_STR, SCAN_STR_ESC, SCAN_DCS, SCAN_DCS_ESC };

static void apply_pending_advance(KtTerm *t)
{
    if (t->pending_advance <= 0)
        return;
    int rows = t->pending_advance;
    t->pending_advance = 0;
    char *seq = g_malloc((size_t)rows + 1);
    seq[0] = '\r';
    memset(seq + 1, '\n', (size_t)rows);
    vterm_input_write(t->vt, seq, (size_t)rows + 1);
    g_free(seq);
}

static void feed_bytes(KtTerm *t, const char *buf, size_t len)
{
    size_t seg = 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)buf[i];
        switch (t->scan_state) {
        case SCAN_NORM:
            if (c == 0x1b)
                t->scan_state = SCAN_ESC;
            break;
        case SCAN_ESC:
            if (c == 'P')
                t->scan_state = SCAN_DCS;
            else if (c == ']' || c == '^' || c == '_' || c == 'X')
                t->scan_state = SCAN_STR;
            else
                t->scan_state = SCAN_NORM;
            break;
        case SCAN_STR:
            if (c == 0x1b)
                t->scan_state = SCAN_STR_ESC;
            else if (c == 0x07) /* BEL ends OSC */
                t->scan_state = SCAN_NORM;
            break;
        case SCAN_STR_ESC:
            t->scan_state = (c == '\\') ? SCAN_NORM : SCAN_STR;
            break;
        case SCAN_DCS:
            if (c == 0x1b)
                t->scan_state = SCAN_DCS_ESC;
            break;
        case SCAN_DCS_ESC:
            if (c == '\\') {
                t->scan_state = SCAN_NORM;
                vterm_input_write(t->vt, buf + seg, i + 1 - seg);
                apply_pending_advance(t);
                seg = i + 1;
            } else {
                t->scan_state = SCAN_DCS;
            }
            break;
        }
    }
    if (seg < len)
        vterm_input_write(t->vt, buf + seg, len - seg);
    vterm_screen_flush_damage(t->screen);
    if (t->scroll_on_output)
        snap_to_bottom(t);
}

/* Classify the child's SIGWINCH redraw style from the first
 * output after a TIOCSWINSZ, and pick the reflow cursor model
 * that style expects (see vterm_screen_set_cursor_line_start_
 * on_resize).  Classic readline clears the previous prompt
 * layout upwards: CR ESC[K CR ...  Newer readline redraws with
 * a bare CR ESC[K + prompt, no cursor-up and no second CR --
 * verified from a diagnostic log on a real machine, where every
 * redraw was exactly that and the segment-offset cursor left a
 * fresh prompt copy below the real one on every grow.  The two
 * styles need incompatible cursor placement, so observe and
 * adapt; reclassify on every winsize, so exec'ing a different
 * shell re-teaches it.  Anything that does not start with the
 * readline signature leaves the current model alone. */
static void classify_redraw(KtTerm *t, const char *buf, size_t len)
{
    static const char sig[] = "\r\x1b[K";
    for (size_t i = 0; i < len && t->redraw_scan >= 0; i++) {
        unsigned char c = (unsigned char)buf[i];
        if (t->redraw_scan < 4) {
            if (c != (unsigned char)sig[t->redraw_scan]) {
                t->redraw_scan = -1;
                return;
            }
            t->redraw_scan++;
        } else {
            /* Byte after CR ESC[K: a second CR is the classic
             * clear-upwards redraw; anything else (OSC title,
             * SGR, prompt text) is the bare redraw. */
            if (!t->altscreen)
                vterm_screen_set_cursor_line_start_on_resize(
                    t->screen, c != '\r');
            t->redraw_scan = -1;
            return;
        }
    }
}

static gboolean on_pty_readable(GIOChannel *chan, GIOCondition cond,
                                gpointer user)
{
    KtTerm *t = user;
    char buf[65536];
    gsize n = 0;
    GError *err = NULL;
    GIOStatus st = g_io_channel_read_chars(chan, buf, sizeof(buf), &n, &err);
    if (st == G_IO_STATUS_NORMAL && n > 0) {
        classify_redraw(t, buf, n);
        feed_bytes(t, buf, n);
    }
    g_clear_error(&err);
    if (cond & (G_IO_HUP | G_IO_ERR)) {
        t->pty_watch = 0;
        return FALSE;
    }
    return TRUE;
}

static void on_child_watch(GPid pid, gint status, gpointer user)
{
    KtTerm *t = user;
    (void)pid; (void)status;
    t->child_pid = 0;
    g_signal_emit(t, signals[SIG_CHILD_EXITED], 0);
    g_object_unref(t); /* the ref taken in kt_term_spawn */
}

/* ---------- rendering ---------- */

static void cell_colors(KtTerm *t, const VTermScreenCell *cell, int selected,
                        double fg[3], double bg[3], int *bg_is_default)
{
    /* libvterm folds DEC reverse video (?5) into attrs.reverse
     * already (screen.c get_cell), so attrs.reverse alone decides
     * the fg/bg swap -- XORing reverse_video again here cancelled
     * ?5 out entirely.  The shown background is the screen's
     * default background (the one opacity applies to) when the
     * cell's own pen did not ask for reverse (attrs.reverse ==
     * reverse_video) and the colour that lands in the background
     * is the default one -- under ?5 that is the default fg. */
    *bg_is_default = !selected &&
                     cell->attrs.reverse == t->reverse_video &&
                     (t->reverse_video
                          ? VTERM_COLOR_IS_DEFAULT_FG(&cell->fg)
                          : VTERM_COLOR_IS_DEFAULT_BG(&cell->bg));
    VTermColor f = cell->fg, b = cell->bg;
    /* Selection is reverse video, like VTE's default (the config
     * has no selection colours of its own). */
    int rev = cell->attrs.reverse ^ selected;
    if (rev) {
        VTermColor tmp = f;
        f = b;
        b = tmp;
    }
    vterm_screen_convert_color_to_rgb(t->screen, &f);
    vterm_screen_convert_color_to_rgb(t->screen, &b);
    fg[0] = f.rgb.red / 255.0;
    fg[1] = f.rgb.green / 255.0;
    fg[2] = f.rgb.blue / 255.0;
    bg[0] = b.rgb.red / 255.0;
    bg[1] = b.rgb.green / 255.0;
    bg[2] = b.rgb.blue / 255.0;
}

/* The cell shown at view row `vrow`, column `col`, or NULL. */
static const VTermScreenCell *view_cell(KtTerm *t, int vrow, int col,
                                        VTermScreenCell *scratch)
{
    long abs_line = (t->sb_total - t->scroll_off) + vrow;
    long screen_top = t->sb_total;
    if (abs_line < screen_top) {
        long idx = abs_line - (t->sb_total - t->sb_count);
        if (idx < 0 || idx >= t->sb_count)
            return NULL;
        SbLine *line = sb_at(t, (int)idx);
        if (col >= line->len)
            return NULL; /* trimmed padding */
        *scratch = line->cells[col];
        scratch->attrs.reverse ^=
            line->reverse_video ^ t->reverse_video;
        return scratch;
    }
    int row = (int)(abs_line - screen_top);
    if (row >= t->rows)
        return NULL;
    if (!vterm_screen_get_cell(t->screen, (VTermPos){row, col}, scratch))
        return NULL;
    return scratch;
}

static int same_style(const VTermScreenCell *a, const VTermScreenCell *b)
{
    return vterm_color_is_equal(&a->fg, &b->fg) &&
           vterm_color_is_equal(&a->bg, &b->bg) &&
           a->attrs.bold == b->attrs.bold &&
           a->attrs.italic == b->attrs.italic &&
           a->attrs.underline == b->attrs.underline &&
           a->attrs.reverse == b->attrs.reverse &&
           a->attrs.strike == b->attrs.strike &&
           a->attrs.conceal == b->attrs.conceal;
}

static void draw_row(KtTerm *t, cairo_t *cr, int vrow)
{
    /* Selected column range on this row, if any. */
    long abs_line = (t->sb_total - t->scroll_off) + vrow;
    int sel_c0 = -1, sel_c1 = -1;
    if (t->sel_active && abs_line >= t->sel_start.line &&
        abs_line <= t->sel_end.line) {
        sel_c0 = abs_line == t->sel_start.line ? t->sel_start.col : 0;
        sel_c1 = abs_line == t->sel_end.line ? t->sel_end.col : t->cols;
    }
    /* Hovered URL match on this row: underlined after the runs,
     * in the foreground colour, like VTE's match highlight. */
    int hov_c0 = -1, hov_c1 = -1;
    if (t->hover_valid && abs_line >= t->hover_start.line &&
        abs_line <= t->hover_end.line) {
        hov_c0 = abs_line == t->hover_start.line ? t->hover_start.col : 0;
        hov_c1 = abs_line == t->hover_end.line ? t->hover_end.col : t->cols;
        hov_c0 = CLAMP(hov_c0, 0, t->cols);
        hov_c1 = CLAMP(hov_c1, hov_c0, t->cols);
    }
    int col = 0;
    while (col < t->cols) {
        int selected = col >= sel_c0 && col < sel_c1;
        VTermScreenCell scratch;
        const VTermScreenCell *first = view_cell(t, vrow, col, &scratch);
        if (!first) {
            if (!selected) {
                col++;
                continue;
            }
            /* Selected padding past the trimmed line end still
             * highlights (line/all selection to the grid edge). */
            memset(&scratch, 0, sizeof(scratch));
            scratch.width = 1;
            scratch.fg.type = VTERM_COLOR_DEFAULT_FG;
            scratch.bg.type = VTERM_COLOR_DEFAULT_BG;
            first = &scratch;
        }
        VTermScreenCell style = *first;
        GString *text = g_string_new(NULL);
        int run_cols = 0;
        int c = col;
        while (c < t->cols) {
            if ((c >= sel_c0 && c < sel_c1) != selected)
                break;
            VTermScreenCell sc2;
            const VTermScreenCell *cell = view_cell(t, vrow, c, &sc2);
            if (!cell) {
                if (!selected)
                    break;
                memset(&sc2, 0, sizeof(sc2));
                sc2.width = 1;
                sc2.fg.type = VTERM_COLOR_DEFAULT_FG;
                sc2.bg.type = VTERM_COLOR_DEFAULT_BG;
                cell = &sc2;
            }
            if (!same_style(&style, cell))
                break;
            if (cell->chars[0] == 0 || cell->chars[0] == 0xffffffff ||
                style.attrs.conceal) {
                /* continuation of a wide char, or hidden text: pad
                 * with a space so the run keeps cell alignment */
                g_string_append_c(text, ' ');
            } else {
                for (int i = 0; i < VTERM_MAX_CHARS_PER_CELL && cell->chars[i];
                     i++) {
                    char utf8[8];
                    if (!g_unichar_validate((gunichar)cell->chars[i]))
                        continue;
                    int n = g_unichar_to_utf8((gunichar)cell->chars[i], utf8);
                    g_string_append_len(text, utf8, n);
                }
            }
            run_cols++;
            c++;
        }

        double fg[3], bg[3];
        int bg_is_default;
        cell_colors(t, &style, selected, fg, bg, &bg_is_default);
        int x = col * t->cell_w;
        int y = vrow * t->cell_h;
        int w = run_cols * t->cell_w;
        /* Default-background runs are already painted, at the
         * configured alpha, by on_expose's base fill; painting them
         * again would stack alpha.  Explicit backgrounds (and
         * reversed cells) are opaque, as with VTE. */
        if (!bg_is_default) {
            cairo_set_source_rgb(cr, bg[0], bg[1], bg[2]);
            cairo_rectangle(cr, x, y, w, t->cell_h);
            cairo_fill(cr);
        }

        if (text->len > 0) {
            PangoLayout *layout = pango_cairo_create_layout(cr);
            int fi = (style.attrs.bold ? 1 : 0) |
                     (style.attrs.italic ? 2 : 0);
            pango_layout_set_font_description(layout, t->fonts[fi]);
            pango_layout_set_text(layout, text->str, (int)text->len);
            cairo_save(cr);
            cairo_rectangle(cr, x, y, w, t->cell_h);
            cairo_clip(cr);
            cairo_set_source_rgb(cr, fg[0], fg[1], fg[2]);
            cairo_move_to(cr, x, y);
            pango_cairo_show_layout(cr, layout);
            cairo_restore(cr);
            g_object_unref(layout);
        }
        if (style.attrs.underline) {
            cairo_set_source_rgb(cr, fg[0], fg[1], fg[2]);
            int uy = y + t->ascent + 2;
            cairo_rectangle(cr, x, uy, w, 1);
            cairo_fill(cr);
            if (style.attrs.underline == VTERM_UNDERLINE_DOUBLE) {
                cairo_rectangle(cr, x, uy + 2, w, 1);
                cairo_fill(cr);
            }
        }
        if (style.attrs.strike) {
            cairo_set_source_rgb(cr, fg[0], fg[1], fg[2]);
            cairo_rectangle(cr, x, y + t->cell_h / 2, w, 1);
            cairo_fill(cr);
        }
        g_string_free(text, TRUE);
        col += run_cols > 0 ? run_cols : 1;
    }
    if (hov_c1 > hov_c0) {
        const GdkColor *fgc = t->reverse_video ? &t->bg : &t->fg;
        cairo_set_source_rgb(cr, fgc->red / 65535.0,
                             fgc->green / 65535.0,
                             fgc->blue / 65535.0);
        cairo_rectangle(cr, hov_c0 * t->cell_w,
                        vrow * t->cell_h + t->ascent + 2,
                        (hov_c1 - hov_c0) * t->cell_w, 1);
        cairo_fill(cr);
    }
}

static gboolean cursor_blinking(KtTerm *t)
{
    if (!t->cursor_blink_cfg)
        return FALSE;
    return t->cursor_blink_prop < 0 || t->cursor_blink_prop;
}

static void draw_cursor(KtTerm *t, cairo_t *cr)
{
    if (!t->cursor_visible || t->scroll_off > 0)
        return;
    /* Blink even unfocused: the preferences dialog steals focus, and
     * its live preview must show blink/shape changes right away. */
    if (cursor_blinking(t) && !t->blink_on)
        return;
    VTermPos pos;
    vterm_state_get_cursorpos(t->state, &pos);
    if (t->preedit)
        preedit_cursor_pos(t, &pos.row, &pos.col);
    int x = pos.col * t->cell_w;
    int y = pos.row * t->cell_h;
    double r = t->cursor_color.red / 65535.0;
    double g = t->cursor_color.green / 65535.0;
    double b = t->cursor_color.blue / 65535.0;
    /* The program's DECSCUSR shape wins over the configured one. */
    int shape = t->cursor_shape_cfg;
    if (t->cursor_shape_prop == VTERM_PROP_CURSORSHAPE_BLOCK)
        shape = KT_CURSOR_SHAPE_BLOCK;
    else if (t->cursor_shape_prop == VTERM_PROP_CURSORSHAPE_UNDERLINE)
        shape = KT_CURSOR_SHAPE_UNDERLINE;
    else if (t->cursor_shape_prop == VTERM_PROP_CURSORSHAPE_BAR_LEFT)
        shape = KT_CURSOR_SHAPE_IBEAM;
    if (!t->focused && shape == KT_CURSOR_SHAPE_BLOCK) {
        /* Hollow block when unfocused; underline/I-beam already read
         * as unfocused enough, and drawing them as-is keeps the
         * preferences preview honest while the dialog has focus. */
        cairo_set_source_rgb(cr, r, g, b);
        cairo_set_line_width(cr, 1.0);
        cairo_rectangle(cr, x + 0.5, y + 0.5, t->cell_w - 1, t->cell_h - 1);
        cairo_stroke(cr);
        return;
    }
    cairo_set_source_rgba(cr, r, g, b, 0.9);
    switch (shape) {
    case KT_CURSOR_SHAPE_UNDERLINE:
        cairo_rectangle(cr, x, y + t->cell_h - 2, t->cell_w, 2);
        break;
    case KT_CURSOR_SHAPE_IBEAM:
        cairo_rectangle(cr, x, y, 2, t->cell_h);
        break;
    default: /* block: translucent so the glyph shows through */
        cairo_set_source_rgba(cr, r, g, b, 0.45);
        cairo_rectangle(cr, x, y, t->cell_w, t->cell_h);
        break;
    }
    cairo_fill(cr);
}

static gboolean on_expose(GtkWidget *widget, GdkEventExpose *ev, gpointer user)
{
    KtTerm *t = user;
    cairo_t *cr = gdk_cairo_create(gtk_widget_get_window(widget));
    cairo_rectangle(cr, ev->area.x, ev->area.y, ev->area.width,
                    ev->area.height);
    cairo_clip(cr);
    /* Default background at the configured alpha.  SOURCE, not
     * OVER: the clip must end up with exactly this alpha, whatever
     * was painted there before (the double buffer, the theme). */
    const GdkColor *bg = t->reverse_video ? &t->fg : &t->bg;
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_rgba(cr, bg->red / 65535.0, bg->green / 65535.0,
                          bg->blue / 65535.0, bg_alpha(t));
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

    int row0 = ev->area.y / t->cell_h;
    int row1 = (ev->area.y + ev->area.height + t->cell_h - 1) / t->cell_h;
    if (row1 > t->rows)
        row1 = t->rows;
    for (int r = row0; r < row1; r++)
        draw_row(t, cr, r);

    /* sixel images, anchored to absolute lines */
    long view_top_abs = t->sb_total - t->scroll_off;
    for (GList *l = t->images; l; l = l->next) {
        KtImage *im = l->data;
        if (im->altscreen != t->altscreen)
            continue;
        int y = (int)(im->anchor_abs - view_top_abs) * t->cell_h;
        if (y + im->h < 0 || y > t->rows * t->cell_h)
            continue;
        cairo_set_source_surface(cr, im->surf, im->col * t->cell_w, y);
        cairo_rectangle(cr, im->col * t->cell_w, y, im->w, im->h);
        cairo_fill(cr);
    }

    draw_preedit(t, cr);
    draw_cursor(t, cr);
    cairo_destroy(cr);
    return TRUE;
}

static gboolean on_blink(gpointer user)
{
    KtTerm *t = user;
    if (cursor_blinking(t)) {
        t->blink_on = !t->blink_on;
        queue_cursor(t);
    }
    return TRUE;
}

/* ---------- selection ----------
 * Mouse selection over scrollback + screen in absolute line
 * coordinates (SelPos), like VTE: drag selects, double-click a
 * word (word_chars from the config), triple-click a logical line,
 * Shift+click extends, the result feeds the PRIMARY clipboard and
 * Ctrl+Shift+C / menu Copy feed CLIPBOARD.  When the program asked
 * for mouse reporting, plain drags go to it and Shift+drag selects
 * locally, as in other terminals. */

static long sel_abs_top(KtTerm *t) { return t->sb_total - t->sb_count; }
static long sel_abs_bottom(KtTerm *t) { return t->sb_total + t->rows; }

static int sel_line_cols(KtTerm *t, long abs_line)
{
    if (abs_line < t->sb_total) {
        long idx = abs_line - sel_abs_top(t);
        if (idx < 0 || idx >= t->sb_count)
            return t->cols;
        return sb_at(t, (int)idx)->cols;
    }
    return t->cols;
}

static const VTermScreenCell *sel_cell(KtTerm *t, long abs_line, int col,
                                       VTermScreenCell *scratch)
{
    if (abs_line < t->sb_total) {
        long idx = abs_line - sel_abs_top(t);
        if (idx < 0 || idx >= t->sb_count)
            return NULL;
        SbLine *line = sb_at(t, (int)idx);
        if (col < 0 || col >= line->len)
            return NULL;
        *scratch = line->cells[col];
        return scratch;
    }
    int row = (int)(abs_line - t->sb_total);
    if (row < 0 || row >= t->rows || col < 0 || col >= t->cols)
        return NULL;
    if (!vterm_screen_get_cell(t->screen, (VTermPos){row, col}, scratch))
        return NULL;
    return scratch;
}

/* Does abs_line flow into the next line (wrap, not newline)? */
static gboolean sel_line_wraps(KtTerm *t, long abs_line)
{
    if (abs_line < t->sb_total) {
        long idx = abs_line - sel_abs_top(t);
        if (idx < 0 || idx >= t->sb_count)
            return FALSE;
        return sb_at(t, (int)idx)->wraps;
    }
    int row = (int)(abs_line - t->sb_total);
    if (row < 0 || row + 1 >= t->rows)
        return FALSE;
    const VTermLineInfo *info = vterm_state_get_lineinfo(t->state, row + 1);
    return info && info->continuation;
}

static int sel_pos_cmp(SelPos a, SelPos b)
{
    if (a.line != b.line)
        return a.line < b.line ? -1 : 1;
    return a.col - b.col;
}

static SelPos sel_pos_clamp(KtTerm *t, SelPos p)
{
    p.line = CLAMP(p.line, sel_abs_top(t), sel_abs_bottom(t) - 1);
    p.col = CLAMP(p.col, 0, sel_line_cols(t, p.line));
    return p;
}

static void clear_selection(KtTerm *t)
{
    if (!t->sel_active)
        return;
    t->sel_active = FALSE;
    t->sel_dragging = FALSE;
    if (t->sel_autoscroll_id) {
        g_source_remove(t->sel_autoscroll_id);
        t->sel_autoscroll_id = 0;
    }
    if (t->sb_rewrap_id) {
        g_source_remove(t->sb_rewrap_id);
        t->sb_rewrap_id = 0;
    }
    gtk_widget_queue_draw(GTK_WIDGET(t));
}

/* Oldest lines were evicted: clamp, or drop a selection that
 * scrolled entirely out of the scrollback. */
static void sel_clamp_after_evict(KtTerm *t)
{
    long top = sel_abs_top(t);
    if (t->search_valid) {
        if (t->search_end.line < top)
            t->search_valid = FALSE;
        else if (t->search_start.line < top) {
            t->search_start.line = top;
            t->search_start.col = 0;
        }
    }
    if (!t->sel_active)
        return;
    if (t->sel_end.line < top) {
        clear_selection(t);
        return;
    }
    if (t->sel_start.line < top) {
        t->sel_start.line = top;
        t->sel_start.col = 0;
    }
    if (t->sel_anchor_start.line < top) {
        t->sel_anchor_start.line = top;
        t->sel_anchor_start.col = 0;
    }
    if (t->sel_anchor_end.line < top) {
        t->sel_anchor_end.line = top;
        t->sel_anchor_end.col = 0;
    }
}

static gboolean sel_has(KtTerm *t)
{
    return t->sel_active && sel_pos_cmp(t->sel_start, t->sel_end) != 0;
}

/* Extract the selected text: wide chars once (continuation cells
 * skipped), combining chars kept, trailing padding trimmed per
 * line, wrapped lines joined without a newline. */
static char *sel_extract_text(KtTerm *t)
{
    if (!sel_has(t))
        return NULL;
    GString *out = g_string_new(NULL);
    for (long line = t->sel_start.line; line <= t->sel_end.line; line++) {
        int cols = sel_line_cols(t, line);
        int c0 = line == t->sel_start.line ? t->sel_start.col : 0;
        int c1 = line == t->sel_end.line ? t->sel_end.col : cols;
        c0 = CLAMP(c0, 0, cols);
        c1 = CLAMP(c1, c0, cols);
        GString *seg = g_string_new(NULL);
        for (int c = c0; c < c1; c++) {
            VTermScreenCell scratch;
            const VTermScreenCell *cell = sel_cell(t, line, c, &scratch);
            if (!cell || cell->chars[0] == 0) {
                g_string_append_c(seg, ' ');
                continue;
            }
            if (cell->chars[0] == 0xffffffff)
                continue; /* wide-char continuation */
            for (int i = 0; i < VTERM_MAX_CHARS_PER_CELL && cell->chars[i];
                 i++) {
                char utf8[8];
                if (!g_unichar_validate((gunichar)cell->chars[i]))
                    continue;
                int n = g_unichar_to_utf8((gunichar)cell->chars[i], utf8);
                g_string_append_len(seg, utf8, n);
            }
        }
        while (seg->len > 0 && seg->str[seg->len - 1] == ' ')
            g_string_truncate(seg, seg->len - 1);
        g_string_append(out, seg->str);
        g_string_free(seg, TRUE);
        if (line < t->sel_end.line && !sel_line_wraps(t, line))
            g_string_append_c(out, '\n');
    }
    /* No leading/trailing blank lines: select-all spans the whole
     * scrollback and screen, blanks included. */
    while (out->len > 0 && out->str[0] == '\n')
        g_string_erase(out, 0, 1);
    while (out->len > 0 && out->str[out->len - 1] == '\n')
        g_string_truncate(out, out->len - 1);
    return g_string_free(out, FALSE);
}

static void sel_set_clipboard(KtTerm *t, GdkAtom atom)
{
    char *text = sel_extract_text(t);
    if (text && *text)
        gtk_clipboard_set_text(gtk_clipboard_get(atom), text, -1);
    g_free(text);
}

void kt_term_copy_clipboard(KtTerm *t)
{
    sel_set_clipboard(t, GDK_SELECTION_CLIPBOARD);
}

gboolean kt_term_get_has_selection(KtTerm *t)
{
    return sel_has(t);
}

void kt_term_select_all(KtTerm *t)
{
    t->sel_mode = 0;
    t->sel_anchor_start = (SelPos){sel_abs_top(t), 0};
    long last = sel_abs_bottom(t) - 1;
    t->sel_anchor_end = (SelPos){last, sel_line_cols(t, last)};
    t->sel_start = t->sel_anchor_start;
    t->sel_end = t->sel_anchor_end;
    t->sel_active = TRUE;
    sel_set_clipboard(t, GDK_SELECTION_PRIMARY);
    gtk_widget_queue_draw(GTK_WIDGET(t));
}

void kt_term_select_none(KtTerm *t)
{
    clear_selection(t);
}

/* Word characters: the config string mixes ranges ("A-Z") and
 * literal punctuation, VTE-style.  Non-ASCII alphanumerics also
 * count as word characters. */
static gboolean sel_is_word_char(KtTerm *t, gunichar uc)
{
    if (uc > 0x20 && g_unichar_isalnum(uc))
        return TRUE;
    if (uc >= 0x80 || !t->word_chars)
        return FALSE;
    const char *s = t->word_chars;
    for (int i = 0; s[i]; i++) {
        if (s[i + 1] == '-' && s[i + 2]) {
            if (uc >= (gunichar)s[i] && uc <= (gunichar)s[i + 2])
                return TRUE;
            i += 2;
        } else if (uc == (gunichar)s[i]) {
            return TRUE;
        }
    }
    return FALSE;
}

/* 0 blank, 1 word, 2 other punctuation */
static int sel_char_class(KtTerm *t, long line, int col)
{
    VTermScreenCell scratch;
    const VTermScreenCell *cell = sel_cell(t, line, col, &scratch);
    if (!cell || cell->chars[0] == 0)
        return 0;
    if (cell->chars[0] == 0xffffffff) /* wide continuation: main cell */
        return col > 0 ? sel_char_class(t, line, col - 1) : 0;
    if (cell->chars[0] == ' ')
        return 0;
    return sel_is_word_char(t, (gunichar)cell->chars[0]) ? 1 : 2;
}

/* Step one cell in flow order across wrapped segments; returns
 * FALSE at the ends of the logical line. */
static gboolean sel_step(KtTerm *t, SelPos *p, int dir)
{
    if (dir > 0) {
        if (p->col + 1 < sel_line_cols(t, p->line)) {
            p->col++;
            return TRUE;
        }
        if (sel_line_wraps(t, p->line) &&
            p->line + 1 < sel_abs_bottom(t)) {
            p->line++;
            p->col = 0;
            return TRUE;
        }
        return FALSE;
    }
    if (p->col > 0) {
        p->col--;
        return TRUE;
    }
    if (p->line > sel_abs_top(t) && sel_line_wraps(t, p->line - 1)) {
        p->line--;
        p->col = sel_line_cols(t, p->line) - 1;
        return TRUE;
    }
    return FALSE;
}

static void sel_word_range(KtTerm *t, long line, int col,
                           SelPos *start, SelPos *end)
{
    col = CLAMP(col, 0, sel_line_cols(t, line) - 1);
    int cls = sel_char_class(t, line, col);
    SelPos p = {line, col};
    while (sel_step(t, &p, -1)) {
        if (sel_char_class(t, p.line, p.col) != cls) {
            sel_step(t, &p, 1);
            break;
        }
    }
    *start = p;
    p = (SelPos){line, col};
    for (;;) {
        SelPos next = p;
        if (!sel_step(t, &next, 1))
            break;
        if (sel_char_class(t, next.line, next.col) != cls)
            break;
        p = next;
    }
    /* End is exclusive, past a wide char's continuation cell. */
    VTermScreenCell scratch;
    const VTermScreenCell *cell = sel_cell(t, p.line, p.col, &scratch);
    int w = cell && cell->width > 1 ? cell->width : 1;
    end->line = p.line;
    end->col = MIN(p.col + w, sel_line_cols(t, p.line));
}

static void sel_line_range(KtTerm *t, long line, SelPos *start, SelPos *end)
{
    long first = line, last = line;
    while (first > sel_abs_top(t) && sel_line_wraps(t, first - 1))
        first--;
    while (last + 1 < sel_abs_bottom(t) && sel_line_wraps(t, last))
        last++;
    *start = (SelPos){first, 0};
    *end = (SelPos){last, sel_line_cols(t, last)};
}

/* Union of the anchor range with the range/point under the mouse,
 * per selection mode. */
static void sel_update_to(KtTerm *t, SelPos cur, int cur_col_cell)
{
    SelPos cs, ce;
    if (t->sel_mode == 1)
        sel_word_range(t, cur.line, cur_col_cell, &cs, &ce);
    else if (t->sel_mode == 2)
        sel_line_range(t, cur.line, &cs, &ce);
    else
        cs = ce = cur;
    t->sel_start = sel_pos_cmp(t->sel_anchor_start, cs) < 0
                       ? t->sel_anchor_start
                       : cs;
    t->sel_end = sel_pos_cmp(t->sel_anchor_end, ce) > 0
                     ? t->sel_anchor_end
                     : ce;
    t->sel_start = sel_pos_clamp(t, t->sel_start);
    t->sel_end = sel_pos_clamp(t, t->sel_end);
    t->sel_active = TRUE;
    gtk_widget_queue_draw(GTK_WIDGET(t));
}

/* Mouse coordinates to a selection boundary / cell.  The row is
 * clamped to the view; autoscroll moves the view under a drag
 * that leaves the widget. */
static SelPos sel_pos_at(KtTerm *t, double x, double y, int *col_cell)
{
    int vrow = CLAMP((int)(y / t->cell_h), 0, t->rows - 1);
    if (y < 0)
        vrow = 0;
    long line = (t->sb_total - t->scroll_off) + vrow;
    int cols = sel_line_cols(t, line);
    int boundary = (int)((x + t->cell_w / 2) / t->cell_w);
    if (x < 0)
        boundary = 0;
    if (col_cell)
        *col_cell = CLAMP((int)(x / t->cell_w), 0, cols - 1);
    return (SelPos){line, CLAMP(boundary, 0, cols)};
}

static gboolean sel_autoscroll_tick(gpointer user)
{
    KtTerm *t = user;
    if (!t->sel_dragging) {
        t->sel_autoscroll_id = 0;
        return FALSE;
    }
    set_scroll_off(t, t->scroll_off + t->sel_autoscroll_dir);
    int col_cell;
    SelPos cur = sel_pos_at(t, t->sel_last_x, t->sel_last_y, &col_cell);
    sel_update_to(t, cur, col_cell);
    return TRUE;
}

static void sel_autoscroll_update(KtTerm *t, double y)
{
    GtkAllocation alloc;
    gtk_widget_get_allocation(GTK_WIDGET(t), &alloc);
    int dir = y < 0 ? 1 : y >= alloc.height ? -1 : 0;
    if (dir == 0 || !t->sel_dragging) {
        if (t->sel_autoscroll_id) {
            g_source_remove(t->sel_autoscroll_id);
            t->sel_autoscroll_id = 0;
        }
        return;
    }
    t->sel_autoscroll_dir = dir;
    if (!t->sel_autoscroll_id)
        t->sel_autoscroll_id = g_timeout_add(50, sel_autoscroll_tick, t);
}

/* ---------- input ---------- */

static VTermModifier mods_from_state(guint state)
{
    VTermModifier m = VTERM_MOD_NONE;
    if (state & GDK_SHIFT_MASK)
        m |= VTERM_MOD_SHIFT;
    if (state & GDK_MOD1_MASK)
        m |= VTERM_MOD_ALT;
    if (state & GDK_CONTROL_MASK)
        m |= VTERM_MOD_CTRL;
    return m;
}

static void hide_mouse(KtTerm *t)
{
    GdkWindow *win = gtk_widget_get_window(GTK_WIDGET(t));
    if (!win || t->mouse_hidden)
        return;
    static GdkCursor *blank;
    if (!blank) {
        char bits[1] = { 0 };
        GdkPixmap *pm = gdk_bitmap_create_from_data(NULL, bits, 1, 1);
        GdkColor black = { 0, 0, 0, 0 };
        blank = gdk_cursor_new_from_pixmap(pm, pm, &black, &black, 0, 0);
        g_object_unref(pm);
    }
    gdk_window_set_cursor(win, blank);
    t->mouse_hidden = TRUE;
}

static void show_mouse(KtTerm *t)
{
    GdkWindow *win = gtk_widget_get_window(GTK_WIDGET(t));
    if (win && t->mouse_hidden) {
        GdkCursor *cur = NULL;
        if (t->hover_valid)
            cur = gdk_cursor_new_for_display(
                gdk_window_get_display(win), t->match_cursor);
        gdk_window_set_cursor(win, cur);
        if (cur)
            gdk_cursor_unref(cur);
    }
    t->mouse_hidden = FALSE;
}

static void paste_atom(KtTerm *t, GdkAtom atom)
{
    char *text = gtk_clipboard_wait_for_text(gtk_clipboard_get(atom));
    if (!text)
        return;
    clear_selection(t);
    if (t->scroll_on_keystroke)
        snap_to_bottom(t);
    vterm_keyboard_start_paste(t->vt);
    /* Terminals send CR for newlines in pasted text. */
    for (char *p = text; *p; p++)
        if (*p == '\n')
            *p = '\r';
    pty_write(t, text, strlen(text));
    vterm_keyboard_end_paste(t->vt);
    g_free(text);
}

void kt_term_paste_clipboard(KtTerm *t)
{
    paste_atom(t, GDK_SELECTION_CLIPBOARD);
}

static gboolean on_key_press(GtkWidget *widget, GdkEventKey *ev, gpointer user)
{
    KtTerm *t = user;
    (void)widget;
    guint kv = ev->keyval;
    VTermModifier mod = mods_from_state(ev->state);

    /* Scrollback keys.  (Ctrl+Shift+PgUp/PgDn reorder tabs and are
     * handled by the window before this ever runs.) */
    if ((ev->state & (GDK_SHIFT_MASK | GDK_CONTROL_MASK)) == GDK_SHIFT_MASK) {
        int page = t->rows > 2 ? t->rows - 2 : 1;
        if (kv == GDK_KEY_Page_Up || kv == GDK_KEY_KP_Page_Up) {
            set_scroll_off(t, t->scroll_off + page);
            return TRUE;
        }
        if (kv == GDK_KEY_Page_Down || kv == GDK_KEY_KP_Page_Down) {
            set_scroll_off(t, t->scroll_off - page);
            return TRUE;
        }
    }

    /* IME before everything else: dead keys, compose and real IMs
     * consume what they need (including Ctrl+Shift+U hex input and
     * an IM's own toggle), commit through on_im_commit, and let
     * the rest through.  Plain text commits inside this call, so
     * it must not also fall through to the unichar path below. */
    t->im_committed = FALSE;
    gboolean had_preedit = t->preedit != NULL;
    if (t->im && gtk_im_context_filter_keypress(t->im, ev))
        return TRUE;
    /* The simple context commits hex input on Return but reports
     * the key unconsumed; without this the Return would also be
     * typed, executing the command the composition just finished. */
    if (had_preedit && t->im_committed)
        return TRUE;

    VTermKey key = VTERM_KEY_NONE;
    switch (kv) {
    case GDK_KEY_Return: case GDK_KEY_KP_Enter: key = VTERM_KEY_ENTER; break;
    case GDK_KEY_Tab: case GDK_KEY_ISO_Left_Tab: key = VTERM_KEY_TAB; break;
    case GDK_KEY_BackSpace: key = VTERM_KEY_BACKSPACE; break;
    case GDK_KEY_Escape: key = VTERM_KEY_ESCAPE; break;
    case GDK_KEY_Up: case GDK_KEY_KP_Up: key = VTERM_KEY_UP; break;
    case GDK_KEY_Down: case GDK_KEY_KP_Down: key = VTERM_KEY_DOWN; break;
    case GDK_KEY_Left: case GDK_KEY_KP_Left: key = VTERM_KEY_LEFT; break;
    case GDK_KEY_Right: case GDK_KEY_KP_Right: key = VTERM_KEY_RIGHT; break;
    case GDK_KEY_Insert: case GDK_KEY_KP_Insert: key = VTERM_KEY_INS; break;
    case GDK_KEY_Delete: case GDK_KEY_KP_Delete: key = VTERM_KEY_DEL; break;
    case GDK_KEY_Home: case GDK_KEY_KP_Home: key = VTERM_KEY_HOME; break;
    case GDK_KEY_End: case GDK_KEY_KP_End: key = VTERM_KEY_END; break;
    case GDK_KEY_Page_Up: case GDK_KEY_KP_Page_Up:
        key = VTERM_KEY_PAGEUP; break;
    case GDK_KEY_Page_Down: case GDK_KEY_KP_Page_Down:
        key = VTERM_KEY_PAGEDOWN; break;
    default: break;
    }
    if (kv >= GDK_KEY_F1 && kv <= GDK_KEY_F35)
        key = VTERM_KEY_FUNCTION((int)(kv - GDK_KEY_F1) + 1);

    gunichar uc = gdk_keyval_to_unicode(kv);
    if (key == VTERM_KEY_NONE && uc < 0x20 &&
        !(uc > 0 && (mod & VTERM_MOD_CTRL)))
        return FALSE; /* modifier-only and friends: not ours */

    note_typing(t);
    if (key != VTERM_KEY_NONE) {
        vterm_keyboard_key(t->vt, key, mod);
        return TRUE;
    }
    if (uc >= 0x20 && uc != 0x7f) {
        vterm_keyboard_unichar(t->vt, uc, mod);
        return TRUE;
    }
    /* Ctrl+@, Ctrl+[, Ctrl+\, Ctrl+], Ctrl+^, Ctrl+_ arrive as
     * control codes from GDK; hand libvterm the base char. */
    vterm_keyboard_unichar(t->vt, uc + 0x40, mod);
    return TRUE;
}

/* Some IMs act on key release; the terminal itself does not. */
static gboolean on_key_release(GtkWidget *widget, GdkEventKey *ev,
                               gpointer user)
{
    (void)widget;
    KtTerm *t = user;
    return t->im && gtk_im_context_filter_keypress(t->im, ev);
}

static void mouse_at(KtTerm *t, double x, double y, guint state)
{
    int col = (int)(x / t->cell_w);
    int row = (int)(y / t->cell_h);
    col = CLAMP(col, 0, t->cols - 1);
    row = CLAMP(row, 0, t->rows - 1);
    vterm_mouse_move(t->vt, row, col, mods_from_state(state));
}

static gboolean on_button(GtkWidget *widget, GdkEventButton *ev, gpointer user)
{
    KtTerm *t = user;
    gboolean shift = (ev->state & GDK_SHIFT_MASK) != 0;
    gboolean reporting = t->mouse_mode != VTERM_PROP_MOUSE_NONE && !shift;
    if (ev->type == GDK_BUTTON_PRESS ||
        ev->type == GDK_2BUTTON_PRESS || ev->type == GDK_3BUTTON_PRESS) {
        gtk_widget_grab_focus(widget);
        show_mouse(t);
    }
    /* Button 3 is kiterm's context menu and Ctrl+button 1 is the URL
     * click (kt_tab.c, connected after this): never report those to
     * the program, even when it asked for mouse reporting. */
    if (ev->button == 3 || (ev->button == 1 && (ev->state & GDK_CONTROL_MASK)))
        return FALSE;

    /* A local drag ends locally even if Shift came up first. */
    if (ev->button == 1 && (!reporting || t->sel_dragging)) {
        int col_cell;
        SelPos cur = sel_pos_at(t, ev->x, ev->y, &col_cell);
        if (ev->type == GDK_2BUTTON_PRESS || ev->type == GDK_3BUTTON_PRESS) {
            t->sel_mode = ev->type == GDK_2BUTTON_PRESS ? 1 : 2;
            if (t->sel_mode == 1)
                sel_word_range(t, cur.line, col_cell,
                               &t->sel_anchor_start, &t->sel_anchor_end);
            else
                sel_line_range(t, cur.line,
                               &t->sel_anchor_start, &t->sel_anchor_end);
            t->sel_start = t->sel_anchor_start;
            t->sel_end = t->sel_anchor_end;
            t->sel_active = TRUE;
            t->sel_dragging = TRUE;
            gtk_widget_queue_draw(GTK_WIDGET(t));
            return TRUE;
        }
        if (ev->type == GDK_BUTTON_PRESS) {
            if (shift && sel_has(t)) {
                /* Extend from the existing selection. */
                t->sel_mode = 0;
                t->sel_anchor_start = t->sel_start;
                t->sel_anchor_end = t->sel_end;
                t->sel_dragging = TRUE;
                sel_update_to(t, cur, col_cell);
            } else {
                t->sel_mode = 0;
                t->sel_anchor_start = t->sel_anchor_end = cur;
                t->sel_start = t->sel_end = cur;
                t->sel_active = TRUE;
                t->sel_dragging = TRUE;
                gtk_widget_queue_draw(GTK_WIDGET(t));
            }
            return TRUE;
        }
        if (ev->type == GDK_BUTTON_RELEASE && t->sel_dragging) {
            t->sel_dragging = FALSE;
            sel_autoscroll_update(t, 0);
            if (sel_has(t))
                sel_set_clipboard(t, GDK_SELECTION_PRIMARY);
            else
                clear_selection(t); /* plain click deselects */
            return TRUE;
        }
        return FALSE;
    }

    if (ev->button == 2 && !reporting) {
        if (ev->type == GDK_BUTTON_PRESS)
            paste_atom(t, GDK_SELECTION_PRIMARY);
        return TRUE;
    }

    if (!reporting || ev->button < 1 || ev->button > 3)
        return FALSE;
    if (ev->type != GDK_BUTTON_PRESS && ev->type != GDK_BUTTON_RELEASE)
        return FALSE;
    mouse_at(t, ev->x, ev->y, ev->state);
    vterm_mouse_button(t->vt, (int)ev->button,
                       ev->type == GDK_BUTTON_PRESS,
                       mods_from_state(ev->state));
    return TRUE;
}

static gboolean on_motion(GtkWidget *widget, GdkEventMotion *ev, gpointer user)
{
    KtTerm *t = user;
    (void)widget;
    show_mouse(t);
    if (!t->sel_dragging)
        match_hover_update(t, ev->x, ev->y);
    if (t->sel_dragging) {
        t->sel_last_x = ev->x;
        t->sel_last_y = ev->y;
        int col_cell;
        SelPos cur = sel_pos_at(t, ev->x, ev->y, &col_cell);
        sel_update_to(t, cur, col_cell);
        sel_autoscroll_update(t, ev->y);
        return TRUE;
    }
    if (t->mouse_mode == VTERM_PROP_MOUSE_NONE ||
        (ev->state & GDK_SHIFT_MASK))
        return FALSE;
    if (t->mouse_mode == VTERM_PROP_MOUSE_CLICK &&
        !(ev->state & (GDK_BUTTON1_MASK | GDK_BUTTON2_MASK |
                       GDK_BUTTON3_MASK)))
        return FALSE;
    mouse_at(t, ev->x, ev->y, ev->state);
    return TRUE;
}

static gboolean on_scroll(GtkWidget *widget, GdkEventScroll *ev, gpointer user)
{
    KtTerm *t = user;
    (void)widget;
    int up = ev->direction == GDK_SCROLL_UP;
    int down = ev->direction == GDK_SCROLL_DOWN;
    if (!up && !down)
        return FALSE;
    if (ev->state & GDK_CONTROL_MASK)
        return FALSE; /* Ctrl+wheel is font zoom (kt_tab.c) */
    if (t->mouse_mode != VTERM_PROP_MOUSE_NONE &&
        !(ev->state & GDK_SHIFT_MASK)) {
        mouse_at(t, ev->x, ev->y, ev->state);
        vterm_mouse_button(t->vt, up ? 4 : 5, TRUE,
                           mods_from_state(ev->state));
        vterm_mouse_button(t->vt, up ? 4 : 5, FALSE,
                           mods_from_state(ev->state));
        return TRUE;
    }
    set_scroll_off(t, t->scroll_off + (up ? 3 : -3));
    return TRUE;
}

static gboolean on_focus(GtkWidget *widget, GdkEventFocus *ev, gpointer user)
{
    KtTerm *t = user;
    (void)widget;
    t->focused = ev->in;
    reset_blink(t);
    if (ev->in) {
        show_mouse(t);
        vterm_state_focus_in(t->state);
        if (t->im) {
            gtk_im_context_focus_in(t->im);
            im_update_cursor_location(t);
        }
    } else {
        vterm_state_focus_out(t->state);
        if (t->im) {
            gtk_im_context_focus_out(t->im);
            /* A composition must not survive into the next focus
             * (another tab, another window): cancel whatever the
             * IM did not commit on focus-out. */
            gtk_im_context_reset(t->im);
        }
    }
    queue_cursor(t);
    return FALSE;
}

static void do_apply_winsize(KtTerm *t)
{
    if (t->pty_fd < 0)
        return;
    struct winsize ws;
    memset(&ws, 0, sizeof(ws));
    ws.ws_col = (unsigned short)t->cols;
    ws.ws_row = (unsigned short)t->rows;
    ws.ws_xpixel = (unsigned short)(t->cols * t->cell_w);
    ws.ws_ypixel = (unsigned short)(t->rows * t->cell_h);
    ioctl(t->pty_fd, TIOCSWINSZ, &ws);
    t->redraw_scan = 0; /* classify the redraw this provokes */
}

static gboolean winsize_timeout(gpointer user)
{
    KtTerm *t = user;
    t->winsize_id = 0;
    do_apply_winsize(t);
    return FALSE;
}

/* Coalesce TIOCSWINSZ during a drag: the grid reflows live,
 * but the child only gets SIGWINCH once the size settles for
 * 50 ms.  Sending every intermediate size makes readline
 * queue a prompt redraw per step; those redraws carry no
 * width tag, so when they are read after further resizes
 * their cleanup erases the wrong rows and the prompt
 * duplicates above the real one.  One redraw at the settled
 * size is always consistent with the grid it lands on. */
static void apply_winsize(KtTerm *t)
{
    if (t->winsize_id)
        g_source_remove(t->winsize_id);
    t->winsize_id = g_timeout_add(50, winsize_timeout, t);
}

/* Feed any PTY output already queued before reflowing, so a
 * redraw generated for the current size lands on the grid it
 * was drawn for, not on the next one.  Bounded so a flooding
 * child cannot stall the resize. */
static void drain_pty(KtTerm *t)
{
    if (t->pty_fd < 0)
        return;
    char buf[65536];
    size_t budget = 262144;
    while (budget > 0) {
        struct pollfd pfd = { .fd = t->pty_fd, .events = POLLIN };
        if (poll(&pfd, 1, 0) <= 0 || !(pfd.revents & POLLIN))
            break;
        ssize_t n = read(t->pty_fd, buf,
                         budget < sizeof(buf) ? budget : sizeof(buf));
        if (n <= 0)
            break;
        classify_redraw(t, buf, (size_t)n);
        feed_bytes(t, buf, (size_t)n);
        budget -= (size_t)n;
    }
}

/* Resize: vterm_set_size, then settle the scrollback.  The
 * libvterm 0.3.3 reflow abort on shrink ("screen_resize failed
 * to update cursor position") and the reflow text corruption at
 * wrap points (boundary line tail dropped, backfill truncated)
 * are fixed in the vendored copy itself (see libvterm/VENDORED.md)
 * with wrap-aware sb_pushline2/sb_popline2 callbacks.  Backfill
 * segments the resize did not consume go back onto the
 * scrollback, and a width change schedules a debounced rewrap of
 * the scrollback segments still at the old width. */
static void term_set_size(KtTerm *t, int rows, int cols)
{
    cols = MAX(cols, 1);
    int old_cols = t->cols;
    vterm_set_size(t->vt, MAX(rows, 1), cols);
    sb_flush_pop_queue(t);
    if (cols != old_cols)
        sb_schedule_rewrap(t);
}

static void on_size_allocate(GtkWidget *widget, GtkAllocation *alloc,
                             gpointer user)
{
    KtTerm *t = user;
    (void)widget;
    int cols = alloc->width / t->cell_w;
    int rows = alloc->height / t->cell_h;
    cols = MAX(cols, 1);
    rows = MAX(rows, 1);
    if (cols == t->cols && rows == t->rows)
        return;
    drain_pty(t);
    match_clear_hover(t);
    term_set_size(t, rows, cols);
    t->cols = cols;
    t->rows = rows;
    apply_winsize(t);
    sync_adjustment(t);
    gtk_widget_queue_draw(GTK_WIDGET(t));
}

static void on_adjustment_changed(GtkAdjustment *adj, gpointer user)
{
    KtTerm *t = user;
    if (t->syncing_adjustment)
        return;
    set_scroll_off(t, t->sb_count - (int)gtk_adjustment_get_value(adj));
}

/* ---------- settings ---------- */

static void measure_font(KtTerm *t, const PangoFontDescription *base)
{
    for (int i = 0; i < 4; i++) {
        if (t->fonts[i])
            pango_font_description_free(t->fonts[i]);
        t->fonts[i] = pango_font_description_copy(base);
        if (i & 1)
            pango_font_description_set_weight(t->fonts[i], PANGO_WEIGHT_BOLD);
        if (i & 2)
            pango_font_description_set_style(t->fonts[i], PANGO_STYLE_ITALIC);
    }
    PangoContext *ctx = gtk_widget_get_pango_context(GTK_WIDGET(t));
    PangoLayout *layout = pango_layout_new(ctx);
    pango_layout_set_font_description(layout, t->fonts[0]);
    pango_layout_set_text(layout, "M", 1);
    PangoRectangle ink, logical;
    pango_layout_get_pixel_extents(layout, &ink, &logical);
    t->cell_w = logical.width > 0 ? logical.width : 8;
    PangoFontMetrics *metrics =
        pango_context_get_metrics(ctx, t->fonts[0], NULL);
    t->ascent = pango_font_metrics_get_ascent(metrics) / PANGO_SCALE;
    int descent = pango_font_metrics_get_descent(metrics) / PANGO_SCALE;
    t->cell_h = t->ascent + descent;
    if (t->cell_h < 1)
        t->cell_h = logical.height > 0 ? logical.height : 16;
    pango_font_metrics_unref(metrics);
    g_object_unref(layout);
}

void kt_term_set_font(KtTerm *t, const PangoFontDescription *fd)
{
    measure_font(t, fd);
    /* No size request here: kt_tab_allow_shrink() drops it to a few
     * cells once the initial size is fixed, and stomping it back to
     * the full grid on every zoom/prefs change made the window
     * unable to shrink again.  The initial grid size is requested
     * by kt_term_set_size() at tab creation. */
    GtkAllocation alloc;
    gtk_widget_get_allocation(GTK_WIDGET(t), &alloc);
    if (alloc.width > 1 && alloc.height > 1)
        on_size_allocate(GTK_WIDGET(t), &alloc, t);
    gtk_widget_queue_draw(GTK_WIDGET(t));
}

static VTermColor gdk_to_vterm(const GdkColor *c)
{
    VTermColor col;
    vterm_color_rgb(&col, c->red >> 8, c->green >> 8, c->blue >> 8);
    return col;
}

void kt_term_set_colors(KtTerm *t, const GdkColor *fg, const GdkColor *bg,
                        const GdkColor *palette, int palette_size)
{
    t->fg = *fg;
    t->bg = *bg;
    VTermColor vfg = gdk_to_vterm(fg), vbg = gdk_to_vterm(bg);
    vterm_screen_set_default_colors(t->screen, &vfg, &vbg);
    for (int i = 0; i < palette_size && i < 16; i++) {
        t->palette[i] = palette[i];
        VTermColor col = gdk_to_vterm(&palette[i]);
        vterm_state_set_palette_color(t->state, i, &col);
    }
    update_backing(t);
    gtk_widget_queue_draw(GTK_WIDGET(t));
}

void kt_term_set_color_cursor(KtTerm *t, const GdkColor *cursor)
{
    t->cursor_color = *cursor;
    reset_blink(t);
    queue_cursor(t);
}

void kt_term_set_opacity(KtTerm *t, guint16 opacity)
{
    t->opacity = opacity;
    update_backing(t);
    gtk_widget_queue_draw(GTK_WIDGET(t)); /* live, like font/colors */
}

void kt_term_set_scrollback_lines(KtTerm *t, int lines)
{
    t->scrollback_max = MAX(lines, 0);
    while (t->sb_count > t->scrollback_max)
        sb_evict_oldest(t);
    if (t->scroll_off > t->sb_count)
        t->scroll_off = t->sb_count;
    drop_images_above(t, t->sb_total - t->sb_count);
    sync_adjustment(t);
    gtk_widget_queue_draw(GTK_WIDGET(t));
}

void kt_term_set_cursor_shape(KtTerm *t, int shape)
{
    t->cursor_shape_cfg = shape;
    reset_blink(t);
    queue_cursor(t);
}

void kt_term_set_cursor_blink(KtTerm *t, gboolean blink)
{
    t->cursor_blink_cfg = blink;
    reset_blink(t);
    queue_cursor(t);
}

void kt_term_set_scroll_on_output(KtTerm *t, gboolean on)
{
    t->scroll_on_output = on;
}

void kt_term_set_scroll_on_keystroke(KtTerm *t, gboolean on)
{
    t->scroll_on_keystroke = on;
}

void kt_term_set_word_chars(KtTerm *t, const char *chars)
{
    g_free(t->word_chars);
    t->word_chars = g_strdup(chars);
}

void kt_term_set_mouse_autohide(KtTerm *t, gboolean on)
{
    t->mouse_autohide = on;
    if (!on)
        show_mouse(t);
}

void kt_term_set_size(KtTerm *t, int cols, int rows)
{
    cols = MAX(cols, 1);
    rows = MAX(rows, 1);
    term_set_size(t, rows, cols);
    t->cols = cols;
    t->rows = rows;
    apply_winsize(t);
    gtk_widget_set_size_request(GTK_WIDGET(t),
                                t->cols * t->cell_w, t->rows * t->cell_h);
    sync_adjustment(t);
}

/* ---------- state ---------- */

int kt_term_get_char_width(KtTerm *t) { return t->cell_w; }
int kt_term_get_char_height(KtTerm *t) { return t->cell_h; }
int kt_term_get_column_count(KtTerm *t) { return t->cols; }
int kt_term_get_row_count(KtTerm *t) { return t->rows; }
const char *kt_term_get_window_title(KtTerm *t) { return t->title; }
int kt_term_get_pty(KtTerm *t) { return t->pty_fd; }
GtkAdjustment *kt_term_get_adjustment(KtTerm *t) { return t->adjustment; }

/* ---------- I/O ---------- */

void kt_term_feed(KtTerm *t, const char *data, gssize len)
{
    feed_bytes(t, data, len < 0 ? strlen(data) : (size_t)len);
}

void kt_term_feed_child(KtTerm *t, const char *data, gssize len)
{
    pty_write(t, data, len < 0 ? strlen(data) : (size_t)len);
}

void kt_term_reset(KtTerm *t)
{
    vterm_screen_reset(t->screen, 1);
    clear_scrollback(t);
    for (GList *l = t->images; l; l = l->next) {
        KtImage *im = l->data;
        cairo_surface_destroy(im->surf);
        g_free(im);
    }
    g_list_free(t->images);
    t->images = NULL;
    t->cursor_shape_prop = -1;
    t->cursor_blink_prop = -1;
    gtk_widget_queue_draw(GTK_WIDGET(t));
}

/* ---------- spawn ---------- */

gboolean kt_term_spawn(KtTerm *t, const char *cwd, char **argv,
                       GPid *pid_out, GError **err)
{
    struct winsize ws;
    memset(&ws, 0, sizeof(ws));
    ws.ws_col = (unsigned short)t->cols;
    ws.ws_row = (unsigned short)t->rows;
    ws.ws_xpixel = (unsigned short)(t->cols * t->cell_w);
    ws.ws_ypixel = (unsigned short)(t->rows * t->cell_h);
    int master = -1, slave = -1;
    if (openpty(&master, &slave, NULL, NULL, &ws) != 0) {
        g_set_error(err, G_SPAWN_ERROR, G_SPAWN_ERROR_FAILED,
                    "openpty: %s", g_strerror(errno));
        return FALSE;
    }
    /* The child reports chdir/exec failure through this pipe; a
     * successful exec closes it (CLOEXEC) and the parent reads EOF. */
    int pipefd[2];
    if (pipe2(pipefd, O_CLOEXEC) != 0) {
        g_set_error(err, G_SPAWN_ERROR, G_SPAWN_ERROR_FAILED,
                    "pipe: %s", g_strerror(errno));
        close(master);
        close(slave);
        return FALSE;
    }
    pid_t pid = fork();
    if (pid == 0) {
        close(master);
        close(pipefd[0]);
        setsid();
        ioctl(slave, TIOCSCTTY, 0);
        dup2(slave, STDIN_FILENO);
        dup2(slave, STDOUT_FILENO);
        dup2(slave, STDERR_FILENO);
        if (pipefd[1] != 3)
            dup2(pipefd[1], 3);
        /* dup2 clears FD_CLOEXEC; without this the child keeps the
         * pipe open after exec and the parent blocks reading it. */
        fcntl(3, F_SETFD, FD_CLOEXEC);
        /* Close everything else: other tabs' PTYs, X, ... */
#ifdef SYS_close_range
        syscall(SYS_close_range, 4, ~0U, 0);
#else
        for (int fd = 4; fd < 1024; fd++)
            close(fd);
#endif
        signal(SIGPIPE, SIG_DFL);
        signal(SIGCHLD, SIG_DFL);
        if (cwd && chdir(cwd) != 0) {
            int e = errno;
            ssize_t unused = write(3, &e, sizeof(e));
            (void)unused;
            _exit(127);
        }
        setenv("TERM", "xterm-256color", 1);
        setenv("COLORTERM", "truecolor", 1);
        execvp(argv[0], argv);
        int e = errno;
        ssize_t unused = write(3, &e, sizeof(e));
        (void)unused;
        _exit(127);
    }
    close(slave);
    close(pipefd[1]);
    if (pid < 0) {
        g_set_error(err, G_SPAWN_ERROR, G_SPAWN_ERROR_FAILED,
                    "fork: %s", g_strerror(errno));
        close(master);
        close(pipefd[0]);
        return FALSE;
    }
    int child_errno = 0;
    ssize_t n;
    do {
        n = read(pipefd[0], &child_errno, sizeof(child_errno));
    } while (n < 0 && errno == EINTR);
    close(pipefd[0]);
    if (n == (ssize_t)sizeof(child_errno) && child_errno != 0) {
        g_set_error(err, G_SPAWN_ERROR, G_SPAWN_ERROR_FAILED, "%s",
                    g_strerror(child_errno));
        close(master);
        /* Reap it ourselves: no child watch is installed yet. */
        int status;
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
            ;
        return FALSE;
    }
    t->pty_fd = master;
    t->child_pid = pid;
    int flags = fcntl(master, F_GETFL, 0);
    fcntl(master, F_SETFL, flags | O_NONBLOCK);
    GIOChannel *chan = g_io_channel_unix_new(master);
    g_io_channel_set_encoding(chan, NULL, NULL);
    g_io_channel_set_buffered(chan, FALSE);
    t->pty_watch = g_io_add_watch(chan, G_IO_IN | G_IO_HUP | G_IO_ERR,
                                  on_pty_readable, t);
    g_io_channel_unref(chan);
    /* The watch keeps the widget alive until the child exits, so
     * closing a tab first cannot leave a dangling callback. */
    g_object_ref(t);
    g_child_watch_add(pid, on_child_watch, t);
    if (pid_out)
        *pid_out = pid;
    return TRUE;
}

/* ---------- search ----------
 * Find in scrollback + screen, like the old VTE search: scan
 * logical lines (wrapped segments joined, no spurious newline),
 * scroll the match into view and select it.  The bar in
 * kt_search.c drives this: pattern/case/regex options arrive as a
 * ready GRegex, typing re-applies the pattern and finds again, so
 * the current match is kept as an anchor across pattern changes
 * and incremental search stays near it instead of jumping to the
 * oldest match in the scrollback on every keystroke.
 *
 * Scanning builds one logical line's UTF-8 text plus a byte ->
 * cell map at a time; nothing is cached, so new output and
 * reflow need no invalidation beyond the anchor clamps above.
 * A full scan is linear in the scrollback; measured on 100k
 * lines it stays well under a frame per keystroke for the
 * patterns the bar produces (see RELATORIO-busca.md). */

typedef struct {
    int byte;                   /* offset in the logical text */
    long line;                  /* absolute line of the cell */
    int col;                    /* cell column */
    int width;                  /* cell width (wide char = 2) */
} SearchMap;

static long search_logical_first(KtTerm *t, long line, long top)
{
    while (line > top && sel_line_wraps(t, line - 1))
        line--;
    return line;
}

static long search_logical_last(KtTerm *t, long line, long bottom)
{
    while (line + 1 < bottom && sel_line_wraps(t, line))
        line++;
    return line;
}

/* Build the UTF-8 text of the logical line starting at `first`
 * (segments joined, wide chars once, combining kept, blanks as
 * spaces) and, when map is given, the byte -> cell map.
 * Trailing blanks of the final segment are trimmed, like
 * extraction; blanks inside a wrapped segment are real cells
 * and stay.  Returns the last segment's absolute line.
 * Scrollback segments are read straight from the ring and ASCII
 * runs are buffered: this runs per logical line on a full
 * scrollback scan, so per-cell function calls and per-character
 * GString appends are the difference between a frame and a
 * stall at 100k lines. */
static long search_build_line(KtTerm *t, long first, long bottom,
                              GString *text, GArray *map)
{
    char run[512];
    int runlen = 0;
    long line = first;
    for (;;) {
        int cols = sel_line_cols(t, line);
        gboolean last = line + 1 >= bottom || !sel_line_wraps(t, line);
        const VTermScreenCell *cells = NULL;
        int stored = 0;
        VTermScreenCell *row = NULL;
        if (line < t->sb_total) {
            long idx = line - sel_abs_top(t);
            if (idx >= 0 && idx < t->sb_count) {
                SbLine *seg = sb_at(t, (int)idx);
                cells = seg->cells;
                stored = seg->len;
            }
        } else {
            row = g_newa(VTermScreenCell, MAX(cols, 1));
            cells = row;
            stored = cols;
            int r = (int)(line - t->sb_total);
            for (int c = 0; c < cols; c++)
                if (!vterm_screen_get_cell(t->screen,
                                           (VTermPos){r, c}, &row[c]))
                    memset(&row[c], 0, sizeof(row[c]));
        }
        for (int c = 0; c < cols; c++) {
            const VTermScreenCell *cell =
                c < stored ? &cells[c] : NULL;
            if (cell && cell->chars[0] == 0xffffffff)
                continue; /* wide-char continuation */
            if (map) {
                SearchMap m = { (int)text->len + runlen, line, c,
                                cell && cell->width > 1
                                    ? cell->width : 1 };
                g_array_append_val(map, m);
            }
            uint32_t ch = cell ? cell->chars[0] : 0;
            if (ch == 0)
                ch = ' ';
            if (ch < 0x80 && (!cell || cell->chars[1] == 0)) {
                if (runlen == (int)sizeof(run)) {
                    g_string_append_len(text, run, runlen);
                    runlen = 0;
                }
                run[runlen++] = (char)ch;
                continue;
            }
            if (runlen) {
                g_string_append_len(text, run, runlen);
                runlen = 0;
            }
            for (int i = 0; i < VTERM_MAX_CHARS_PER_CELL &&
                            cell->chars[i]; i++) {
                char utf8[8];
                if (!g_unichar_validate((gunichar)cell->chars[i]))
                    continue;
                int n = g_unichar_to_utf8((gunichar)cell->chars[i],
                                          utf8);
                g_string_append_len(text, utf8, n);
            }
        }
        if (last)
            break;
        line++;
    }
    if (runlen)
        g_string_append_len(text, run, runlen);
    while (text->len > 0 && text->str[text->len - 1] == ' ')
        g_string_truncate(text, text->len - 1);
    if (map)
        while (map->len > 0 &&
               g_array_index(map, SearchMap, map->len - 1).byte >=
                   (int)text->len)
            g_array_set_size(map, map->len - 1);
    return line;
}

/* Cell position of the character at byte offset `byte` (the map
 * entry containing it), or the end of the line for byte == len. */
static SelPos search_pos_at(KtTerm *t, GArray *map, int byte, long last)
{
    SelPos p = { last, sel_line_cols(t, last) };
    for (guint i = 0; i < map->len; i++) {
        SearchMap *m = &g_array_index(map, SearchMap, i);
        int next = i + 1 < map->len
                       ? g_array_index(map, SearchMap, i + 1).byte
                       : G_MAXINT;
        if (byte >= m->byte && byte < next) {
            p.line = m->line;
            p.col = m->col;
            return p;
        }
    }
    return p;
}

/* End position (exclusive) of a match ending at byte `byte`. */
static SelPos search_end_at(KtTerm *t, GArray *map, int byte, long last)
{
    if (byte <= 0)
        return search_pos_at(t, map, 0, last);
    for (guint i = 0; i < map->len; i++) {
        SearchMap *m = &g_array_index(map, SearchMap, i);
        int next = i + 1 < map->len
                       ? g_array_index(map, SearchMap, i + 1).byte
                       : G_MAXINT;
        if (byte - 1 >= m->byte && byte - 1 < next) {
            SelPos p = { m->line,
                         MIN(m->col + m->width,
                             sel_line_cols(t, m->line)) };
            return p;
        }
    }
    return search_pos_at(t, map, byte, last);
}

/* If the pattern is a plain literal (the bar escapes literal
 * searches; regex searches with real metacharacters are not),
 * return it unescaped for a memmem scan: g_regex_match_full per
 * line dominates a full-scrollback scan.  Caseless non-ASCII
 * stays on the regex path (case folding is not ASCII there). */
static char *search_literal(KtTerm *t, gboolean *caseless)
{
    const char *pat = g_regex_get_pattern(t->search_regex);
    *caseless = (g_regex_get_compile_flags(t->search_regex) &
                 G_REGEX_CASELESS) != 0;
    GString *out = g_string_new(NULL);
    for (const char *p = pat; *p; p++) {
        if (*p == '\\' && p[1]) {
            if (g_ascii_isalnum(p[1])) { /* \d, \w, \b ...: regex */
                g_string_free(out, TRUE);
                return NULL;
            }
            g_string_append_c(out, p[1]);
            p++;
        } else if (strchr(".[](){}*+?^$|", *p)) {
            g_string_free(out, TRUE);
            return NULL;
        } else {
            g_string_append_c(out, *p);
        }
    }
    if (out->len == 0 ||
        (*caseless && !g_str_is_ascii(out->str))) {
        g_string_free(out, TRUE);
        return NULL;
    }
    return g_string_free(out, FALSE);
}

/* Find a match in one logical line.  Forward: first match with
 * start >= *min (if given) and start < *max (if given).
 * Backward: last such match.  Empty matches never count.
 * text/map/cands are caller scratch, reused across lines; the
 * byte -> cell map is only built for a line that matches. */
static long search_in_line(KtTerm *t, long first, long bottom,
                           gboolean forward,
                           const SelPos *min, const SelPos *max,
                           const char *literal, gboolean caseless,
                           GString *text, GArray *map, GArray *cands,
                           SelPos *out_start, SelPos *out_end,
                           gboolean *found)
{
    g_string_truncate(text, 0);
    g_array_set_size(cands, 0);
    long last = search_build_line(t, first, bottom, text, NULL);
    *found = FALSE;
    if (text->len == 0)
        return last;
    if (literal) {
        int nlen = (int)strlen(literal);
        for (int pos = 0; pos + nlen <= (int)text->len;) {
            const char *hit = caseless
                ? strcasestr(text->str + pos, literal)
                : memmem(text->str + pos, text->len - pos,
                         literal, nlen);
            if (!hit)
                break;
            int s = (int)(hit - text->str);
            SearchMap cand = { s, s + nlen, 0, 0 };
            g_array_append_val(cands, cand);
            if (forward && !min && !max)
                break;
            pos = s + 1; /* byte step: overlapping matches count,
                          * and a valid UTF-8 needle never matches
                          * starting on a continuation byte */
        }
    } else {
        int pos = 0;
        while (pos <= (int)text->len) {
            GMatchInfo *mi = NULL;
            if (!g_regex_match_full(t->search_regex, text->str,
                                    (gssize)text->len, pos, 0, &mi,
                                    NULL)) {
                g_match_info_free(mi);
                break;
            }
            int s = -1, e = -1;
            g_match_info_fetch_pos(mi, 0, &s, &e);
            g_match_info_free(mi);
            if (s < 0)
                break;
            if (e > s) {
                SearchMap cand = { s, e, 0, 0 };
                g_array_append_val(cands, cand);
                if (forward && !min && !max)
                    break;
            }
            /* Advance one character past the match start so
             * overlapping matches are found too. */
            const char *next = g_utf8_next_char(text->str + s);
            pos = (int)(next - text->str);
            if (pos <= s)
                break;
        }
    }
    if (cands->len == 0)
        return last;
    g_array_set_size(map, 0);
    g_string_truncate(text, 0);
    search_build_line(t, first, bottom, text, map);
    for (guint i = 0; i < cands->len; i++) {
        SearchMap *cand = &g_array_index(cands, SearchMap, i);
        SelPos ms = search_pos_at(t, map, cand->byte, last);
        if ((min && sel_pos_cmp(ms, *min) < 0) ||
            (max && sel_pos_cmp(ms, *max) >= 0))
            continue;
        *out_start = ms;
        *out_end = search_end_at(t, map, (int)cand->line, last);
        *found = TRUE;
        if (forward)
            break;
    }
    return last;
}

static void search_show_match(KtTerm *t, SelPos start, SelPos end)
{
    t->search_valid = TRUE;
    t->search_start = start;
    t->search_end = end;
    t->sel_mode = 0;
    t->sel_anchor_start = start;
    t->sel_anchor_end = end;
    t->sel_start = start;
    t->sel_end = end;
    t->sel_active = TRUE;
    sel_set_clipboard(t, GDK_SELECTION_PRIMARY);
    /* Scroll the match into view, minimally: already visible
     * stays put, above goes to the top, below to the bottom. */
    long view_top = t->sb_total - t->scroll_off;
    if (start.line < view_top)
        set_scroll_off(t, (int)(t->sb_total - start.line));
    else if (start.line >= view_top + t->rows)
        set_scroll_off(t, (int)(t->sb_total -
                                (start.line - t->rows + 1)));
    gtk_widget_queue_draw(GTK_WIDGET(t));
}

/* One cell forward in flow order (for overlapping next matches),
 * clamped to the searchable range. */
static SelPos search_advance(KtTerm *t, SelPos p, long bottom)
{
    if (p.col + 1 < sel_line_cols(t, p.line))
        p.col++;
    else if (p.line + 1 < bottom) {
        p.line++;
        p.col = 0;
    }
    return p;
}

static gboolean search_step(KtTerm *t, gboolean forward)
{
    if (!t->search_regex)
        return FALSE;
    /* The alternate screen has no scrollback of its own; search
     * only what is on it, not the main screen's history behind. */
    long top = t->altscreen ? t->sb_total : sel_abs_top(t);
    long bottom = sel_abs_bottom(t);
    if (bottom <= top)
        return FALSE;

    SelPos anchor;
    gboolean have_anchor = t->search_valid &&
                           t->search_start.line >= top &&
                           t->search_start.line < bottom;
    if (have_anchor) {
        anchor = t->search_start;
        if (forward && !t->search_pattern_changed)
            anchor = search_advance(t, anchor, bottom);
    } else if (forward) {
        anchor = (SelPos){ t->sb_total - t->scroll_off, 0 };
        if (anchor.line < top)
            anchor.line = top;
    } else {
        anchor = (SelPos){ MIN(t->sb_total - t->scroll_off + t->rows,
                                bottom),
                           0 };
    }
    t->search_pattern_changed = FALSE;

    SelPos ms, me;
    gboolean found = FALSE;
    gboolean caseless = FALSE;
    char *literal = search_literal(t, &caseless);
    GString *text = g_string_new(NULL);
    GArray *map = g_array_new(FALSE, FALSE, sizeof(SearchMap));
    GArray *cands = g_array_new(FALSE, FALSE, sizeof(SearchMap));
    if (forward) {
        long line = search_logical_first(t, MIN(anchor.line, bottom - 1),
                                         top);
        for (; line < bottom && !found;) {
            long last = search_in_line(t, line, bottom, TRUE,
                                       &anchor, NULL, literal, caseless,
                                       text, map, cands, &ms, &me, &found);
            line = last + 1;
        }
        if (!found && t->search_wrap) {
            for (line = top; line < bottom && !found;) {
                long last = search_in_line(t, line, bottom, TRUE,
                                           NULL, &anchor, literal,
                                           caseless, text, map, cands,
                                           &ms, &me, &found);
                if (last + 1 <= line)
                    break;
                line = last + 1;
                if (line > anchor.line)
                    break;
            }
        }
    } else {
        long line = anchor.line >= bottom
                        ? bottom - 1
                        : search_logical_first(t, anchor.line, top);
        for (; line >= top && !found;) {
            search_in_line(t, line, bottom, FALSE,
                           NULL, &anchor, literal, caseless,
                           text, map, cands, &ms, &me, &found);
            if (line == top)
                break;
            line = search_logical_first(t, line - 1, top);
        }
        if (!found && t->search_wrap) {
            line = search_logical_first(t, bottom - 1, top);
            for (; line >= top && !found;) {
                search_in_line(t, line, bottom, FALSE,
                               &anchor, NULL, literal, caseless,
                               text, map, cands, &ms, &me, &found);
                if (line == top)
                    break;
                line = search_logical_first(t, line - 1, top);
                if (line < anchor.line &&
                    search_logical_last(t, line, bottom) < anchor.line)
                    break;
            }
        }
    }
    g_free(literal);
    g_string_free(text, TRUE);
    g_array_free(map, TRUE);
    g_array_free(cands, TRUE);
    if (!found)
        return FALSE;
    search_show_match(t, ms, me);
    return TRUE;
}

void kt_term_search_set_gregex(KtTerm *t, GRegex *re)
{
    if (t->search_regex)
        g_regex_unref(t->search_regex);
    t->search_regex = re ? g_regex_ref(re) : NULL;
    /* Keep the current match as the incremental-search anchor;
     * the next find starts at it, not after it. */
    t->search_pattern_changed = TRUE;
}

GRegex *kt_term_search_get_gregex(KtTerm *t)
{
    return t->search_regex;
}

void kt_term_search_set_wrap_around(KtTerm *t, gboolean wrap)
{
    t->search_wrap = wrap;
}

gboolean kt_term_search_find_next(KtTerm *t)
{
    return search_step(t, TRUE);
}

gboolean kt_term_search_find_previous(KtTerm *t)
{
    return search_step(t, FALSE);
}

/* ---------- URL match ----------
 * The old VTE match, as kt_tab.c registers it: one regex over the
 * logical line under the pointer (wrapped segments joined, so a
 * URL broken by wrap still matches whole; the regex's final
 * character class trims trailing punctuation), hand cursor and
 * underline on hover, Ctrl+click opens it via kt_tab.c -- also
 * under mouse reporting, where on_button never reports Ctrl+click
 * to the program.  Plain click/drag stays selection.  OSC 8 spans
 * take precedence over the regex.  Nothing is cached across
 * output: hover is recomputed per motion event over one logical
 * line, which is cheap, and the absolute coordinates keep the
 * underline put while output scrolls. */

/* Match covering the cell at absolute (line, col), if any.
 * Returns the URL (newly allocated) and the span. */
static char *match_at(KtTerm *t, long line, int col,
                      SelPos *out_start, SelPos *out_end)
{
    SelPos pos = { line, col };
    for (GList *l = t->links; l; l = l->next) {
        KtLink *link = l->data;
        if (link->altscreen != t->altscreen)
            continue;
        if (sel_pos_cmp(pos, link->start) >= 0 &&
            sel_pos_cmp(pos, link->end) < 0) {
            *out_start = link->start;
            *out_end = link->end;
            return g_strdup(link->uri);
        }
    }
    if (!t->match_regex)
        return NULL;
    long top = t->altscreen ? t->sb_total : sel_abs_top(t);
    long bottom = sel_abs_bottom(t);
    if (line < top || line >= bottom)
        return NULL;
    long first = search_logical_first(t, line, top);
    GString *text = g_string_new(NULL);
    GArray *map = g_array_new(FALSE, FALSE, sizeof(SearchMap));
    long last = search_build_line(t, first, bottom, text, map);
    char *url = NULL;
    int start = 0;
    while (start <= (int)text->len) {
        GMatchInfo *mi = NULL;
        if (!g_regex_match_full(t->match_regex, text->str,
                                (gssize)text->len, start, 0, &mi,
                                NULL)) {
            g_match_info_free(mi);
            break;
        }
        int s = -1, e = -1;
        g_match_info_fetch_pos(mi, 0, &s, &e);
        g_match_info_free(mi);
        if (s < 0 || e <= s)
            break;
        SelPos ms = search_pos_at(t, map, s, last);
        SelPos me = search_end_at(t, map, e, last);
        if (sel_pos_cmp(pos, ms) >= 0 && sel_pos_cmp(pos, me) < 0) {
            url = g_strndup(text->str + s, (gsize)(e - s));
            *out_start = ms;
            *out_end = me;
            break;
        }
        if (sel_pos_cmp(ms, pos) > 0)
            break; /* matches are in order; past the cell */
        const char *next = g_utf8_next_char(text->str + s);
        start = (int)(next - text->str);
        if (start <= s)
            break;
    }
    g_string_free(text, TRUE);
    g_array_free(map, TRUE);
    return url;
}

static void match_set_pointer(KtTerm *t)
{
    GdkWindow *win = gtk_widget_get_window(GTK_WIDGET(t));
    if (!win || t->mouse_hidden)
        return;
    GdkCursor *cur = NULL;
    if (t->hover_valid)
        cur = gdk_cursor_new_for_display(gdk_window_get_display(win),
                                         t->match_cursor);
    gdk_window_set_cursor(win, cur);
    if (cur)
        gdk_cursor_unref(cur);
}

static void match_clear_hover(KtTerm *t)
{
    if (!t->hover_valid)
        return;
    t->hover_valid = FALSE;
    match_set_pointer(t);
    gtk_widget_queue_draw(GTK_WIDGET(t));
}

static void match_hover_update(KtTerm *t, double x, double y)
{
    int col_cell;
    SelPos cur = sel_pos_at(t, x, y, &col_cell);
    SelPos start, end;
    char *url = match_at(t, cur.line, col_cell, &start, &end);
    gboolean valid = url != NULL;
    g_free(url);
    if (valid == t->hover_valid &&
        (!valid || (sel_pos_cmp(start, t->hover_start) == 0 &&
                    sel_pos_cmp(end, t->hover_end) == 0)))
        return;
    t->hover_valid = valid;
    if (valid) {
        t->hover_start = start;
        t->hover_end = end;
    }
    match_set_pointer(t);
    gtk_widget_queue_draw(GTK_WIDGET(t));
}

int kt_term_match_add_gregex(KtTerm *t, GRegex *re)
{
    if (t->match_regex)
        g_regex_unref(t->match_regex);
    t->match_regex = re ? g_regex_ref(re) : NULL;
    match_clear_hover(t);
    return 1;
}

void kt_term_match_set_cursor_type(KtTerm *t, int tag, GdkCursorType type)
{
    (void)tag;
    t->match_cursor = type;
    match_set_pointer(t);
}

/* col/row are view cells, as kt_tab.c computes them from the
 * click; the scrollback offset is applied here. */
char *kt_term_match_check(KtTerm *t, int col, int row, int *tag)
{
    if (tag)
        *tag = 1;
    if (col < 0 || col >= t->cols || row < 0 || row >= t->rows)
        return NULL;
    long line = (t->sb_total - t->scroll_off) + row;
    SelPos start, end;
    return match_at(t, line, col, &start, &end);
}

/* ---------- GObject ---------- */

static void kt_term_dispose(GObject *obj)
{
    KtTerm *t = KT_TERM(obj);
    if (t->blink_id) {
        g_source_remove(t->blink_id);
        t->blink_id = 0;
    }
    if (t->sel_autoscroll_id) {
        g_source_remove(t->sel_autoscroll_id);
        t->sel_autoscroll_id = 0;
    }
    if (t->sb_rewrap_id) {
        g_source_remove(t->sb_rewrap_id);
        t->sb_rewrap_id = 0;
    }
    if (t->winsize_id) {
        g_source_remove(t->winsize_id);
        t->winsize_id = 0;
    }
    if (t->pty_watch) {
        g_source_remove(t->pty_watch);
        t->pty_watch = 0;
    }
    if (t->pty_fd >= 0) {
        close(t->pty_fd); /* the child gets SIGHUP, like closing VTE */
        t->pty_fd = -1;
    }
    if (t->im) {
        gtk_im_context_set_client_window(t->im, NULL);
        g_object_unref(t->im);
        t->im = NULL;
    }
    G_OBJECT_CLASS(kt_term_parent_class)->dispose(obj);
}

static void kt_term_finalize(GObject *obj)
{
    KtTerm *t = KT_TERM(obj);
    for (int i = 0; i < t->sb_count; i++)
        free(sb_at(t, i)->cells);
    g_free(t->sb);
    for (int i = 0; i < t->pop_queue_count; i++)
        free(t->pop_queue[i].cells);
    g_free(t->pop_queue);
    for (GList *l = t->images; l; l = l->next) {
        KtImage *im = l->data;
        cairo_surface_destroy(im->surf);
        g_free(im);
    }
    g_list_free(t->images);
    for (int i = 0; i < 4; i++)
        if (t->fonts[i])
            pango_font_description_free(t->fonts[i]);
    g_string_free(t->title_buf, TRUE);
    g_string_free(t->dcs_buf, TRUE);
    g_string_free(t->sel_buf, TRUE);
    g_free(t->preedit);
    if (t->preedit_attrs)
        pango_attr_list_unref(t->preedit_attrs);
    g_free(t->title);
    g_free(t->word_chars);
    if (t->search_regex)
        g_regex_unref(t->search_regex);
    if (t->match_regex)
        g_regex_unref(t->match_regex);
    g_string_free(t->osc8_buf, TRUE);
    g_free(t->osc8_uri);
    for (GList *l = t->links; l; l = l->next) {
        KtLink *link = l->data;
        g_free(link->uri);
        g_free(link);
    }
    g_list_free(t->links);
    if (t->adjustment)
        g_object_unref(t->adjustment);
    vterm_free(t->vt);
    G_OBJECT_CLASS(kt_term_parent_class)->finalize(obj);
}

static void kt_term_class_init(KtTermClass *klass)
{
    GObjectClass *gobject_class = G_OBJECT_CLASS(klass);
    gobject_class->dispose = kt_term_dispose;
    gobject_class->finalize = kt_term_finalize;
    signals[SIG_TITLE_CHANGED] = g_signal_new(
        "title-changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
        0, NULL, NULL, g_cclosure_marshal_VOID__VOID, G_TYPE_NONE, 0);
    signals[SIG_CHILD_EXITED] = g_signal_new(
        "child-exited", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
        0, NULL, NULL, g_cclosure_marshal_VOID__VOID, G_TYPE_NONE, 0);
    signals[SIG_BEEP] = g_signal_new(
        "beep", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
        0, NULL, NULL, g_cclosure_marshal_VOID__VOID, G_TYPE_NONE, 0);
}

static void kt_term_init(KtTerm *t)
{
    t->pty_fd = -1;
    t->cols = 80;
    t->rows = 24;
    t->cursor_visible = TRUE;
    t->cursor_blink_cfg = TRUE;
    t->cursor_blink_prop = -1;
    t->cursor_shape_prop = -1;
    t->blink_on = TRUE;
    t->scrollback_max = 10000;
    t->redraw_scan = -1;
    t->scroll_on_keystroke = TRUE;
    t->opacity = 65535;
    gdk_color_parse("#d3d7cf", &t->fg);
    gdk_color_parse("#101114", &t->bg);
    t->cursor_color = t->fg;
    t->title_buf = g_string_new(NULL);
    t->dcs_buf = g_string_new(NULL);
    t->sel_buf = g_string_new(NULL);
    t->osc8_buf = g_string_new(NULL);
    t->match_cursor = GDK_HAND2;
    t->adjustment = GTK_ADJUSTMENT(gtk_adjustment_new(0, 0, t->rows, 1, 1, t->rows));
    g_object_ref_sink(t->adjustment);
    g_signal_connect(t->adjustment, "value-changed",
                     G_CALLBACK(on_adjustment_changed), t);

    gtk_widget_set_can_focus(GTK_WIDGET(t), TRUE);
    /* We paint every pixel of the expose ourselves, alpha included;
     * GTK must not fill the window with the opaque theme background
     * first (update_backing sets the X background instead). */
    gtk_widget_set_app_paintable(GTK_WIDGET(t), TRUE);
    gtk_widget_add_events(GTK_WIDGET(t),
                          GDK_KEY_PRESS_MASK | GDK_KEY_RELEASE_MASK |
                          GDK_BUTTON_PRESS_MASK |
                          GDK_BUTTON_RELEASE_MASK | GDK_POINTER_MOTION_MASK |
                          GDK_SCROLL_MASK | GDK_FOCUS_CHANGE_MASK |
                          GDK_LEAVE_NOTIFY_MASK);
    /* Dropped files are typed as shell-quoted paths by kt_tab.c. */
    static const GtkTargetEntry drop_targets[] = {
        { (char *)"text/uri-list", 0, 0 },
    };
    gtk_drag_dest_set(GTK_WIDGET(t), GTK_DEST_DEFAULT_ALL,
                      drop_targets, 1, GDK_ACTION_COPY);

    PangoFontDescription *fd =
        pango_font_description_from_string("Monospace 11");
    measure_font(t, fd);
    pango_font_description_free(fd);
    gtk_widget_set_size_request(GTK_WIDGET(t),
                                t->cols * t->cell_w, t->rows * t->cell_h);

    t->vt = vterm_new(t->rows, t->cols);
    vterm_set_utf8(t->vt, 1);
    vterm_output_set_callback(t->vt, on_vterm_output, t);
    t->screen = vterm_obtain_screen(t->vt);
    t->state = vterm_obtain_state(t->vt);
    static const VTermScreenCallbacks screen_cbs = {
        .damage = cb_damage,
        .movecursor = cb_movecursor,
        .settermprop = cb_settermprop,
        .bell = cb_bell,
        .resize = cb_resize,
        .sb_pushline = cb_sb_pushline,
        .sb_popline = cb_sb_popline,
        .sb_pushline2 = cb_sb_pushline2,
        .sb_popline2 = cb_sb_popline2,
        .sb_clear = cb_sb_clear,
    };
    vterm_screen_set_callbacks(t->screen, &screen_cbs, t);
    vterm_screen_set_damage_merge(t->screen, VTERM_DAMAGE_ROW);
    vterm_screen_enable_altscreen(t->screen, 1);
    vterm_screen_enable_reflow(t->screen, 1);
    static const VTermStateFallbacks fallbacks = {
        .csi = fb_csi,
        .osc = fb_osc,
        .dcs = fb_dcs,
        .apc = fb_apc,
    };
    vterm_screen_set_unrecognised_fallbacks(t->screen, &fallbacks, t);
    static const VTermSelectionCallbacks sel_cbs = {
        .set = sel_set,
        .query = sel_query,
    };
    /* The buffer is libvterm's OSC 52 workspace, per terminal. */
    char *sel_buffer = g_malloc(8192);
    vterm_state_set_selection_callbacks(t->state, &sel_cbs, t,
                                        sel_buffer, 8192);
    g_object_set_data_full(G_OBJECT(t), "kt-sel-buffer", sel_buffer, g_free);
    VTermColor fg = gdk_to_vterm(&t->fg), bg = gdk_to_vterm(&t->bg);
    vterm_screen_set_default_colors(t->screen, &fg, &bg);
    vterm_screen_reset(t->screen, 1);
    /* The reset emits cursor shape/blink props (block, blinking);
     * the program has not actually said anything, so forget them
     * or they would override the configured shape/blink forever
     * (kt_term_reset() already does this). */
    t->cursor_shape_prop = -1;
    t->cursor_blink_prop = -1;

    /* Multicontext: the user's configured IM (ibus, fcitx, ...)
     * when there is one, GTK's simple context otherwise -- the
     * simple one is what makes dead keys and compose work with no
     * IM daemon running, as in VTE. */
    t->im = gtk_im_multicontext_new();
    gtk_im_context_set_use_preedit(t->im, TRUE);
    g_signal_connect(t->im, "commit", G_CALLBACK(on_im_commit), t);
    g_signal_connect(t->im, "preedit-changed",
                     G_CALLBACK(on_im_preedit_changed), t);
    g_signal_connect(t->im, "preedit-start",
                     G_CALLBACK(on_im_preedit_start_end), t);
    g_signal_connect(t->im, "preedit-end",
                     G_CALLBACK(on_im_preedit_start_end), t);

    g_signal_connect(t, "realize", G_CALLBACK(on_realize), t);
    g_signal_connect(t, "unrealize", G_CALLBACK(on_unrealize), t);
    g_signal_connect(t, "expose-event", G_CALLBACK(on_expose), t);
    g_signal_connect(t, "key-press-event", G_CALLBACK(on_key_press), t);
    g_signal_connect(t, "key-release-event",
                     G_CALLBACK(on_key_release), t);
    g_signal_connect(t, "button-press-event", G_CALLBACK(on_button), t);
    g_signal_connect(t, "button-release-event", G_CALLBACK(on_button), t);
    g_signal_connect(t, "motion-notify-event", G_CALLBACK(on_motion), t);
    g_signal_connect_swapped(t, "leave-notify-event",
                             G_CALLBACK(match_clear_hover), t);
    g_signal_connect(t, "scroll-event", G_CALLBACK(on_scroll), t);
    g_signal_connect(t, "focus-in-event", G_CALLBACK(on_focus), t);
    g_signal_connect(t, "focus-out-event", G_CALLBACK(on_focus), t);
    g_signal_connect(t, "size-allocate", G_CALLBACK(on_size_allocate), t);
    t->blink_id = g_timeout_add(530, on_blink, t);
    sync_adjustment(t);
}

GtkWidget *kt_term_new(void)
{
    return g_object_new(KT_TYPE_TERM, NULL);
}
