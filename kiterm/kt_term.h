/* kt_term.h - kiterm's own terminal widget: GtkDrawingArea + libvterm
 * (vendored, see libvterm/VENDORED.md) + its own PTY, with sixel.
 * Replaces the VTE 0.28 widget the kiterm used before.
 *
 * Signals: "title-changed", "child-exited", "beep" (no arguments).
 *
 * Selection, copy, paste, search, IME/dead keys and URL match
 * (regex + OSC 8 hyperlinks) are real. */
#ifndef KT_TERM_H
#define KT_TERM_H

#include <gtk/gtk.h>

#define KT_TYPE_TERM (kt_term_get_type())
#define KT_TERM(obj) (G_TYPE_CHECK_INSTANCE_CAST((obj), KT_TYPE_TERM, KtTerm))
#define KT_IS_TERM(obj) (G_TYPE_CHECK_INSTANCE_TYPE((obj), KT_TYPE_TERM))

typedef struct _KtTerm KtTerm;
typedef struct _KtTermClass KtTermClass;

struct _KtTermClass {
    GtkDrawingAreaClass parent_class;
};

/* Cursor shapes, in the config file's order (kt_config.c kShapes). */
enum { KT_CURSOR_SHAPE_BLOCK, KT_CURSOR_SHAPE_IBEAM, KT_CURSOR_SHAPE_UNDERLINE };

GType kt_term_get_type(void);
GtkWidget *kt_term_new(void);

/* Spawn argv (NULL-terminated, searched in PATH) on a new PTY in cwd
 * (NULL = inherit), with TERM=xterm-256color set for the child.
 * On success *pid_out is the child; on failure returns FALSE with
 * *err set and no child running. */
gboolean kt_term_spawn(KtTerm *t, const char *cwd, char **argv,
                       GPid *pid_out, GError **err);

/* Settings (the old VTE setters, same meanings). */
void kt_term_set_font(KtTerm *t, const PangoFontDescription *fd);
void kt_term_set_colors(KtTerm *t, const GdkColor *fg, const GdkColor *bg,
                        const GdkColor *palette, int palette_size);
void kt_term_set_color_cursor(KtTerm *t, const GdkColor *cursor);
/* Default-background alpha, 0 (transparent) .. 65535 (opaque), the
 * old vte_terminal_set_opacity meaning: text, explicit cell
 * backgrounds, reversed cells and the cursor stay opaque.  Only
 * visible on an ARGB visual (compositor running); otherwise the
 * background is painted opaque.  Applies immediately. */
void kt_term_set_opacity(KtTerm *t, guint16 opacity);
void kt_term_set_scrollback_lines(KtTerm *t, int lines);
void kt_term_set_cursor_shape(KtTerm *t, int shape);
void kt_term_set_cursor_blink(KtTerm *t, gboolean blink);
void kt_term_set_scroll_on_output(KtTerm *t, gboolean on);
void kt_term_set_scroll_on_keystroke(KtTerm *t, gboolean on);
void kt_term_set_word_chars(KtTerm *t, const char *chars);
void kt_term_set_mouse_autohide(KtTerm *t, gboolean on);
void kt_term_set_size(KtTerm *t, int cols, int rows);

/* State. */
int kt_term_get_char_width(KtTerm *t);
int kt_term_get_char_height(KtTerm *t);
int kt_term_get_column_count(KtTerm *t);
int kt_term_get_row_count(KtTerm *t);
const char *kt_term_get_window_title(KtTerm *t);
int kt_term_get_pty(KtTerm *t);
GtkAdjustment *kt_term_get_adjustment(KtTerm *t);

/* I/O.  feed() shows bytes on the terminal, feed_child() types them. */
void kt_term_feed(KtTerm *t, const char *data, gssize len);
void kt_term_feed_child(KtTerm *t, const char *data, gssize len);
void kt_term_reset(KtTerm *t);

/* Clipboard/selection: drag, double-click word, triple-click
 * logical line, Shift+click extends, Shift+drag selects locally
 * even under mouse reporting.  Selection feeds PRIMARY; copy
 * feeds CLIPBOARD; paste is bracketed when the program asked. */
void kt_term_paste_clipboard(KtTerm *t);
void kt_term_copy_clipboard(KtTerm *t);
gboolean kt_term_get_has_selection(KtTerm *t);
void kt_term_select_all(KtTerm *t);
void kt_term_select_none(KtTerm *t);

/* Search scrollback + screen for the regex, scroll the match
 * into view and select it, like the old VTE search.  Setting a
 * new pattern keeps the current match as the anchor, so the
 * bar's incremental search stays near it. */
void kt_term_search_set_gregex(KtTerm *t, GRegex *re);
GRegex *kt_term_search_get_gregex(KtTerm *t);
void kt_term_search_set_wrap_around(KtTerm *t, gboolean wrap);
gboolean kt_term_search_find_next(KtTerm *t);
gboolean kt_term_search_find_previous(KtTerm *t);
/* URL match: regex over the logical line under the pointer
 * (wrap-joined), hand cursor + underline on hover; OSC 8
 * hyperlinks take precedence.  match_check takes view cells
 * and returns the URL at that cell, or NULL. */
int kt_term_match_add_gregex(KtTerm *t, GRegex *re);
void kt_term_match_set_cursor_type(KtTerm *t, int tag, GdkCursorType type);
char *kt_term_match_check(KtTerm *t, int col, int row, int *tag);

#endif
