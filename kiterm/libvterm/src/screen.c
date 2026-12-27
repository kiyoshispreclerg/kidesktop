#include "vterm_internal.h"

#include <stdio.h>
#include <string.h>

#include "rect.h"
#include "utf8.h"

#define UNICODE_SPACE 0x20
#define UNICODE_LINEFEED 0x0a

#undef DEBUG_REFLOW

/* State of the pen at some moment in time, also used in a cell */
typedef struct
{
  /* After the bitfield */
  VTermColor   fg, bg;

  unsigned int bold      : 1;
  unsigned int underline : 2;
  unsigned int italic    : 1;
  unsigned int blink     : 1;
  unsigned int reverse   : 1;
  unsigned int conceal   : 1;
  unsigned int strike    : 1;
  unsigned int font      : 4; /* 0 to 9 */
  unsigned int small     : 1;
  unsigned int baseline  : 2;

  /* Extra state storage that isn't strictly pen-related */
  unsigned int protected_cell : 1;
  unsigned int dwl            : 1; /* on a DECDWL or DECDHL line */
  unsigned int dhl            : 2; /* on a DECDHL line (1=top 2=bottom) */
} ScreenPen;

/* Internal representation of a screen cell */
typedef struct
{
  uint32_t chars[VTERM_MAX_CHARS_PER_CELL];
  ScreenPen pen;
} ScreenCell;

struct VTermScreen
{
  VTerm *vt;
  VTermState *state;

  const VTermScreenCallbacks *callbacks;
  void *cbdata;

  VTermDamageSize damage_merge;
  /* start_row == -1 => no damage */
  VTermRect damaged;
  VTermRect pending_scrollrect;
  int pending_scroll_downward, pending_scroll_rightward;

  int rows;
  int cols;

  unsigned int global_reverse : 1;
  unsigned int reflow : 1;
  unsigned int cursor_line_start_on_resize : 1; /* kiterm local patch */

  /* Primary and Altscreen. buffers[1] is lazily allocated as needed */
  ScreenCell *buffers[2];

  /* buffer will == buffers[0] or buffers[1], depending on altscreen */
  ScreenCell *buffer;

  /* buffer for a single screen row used in scrollback storage callbacks */
  VTermScreenCell *sb_buffer;

  /* kiterm local patch: bottom scrollback line flows into the
   * screen top (live), and the screen part has since been
   * rewritten in place (stale): the scrollback head is then a
   * stale copy the consumer should drop instead of backfilling.
   * Scrolling output does not mark stale; only putglyph/erase
   * on the continuation top row does. */
  int sb_head_live;
  int sb_head_stale;

  ScreenPen pen;
};

static inline void clearcell(const VTermScreen *screen, ScreenCell *cell)
{
  cell->chars[0] = 0;
  cell->pen = screen->pen;
}

static inline ScreenCell *getcell(const VTermScreen *screen, int row, int col)
{
  if(row < 0 || row >= screen->rows)
    return NULL;
  if(col < 0 || col >= screen->cols)
    return NULL;
  return screen->buffer + (screen->cols * row) + col;
}

static ScreenCell *alloc_buffer(VTermScreen *screen, int rows, int cols)
{
  ScreenCell *new_buffer = vterm_allocator_malloc(screen->vt, sizeof(ScreenCell) * rows * cols);

  for(int row = 0; row < rows; row++) {
    for(int col = 0; col < cols; col++) {
      clearcell(screen, &new_buffer[row * cols + col]);
    }
  }

  return new_buffer;
}

static void damagerect(VTermScreen *screen, VTermRect rect)
{
  VTermRect emit;

  switch(screen->damage_merge) {
  case VTERM_DAMAGE_CELL:
    /* Always emit damage event */
    emit = rect;
    break;

  case VTERM_DAMAGE_ROW:
    /* Emit damage longer than one row. Try to merge with existing damage in
     * the same row */
    if(rect.end_row > rect.start_row + 1) {
      // Bigger than 1 line - flush existing, emit this
      vterm_screen_flush_damage(screen);
      emit = rect;
    }
    else if(screen->damaged.start_row == -1) {
      // None stored yet
      screen->damaged = rect;
      return;
    }
    else if(rect.start_row == screen->damaged.start_row) {
      // Merge with the stored line
      if(screen->damaged.start_col > rect.start_col)
        screen->damaged.start_col = rect.start_col;
      if(screen->damaged.end_col < rect.end_col)
        screen->damaged.end_col = rect.end_col;
      return;
    }
    else {
      // Emit the currently stored line, store a new one
      emit = screen->damaged;
      screen->damaged = rect;
    }
    break;

  case VTERM_DAMAGE_SCREEN:
  case VTERM_DAMAGE_SCROLL:
    /* Never emit damage event */
    if(screen->damaged.start_row == -1)
      screen->damaged = rect;
    else {
      rect_expand(&screen->damaged, &rect);
    }
    return;

  default:
    DEBUG_LOG("TODO: Maybe merge damage for level %d\n", screen->damage_merge);
    return;
  }

  if(screen->callbacks && screen->callbacks->damage)
    (*screen->callbacks->damage)(emit, screen->cbdata);
}

static void damagescreen(VTermScreen *screen)
{
  VTermRect rect = {
    .start_row = 0,
    .end_row   = screen->rows,
    .start_col = 0,
    .end_col   = screen->cols,
  };

  damagerect(screen, rect);
}

static void sb_head_maybe_stale(VTermScreen *screen, int row)
{
  if(row == 0 && screen->sb_head_live &&
     screen->buffer == screen->buffers[BUFIDX_PRIMARY]) {
    const VTermLineInfo *top = vterm_state_get_lineinfo(screen->state, 0);
    if(top && top->continuation)
      screen->sb_head_stale = 1;
  }
}

static int putglyph(VTermGlyphInfo *info, VTermPos pos, void *user)
{
  VTermScreen *screen = user;
  ScreenCell *cell = getcell(screen, pos.row, pos.col);
  sb_head_maybe_stale(screen, pos.row);

  if(!cell)
    return 0;

  int i;
  for(i = 0; i < VTERM_MAX_CHARS_PER_CELL && info->chars[i]; i++) {
    cell->chars[i] = info->chars[i];
    cell->pen = screen->pen;
  }
  if(i < VTERM_MAX_CHARS_PER_CELL)
    cell->chars[i] = 0;

  for(int col = 1; col < info->width; col++)
    getcell(screen, pos.row, pos.col + col)->chars[0] = (uint32_t)-1;

  VTermRect rect = {
    .start_row = pos.row,
    .end_row   = pos.row+1,
    .start_col = pos.col,
    .end_col   = pos.col+info->width,
  };

  cell->pen.protected_cell = info->protected_cell;
  cell->pen.dwl            = info->dwl;
  cell->pen.dhl            = info->dhl;

  damagerect(screen, rect);

  return 1;
}

/* Defined with the resize code below; see the kiterm local patch
 * note there. */
static void sb_push_buffer_row(VTermScreen *screen,
    const ScreenCell *buffer, int cols, int row, int wraps);

static void sb_pushline_from_row(VTermScreen *screen, int row, int wraps)
{
  sb_push_buffer_row(screen, screen->buffer, screen->cols, row, wraps);
}

