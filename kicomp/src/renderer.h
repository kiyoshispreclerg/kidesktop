/*
 * kicomp - renderer abstraction (section 28).
 *
 * The core knows only these five entry points. renderer-xrender.c is the
 * first (and so far only) backend; renderer-gl.c is Fase 6.
 */
#ifndef KICOMP_RENDERER_H
#define KICOMP_RENDERER_H

#include "comp.h"
#include "scene.h"

/* What a censored picture is made of (capture.h). */
typedef struct CompCaptureStyle {
    bool hide;             /* excluded windows are not drawn at all (else filled) */
    uint32_t color;        /* the fill, 0x00RRGGBB */
    uint32_t hide_pid;     /* windows of this process are never drawn; 0 = none */
} CompCaptureStyle;

/* 0: draw the window; 1: draw it as a flat shape of the fill colour;
 * 2: do not draw it, nor its shadow. */
static inline int comp_capture_kind(const CompCaptureStyle *st, const CompWindow *w)
{
    if (st->hide_pid && w->pid == st->hide_pid)
        return 2;
    if (w->capture_excluded)
        return st->hide ? 2 : 1;
    return 0;
}

/* Where a censored picture's time went, filled in by capture_render when
 * the backend can tell (draw, readback, upload, in ms) -- for capture.c's
 * KICOMP_CAPDBG statistics. */
extern double comp_capture_timing[3];

typedef struct CompRenderer {
    const char *name;

    /* Can this backend draw a node through a *projective* matrix -- one
     * with a perspective divide -- or only an affine one?
     *
     * The GL backends carry the node's whole 4x4 to the vertex shader and
     * let the pipeline divide by w, so they can. XRender inverts the
     * affine part and gives up on anything else (comp_transform_invert_
     * affine), drawing the node untransformed rather than drawing
     * nonsense -- which for an effect built on perspective would mean
     * every window sitting where it really is. So an effect asks first,
     * and flattens itself into something affine when the answer is no.
     */
    bool projective;

    /* Can a scaled output drawn by this backend be handed to the server
     * as an X-SCALE scanout source (xscale.h)? XRender can,
     * through a pixmap the core composites finished frames into; a backend
     * with a drawable of its own that only ever changes by whole frames
     * says which through output_source below. A backend that can't has
     * its scaled outputs drawn at logical size and magnified by the
     * server. */
    bool scanout_source;

    /* Can a scaled output drawn by this backend hand its own buffers to
     * the server one finished frame at a time (X-SCALE,
     * xscale_present_pixmap)? Needs a swapchain of pixmaps the server
     * can scan out, output_pixmap and output_pixmap_idle below, and the
     * Present presenter that drives them: the EGL backend. Where the
     * server is new enough this replaces scanout_source, and the frames
     * are flipped onto the CRTC instead of copied twice. */
    bool scanout_present;

    bool (*init)(CompOutput *o);      /* create this output's target */
    void (*destroy)(CompOutput *o);

    /* `damage` is what changed since this output was last painted, in
     * root coordinates (region.h). A backend is free to ignore it and
     * repaint the whole output -- the result is identical, only slower --
     * but is expected to honour it: restrict the background fill to it,
     * skip windows it doesn't touch, and clip whatever it draws.
     *
     * The region is what the *core* tracked, and it stays backend-neutral
     * on purpose. XRender turns it into an XFixes region and clips the
     * target Picture; a GL backend would scissor with it. One caveat for
     * that backend: with a swapchain the buffer being drawn into is not
     * the one presented last frame, so it must widen this region by its
     * own buffer age -- the core cannot know how many frames back a given
     * buffer is. */
    void (*begin)(CompOutput *o, const CompRegion *damage);
    void (*draw_scene)(CompOutput *o, CompScene *s, const CompRegion *damage);
    void (*end)(CompOutput *o);

    /* Everything below is what the *core* asks of a backend without
     * knowing which one it is -- the free functions further down this
     * header dispatch through here. They were plain globals while there
     * was one backend; with two, "the backend's answer" has to be a
     * question the vtable can answer, not a symbol the linker picks.
     *
     * Every one of them is optional: a backend that has no such concept
     * (a stash, a density layer, a pixmap an X presenter could copy)
     * leaves it NULL and the wrapper does the harmless thing. */
    void (*window_invalidate)(CompWindow *w);
    void (*window_shape_invalidate)(CompWindow *w);
    void (*window_free)(CompWindow *w);
    bool (*window_has_content)(const CompWindow *w);
    void (*window_density_invalidate)(CompWindow *w, bool decoration);
    void (*window_density_sources_invalidate)(CompWindow *w);

    xcb_pixmap_t (*window_pixmap)(const CompWindow *w);

    void (*window_stash)(CompWindow *w, const CompRect *was);
    bool (*window_has_stash)(const CompWindow *w);
    CompRect (*window_stash_rect)(const CompWindow *w);
    void (*stash_hold)(CompWindow *w);
    void (*stash_release)(CompWindow *w);
    void (*stash_drop_unheld)(CompWindow *w);

    void (*background_invalidate)(void);
    xcb_pixmap_t (*output_pixmap)(const CompOutput *o);
    /* For a sourced output (o->sourced): the backend's own physical-sized
     * drawable holding the finished frame, which the server is told to
     * scan out. Optional: without it the core keeps a source pixmap of
     * its own and copies the target into it (xscale.h). */
    xcb_drawable_t (*output_source)(const CompOutput *o);
    void (*output_pixmap_idle)(CompOutput *o, xcb_pixmap_t pixmap);
    bool (*output_has_free_buffer)(const CompOutput *o);
    void (*shutdown)(void);

    /* The capture protocol's second assembly: draws `s` -- a complete
     * scene, no occlusion culling -- into `slot` (a pixmap of the output's
     * physical size) with the excluded windows substituted as `style`
     * says, but only inside `region` (root coordinates; full = all of it):
     * the slot keeps its pixels from the last time, and the region is what
     * changed since -- the same partial repaint the real frame does.
     * Leaves the output's own target and its covered region as they were.
     * Optional: a backend without it cannot offer censored pictures (its
     * outputs are UNAVAILABLE). */
    bool (*capture_render)(CompOutput *o, CompScene *s, xcb_pixmap_t slot,
                           const CompCaptureStyle *style, const CompRegion *region);
    /* A slot pixmap is about to be freed: drop whatever the backend keeps
     * bound to it (a GLX pixmap). Optional. */
    void (*capture_slot_freed)(xcb_pixmap_t slot);
} CompRenderer;

