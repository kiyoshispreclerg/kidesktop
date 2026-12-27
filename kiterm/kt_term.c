/* kt_term.c - kiterm's own terminal widget, replacing VTE 0.28.
 *
 * GtkDrawingArea + the vendored libvterm screen layer + its own PTY.
 * Rendering is cairo/pango with damage rectangles from libvterm;
 * scrollback is a ring of copied cell lines fed by sb_pushline;
 * sixel images arrive through the unrecognised-DCS fallback, are
 * decoded by kt_sixel.c and anchored to absolute scrollback lines.
 * libvterm answers DA1 without sixel, so the reply is rewritten on
 * its way to the PTY (see on_vterm_output).
 *
 * Grown from the 2026-12-26 spike that proved the approach; what is
 * still missing (selection, search, match, IME) is listed in
 * kt_term.h.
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
    int cols;
    int reverse_video;  /* DEC ?5 state when the line was pushed:
                         * libvterm folds it into attrs.reverse, so
                         * view_cell() re-folds against the current
                         * state before drawing */
    VTermScreenCell *cells;
} SbLine;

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

    /* scrollback */
    SbLine *sb;
    int sb_cap;
    int sb_count;
    long sb_total;              /* lines ever pushed (minus popped) */
    int scroll_off;             /* lines scrolled back from the bottom */
    GtkAdjustment *adjustment;
    gboolean syncing_adjustment;

    /* sixel */
    GString *dcs_buf;
    char dcs_cmd[64];
    GList *images;
    int pending_advance;        /* rows to move cursor after a sixel image */
    int scan_state;             /* stream splitter, see feed_bytes */

    /* OSC 52 accumulation */
    GString *sel_buf;

    /* stubs' remembered state (search/match stages) */
    GRegex *search_regex;
    gboolean search_wrap;
    GRegex *match_regex;
};

G_DEFINE_TYPE(KtTerm, kt_term, GTK_TYPE_DRAWING_AREA)

enum { SIG_TITLE_CHANGED, SIG_CHILD_EXITED, SIG_BEEP, N_SIGNALS };
static guint signals[N_SIGNALS];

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
    (void)widget;
    update_backing(user);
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