static int moverect_internal(VTermRect dest, VTermRect src, void *user)
{
  VTermScreen *screen = user;

  if(screen->callbacks &&
     (screen->callbacks->sb_pushline2 || screen->callbacks->sb_pushline) &&
     dest.start_row == 0 && dest.start_col == 0 &&        // starts top-left corner
     dest.end_col == screen->cols &&                      // full width
     screen->buffer == screen->buffers[BUFIDX_PRIMARY]) { // not altscreen
    /* Lineinfos have already shifted by the time we are called, so
     * only the last pushed row's wraps flag is still exact (it is
     * the new top row's continuation); earlier rows in a multi-line
     * batch fall back to the full-width heuristic. */
    const VTermLineInfo *top = vterm_state_get_lineinfo(screen->state, 0);
    for(int row = 0; row < src.start_row; row++) {
      int wraps;
      if(row == src.start_row - 1)
        wraps = top && top->continuation;
      else
        wraps = getcell(screen, row, screen->cols - 1)->chars[0] != 0;
      sb_pushline_from_row(screen, row, wraps);
    }
  }

  int cols = src.end_col - src.start_col;
  int downward = src.start_row - dest.start_row;

  int init_row, test_row, inc_row;
  if(downward < 0) {
    init_row = dest.end_row - 1;
    test_row = dest.start_row - 1;
    inc_row  = -1;
  }
  else {
    init_row = dest.start_row;
    test_row = dest.end_row;
    inc_row  = +1;
  }

  for(int row = init_row; row != test_row; row += inc_row)
    memmove(getcell(screen, row, dest.start_col),
            getcell(screen, row + downward, src.start_col),
            cols * sizeof(ScreenCell));

  return 1;
}

static int moverect_user(VTermRect dest, VTermRect src, void *user)
{
  VTermScreen *screen = user;

  if(screen->callbacks && screen->callbacks->moverect) {
    if(screen->damage_merge != VTERM_DAMAGE_SCROLL)
      // Avoid an infinite loop
      vterm_screen_flush_damage(screen);

    if((*screen->callbacks->moverect)(dest, src, screen->cbdata))
      return 1;
  }

  damagerect(screen, dest);

  return 1;
}

static int erase_internal(VTermRect rect, int selective, void *user)
{
  VTermScreen *screen = user;
  sb_head_maybe_stale(screen, rect.start_row);

  for(int row = rect.start_row; row < screen->state->rows && row < rect.end_row; row++) {
    const VTermLineInfo *info = vterm_state_get_lineinfo(screen->state, row);

    for(int col = rect.start_col; col < rect.end_col; col++) {
      ScreenCell *cell = getcell(screen, row, col);

      if(selective && cell->pen.protected_cell)
        continue;

      cell->chars[0] = 0;
      cell->pen = (ScreenPen){
        /* Only copy .fg and .bg; leave things like rv in reset state */
        .fg = screen->pen.fg,
        .bg = screen->pen.bg,
      };
      cell->pen.dwl = info->doublewidth;
      cell->pen.dhl = info->doubleheight;
    }
  }

  return 1;
}

static int erase_user(VTermRect rect, int selective, void *user)
{
  VTermScreen *screen = user;

  damagerect(screen, rect);

  return 1;
}

static int erase(VTermRect rect, int selective, void *user)
{
  erase_internal(rect, selective, user);
  return erase_user(rect, 0, user);
}

static int scrollrect(VTermRect rect, int downward, int rightward, void *user)
{
  VTermScreen *screen = user;

  if(screen->damage_merge != VTERM_DAMAGE_SCROLL) {
    vterm_scroll_rect(rect, downward, rightward,
        moverect_internal, erase_internal, screen);

    vterm_screen_flush_damage(screen);

    vterm_scroll_rect(rect, downward, rightward,
        moverect_user, erase_user, screen);

    return 1;
  }

  if(screen->damaged.start_row != -1 &&
     !rect_intersects(&rect, &screen->damaged)) {
    vterm_screen_flush_damage(screen);
  }

  if(screen->pending_scrollrect.start_row == -1) {
    screen->pending_scrollrect = rect;
    screen->pending_scroll_downward  = downward;
    screen->pending_scroll_rightward = rightward;
  }
  else if(rect_equal(&screen->pending_scrollrect, &rect) &&
     ((screen->pending_scroll_downward  == 0 && downward  == 0) ||
      (screen->pending_scroll_rightward == 0 && rightward == 0))) {
    screen->pending_scroll_downward  += downward;
    screen->pending_scroll_rightward += rightward;
  }
  else {
    vterm_screen_flush_damage(screen);

    screen->pending_scrollrect = rect;
    screen->pending_scroll_downward  = downward;
    screen->pending_scroll_rightward = rightward;
  }

  vterm_scroll_rect(rect, downward, rightward,
      moverect_internal, erase_internal, screen);

  if(screen->damaged.start_row == -1)
    return 1;

  if(rect_contains(&rect, &screen->damaged)) {
    /* Scroll region entirely contains the damage; just move it */
    vterm_rect_move(&screen->damaged, -downward, -rightward);
    rect_clip(&screen->damaged, &rect);
  }
  /* There are a number of possible cases here, but lets restrict this to only
   * the common case where we might actually gain some performance by
   * optimising it. Namely, a vertical scroll that neatly cuts the damage
   * region in half.
   */
  else if(rect.start_col <= screen->damaged.start_col &&
          rect.end_col   >= screen->damaged.end_col &&
          rightward == 0) {
    if(screen->damaged.start_row >= rect.start_row &&
       screen->damaged.start_row  < rect.end_row) {
      screen->damaged.start_row -= downward;
      if(screen->damaged.start_row < rect.start_row)
        screen->damaged.start_row = rect.start_row;
      if(screen->damaged.start_row > rect.end_row)
        screen->damaged.start_row = rect.end_row;
    }
    if(screen->damaged.end_row >= rect.start_row &&
       screen->damaged.end_row  < rect.end_row) {
      screen->damaged.end_row -= downward;
      if(screen->damaged.end_row < rect.start_row)
        screen->damaged.end_row = rect.start_row;
      if(screen->damaged.end_row > rect.end_row)
        screen->damaged.end_row = rect.end_row;
    }
  }
  else {
    DEBUG_LOG("TODO: Just flush and redo damaged=" STRFrect " rect=" STRFrect "\n",
        ARGSrect(screen->damaged), ARGSrect(rect));
  }

  return 1;
}

static int movecursor(VTermPos pos, VTermPos oldpos, int visible, void *user)
{
  VTermScreen *screen = user;

  if(screen->callbacks && screen->callbacks->movecursor)
    return (*screen->callbacks->movecursor)(pos, oldpos, visible, screen->cbdata);

  return 0;
}