const CompRenderer *renderer_xrender(void);
const CompRenderer *renderer_glx(void);
const CompRenderer *renderer_egl(void);
/* Whether the EGL platform can start on this server (DRI3, a GBM device,
 * the EGL extensions it needs) -- asked before choosing it, so the
 * fallback happens before any output is created. */
bool renderer_egl_available(void);
/* The same question for GLX (a display connection, framebuffer configs,
 * texture-from-pixmap, a context). `require_direct` also refuses an
 * indirect, software context: that is the auto probe's rule, since
 * XRender draws faster than GL through the server. */
bool renderer_glx_available(bool require_direct);

/* Chosen once at startup, in main.c. */
extern const CompRenderer *renderer;

/* Backend hooks the rest of the core calls without knowing the backend:
 *
 *   window_invalidate  the window's contents pixmap is stale (resized,
 *                      unmapped, about to go away) -- drop it, the next
 *                      paint rebinds.
 *   window_free        the window is gone; release everything.
 *   background_invalidate  the root background changed (_XROOTPMAP_ID).
 */
void renderer_window_invalidate(CompWindow *w);
/* Only the cached shape region -- for a ShapeNotify, where the window's
 * contents are untouched and dropping the bound pixmap with them would be
 * pure waste (kiwm reshapes a frame on every resize). */
void renderer_window_shape_invalidate(CompWindow *w);
void renderer_window_free(CompWindow *w);