static int cb_sb_pushline(int cols, const VTermScreenCell *cells, void *user)
{
    KtTerm *t = user;
    t->sb_total++;
    if (t->scrollback_max > 0) {
        if (t->sb_count == t->sb_cap) {
            int cap = t->sb_cap ? t->sb_cap * 2 : 256;
            if (cap > t->scrollback_max)
                cap = t->scrollback_max;
            t->sb = g_renew(SbLine, t->sb, cap);
            t->sb_cap = cap;
        }
        if (t->sb_count == t->scrollback_max) {
            free(t->sb[0].cells);
            memmove(&t->sb[0], &t->sb[1],
                    (size_t)(t->sb_count - 1) * sizeof(SbLine));
            t->sb_count--;
        }
        SbLine *line = &t->sb[t->sb_count++];
        line->cols = cols;
        line->reverse_video = t->reverse_video;
        line->cells = g_memdup2(cells, (size_t)cols * sizeof(VTermScreenCell));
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

static int cb_sb_popline(int cols, VTermScreenCell *cells, void *user)
{
    KtTerm *t = user;
    if (t->sb_count == 0)
        return 0;
    SbLine *line = &t->sb[--t->sb_count];
    int n = cols < line->cols ? cols : line->cols;
    memcpy(cells, line->cells, (size_t)n * sizeof(VTermScreenCell));
    for (int i = n; i < cols; i++) {
        memset(&cells[i], 0, sizeof(cells[i]));
        cells[i].width = 1;
        vterm_color_rgb(&cells[i].fg, t->fg.red >> 8, t->fg.green >> 8,
                        t->fg.blue >> 8);
        vterm_color_rgb(&cells[i].bg, t->bg.red >> 8, t->bg.green >> 8,
                        t->bg.blue >> 8);
    }
    free(line->cells);
    t->sb_total--;
    if (t->scroll_off > t->sb_count)
        t->scroll_off = t->sb_count;
    sync_adjustment(t);
    return 1;
}

static void clear_scrollback(KtTerm *t)
{
    for (int i = 0; i < t->sb_count; i++)
        free(t->sb[i].cells);
    t->sb_count = 0;
    t->scroll_off = 0;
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

static int fb_osc(int command, VTermStringFragment frag, void *user)
{
    (void)command; (void)frag; (void)user;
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

static gboolean on_pty_readable(GIOChannel *chan, GIOCondition cond,
                                gpointer user)
{
    KtTerm *t = user;
    char buf[65536];
    gsize n = 0;
    GError *err = NULL;
    GIOStatus st = g_io_channel_read_chars(chan, buf, sizeof(buf), &n, &err);
    if (st == G_IO_STATUS_NORMAL && n > 0)
        feed_bytes(t, buf, n);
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

static void cell_colors(KtTerm *t, const VTermScreenCell *cell,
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
    *bg_is_default = cell->attrs.reverse == t->reverse_video &&
                     (t->reverse_video
                          ? VTERM_COLOR_IS_DEFAULT_FG(&cell->fg)
                          : VTERM_COLOR_IS_DEFAULT_BG(&cell->bg));
    VTermColor f = cell->fg, b = cell->bg;
    int rev = cell->attrs.reverse;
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
        SbLine *line = &t->sb[idx];
        if (col >= line->cols)
            return NULL;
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
    int col = 0;
    while (col < t->cols) {
        VTermScreenCell scratch;
        const VTermScreenCell *first = view_cell(t, vrow, col, &scratch);
        if (!first) {
            col++;
            continue;
        }
        VTermScreenCell style = *first;
        GString *text = g_string_new(NULL);
        int run_cols = 0;
        int c = col;
        while (c < t->cols) {
            VTermScreenCell sc2;
            const VTermScreenCell *cell = view_cell(t, vrow, c, &sc2);
            if (!cell || !same_style(&style, cell))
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
        cell_colors(t, &style, fg, bg, &bg_is_default);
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
    if (win && t->mouse_hidden)
        gdk_window_set_cursor(win, NULL);
    t->mouse_hidden = FALSE;
}

void kt_term_paste_clipboard(KtTerm *t)
{
    char *text = gtk_clipboard_wait_for_text(
        gtk_clipboard_get(GDK_SELECTION_CLIPBOARD));
    if (!text)
        return;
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

    if (t->scroll_on_keystroke)
        snap_to_bottom(t);
    if (t->mouse_autohide)
        hide_mouse(t);
    reset_blink(t);
    queue_cursor(t); /* typing shows the cursor now, not next tick */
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
    if (ev->type == GDK_BUTTON_PRESS) {
        gtk_widget_grab_focus(widget);
        show_mouse(t);
    }
    /* Button 3 is kiterm's context menu and Ctrl+button 1 is the URL
     * click (kt_tab.c, connected after this): never report those to
     * the program, even when it asked for mouse reporting. */
    if (ev->button == 3 || (ev->button == 1 && (ev->state & GDK_CONTROL_MASK)))
        return FALSE;
    if (t->mouse_mode == VTERM_PROP_MOUSE_NONE ||
        (ev->state & GDK_SHIFT_MASK))
        return FALSE;
    if (ev->button < 1 || ev->button > 3)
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
    if (ev->in)
        show_mouse(t);
    if (ev->in)
        vterm_state_focus_in(t->state);
    else
        vterm_state_focus_out(t->state);
    queue_cursor(t);
    return FALSE;
}

static void apply_winsize(KtTerm *t)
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
    t->cols = cols;
    t->rows = rows;
    vterm_set_size(t->vt, rows, cols);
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
    while (t->sb_count > t->scrollback_max) {
        free(t->sb[0].cells);
        memmove(&t->sb[0], &t->sb[1],
                (size_t)(t->sb_count - 1) * sizeof(SbLine));
        t->sb_count--;
    }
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
    t->cols = MAX(cols, 1);
    t->rows = MAX(rows, 1);
    vterm_set_size(t->vt, t->rows, t->cols);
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

/* ---------- stubs for the later stages ----------
 * Selection/copy, search and URL match land in the next stages.
 * These keep the surrounding UI working without pretending: there
 * is never a selection, copy does nothing, search and match find
 * nothing.  The patterns are remembered so kt_search.c's state
 * logic (pattern set -> step, not apply again) behaves as before. */

void kt_term_copy_clipboard(KtTerm *t) { (void)t; }
gboolean kt_term_get_has_selection(KtTerm *t) { (void)t; return FALSE; }
void kt_term_select_all(KtTerm *t) { (void)t; }
void kt_term_select_none(KtTerm *t) { (void)t; }

void kt_term_search_set_gregex(KtTerm *t, GRegex *re)
{
    if (t->search_regex)
        g_regex_unref(t->search_regex);
    t->search_regex = re ? g_regex_ref(re) : NULL;
}

GRegex *kt_term_search_get_gregex(KtTerm *t)
{
    return t->search_regex;
}

void kt_term_search_set_wrap_around(KtTerm *t, gboolean wrap)
{
    t->search_wrap = wrap;
}

gboolean kt_term_search_find_next(KtTerm *t) { (void)t; return FALSE; }
gboolean kt_term_search_find_previous(KtTerm *t) { (void)t; return FALSE; }

int kt_term_match_add_gregex(KtTerm *t, GRegex *re)
{
    if (t->match_regex)
        g_regex_unref(t->match_regex);
    t->match_regex = re ? g_regex_ref(re) : NULL;
    return 1;
}

void kt_term_match_set_cursor_type(KtTerm *t, int tag, GdkCursorType type)
{
    (void)t; (void)tag; (void)type;
}

char *kt_term_match_check(KtTerm *t, int col, int row, int *tag)
{
    (void)t; (void)col; (void)row;
    if (tag)
        *tag = 0;
    return NULL;
}

/* ---------- GObject ---------- */

static void kt_term_dispose(GObject *obj)
{
    KtTerm *t = KT_TERM(obj);
    if (t->blink_id) {
        g_source_remove(t->blink_id);
        t->blink_id = 0;
    }
    if (t->pty_watch) {
        g_source_remove(t->pty_watch);
        t->pty_watch = 0;
    }
    if (t->pty_fd >= 0) {
        close(t->pty_fd); /* the child gets SIGHUP, like closing VTE */
        t->pty_fd = -1;
    }
    G_OBJECT_CLASS(kt_term_parent_class)->dispose(obj);
}

static void kt_term_finalize(GObject *obj)
{
    KtTerm *t = KT_TERM(obj);
    for (int i = 0; i < t->sb_count; i++)
        free(t->sb[i].cells);
    g_free(t->sb);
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
    g_free(t->title);
    g_free(t->word_chars);
    if (t->search_regex)
        g_regex_unref(t->search_regex);
    if (t->match_regex)
        g_regex_unref(t->match_regex);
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
    t->scroll_on_keystroke = TRUE;
    t->opacity = 65535;
    gdk_color_parse("#d3d7cf", &t->fg);
    gdk_color_parse("#101114", &t->bg);
    t->cursor_color = t->fg;
    t->title_buf = g_string_new(NULL);
    t->dcs_buf = g_string_new(NULL);
    t->sel_buf = g_string_new(NULL);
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
                          GDK_KEY_PRESS_MASK | GDK_BUTTON_PRESS_MASK |
                          GDK_BUTTON_RELEASE_MASK | GDK_POINTER_MOTION_MASK |
                          GDK_SCROLL_MASK | GDK_FOCUS_CHANGE_MASK);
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

    g_signal_connect(t, "realize", G_CALLBACK(on_realize), t);
    g_signal_connect(t, "expose-event", G_CALLBACK(on_expose), t);
    g_signal_connect(t, "key-press-event", G_CALLBACK(on_key_press), t);
    g_signal_connect(t, "button-press-event", G_CALLBACK(on_button), t);
    g_signal_connect(t, "button-release-event", G_CALLBACK(on_button), t);
    g_signal_connect(t, "motion-notify-event", G_CALLBACK(on_motion), t);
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