static int setpenattr(VTermAttr attr, VTermValue *val, void *user)
{
  VTermScreen *screen = user;

  switch(attr) {
  case VTERM_ATTR_BOLD:
    screen->pen.bold = val->boolean;
    return 1;
  case VTERM_ATTR_UNDERLINE:
    screen->pen.underline = val->number;
    return 1;
  case VTERM_ATTR_ITALIC:
    screen->pen.italic = val->boolean;
    return 1;
  case VTERM_ATTR_BLINK:
    screen->pen.blink = val->boolean;
    return 1;
  case VTERM_ATTR_REVERSE:
    screen->pen.reverse = val->boolean;
    return 1;
  case VTERM_ATTR_CONCEAL:
    screen->pen.conceal = val->boolean;
    return 1;
  case VTERM_ATTR_STRIKE:
    screen->pen.strike = val->boolean;
    return 1;
  case VTERM_ATTR_FONT:
    screen->pen.font = val->number;
    return 1;
  case VTERM_ATTR_FOREGROUND:
    screen->pen.fg = val->color;
    return 1;
  case VTERM_ATTR_BACKGROUND:
    screen->pen.bg = val->color;
    return 1;
  case VTERM_ATTR_SMALL:
    screen->pen.small = val->boolean;
    return 1;
  case VTERM_ATTR_BASELINE:
    screen->pen.baseline = val->number;
    return 1;

  case VTERM_N_ATTRS:
    return 0;
  }

  return 0;
}

static int settermprop(VTermProp prop, VTermValue *val, void *user)
{
  VTermScreen *screen = user;

  switch(prop) {
  case VTERM_PROP_ALTSCREEN:
    if(val->boolean && !screen->buffers[BUFIDX_ALTSCREEN])
      return 0;

    screen->buffer = val->boolean ? screen->buffers[BUFIDX_ALTSCREEN] : screen->buffers[BUFIDX_PRIMARY];
    /* only send a damage event on disable; because during enable there's an
     * erase that sends a damage anyway
     */
    if(!val->boolean)
      damagescreen(screen);
    break;
  case VTERM_PROP_REVERSE:
    screen->global_reverse = val->boolean;
    damagescreen(screen);
    break;
  default:
    ; /* ignore */
  }

  if(screen->callbacks && screen->callbacks->settermprop)
    return (*screen->callbacks->settermprop)(prop, val, screen->cbdata);

  return 1;
}

static int bell(void *user)
{
  VTermScreen *screen = user;

  if(screen->callbacks && screen->callbacks->bell)
    return (*screen->callbacks->bell)(screen->cbdata);

  return 0;
}

/* Stream width of one segment: position after the last cell that
 * carries something (glyph, reverse, explicit background).
 * kiterm local patch: upstream counted a wrapped segment as a
 * full old_cols even when its tail was blank cells, so a short
 * segment that had landed on screen (backfilled head of a wrapped
 * line) gained a rowful of invented blanks at the next resize,
 * and erased/tab blanks at a wrap point became spaces.  Typed
 * spaces are glyphs (0x20) and still count. */
static int line_popcount(ScreenCell *buffer, int row, int rows, int cols)
{
  (void)rows;
  int col = cols - 1;
  while(col >= 0) {
    ScreenCell *cell = &buffer[row * cols + col];
    if(cell->chars[0] || cell->pen.reverse ||
       !VTERM_COLOR_IS_DEFAULT_BG(&cell->pen.bg))
      break;
    col--;
  }
  return col + 1;
}

#define REFLOW (screen->reflow)

/* kiterm local patch: scrollback push/pop with wrap information.
 * Upstream sb_pushline/sb_popline carry no continuation flag, so a
 * consumer cannot tell a wrapped segment from a whole line: on
 * resize the boundary logical line lost every segment after the
 * first (only rows up to its first segment were pushed), and
 * backfill popped old-width segments into a new-width grid,
 * truncating them and losing their continuation flag.  The
 * optional sb_pushline2/sb_popline2 callbacks fix both: push
 * reports whether the segment flows into the next line, pop is
 * asked for a segment already rewrapped to the new width and
 * reports whether it continues the line above it.  Consumers
 * without the new callbacks keep the old behaviour, except that
 * no segment is silently dropped any more. */

static void cell_to_external(const VTermScreen *screen,
    const ScreenCell *intcell, int next_cont, VTermScreenCell *cell)
{
  for(int i = 0; i < VTERM_MAX_CHARS_PER_CELL; i++) {
    cell->chars[i] = intcell->chars[i];
    if(!intcell->chars[i])
      break;
  }
  cell->attrs.bold      = intcell->pen.bold;
  cell->attrs.underline = intcell->pen.underline;
  cell->attrs.italic    = intcell->pen.italic;
  cell->attrs.blink     = intcell->pen.blink;
  cell->attrs.reverse   = intcell->pen.reverse ^ screen->global_reverse;
  cell->attrs.conceal   = intcell->pen.conceal;
  cell->attrs.strike    = intcell->pen.strike;
  cell->attrs.font      = intcell->pen.font;
  cell->attrs.small     = intcell->pen.small;
  cell->attrs.baseline  = intcell->pen.baseline;
  cell->attrs.dwl       = intcell->pen.dwl;
  cell->attrs.dhl       = intcell->pen.dhl;
  cell->fg = intcell->pen.fg;
  cell->bg = intcell->pen.bg;
  cell->width = next_cont ? 2 : 1;
}

static void sb_push_cells(VTermScreen *screen, int cols,
    const VTermScreenCell *cells, int wraps)
{
  if(!screen->callbacks)
    return;
  if(screen->callbacks->sb_pushline2)
    (*screen->callbacks->sb_pushline2)(cols, cells, wraps, screen->cbdata);
  else if(screen->callbacks->sb_pushline)
    (*screen->callbacks->sb_pushline)(cols, cells, screen->cbdata);
  screen->sb_head_live = wraps;
  screen->sb_head_stale = 0;
}

int vterm_screen_sb_head_stale(VTermScreen *screen)
{
  return screen->sb_head_stale;
}

void vterm_screen_sb_head_dropped(VTermScreen *screen)
{
  screen->sb_head_live = 0;
  screen->sb_head_stale = 0;
}

/* Push one row of an arbitrary buffer (not necessarily the active
 * one: during resize the primary buffer is pushed even while the
 * altscreen is showing, which the old get_cell-based path read
 * from the wrong buffer).  sb_buffer must hold cols cells; the
 * resize entry point sizes it for max(old, new) columns. */
static void sb_push_buffer_row(VTermScreen *screen,
    const ScreenCell *buffer, int cols, int row, int wraps)
{
  for(int col = 0; col < cols; col++) {
    const ScreenCell *cell = &buffer[row * cols + col];
    int next_cont = col + 1 < cols &&
      buffer[row * cols + col + 1].chars[0] == (uint32_t)-1;
    cell_to_external(screen, cell, next_cont, &screen->sb_buffer[col]);
  }
  sb_push_cells(screen, cols, screen->sb_buffer, wraps);
}

/* A logical line as a flat cell stream.  Segments have variable
 * stream widths (see line_popcount), so stream index -> old cell
 * goes through the per-segment offsets array (nseg + 1 entries,
 * offsets[nseg] == total width). */
static const ScreenCell *stream_cell(const ScreenCell *old_buffer,
    int old_cols, int row_start, const int *offsets, int nseg, int idx)
{
  int seg = 0;
  while(seg + 1 < nseg && idx >= offsets[seg + 1])
    seg++;
  return &old_buffer[(row_start + seg) * old_cols + (idx - offsets[seg])];
}