/* The stash: the window's previous contents, kept instead of thrown away
 * when a resize replaces them (see comp.h's prev_pixmap).
 *
 *   stash        move the current contents aside; `was` is the rectangle
 *                they covered, which the caller has to pass because the
 *                window's own fields already describe the new size by
 *                the time this is called; whatever was stashed before
 *                and nobody held is freed
 *   has_stash    is there something to draw
 *   stash_rect   the rectangle those contents covered
 *   hold/release an effect claiming them for as long as it draws them
 *   drop_unheld  free a stash nothing claimed -- called once the batch of
 *                events has been classified, so a plain resize doesn't
 *                leave a pixmap lying around
 */
void renderer_window_stash(CompWindow *w, const CompRect *was);
bool renderer_window_has_stash(const CompWindow *w);
CompRect renderer_window_stash_rect(const CompWindow *w);
void renderer_stash_hold(CompWindow *w);
void renderer_stash_release(CompWindow *w);
void renderer_stash_drop_unheld(CompWindow *w);

/* Whether the window has drawable contents bound right now. An effect
 * that means to outlive the window must check this before retaining it:
 * a window that was never painted has no pixmap to keep, and naming one
 * after it is unmapped simply fails. */
bool renderer_window_has_content(const CompWindow *w);

/* The pixmap the window's contents are bound to right now -- the one
 * NameWindowPixmap handed this side, which goes on holding the last
 * picture the window drew after it is unmapped. XCB_NONE when nothing
 * is bound (never painted, just invalidated) or when what is bound is
 * not ours to offer: an X-DENSITY layer is the *client's* pixmap, named
 * by the client and gone whenever it says so.
 *
 * Exists for stowpix.h, which publishes that XID so a panel can draw a
 * minimized window's kept picture. Nobody may free it: it is freed here,
 * through renderer_window_invalidate(). */
xcb_pixmap_t renderer_window_pixmap(const CompWindow *w);

void renderer_background_invalidate(void);

/* The cached Picture for a window's X-DENSITY pixmap is stale (a
 * different XID was published, or it stopped). `decoration` picks which
 * of the two: the frame's decoration, or the client's contents. */
void renderer_window_density_invalidate(CompWindow *w, bool decoration);

/* Whatever was imported of the window's X-DENSITY sources (comp.h's
 * density_sources) is stale: their pixmaps are about to be freed or
 * renamed. */
void renderer_window_density_sources_invalidate(CompWindow *w);

/* The pixmap behind an output's render target, for a presenter that
 * hands the server a pixmap rather than reading a Picture (Present).
 * XCB_NONE when the backend has no such thing -- a GL backend would
 * answer that, and would come with a presenter that doesn't ask. */
xcb_pixmap_t renderer_output_pixmap(const CompOutput *o);

/* The server is done with a pixmap it was handed to present (Present's
 * IdleNotify): a backend that rotates buffers may draw into it again.
 * Until this arrives a flipped buffer is still what the monitor shows,
 * and drawing into it would draw onto the screen. A backend with one
 * target per output has nothing to release and leaves the op NULL. */
void renderer_output_pixmap_idle(CompOutput *o, xcb_pixmap_t pixmap);

/* Whether the next frame has a buffer to go into that the server is not
 * still holding -- a swapchain with one idle buffer says yes. False for
 * a backend with a single target per output, where the only buffer is
 * the one in flight, and the presenter has to wait for that frame to
 * land before the next may be drawn. */
bool renderer_output_has_free_buffer(const CompOutput *o);

/* Whether outputs draw into a swapchain whose buffers come back one by
 * one (output_has_free_buffer): with one, no free buffer means wait,
 * even when no frame is in flight any more. */
bool renderer_has_swapchain(void);

/* Whether the chosen backend can draw a perspective transform. */
bool renderer_is_projective(void);

/* Picture format of the root visual. An XRender detail, but the COPY
 * presenter needs the same answer and there should be exactly one place
 * that knows how to compute it. */
xcb_render_pictformat_t comp_root_pictformat(void);

/* Global teardown: pict formats cache, background picture. */
void renderer_shutdown(void);

#endif /* KICOMP_RENDERER_H */