static int stream_is_wide_main(const ScreenCell *old_buffer,
    int old_cols, int row_start, const int *offsets, int nseg,
    int idx, int width)
{
  uint32_t c = stream_cell(old_buffer, old_cols, row_start, offsets,
      nseg, idx)->chars[0];
  return c != 0 && c != (uint32_t)-1 && idx + 1 < width &&
    stream_cell(old_buffer, old_cols, row_start, offsets, nseg,
        idx + 1)->chars[0] == (uint32_t)-1;
}

/* Segment start offsets for rewrapping width cells into new_cols,
 * never splitting a double-width char across segments (it moves
 * to the next segment, leaving a blank pad).  starts[] must hold
 * width + 2 ints.  Returns the segment count (at least 1). */
static int reflow_segments(const ScreenCell *old_buffer, int old_cols,
    int row_start, const int *offsets, int nseg, int width,
    int new_cols, int *starts)
{
  int height = 0, idx = 0;
  if(width == 0) {
    starts[0] = starts[1] = 0;
    return 1;
  }
  while(idx < width) {
    starts[height++] = idx;
    int col = 0;
    while(idx < width && col < new_cols) {
      if(col > 0 && col == new_cols - 1 &&
         stream_is_wide_main(old_buffer, old_cols, row_start, offsets,
             nseg, idx, width))
        break;
      idx++;
      col++;
    }
  }
  starts[height] = width;
  return height;
}

static void resize_buffer(VTermScreen *screen, int bufidx, int new_rows, int new_cols, bool active, VTermStateFields *statefields)
{
  int old_rows = screen->rows;
  int old_cols = screen->cols;

  ScreenCell *old_buffer = screen->buffers[bufidx];
  VTermLineInfo *old_lineinfo = statefields->lineinfos[bufidx];

  ScreenCell *new_buffer = vterm_allocator_malloc(screen->vt, sizeof(ScreenCell) * new_rows * new_cols);
  VTermLineInfo *new_lineinfo = vterm_allocator_malloc(screen->vt, sizeof(new_lineinfo[0]) * new_rows);

  int old_row = old_rows - 1;
  int new_row = new_rows - 1;

  VTermPos old_cursor = statefields->pos;
  VTermPos new_cursor = { -1, -1 };

  /* Keep track of the final row that is known to be blank, so we know what
   * spare space we have for scrolling into
   */
  int final_blank_row = new_rows;

  while(old_row >= 0) {
    int old_row_end = old_row;
    /* TODO: Stop if dwl or dhl */
    /* kiterm local patch: stop at the top row.  A logical line that
     * started above the screen (top row is a continuation) used to
     * walk old_row to -1, inventing a phantom segment: width was
     * overcounted (spurious fall-off-the-top, cursor never mapped,
     * abort below) and, when it fit, the copy read before the
     * buffer.  Reflow only the visible part of such a line. */
    while(REFLOW && old_lineinfo && old_row > 0 && old_lineinfo[old_row].continuation)
      old_row--;
    int old_row_start = old_row;

    int nseg = old_row_end - old_row_start + 1;
    int *offsets = vterm_allocator_malloc(screen->vt,
        sizeof(int) * (nseg + 1));
    int width = 0;
    for(int seg = 0; seg < nseg; seg++) {
      offsets[seg] = width;
      width += line_popcount(old_buffer, old_row_start + seg,
          old_rows, old_cols);
    }
    offsets[nseg] = width;

    if(final_blank_row == (new_row + 1) && width == 0)
      final_blank_row = new_row;

    /* kiterm local patch: wide-aware segment breaks. */
    int *starts = vterm_allocator_malloc(screen->vt,
        sizeof(int) * (width + 2));
    int new_height;
    if(REFLOW) {
      new_height = reflow_segments(old_buffer, old_cols, old_row_start,
          offsets, nseg, width, new_cols, starts);
    }
    else {
      starts[0] = 0;
      starts[1] = width < new_cols ? width : new_cols;
      new_height = 1;
    }

    /* kiterm local patch: cursor mapping preserves the cursor's
     * segment offset within its logical line (and its column,
     * clamped), not its logical cell position.  Classic readline
     * redraws the prompt on SIGWINCH by clearing the previous
     * layout -- CR, erase, cursor-up (previous prompt lines - 1)
     * -- from wherever the cursor is.  If reflow first moves the
     * cursor to the prompt's new logical end, that clearing
     * misses the first segment(s) and the prompt duplicates at
     * every resize step, concatenating fragments.  Keeping the
     * offset the program last saw makes its clearing land exactly
     * on the old segments, which its rewrite then overwrites.
     *
     * Newer readline instead redraws with a bare CR + erase-line
     * + prompt and no cursor-up at all (verified from a real
     * diagnostic log: every SIGWINCH redraw was exactly that).
     * That style expects the cursor on the prompt's first row:
     * shrinking works either way (offset 0), but growing back
     * from a wrapped prompt strands a segment-offset cursor on a
     * blank row below the collapsed prompt, and the redraw
     * writes a second prompt there -- one copy per cycle.  The
     * two styles are incompatible, so the consumer selects with
     * vterm_screen_set_cursor_line_start_on_resize() after
     * observing the child's redraw; line-start mode puts the
     * cursor on the first row of its logical line (primary
     * buffer only). */
    int cursor_offset = -1;
    if(old_cursor.row >= old_row_start && old_cursor.row <= old_row_end)
      cursor_offset = old_cursor.row - old_row_start;

    int new_row_end = new_row;
    int new_row_start = new_row - new_height + 1;

    int spare_rows = new_rows - final_blank_row;

    if(new_row_start < 0 && /* we'd fall off the top */
        spare_rows >= 0 && /* we actually have spare rows */
        (!active || new_cursor.row == -1 || (new_cursor.row - new_row_start) < new_rows))
    {
      /* Attempt to scroll content down into the blank rows at the bottom to
       * make it fit
       */
      int downwards = -new_row_start;
      if(downwards > spare_rows)
        downwards = spare_rows;
      int rowcount = new_rows - downwards;

      memmove(&new_buffer[downwards * new_cols], &new_buffer[0],   rowcount * new_cols * sizeof(ScreenCell));
      memmove(&new_lineinfo[downwards],          &new_lineinfo[0], rowcount            * sizeof(new_lineinfo[0]));

      new_row += downwards;
      new_row_start += downwards;
      new_row_end += downwards;

      if(new_cursor.row >= 0)
        new_cursor.row += downwards;

      final_blank_row += downwards;
    }

    int top_continuation = REFLOW && old_lineinfo &&
      old_row_start == 0 && old_lineinfo[0].continuation;

    if(new_row_start < 0) {
      /* kiterm local patch: the boundary logical line does not
       * fit whole.  Upstream pushed only the rows up to its first
       * segment and dropped the rest of the line on the floor --
       * every shrink past a wrapped line ate its tail.  Instead:
       * keep the last segments that fit on screen (so a wrapped
       * prompt in a tiny window stays visible), push the head
       * segments, rewrapped, and every row above the line, each
       * with its exact wraps flag. */
      int available = new_row + 1;
      if(available < 0)
        available = 0;
      int tail_segs = new_height < available ? new_height : available;
      int head_segs = new_height - tail_segs;

      if(bufidx == BUFIDX_PRIMARY && screen->callbacks &&
         (screen->callbacks->sb_pushline2 ||
          screen->callbacks->sb_pushline)) {
        for(int row = 0; row < old_row_start; row++) {
          int wraps = old_lineinfo && old_lineinfo[row + 1].continuation;
          sb_push_buffer_row(screen, old_buffer, old_cols, row, wraps);
        }
        for(int seg = 0; seg < head_segs; seg++) {
          for(int col = 0; col < new_cols; col++) {
            int idx = starts[seg] + col;
            VTermScreenCell *dst = &screen->sb_buffer[col];
            if(idx < starts[seg + 1]) {
              const ScreenCell *cell = stream_cell(old_buffer, old_cols,
                  old_row_start, offsets, nseg, idx);
              int next_cont = idx + 1 < width &&
                stream_cell(old_buffer, old_cols, old_row_start,
                    offsets, nseg, idx + 1)->chars[0] == (uint32_t)-1;
              cell_to_external(screen, cell, next_cont, dst);
              if(dst->chars[0] == (uint32_t)-1 && col == 0)
                dst->chars[0] = 0; /* orphan continuation */
            }
            else {
              memset(dst, 0, sizeof(*dst));
              dst->width = 1;
              dst->fg = screen->pen.fg;
              dst->bg = screen->pen.bg;
            }
          }
          /* Push at the segment's stream width, not the grid
           * width: a short head segment (wide-char pad) padded to
           * new_cols would invent blank cells in the middle of
           * the logical line when the consumer rejoins it. */
          sb_push_cells(screen, starts[seg + 1] - starts[seg],
              screen->sb_buffer, seg + 1 < head_segs || tail_segs > 0);
        }
      }

      for(int seg = head_segs; seg < new_height; seg++) {
        int row = seg - head_segs;
        int col = 0;
        for(int idx = starts[seg]; idx < starts[seg + 1] && col < new_cols;
            idx++, col++) {
          ScreenCell *dst = &new_buffer[row * new_cols + col];
          *dst = *stream_cell(old_buffer, old_cols, old_row_start,
              offsets, nseg, idx);
          if(dst->chars[0] == (uint32_t)-1 && col == 0)
            dst->chars[0] = 0;
        }
        for(; col < new_cols; col++)
          clearcell(screen, &new_buffer[row * new_cols + col]);
        new_lineinfo[row] = old_lineinfo ? old_lineinfo[old_row_start]
                                         : (VTermLineInfo){ 0 };
        new_lineinfo[row].continuation =
          seg > head_segs || head_segs > 0 || top_continuation;
      }

      if(cursor_offset >= 0) {
        /* Virtual line start is -head_segs.  Row may fall outside
         * the grid; the shift at the end of resize_buffer makes
         * room instead of clamping, which would break the
         * segment-offset invariant readline relies on. */
        new_cursor.row = (screen->cursor_line_start_on_resize &&
          bufidx == BUFIDX_PRIMARY ? 0 : cursor_offset) - head_segs;
        new_cursor.col = old_cursor.col;
        if(new_cursor.col >= new_cols)
          new_cursor.col = new_cols - 1;
        if(new_cursor.col < 0)
          new_cursor.col = 0;
      }

      vterm_allocator_free(screen->vt, starts);
      vterm_allocator_free(screen->vt, offsets);
      old_row = -1;
      new_row = -1;
      break;
    }

    for(int seg = 0; seg < new_height; seg++) {
      int row = new_row_start + seg;
      int col = 0;
      for(int idx = starts[seg]; idx < starts[seg + 1] && col < new_cols;
          idx++, col++) {
        ScreenCell *dst = &new_buffer[row * new_cols + col];
        *dst = *stream_cell(old_buffer, old_cols, old_row_start,
            offsets, nseg, idx);
        if(dst->chars[0] == (uint32_t)-1 && col == 0)
          dst->chars[0] = 0;
      }
      for(; col < new_cols; col++)
        clearcell(screen, &new_buffer[row * new_cols + col]);
      new_lineinfo[row] = old_lineinfo ? old_lineinfo[old_row_start]
                                       : (VTermLineInfo){ 0 };
      /* kiterm local patch: keep the continuation flag on the first
       * visible segment of a line that started above the screen. */
      new_lineinfo[row].continuation = seg > 0 || top_continuation;
    }
    if(cursor_offset >= 0) {
      /* Row may fall below the grid when the line rewraps to
       * fewer segments than the cursor offset (grow) and the
       * line sits at the bottom; shifted into view below. */
      new_cursor.row = new_row_start +
        (screen->cursor_line_start_on_resize &&
         bufidx == BUFIDX_PRIMARY ? 0 : cursor_offset);
      new_cursor.col = old_cursor.col;
      if(new_cursor.col >= new_cols)
        new_cursor.col = new_cols - 1;
      if(new_cursor.col < 0)
        new_cursor.col = 0;
    }

    vterm_allocator_free(screen->vt, starts);
    vterm_allocator_free(screen->vt, offsets);
    old_row = old_row_start - 1;
    new_row = new_row_start - 1;
  }

  /* kiterm local patch: never abort on resize; clamp the cursor
   * as a belt-and-braces fallback (see VENDORED.md). */
  if(active && (new_cursor.row == -1 || new_cursor.col == -1)) {
    new_cursor.row = 0;
    new_cursor.col = old_cursor.col;
    if(new_cursor.col >= new_cols)
      new_cursor.col = new_cols - 1;
    if(new_cursor.col < 0)
      new_cursor.col = 0;
  }

  if(new_row >= 0 && bufidx == BUFIDX_PRIMARY &&
      screen->callbacks &&
      (screen->callbacks->sb_popline2 || screen->callbacks->sb_popline)) {
    /* Try to backfill rows by popping scrollback buffer.
     * kiterm local patch: with sb_popline2 the consumer returns a
     * segment already rewrapped to new_cols plus its continuation
     * flag; upstream popped old-width segments and copied
     * min(old, new) columns, truncating text whenever the window
     * had narrowed since the line was pushed, and left the
     * continuation flag zeroed. */
    while(new_row >= 0) {
      int continuation = 0;
      int popped;
      if(screen->callbacks->sb_popline2)
        popped = screen->callbacks->sb_popline2(new_cols,
            screen->sb_buffer, &continuation, screen->cbdata);
      else
        popped = screen->callbacks->sb_popline(old_cols,
            screen->sb_buffer, screen->cbdata);
      if(!popped) {
        screen->sb_head_live = 0;
        screen->sb_head_stale = 0;
        break;
      }
      screen->sb_head_live = continuation;
      screen->sb_head_stale = 0;

      int src_cols = screen->callbacks->sb_popline2 ? new_cols : old_cols;
      VTermPos pos = { .row = new_row };
      for(pos.col = 0; pos.col < src_cols && pos.col < new_cols; ) {
        VTermScreenCell *src = &screen->sb_buffer[pos.col];
        ScreenCell *dst = &new_buffer[pos.row * new_cols + pos.col];

        for(int i = 0; i < VTERM_MAX_CHARS_PER_CELL; i++) {
          dst->chars[i] = src->chars[i];
          if(!src->chars[i])
            break;
        }
        if(dst->chars[0] == (uint32_t)-1 && pos.col == 0)
          dst->chars[0] = 0;

        dst->pen.bold      = src->attrs.bold;
        dst->pen.underline = src->attrs.underline;
        dst->pen.italic    = src->attrs.italic;
        dst->pen.blink     = src->attrs.blink;
        dst->pen.reverse   = src->attrs.reverse ^ screen->global_reverse;
        dst->pen.conceal   = src->attrs.conceal;
        dst->pen.strike    = src->attrs.strike;
        dst->pen.font      = src->attrs.font;
        dst->pen.small     = src->attrs.small;
        dst->pen.baseline  = src->attrs.baseline;

        dst->pen.fg = src->fg;
        dst->pen.bg = src->bg;

        if(src->width == 2 && pos.col < (new_cols-1))
          (dst + 1)->chars[0] = (uint32_t) -1;

        pos.col += src->width > 0 ? src->width : 1;
      }
      for( ; pos.col < new_cols; pos.col++)
        clearcell(screen, &new_buffer[pos.row * new_cols + pos.col]);
      new_lineinfo[new_row] = (VTermLineInfo){ 0 };
      new_lineinfo[new_row].continuation = continuation;
      new_row--;

      if(active)
        statefields->pos.row++;
    }
  }
  if(new_row >= 0) {
    /* Scroll new rows back up to the top and fill in blanks at the bottom */
    int moverows = new_rows - new_row - 1;
    memmove(&new_buffer[0], &new_buffer[(new_row + 1) * new_cols], moverows * new_cols * sizeof(ScreenCell));
    memmove(&new_lineinfo[0], &new_lineinfo[new_row + 1], moverows * sizeof(new_lineinfo[0]));

    new_cursor.row -= (new_row + 1);

    for(new_row = moverows; new_row < new_rows; new_row++) {
      for(int col = 0; col < new_cols; col++)
        clearcell(screen, &new_buffer[new_row * new_cols + col]);
      new_lineinfo[new_row] = (VTermLineInfo){ 0 };
    }
  }

  /* kiterm local patch: make room for the offset-preserved
   * cursor instead of clamping it.  Readline clears the previous
   * prompt layout by moving up (previous lines - 1) from the
   * cursor; if reflow clamped the cursor to the bottom row
   * (grow with the prompt at the bottom of a short window) or
   * the top, that clearing lands on the wrong rows and every
   * shrink/grow cycle leaves another copy of the prompt, with
   * fragments below the cursor.  Shifting the whole buffer
   * keeps cursor_row - line_start_row == segment offset. */
  if(active && new_cursor.row >= new_rows) {
    int shift = new_cursor.row - (new_rows - 1);
    if(shift > new_rows)
      shift = new_rows;
    if(bufidx == BUFIDX_PRIMARY && screen->callbacks &&
       (screen->callbacks->sb_pushline2 ||
        screen->callbacks->sb_pushline)) {
      for(int row = 0; row < shift; row++) {
        int wraps = row + 1 < new_rows &&
          new_lineinfo[row + 1].continuation;
        sb_push_buffer_row(screen, new_buffer, new_cols, row, wraps);
      }
    }
    memmove(&new_buffer[0], &new_buffer[shift * new_cols],
        (new_rows - shift) * new_cols * sizeof(ScreenCell));
    memmove(&new_lineinfo[0], &new_lineinfo[shift],
        (new_rows - shift) * sizeof(new_lineinfo[0]));
    for(int row = new_rows - shift; row < new_rows; row++) {
      for(int col = 0; col < new_cols; col++)
        clearcell(screen, &new_buffer[row * new_cols + col]);
      new_lineinfo[row] = (VTermLineInfo){ 0 };
    }
    new_cursor.row -= shift;
  }
  if(active && new_cursor.row < 0) {
    int shift = -new_cursor.row;
    if(shift > new_rows)
      shift = new_rows;
    memmove(&new_buffer[shift * new_cols], &new_buffer[0],
        (new_rows - shift) * new_cols * sizeof(ScreenCell));
    memmove(&new_lineinfo[shift], &new_lineinfo[0],
        (new_rows - shift) * sizeof(new_lineinfo[0]));
    for(int row = 0; row < shift; row++) {
      for(int col = 0; col < new_cols; col++)
        clearcell(screen, &new_buffer[row * new_cols + col]);
      new_lineinfo[row] = (VTermLineInfo){ 0 };
    }
    new_cursor.row += shift;
  }

  vterm_allocator_free(screen->vt, old_buffer);
  screen->buffers[bufidx] = new_buffer;

  vterm_allocator_free(screen->vt, old_lineinfo);
  statefields->lineinfos[bufidx] = new_lineinfo;

  if(active) {
    /* kiterm local patch: the moverows shift above can push a
     * clamped-to-top cursor negative; keep pos inside the grid. */
    if(new_cursor.row < 0)
      new_cursor.row = 0;
    if(new_cursor.row >= new_rows)
      new_cursor.row = new_rows - 1;
    if(new_cursor.col < 0)
      new_cursor.col = 0;
    if(new_cursor.col >= new_cols)
      new_cursor.col = new_cols - 1;
    statefields->pos = new_cursor;
  }

  return;
}

static int resize(int new_rows, int new_cols, VTermStateFields *fields, void *user)
{
  VTermScreen *screen = user;

  int altscreen_active = (screen->buffers[BUFIDX_ALTSCREEN] && screen->buffer == screen->buffers[BUFIDX_ALTSCREEN]);

  int old_rows = screen->rows;
  int old_cols = screen->cols;

  if(new_cols > old_cols) {
    /* Ensure that ->sb_buffer is large enough for a new or and old row */
    if(screen->sb_buffer)
      vterm_allocator_free(screen->vt, screen->sb_buffer);

    screen->sb_buffer = vterm_allocator_malloc(screen->vt, sizeof(VTermScreenCell) * new_cols);
  }

  resize_buffer(screen, 0, new_rows, new_cols, !altscreen_active, fields);
  if(screen->buffers[BUFIDX_ALTSCREEN])
    resize_buffer(screen, 1, new_rows, new_cols, altscreen_active, fields);
  else if(new_rows != old_rows) {
    /* We don't need a full resize of the altscreen because it isn't enabled
     * but we should at least keep the lineinfo the right size */
    vterm_allocator_free(screen->vt, fields->lineinfos[BUFIDX_ALTSCREEN]);

    VTermLineInfo *new_lineinfo = vterm_allocator_malloc(screen->vt, sizeof(new_lineinfo[0]) * new_rows);
    for(int row = 0; row < new_rows; row++)
      new_lineinfo[row] = (VTermLineInfo){ 0 };

    fields->lineinfos[BUFIDX_ALTSCREEN] = new_lineinfo;
  }

  screen->buffer = altscreen_active ? screen->buffers[BUFIDX_ALTSCREEN] : screen->buffers[BUFIDX_PRIMARY];

  screen->rows = new_rows;
  screen->cols = new_cols;

  if(new_cols <= old_cols) {
    if(screen->sb_buffer)
      vterm_allocator_free(screen->vt, screen->sb_buffer);

    screen->sb_buffer = vterm_allocator_malloc(screen->vt, sizeof(VTermScreenCell) * new_cols);
  }

  /* TODO: Maaaaybe we can optimise this if there's no reflow happening */
  damagescreen(screen);

  if(screen->callbacks && screen->callbacks->resize)
    return (*screen->callbacks->resize)(new_rows, new_cols, screen->cbdata);

  return 1;
}

static int setlineinfo(int row, const VTermLineInfo *newinfo, const VTermLineInfo *oldinfo, void *user)
{
  VTermScreen *screen = user;

  if(newinfo->doublewidth != oldinfo->doublewidth ||
     newinfo->doubleheight != oldinfo->doubleheight) {
    for(int col = 0; col < screen->cols; col++) {
      ScreenCell *cell = getcell(screen, row, col);
      cell->pen.dwl = newinfo->doublewidth;
      cell->pen.dhl = newinfo->doubleheight;
    }

    VTermRect rect = {
      .start_row = row,
      .end_row   = row + 1,
      .start_col = 0,
      .end_col   = newinfo->doublewidth ? screen->cols / 2 : screen->cols,
    };
    damagerect(screen, rect);

    if(newinfo->doublewidth) {
      rect.start_col = screen->cols / 2;
      rect.end_col   = screen->cols;

      erase_internal(rect, 0, user);
    }
  }

  return 1;
}

static int sb_clear(void *user) {
  VTermScreen *screen = user;

  if(screen->callbacks && screen->callbacks->sb_clear)
    if((*screen->callbacks->sb_clear)(screen->cbdata))
      return 1;

  return 0;
}

static VTermStateCallbacks state_cbs = {
  .putglyph    = &putglyph,
  .movecursor  = &movecursor,
  .scrollrect  = &scrollrect,
  .erase       = &erase,
  .setpenattr  = &setpenattr,
  .settermprop = &settermprop,
  .bell        = &bell,
  .resize      = &resize,
  .setlineinfo = &setlineinfo,
  .sb_clear    = &sb_clear,
};

static VTermScreen *screen_new(VTerm *vt)
{
  VTermState *state = vterm_obtain_state(vt);
  if(!state)
    return NULL;

  VTermScreen *screen = vterm_allocator_malloc(vt, sizeof(VTermScreen));
  int rows, cols;

  vterm_get_size(vt, &rows, &cols);

  screen->vt = vt;
  screen->state = state;

  screen->damage_merge = VTERM_DAMAGE_CELL;
  screen->damaged.start_row = -1;
  screen->pending_scrollrect.start_row = -1;

  screen->rows = rows;
  screen->cols = cols;

  screen->global_reverse = false;
  screen->reflow = false;
  screen->cursor_line_start_on_resize = false;

  screen->callbacks = NULL;
  screen->cbdata    = NULL;

  screen->buffers[BUFIDX_PRIMARY] = alloc_buffer(screen, rows, cols);

  screen->buffer = screen->buffers[BUFIDX_PRIMARY];

  screen->sb_buffer = vterm_allocator_malloc(screen->vt, sizeof(VTermScreenCell) * cols);

  vterm_state_set_callbacks(screen->state, &state_cbs, screen);

  return screen;
}

INTERNAL void vterm_screen_free(VTermScreen *screen)
{
  vterm_allocator_free(screen->vt, screen->buffers[BUFIDX_PRIMARY]);
  if(screen->buffers[BUFIDX_ALTSCREEN])
    vterm_allocator_free(screen->vt, screen->buffers[BUFIDX_ALTSCREEN]);

  vterm_allocator_free(screen->vt, screen->sb_buffer);

  vterm_allocator_free(screen->vt, screen);
}

void vterm_screen_reset(VTermScreen *screen, int hard)
{
  screen->damaged.start_row = -1;
  screen->pending_scrollrect.start_row = -1;
  vterm_state_reset(screen->state, hard);
  vterm_screen_flush_damage(screen);
}

static size_t _get_chars(const VTermScreen *screen, const int utf8, void *buffer, size_t len, const VTermRect rect)
{
  size_t outpos = 0;
  int padding = 0;

#define PUT(c)                                             \
  if(utf8) {                                               \
    size_t thislen = utf8_seqlen(c);                       \
    if(buffer && outpos + thislen <= len)                  \
      outpos += fill_utf8((c), (char *)buffer + outpos);   \
    else                                                   \
      outpos += thislen;                                   \
  }                                                        \
  else {                                                   \
    if(buffer && outpos + 1 <= len)                        \
      ((uint32_t*)buffer)[outpos++] = (c);                 \
    else                                                   \
      outpos++;                                            \
  }

  for(int row = rect.start_row; row < rect.end_row; row++) {
    for(int col = rect.start_col; col < rect.end_col; col++) {
      ScreenCell *cell = getcell(screen, row, col);

      if(cell->chars[0] == 0)
        // Erased cell, might need a space
        padding++;
      else if(cell->chars[0] == (uint32_t)-1)
        // Gap behind a double-width char, do nothing
        ;
      else {
        while(padding) {
          PUT(UNICODE_SPACE);
          padding--;
        }
        for(int i = 0; i < VTERM_MAX_CHARS_PER_CELL && cell->chars[i]; i++) {
          PUT(cell->chars[i]);
        }
      }
    }

    if(row < rect.end_row - 1) {
      PUT(UNICODE_LINEFEED);
      padding = 0;
    }
  }

  return outpos;
}

size_t vterm_screen_get_chars(const VTermScreen *screen, uint32_t *chars, size_t len, const VTermRect rect)
{
  return _get_chars(screen, 0, chars, len, rect);
}

size_t vterm_screen_get_text(const VTermScreen *screen, char *str, size_t len, const VTermRect rect)
{
  return _get_chars(screen, 1, str, len, rect);
}

/* Copy internal to external representation of a screen cell */
int vterm_screen_get_cell(const VTermScreen *screen, VTermPos pos, VTermScreenCell *cell)
{
  ScreenCell *intcell = getcell(screen, pos.row, pos.col);
  if(!intcell)
    return 0;

  for(int i = 0; i < VTERM_MAX_CHARS_PER_CELL; i++) {
    cell->chars[i] = intcell->chars[i];
    if(!intcell->chars[i])
      break;
  }

  cell->attrs.bold      = intcell->pen.bold;
  cell->attrs.underline = intcell->pen.underline;
  cell->attrs.italic    = intcell->pen.italic;
  cell->attrs.blink     = intcell->pen.blink;
  cell->attrs.reverse   = intcell->pen.reverse ^ screen->global_reverse;
  cell->attrs.conceal   = intcell->pen.conceal;
  cell->attrs.strike    = intcell->pen.strike;
  cell->attrs.font      = intcell->pen.font;
  cell->attrs.small     = intcell->pen.small;
  cell->attrs.baseline  = intcell->pen.baseline;

  cell->attrs.dwl = intcell->pen.dwl;
  cell->attrs.dhl = intcell->pen.dhl;

  cell->fg = intcell->pen.fg;
  cell->bg = intcell->pen.bg;

  if(pos.col < (screen->cols - 1) &&
     getcell(screen, pos.row, pos.col + 1)->chars[0] == (uint32_t)-1)
    cell->width = 2;
  else
    cell->width = 1;

  return 1;
}

int vterm_screen_is_eol(const VTermScreen *screen, VTermPos pos)
{
  /* This cell is EOL if this and every cell to the right is black */
  for(; pos.col < screen->cols; pos.col++) {
    ScreenCell *cell = getcell(screen, pos.row, pos.col);
    if(cell->chars[0] != 0)
      return 0;
  }

  return 1;
}

VTermScreen *vterm_obtain_screen(VTerm *vt)
{
  if(vt->screen)
    return vt->screen;

  VTermScreen *screen = screen_new(vt);
  vt->screen = screen;

  return screen;
}

void vterm_screen_enable_reflow(VTermScreen *screen, bool reflow)
{
  screen->reflow = reflow;
}

/* kiterm local patch: see vterm.h. */
void vterm_screen_set_cursor_line_start_on_resize(VTermScreen *screen, bool line_start)
{
  screen->cursor_line_start_on_resize = line_start;
}

#undef vterm_screen_set_reflow
void vterm_screen_set_reflow(VTermScreen *screen, bool reflow)
{
  vterm_screen_enable_reflow(screen, reflow);
}

void vterm_screen_enable_altscreen(VTermScreen *screen, int altscreen)
{
  if(!screen->buffers[BUFIDX_ALTSCREEN] && altscreen) {
    int rows, cols;
    vterm_get_size(screen->vt, &rows, &cols);

    screen->buffers[BUFIDX_ALTSCREEN] = alloc_buffer(screen, rows, cols);
  }
}

void vterm_screen_set_callbacks(VTermScreen *screen, const VTermScreenCallbacks *callbacks, void *user)
{
  screen->callbacks = callbacks;
  screen->cbdata = user;
}

void *vterm_screen_get_cbdata(VTermScreen *screen)
{
  return screen->cbdata;
}

void vterm_screen_set_unrecognised_fallbacks(VTermScreen *screen, const VTermStateFallbacks *fallbacks, void *user)
{
  vterm_state_set_unrecognised_fallbacks(screen->state, fallbacks, user);
}

void *vterm_screen_get_unrecognised_fbdata(VTermScreen *screen)
{
  return vterm_state_get_unrecognised_fbdata(screen->state);
}

void vterm_screen_flush_damage(VTermScreen *screen)
{
  if(screen->pending_scrollrect.start_row != -1) {
    vterm_scroll_rect(screen->pending_scrollrect, screen->pending_scroll_downward, screen->pending_scroll_rightward,
        moverect_user, erase_user, screen);

    screen->pending_scrollrect.start_row = -1;
  }

  if(screen->damaged.start_row != -1) {
    if(screen->callbacks && screen->callbacks->damage)
      (*screen->callbacks->damage)(screen->damaged, screen->cbdata);

    screen->damaged.start_row = -1;
  }
}

void vterm_screen_set_damage_merge(VTermScreen *screen, VTermDamageSize size)
{
  vterm_screen_flush_damage(screen);
  screen->damage_merge = size;
}

static int attrs_differ(VTermAttrMask attrs, ScreenCell *a, ScreenCell *b)
{
  if((attrs & VTERM_ATTR_BOLD_MASK)       && (a->pen.bold != b->pen.bold))
    return 1;
  if((attrs & VTERM_ATTR_UNDERLINE_MASK)  && (a->pen.underline != b->pen.underline))
    return 1;
  if((attrs & VTERM_ATTR_ITALIC_MASK)     && (a->pen.italic != b->pen.italic))
    return 1;
  if((attrs & VTERM_ATTR_BLINK_MASK)      && (a->pen.blink != b->pen.blink))
    return 1;
  if((attrs & VTERM_ATTR_REVERSE_MASK)    && (a->pen.reverse != b->pen.reverse))
    return 1;
  if((attrs & VTERM_ATTR_CONCEAL_MASK)    && (a->pen.conceal != b->pen.conceal))
    return 1;
  if((attrs & VTERM_ATTR_STRIKE_MASK)     && (a->pen.strike != b->pen.strike))
    return 1;
  if((attrs & VTERM_ATTR_FONT_MASK)       && (a->pen.font != b->pen.font))
    return 1;
  if((attrs & VTERM_ATTR_FOREGROUND_MASK) && !vterm_color_is_equal(&a->pen.fg, &b->pen.fg))
    return 1;
  if((attrs & VTERM_ATTR_BACKGROUND_MASK) && !vterm_color_is_equal(&a->pen.bg, &b->pen.bg))
    return 1;
  if((attrs & VTERM_ATTR_SMALL_MASK)    && (a->pen.small != b->pen.small))
    return 1;
  if((attrs & VTERM_ATTR_BASELINE_MASK)    && (a->pen.baseline != b->pen.baseline))
    return 1;

  return 0;
}

int vterm_screen_get_attrs_extent(const VTermScreen *screen, VTermRect *extent, VTermPos pos, VTermAttrMask attrs)
{
  ScreenCell *target = getcell(screen, pos.row, pos.col);

  // TODO: bounds check
  extent->start_row = pos.row;
  extent->end_row   = pos.row + 1;

  if(extent->start_col < 0)
    extent->start_col = 0;
  if(extent->end_col < 0)
    extent->end_col = screen->cols;

  int col;

  for(col = pos.col - 1; col >= extent->start_col; col--)
    if(attrs_differ(attrs, target, getcell(screen, pos.row, col)))
      break;
  extent->start_col = col + 1;

  for(col = pos.col + 1; col < extent->end_col; col++)
    if(attrs_differ(attrs, target, getcell(screen, pos.row, col)))
      break;
  extent->end_col = col - 1;

  return 1;
}

void vterm_screen_convert_color_to_rgb(const VTermScreen *screen, VTermColor *col)
{
  vterm_state_convert_color_to_rgb(screen->state, col);
}

static void reset_default_colours(VTermScreen *screen, ScreenCell *buffer)
{
  for(int row = 0; row <= screen->rows - 1; row++)
    for(int col = 0; col <= screen->cols - 1; col++) {
      ScreenCell *cell = &buffer[row * screen->cols + col];
      if(VTERM_COLOR_IS_DEFAULT_FG(&cell->pen.fg))
        cell->pen.fg = screen->pen.fg;
      if(VTERM_COLOR_IS_DEFAULT_BG(&cell->pen.bg))
        cell->pen.bg = screen->pen.bg;
    }
}

void vterm_screen_set_default_colors(VTermScreen *screen, const VTermColor *default_fg, const VTermColor *default_bg)
{
  vterm_state_set_default_colors(screen->state, default_fg, default_bg);

  if(default_fg && VTERM_COLOR_IS_DEFAULT_FG(&screen->pen.fg)) {
    screen->pen.fg = *default_fg;
    screen->pen.fg.type = (screen->pen.fg.type & ~VTERM_COLOR_DEFAULT_MASK)
                        | VTERM_COLOR_DEFAULT_FG;
  }

  if(default_bg && VTERM_COLOR_IS_DEFAULT_BG(&screen->pen.bg)) {
    screen->pen.bg = *default_bg;
    screen->pen.bg.type = (screen->pen.bg.type & ~VTERM_COLOR_DEFAULT_MASK)
                        | VTERM_COLOR_DEFAULT_BG;
  }

  reset_default_colours(screen, screen->buffers[0]);
  if(screen->buffers[1])
    reset_default_colours(screen, screen->buffers[1]);
}
