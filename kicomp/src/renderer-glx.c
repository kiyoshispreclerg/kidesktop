/*
 * GLX platform for the GL renderer (Fase 6): the context, a drawable per
 * output, and windows as textures through GLX_EXT_texture_from_pixmap.
 * The drawing itself is renderer-gl.c, shared with the EGL platform;
 * this file is only what GLX does differently.
 *
 * Why GL exists at all, given XRender already draws the desktop: not
 * speed -- XRender composites a desktop perfectly well -- but *what can be
 * expressed*. XRender's picture transform is affine and its clip is a set
 * of rectangles, which is why a transformed window loses its rounded
 * corners today, why the cube and wobbly are impossible, and why a blur is
 * out of the question. A shader has none of those limits.
 *
 * The shape of it follows the same rule as everything else here: one
 * drawable per output (section 18). Each output gets its own GLX window,
 * a child of the Composite overlay covering exactly that output's
 * scanout, and its own swap -- so outputs still never wait for each
 * other, and the per-output frame clock still drives them independently.
 * presenter-glx.c is the other half: with GL, presenting *is* the buffer
 * swap, so the two come as a pair (renderer_glx_swap() is what it calls).
 *
 * Windows arrive as textures through GLX_EXT_texture_from_pixmap: the
 * pixmap the compositor already names for every window is bound directly
 * as a texture, with no copy and no readback. That extension is the whole
 * reason a GL compositor is practical on X11, and it is checked for at
 * startup rather than assumed (section 17/30) -- without it this backend
 * declines to start and kicomp falls back to the next one.
 *
 * GLX needs an Xlib Display, and kicomp is an XCB program. Rather than
 * mixing event queues -- which is a known way to end up with a
 * hard-to-explain spin -- this opens a second, independent connection
 * used for nothing but GLX. X resources are server-side and their ids are
 * global, so the windows and pixmaps the XCB connection owns are perfectly
 * usable from it.
 *
 * Partial repaint rests on GLX_EXT_buffer_age: the drawing (gl_begin)
 * is told how many swaps old the back buffer is and widens the damage by
 * the frames in between. Without the extension it is told 0 and repaints
 * the whole output every frame, which is slower and always right --
 * drawing only the damaged part of a buffer of unknown age is "parts
 * flashing black, then red, with pieces of windows out of place".
 *
 * The X-DENSITY layers come through the same texture-from-pixmap path
 * as the windows themselves (glx_pixmap_bind): the pixmap the client
 * published is attached under the config for the screen's visual of its
 * depth, and rebound every draw the way a window is, so a republished
 * frame reaches the texture on every driver.
 */
#include "renderer-gl.h"
#include "window.h"
#include "animation.h"
#include "region.h"
#include "output.h"

#include <epoxy/gl.h>
#include <epoxy/glx.h>

#include <X11/Xlib.h>
#include <X11/Xlib-xcb.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The GLX connection, separate from kicomp's XCB one (see above). */
static Display *dpy;

static GLXContext context;
static GLXFBConfig window_config;      /* for the per-output drawables */
static bool have_tfp;

/* A texture-from-pixmap config, chosen for one particular *visual*.
 *
 * Not one config for "24-bit" and one for "32-bit", which is what this
 * used to do: an fbconfig says how the driver reads the bits of a pixmap,
 * and several configs of the same depth disagree about which byte is
 * which. Binding an ARGB pixmap through a config that happens to order
 * its components differently samples the window with its channels
 * rotated -- kiwm's own layers, which are the ARGB windows in the
 * session, came out red on a green theme with the text smeared, because
 * the alpha byte was being read as red.
 *
 * Matching the config to the pixmap's visual removes the guess: same
 * visual, same layout, by construction. */
typedef struct TfpConfig {
    struct TfpConfig *next;
    xcb_visualid_t visual;
    GLXFBConfig config;
    bool rgba;          /* bind with RGBA rather than RGB */
    /* Whether this config hands the pixmap over upside down. Per config,
     * it differs between drivers, and getting it wrong draws every window
     * mirrored vertically -- which looks exactly like "pieces of windows
     * out of place". */
    bool y_inverted;
    bool usable;
} TfpConfig;

static TfpConfig *tfp_configs;
/* GLX_EXT_buffer_age, without which there is no way to know what the back
 * buffer already holds and every frame has to be redrawn whole. */
static bool have_buffer_age;

/* GLX_OML_sync_control: the vblank counter behind the drawable, which is
 * what turns "the swap probably waited for vblank" into a number. */
static bool have_oml_sync;

/* GLX_MESA_copy_sub_buffer: a sourced output (xscale.h) puts on screen
 * only what the server copies out of its window, which is whatever that
 * window's Damage says -- the whole of it after a swap. Copying only what
 * was repainted instead keeps the server's copy to the same, and leaves
 * the back buffer holding the frame just shown. */
static bool have_copy_sub_buffer;
/* Per-output GLX state, hung off CompOutput::render_data: the drawable,
 * and the shared drawing's own bookkeeping embedded first. */
typedef struct {
    GlOutput gl;
    Window window;          /* CRTC-covering child of the overlay, or for a
                             * sourced output a top-level of its own */
    GLXWindow drawable;
    bool sub_copy;          /* presented by glXCopySubBufferMESA */
    bool drawn;             /* ...and the back buffer holds the last frame */
} GlxOutput;

/* The GLX half of a window (GlWindow::platform): the named pixmap and
 * the GLXPixmap that lets a texture read it. */
typedef struct {
    Pixmap pixmap;          /* the named contents pixmap */
    GLXPixmap glx_pixmap;
    bool bound;             /* the image is currently bound to the texture */
    uint32_t bound_seq;     /* CompWindow::damage_seq when it was bound */
    /* The pixmap is the client's, not one named here (an X-DENSITY
     * layer, glx_pixmap_bind): let go of the GLXPixmap over it, never
     * of the pixmap itself. */
    bool borrowed;
} GlxWindow;

static bool choose_configs(void)
{
    int screen = DefaultScreen(dpy);

    /* The drawable configs have to match the overlay's own visual, since
     * the per-output windows are its children and inherit its depth. */
    int window_attrs[] = {
        GLX_RENDER_TYPE, GLX_RGBA_BIT,
        GLX_DRAWABLE_TYPE, GLX_WINDOW_BIT,
        GLX_DOUBLEBUFFER, True,
        GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8,
        GLX_DEPTH_SIZE, 0, GLX_STENCIL_SIZE, 0,
        None
    };

    int count = 0;
    GLXFBConfig *configs = glXChooseFBConfig(dpy, screen, window_attrs, &count);
    if (!configs || count == 0) {
        fprintf(stderr, "kicomp: glx: no double-buffered RGB framebuffer config\n");
        return false;
    }
    window_config = configs[0];
    XFree(configs);

    /* Texture-from-pixmap has to be there; without it this backend has
     * no way to sample a window at all. The configs themselves are chosen
     * per visual, lazily, when the first window with that visual is
     * bound (tfp_config_for_visual). */
    const char *ext = glXQueryExtensionsString(dpy, screen);
    have_tfp = ext && strstr(ext, "GLX_EXT_texture_from_pixmap");
    /* Asked through epoxy rather than by searching the server's
     * extension string: buffer age is a *client* extension, so it never
     * appears there, and checking the wrong string is a silent "no"
     * -- every frame a full repaint, with nothing to say why. */
    /* Both sides have to have it: the age comes from the client's
     * buffer bookkeeping, but glXQueryDrawable is answered by the
     * server, and a server that doesn't know the attribute (Xephyr, for
     * one) has nothing useful to say about it. */
    const char *client_ext = glXGetClientString(dpy, GLX_EXTENSIONS);
    have_buffer_age = epoxy_has_glx_extension(dpy, screen, "GLX_EXT_buffer_age") &&
                      client_ext && strstr(client_ext, "GLX_EXT_buffer_age");
    /* The frame counter (presenter-glx.c). Same two-sided test: the
     * counter is the server's, the entry point the client's. */
    have_oml_sync = epoxy_has_glx_extension(dpy, screen, "GLX_OML_sync_control") &&
                    client_ext && strstr(client_ext, "GLX_OML_sync_control");

    have_copy_sub_buffer = epoxy_has_glx_extension(dpy, screen,
                                                   "GLX_MESA_copy_sub_buffer");

    if (!have_tfp) {
        fprintf(stderr, "kicomp: glx: no GLX_EXT_texture_from_pixmap; "
                        "this backend cannot sample windows without it\n");
        return false;
    }

    return true;
}

/* The texture-from-pixmap config for one visual, found once and kept.
 *
 * Every fbconfig the server offers is walked, and the one whose own
 * visual *is* this visual wins: that is what guarantees the driver reads
 * the pixmap's bytes the way the X server wrote them. Falling back to
 * "any config of the right depth" is what the first version of this file
 * did, and on this machine it picked one that reads the channels in a
 * different order -- the session's ARGB windows, which are kiwm's OSD,
 * its outline rectangles and its decoration menu, came out red on a green
 * theme with the text smeared.
 *
 * A visual with no config of its own is not an error: the entry is kept
 * with usable = false so the walk is not repeated for every frame of
 * every window that has it, and that window simply isn't drawn by this
 * backend. */
static TfpConfig *tfp_config_for_visual(xcb_visualid_t visual, bool argb)
{
    for (TfpConfig *c = tfp_configs; c; c = c->next)
        if (c->visual == visual)
            return c;

    TfpConfig *c = calloc(1, sizeof(*c));
    if (!c)
        return NULL;
    c->visual = visual;
    c->rgba = argb;
    c->next = tfp_configs;
    tfp_configs = c;

    int screen = DefaultScreen(dpy);
    int count = 0;
    GLXFBConfig *all = glXGetFBConfigs(dpy, screen, &count);
    if (!all)
        return c;

    for (int i = 0; i < count; i++) {
        int visual_id = 0, drawable = 0, targets = 0, rgb = 0, rgba = 0;
        glXGetFBConfigAttrib(dpy, all[i], GLX_VISUAL_ID, &visual_id);
        if ((xcb_visualid_t)visual_id != visual)
            continue;

        glXGetFBConfigAttrib(dpy, all[i], GLX_DRAWABLE_TYPE, &drawable);
        if (!(drawable & GLX_PIXMAP_BIT))
            continue;
        glXGetFBConfigAttrib(dpy, all[i], GLX_BIND_TO_TEXTURE_TARGETS_EXT, &targets);
        if (!(targets & GLX_TEXTURE_2D_BIT_EXT))
            continue;

        glXGetFBConfigAttrib(dpy, all[i], GLX_BIND_TO_TEXTURE_RGB_EXT, &rgb);
        glXGetFBConfigAttrib(dpy, all[i], GLX_BIND_TO_TEXTURE_RGBA_EXT, &rgba);

        /* An ARGB window wants its alpha; anything else is happy with
         * RGB, and asking for RGBA on a visual that has no alpha bits
         * gets undefined values in that channel rather than an error. */
        if (argb && rgba)
            c->rgba = true;
        else if (rgb)
            c->rgba = false;
        else if (rgba)
            c->rgba = true;
        else
            continue;

        int inverted = 0;
        glXGetFBConfigAttrib(dpy, all[i], GLX_Y_INVERTED_EXT, &inverted);

        c->config = all[i];
        c->y_inverted = inverted != 0;
        c->usable = true;
        break;
    }

    XFree(all);

    if (!c->usable)
        fprintf(stderr, "kicomp: glx: no texture-from-pixmap config for visual 0x%x\n",
                (unsigned)visual);
    return c;
}

/* A bare pixmap has a depth and no visual, and the configs above are
 * matched by visual for a reason (see TfpConfig). So the screen's own
 * visual of that depth stands in: the root's for the root depth, and for
 * 32 the one ARGB TrueColor visual a screen offers -- which is the visual
 * every ARGB window and every ARGB pixmap on this screen was drawn with,
 * cairo's included, so it reads those bytes the way they were written.
 * XCB_NONE for a depth the screen has no visual for. */
static xcb_visualid_t visual_for_depth(uint8_t depth)
{
    if (depth == comp.screen->root_depth)
        return comp.screen->root_visual;

    xcb_depth_iterator_t di = xcb_screen_allowed_depths_iterator(comp.screen);
    for (; di.rem; xcb_depth_next(&di)) {
        if (di.data->depth != depth)
            continue;
        xcb_visualtype_iterator_t vi = xcb_depth_visuals_iterator(di.data);
        for (; vi.rem; xcb_visualtype_next(&vi))
            if (vi.data->_class == XCB_VISUAL_CLASS_TRUE_COLOR)
                return vi.data->visual_id;
        if (xcb_depth_visuals_length(di.data) > 0)
            return xcb_depth_visuals(di.data)[0].visual_id;
    }
    return XCB_NONE;
}

/* Opened once, on the first output. Everything here is per-screen rather
 * than per-output: one context, one program, one set of configs. */
static bool glx_window_bind(CompWindow *w, GlWindow *g);
static void glx_window_unbind(GlWindow *g);
static bool glx_pixmap_bind(xcb_pixmap_t pixmap, int width, int height,
                            uint8_t depth, GlWindow *g);
static xcb_pixmap_t glx_window_pixmap(const GlWindow *g);

static const GlPlatform glx_platform = {
    .window_bind   = glx_window_bind,
    .pixmap_bind   = glx_pixmap_bind,
    .window_unbind = glx_window_unbind,
    .window_pixmap = glx_window_pixmap,
};

/* renderer-gl.h: what window_bind named, and only that -- a borrowed
 * pixmap is the client's own X-DENSITY layer, which nobody here may
 * hand out or promise anything about. */
static xcb_pixmap_t glx_window_pixmap(const GlWindow *g)
{
    const GlxWindow *x = g->platform;
    if (!x || x->borrowed)
        return XCB_NONE;
    return x->pixmap;
}

/* Xlib's default error handler exits the process, and on this
 * connection every request is Mesa's, made on behalf of ids other
 * clients own and may free at any moment -- kiwm replaces its X-DENSITY
 * decoration pixmap on every resize, and a draw that lands between the
 * free and the new property reaching us binds a dead XID (BadDrawable
 * from inside glXBindTexImageEXT; seen killing the compositor under a
 * few rounds of maximize/tile). None of that is fatal: log it, remember
 * that something failed so the caller can drop what it was binding, and
 * carry on. */
static bool glx_error_seen;
static int glx_error_log_budget = 20;

static int glx_x_error(Display *d, XErrorEvent *ev)
{
    (void)d;
    glx_error_seen = true;
    if (glx_error_log_budget > 0) {
        glx_error_log_budget--;
        fprintf(stderr, "kicomp: glx: X error %d (request %d.%d) on 0x%lx, ignored\n",
                ev->error_code, ev->request_code, ev->minor_code, ev->resourceid);
    }
    return 0;
}

static bool glx_start(void)
{
    if (dpy)
        return context != NULL;

    dpy = XOpenDisplay(NULL);
    if (!dpy) {
        fprintf(stderr, "kicomp: glx: cannot open a display connection\n");
        return false;
    }
    XSetErrorHandler(glx_x_error);

    int major = 0, minor = 0;
    if (!glXQueryVersion(dpy, &major, &minor) ||
        major < 1 || (major == 1 && minor < 3)) {
        fprintf(stderr, "kicomp: glx: need GLX 1.3 for framebuffer configs\n");
        return false;
    }

    if (!choose_configs())
        return false;

    context = glXCreateNewContext(dpy, window_config, GLX_RGBA_TYPE, NULL, True);
    if (!context) {
        fprintf(stderr, "kicomp: glx: cannot create a rendering context\n");
        return false;
    }

    comp_info("glx %d.%d, %s, texture-from-pixmap per visual, %s, %s",
              major, minor,
              glXIsDirect(dpy, context) ? "direct" : "indirect (software path)",
              have_buffer_age ? "partial repaint (buffer age)"
                              : "full repaint every frame (no buffer age)",
              have_oml_sync ? "vblank counter (OML sync control)"
                            : "no vblank counter");
    return true;
}

/* For main.c to decide before any output exists, the GLX twin of
 * renderer_egl_available(): can this platform start at all? Failing
 * here falls back cleanly; failing at the first output's init would
 * leave the outputs without a renderer. `require_direct` is the auto
 * probe's rule -- an indirect context is GL by software through the
 * server, slower than the XRender it would replace, so auto passes it
 * over; naming glx outright still takes it, as it always has. */
bool renderer_glx_available(bool require_direct)
{
    if (!glx_start())
        return false;
    if (require_direct && !glXIsDirect(dpy, context)) {
        fprintf(stderr, "kicomp: glx: indirect context only; "
                        "auto leaves software GL to xrender\n");
        return false;
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* outputs                                                             */
/* ------------------------------------------------------------------ */

static bool glx_init(CompOutput *o)
{
    if (!glx_start())
        return false;
    if (comp.overlay == XCB_NONE || o->physical.w <= 0 || o->physical.h <= 0)
        return false;

    GlxOutput *go = calloc(1, sizeof(*go));
    if (!go)
        return false;

    int screen = DefaultScreen(dpy);
    XVisualInfo *vi = glXGetVisualFromFBConfig(dpy, window_config);
    if (!vi) {
        free(go);
        return false;
    }

    /* A window per output, exactly covering its scanout -- the same shape
     * the Present presenter uses, and for the same reasons: outputs stay
     * independent, and a window covering exactly one CRTC is what a page
     * flip can eventually take. */
    XSetWindowAttributes swa;
    memset(&swa, 0, sizeof(swa));
    swa.colormap = XCreateColormap(dpy, RootWindow(dpy, screen), vi->visual, AllocNone);
    swa.background_pixmap = None;
    swa.border_pixel = 0;
    swa.event_mask = 0;

    /* A sourced output (xscale.h) is drawn at its CRTC's physical size
     * while it only covers its smaller logical box in the root, so its
     * window can't sit in the overlay: it would spill over the next
     * output. It becomes a top-level instead, which the compositor's own
     * redirection gives a pixmap of its own that is never put on screen
     * by anyone but the server's scanout-source copy -- and which a swap
     * lands on whole, so the server never copies half a frame. It is
     * override-redirect so no WM touches it, and skipped by the window
     * tracker (xscale_is_own_window). */
    Window parent = comp.overlay;
    unsigned long mask = CWColormap | CWBackPixmap | CWBorderPixel | CWEventMask;
    if (o->sourced) {
        parent = RootWindow(dpy, screen);
        swa.override_redirect = True;
        mask |= CWOverrideRedirect;
    }

    go->window = XCreateWindow(dpy, parent,
                               o->physical.x, o->physical.y,
                               (unsigned)o->physical.w, (unsigned)o->physical.h,
                               0, vi->depth, InputOutput, vi->visual,
                               mask, &swa);
    XFree(vi);

    go->drawable = glXCreateWindow(dpy, window_config, go->window, NULL);
    XMapWindow(dpy, go->window);
    XFlush(dpy);

    if (!glXMakeContextCurrent(dpy, go->drawable, go->drawable, context)) {
        fprintf(stderr, "kicomp: glx: cannot make the context current\n");
        glXDestroyWindow(dpy, go->drawable);
        XDestroyWindow(dpy, go->window);
        free(go);
        return false;
    }

    if (!gl_setup(&glx_platform)) {
        glXDestroyWindow(dpy, go->drawable);
        XDestroyWindow(dpy, go->window);
        free(go);
        return false;
    }

    /* Transparent to input, like the overlay itself: the compositor's own
     * windows must never eat a click. Done through XCB, since that is the
     * connection that owns the shape extension state here. */
    if (comp.caps.xfixes) {
        xcb_xfixes_region_t empty = xcb_generate_id(comp.conn);
        xcb_xfixes_create_region(comp.conn, empty, 0, NULL);
        xcb_xfixes_set_window_shape_region(comp.conn, (xcb_window_t)go->window,
                                           XCB_SHAPE_SK_INPUT, 0, 0, empty);
        xcb_xfixes_destroy_region(comp.conn, empty);
        xcb_flush(comp.conn);
    }

    go->sub_copy = o->sourced && have_copy_sub_buffer;
    if (go->sub_copy)
        comp_info("%s: only what is repainted goes to the server "
                  "(GLX_MESA_copy_sub_buffer)", o->name);
    o->render_data = go;
    /* No XRender target: the presenters that read one are not the ones
     * this backend comes with. */
    o->target = 0;
    return true;
}

static void glx_destroy(CompOutput *o)
{
    GlxOutput *go = o->render_data;
    if (!go)
        return;

    if (go->drawable)
        glXDestroyWindow(dpy, go->drawable);
    if (go->window)
        XDestroyWindow(dpy, go->window);
    XFlush(dpy);

    free(go);
    o->render_data = NULL;
}

/* ------------------------------------------------------------------ */
/* windows as textures                                                 */
/* ------------------------------------------------------------------ */

/* Releases the image without touching the pixmap: what has to happen
 * before every rebind. Binding an already-bound image is undefined by the
 * extension, and "undefined" on a real driver is stale or torn contents. */
static void glx_window_release(GlWindow *g, GlxWindow *x)
{
    if (!x->bound || !x->glx_pixmap)
        return;

    glBindTexture(GL_TEXTURE_2D, g->texture);
    glXReleaseTexImageEXT(dpy, x->glx_pixmap, GLX_FRONT_LEFT_EXT);
    glBindTexture(GL_TEXTURE_2D, 0);
    x->bound = false;
}

static void glx_window_unbind(GlWindow *g)
{
    GlxWindow *x = g->platform;
    if (!x)
        return;

    if (x->glx_pixmap) {
        glx_window_release(g, x);
        glXDestroyPixmap(dpy, x->glx_pixmap);
        x->glx_pixmap = 0;
    }
    if (x->pixmap) {
        if (!x->borrowed)
            xcb_free_pixmap(comp.conn, (xcb_pixmap_t)x->pixmap);
        x->pixmap = 0;
    }
    g->content = false;
}

/* The GLXPixmap that lets a texture read `pixmap`, through the config
 * for `visual` (tfp_config_for_visual). False for a visual no config
 * serves. */
static bool glx_attach(GlxWindow *x, GlWindow *g, xcb_visualid_t visual,
                       bool argb)
{
    TfpConfig *cfg = tfp_config_for_visual(visual, argb);
    if (!cfg || !cfg->usable)
        return false;

    const int attrs[] = {
        GLX_TEXTURE_TARGET_EXT, GLX_TEXTURE_2D_EXT,
        GLX_TEXTURE_FORMAT_EXT, cfg->rgba ? GLX_TEXTURE_FORMAT_RGBA_EXT
                                          : GLX_TEXTURE_FORMAT_RGB_EXT,
        None
    };
    x->glx_pixmap = glXCreatePixmap(dpy, cfg->config, x->pixmap, attrs);
    if (!x->glx_pixmap)
        return false;
    g->y_inverted = cfg->y_inverted;
    return true;
}

/* Mesa's software rasterizers (llvmpipe, softpipe, swrast) read a bound
 * pixmap back with GetImage from this side, on every bind -- and crash
 * in there when the pixmap is gone, which a client publishing a new
 * X-DENSITY layer is free to do to the old one at any moment. A GPU
 * driver binds the buffer the server still holds a reference to, so it
 * never notices. Asked once, with a context current. */
static bool software_reads_pixmaps(void)
{
    static int software = -1;
    if (software < 0) {
        const char *r = (const char *)glGetString(GL_RENDERER);
        software = r && (strstr(r, "llvmpipe") || strstr(r, "softpipe") ||
                         strstr(r, "swrast") || strstr(r, "Software Rasterizer"));
    }
    return software == 1;
}

/* A pixmap the client owns (an X-DENSITY layer): attached once, and
 * bound again every draw with the same release/bind pair a window's own
 * contents get -- the client republishes the same XID with new pixels in
 * it, and that pair is how those pixels reach the texture on drivers
 * that don't update a bound one in place. */
static bool glx_pixmap_bind(xcb_pixmap_t pixmap, int width, int height,
                            uint8_t depth, GlWindow *g)
{
    GlxWindow *x = g->platform;
    if (!x) {
        x = calloc(1, sizeof(*x));
        if (!x)
            return false;
        g->platform = x;
    }
    x->borrowed = true;

    if (x->pixmap && x->pixmap != (Pixmap)pixmap)
        glx_window_unbind(g);

    if (!x->pixmap) {
        xcb_visualid_t visual = visual_for_depth(depth);
        if (visual == XCB_NONE)
            return false;

        x->pixmap = (Pixmap)pixmap;
        g->width = width;
        g->height = height;
        g->argb = (depth == 32);
        if (!glx_attach(x, g, visual, g->argb)) {
            glx_window_unbind(g);
            return false;
        }
        g->content = true;
    }

    /* On a software rasterizer the bind reads the pixmap: make sure it
     * still exists, with the server grabbed so its owner cannot free it
     * between the question and the read. */
    bool guard = software_reads_pixmaps();
    if (guard) {
        XGrabServer(dpy);
        Window root;
        int gx, gy;
        unsigned int gw, gh, gb, gd;
        if (!XGetGeometry(dpy, x->pixmap, &root, &gx, &gy, &gw, &gh, &gb, &gd)) {
            XUngrabServer(dpy);
            XFlush(dpy);
            glx_window_unbind(g);
            return false;
        }
    }

    glx_window_release(g, x);
    glBindTexture(GL_TEXTURE_2D, gl_window_texture(g));
    glx_error_seen = false;
    glXBindTexImageEXT(dpy, x->glx_pixmap, GLX_FRONT_LEFT_EXT, NULL);
    x->bound = true;
    if (guard) {
        XUngrabServer(dpy);
        XFlush(dpy);
    }
    if (glx_error_seen) {
        /* The client freed it under us: let the caller drop the layer
         * until it publishes the next one. */
        glx_window_unbind(g);
        return false;
    }
    return true;
}

/* Names the window's contents and binds them as a texture. The pixmap is
 * named once and kept until the window is resized or unmapped -- the same
 * lifetime the XRender backend gives it -- while the *binding* is redone
 * every frame the window is drawn, which is what picks up new contents on
 * drivers that don't update a bound texture in place. */
static bool glx_window_bind(CompWindow *w, GlWindow *g)
{
    GlxWindow *x = g->platform;
    if (!x) {
        x = calloc(1, sizeof(*x));
        if (!x)
            return false;
        g->platform = x;
    }

    CompRect r = window_rect(w);

    if (x->pixmap && (g->width != r.w || g->height != r.h))
        glx_window_unbind(g);

    if (!x->pixmap) {
        xcb_pixmap_t pixmap = xcb_generate_id(comp.conn);
        xcb_generic_error_t *err = xcb_request_check(comp.conn,
            xcb_composite_name_window_pixmap_checked(comp.conn, w->id, pixmap));
        if (err) {
            free(err);
            return false;
        }

        x->pixmap = pixmap;
        x->borrowed = false;
        g->content = true;
        g->width = r.w;
        g->height = r.h;
        g->argb = w->argb;

        if (!glx_attach(x, g, w->visual, w->argb)) {
            glx_window_unbind(g);
            return false;
        }
    }

    /* Released first, then bound again: that pair is how the contents of
     * a window that has drawn since the last frame actually reach the
     * texture on most drivers. Only when it *has* drawn, though: each
     * pair is a GLX call that makes Mesa's worker threads catch up, and
     * a window is drawn once per repaint rectangle and clip piece -- an
     * unchanged one, or the second piece of a changed one, keeps the
     * binding it has. A window without a Damage object can't say, so it
     * is rebound every time. */
    if (x->bound && w->damage != XCB_NONE && x->bound_seq == w->damage_seq) {
        glBindTexture(GL_TEXTURE_2D, gl_window_texture(g));
        return true;
    }
    glx_window_release(g, x);
    glBindTexture(GL_TEXTURE_2D, gl_window_texture(g));
    glXBindTexImageEXT(dpy, x->glx_pixmap, GLX_FRONT_LEFT_EXT, NULL);
    x->bound = true;
    x->bound_seq = w->damage_seq;
    return true;
}


/* What presenter-glx.c calls: with GL, presenting is the swap, and the
 * drawable belongs to the renderer. */
void renderer_glx_swap(CompOutput *o)
{
    GlxOutput *go = o->render_data;
    if (!go)
        return;

    glXMakeContextCurrent(dpy, go->drawable, go->drawable, context);
    if (!go->sub_copy) {
        glXSwapBuffers(dpy, go->drawable);
        return;
    }

    /* What this frame repainted, in the drawable's pixels (counted from
     * the bottom); a handful of rectangles each, or their bounds. */
    const CompRegion *r = &go->gl.repaint;
    CompRect all = { 0, 0, o->physical.w, o->physical.h };
    CompRect boxes[COMP_REGION_MAX];
    int n = 0;
    if (region_is_full(r) || r->count == 0) {
        boxes[n++] = all;
    } else {
        for (int i = 0; i < r->count; i++) {
            CompRect b = output_target_cover(o, &r->rects[i]), hit;
            if (rect_intersect(&b, &all, &hit))
                boxes[n++] = hit;
        }
        if (n > 4) {
            int x0 = boxes[0].x, y0 = boxes[0].y;
            int x1 = x0 + boxes[0].w, y1 = y0 + boxes[0].h;
            for (int i = 1; i < n; i++) {
                const CompRect *b = &boxes[i];
                if (b->x < x0) x0 = b->x;
                if (b->y < y0) y0 = b->y;
                if (b->x + b->w > x1) x1 = b->x + b->w;
                if (b->y + b->h > y1) y1 = b->y + b->h;
            }
            boxes[0] = (CompRect){ x0, y0, x1 - x0, y1 - y0 };
            n = 1;
        }
    }
    for (int i = 0; i < n; i++)
        glXCopySubBufferMESA(dpy, go->drawable, boxes[i].x,
                             o->physical.h - (boxes[i].y + boxes[i].h),
                             boxes[i].w, boxes[i].h);
    go->drawn = true;
}

/* The drawable's counters right now (GLX_OML_sync_control): ust is the
 * time of the last vblank in microseconds, msc how many there have been,
 * sbc how many swaps have completed. False without the extension, and
 * the presenter goes back to believing rather than measuring. */
bool renderer_glx_sync_values(CompOutput *o, int64_t *ust, int64_t *msc,
                              int64_t *sbc)
{
    GlxOutput *go = o->render_data;
    if (!go || !have_oml_sync)
        return false;
    return glXGetSyncValuesOML(dpy, go->drawable, ust, msc, sbc);
}

bool renderer_glx_ready(void)
{
    return dpy != NULL && context != NULL;
}


/* ------------------------------------------------------------------ */
/* the renderer                                                        */
/* ------------------------------------------------------------------ */

static void glx_begin(CompOutput *o, const CompRegion *damage)
{
    GlxOutput *go = o->render_data;
    if (!go)
        return;

    glXMakeContextCurrent(dpy, go->drawable, go->drawable, context);

    /* How many swaps old the back buffer is, when the driver will say
     * (GLX_EXT_buffer_age); 0 otherwise, and the frame is drawn whole. */
    unsigned age = 0;
    if (go->sub_copy)
        age = go->drawn ? 1 : 0;
    else if (have_buffer_age)
        glXQueryDrawable(dpy, go->drawable, GLX_BACK_BUFFER_AGE_EXT, &age);

    gl_begin(o, &go->gl, damage, age);
}

static void glx_draw_scene(CompOutput *o, CompScene *s, const CompRegion *damage)
{
    GlxOutput *go = o->render_data;
    if (!go)
        return;
    (void)damage;
    gl_draw_scene(o, &go->gl, s);
}

static void glx_end(CompOutput *o)
{
    GlxOutput *go = o->render_data;
    if (!go)
        return;
    gl_end(&go->gl);
}

static void glx_shutdown(void)
{
    gl_teardown();

    while (tfp_configs) {
        TfpConfig *c = tfp_configs;
        tfp_configs = c->next;
        free(c);
    }

    if (context) {
        glXMakeContextCurrent(dpy, None, None, NULL);
        glXDestroyContext(dpy, context);
        context = NULL;
    }
    if (dpy) {
        XCloseDisplay(dpy);
        dpy = NULL;
    }
}

/* The capture protocol's second assembly.
 *
 * Best: draw straight into the slot through a GLX pixmap over it -- with
 * DRI3 the pixmap's own buffer, so there is no copy at all and the picture
 * costs what its drawing costs. That depends on the driver actually
 * sharing that buffer with the server (a nested Xephyr does not: the GL
 * side has the picture and the server never sees it), so the first picture
 * is checked by reading a few pixels back from both sides, and a mismatch
 * switches to drawing off-screen and copying the result into the slot
 * (gl_capture_render) for good. KICOMP_CAPTURE_READBACK=1 forces that. */
static int capture_direct;        /* 0 untested, 1 works, -1 does not */

static GLXFBConfig pixmap_config(uint8_t depth, bool *found)
{
    static GLXFBConfig cfg;
    static uint8_t cfg_depth;
    static bool have;
    if (have && cfg_depth == depth) {
        *found = true;
        return cfg;
    }
    *found = false;
    int attrs[] = {
        GLX_RENDER_TYPE, GLX_RGBA_BIT,
        GLX_DRAWABLE_TYPE, GLX_PIXMAP_BIT,
        GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8,
        GLX_DEPTH_SIZE, 0, GLX_STENCIL_SIZE, 0,
        None
    };
    int count = 0;
    GLXFBConfig *configs = glXChooseFBConfig(dpy, DefaultScreen(dpy), attrs, &count);
    for (int i = 0; configs && i < count && !*found; i++) {
        XVisualInfo *vi = glXGetVisualFromFBConfig(dpy, configs[i]);
        if (vi && vi->depth == depth) {
            cfg = configs[i];
            cfg_depth = depth;
            have = true;
            *found = true;
        }
        if (vi)
            XFree(vi);
    }
    if (configs)
        XFree(configs);
    return cfg;
}

/* Does what GL drew into the pixmap read back the same from the server? */
static bool direct_check(CompOutput *o, xcb_pixmap_t slot)
{
    int pts[3][2] = {
        { o->physical.w / 4, o->physical.h / 4 },
        { o->physical.w / 2, o->physical.h / 2 },
        { 3 * o->physical.w / 4, 3 * o->physical.h / 4 },
    };
    glReadBuffer(GL_FRONT);
    for (int i = 0; i < 3; i++) {
        unsigned char gl[4] = { 0 };
        glReadPixels(pts[i][0], o->physical.h - 1 - pts[i][1], 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, gl);
        xcb_get_image_reply_t *im = xcb_get_image_reply(comp.conn,
            xcb_get_image(comp.conn, XCB_IMAGE_FORMAT_Z_PIXMAP, slot, (int16_t)pts[i][0],
                          (int16_t)pts[i][1], 1, 1, ~0u), NULL);
        if (!im)
            return false;
        const uint8_t *x = xcb_get_image_data(im);      /* B G R X */
        bool same = abs(x[2] - gl[0]) <= 2 && abs(x[1] - gl[1]) <= 2 && abs(x[0] - gl[2]) <= 2;
        free(im);
        if (!same)
            return false;
    }
    return true;
}

/* GLX pixmaps over the slots, made once per slot and kept: making one is a
 * round trip to import the buffer, and a recording asks for a picture every
 * frame. Dropped when capture.c frees the slot. */
#define GLX_SLOT_CACHE 16
static struct { xcb_pixmap_t slot; GLXPixmap glx; } slot_cache[GLX_SLOT_CACHE];

static GLXPixmap slot_glx_pixmap(GLXFBConfig cfg, xcb_pixmap_t slot)
{
    int free_i = -1;
    for (int i = 0; i < GLX_SLOT_CACHE; i++) {
        if (slot_cache[i].slot == slot)
            return slot_cache[i].glx;
        if (!slot_cache[i].slot && free_i < 0)
            free_i = i;
    }
    GLXPixmap p = glXCreatePixmap(dpy, cfg, (Pixmap)slot, NULL);
    if (p && free_i >= 0) {
        slot_cache[free_i].slot = slot;
        slot_cache[free_i].glx = p;
    }
    return p;
}

static void tfp_forget(xcb_pixmap_t slot);

static void glx_capture_slot_freed(xcb_pixmap_t slot)
{
    tfp_forget(slot);
    for (int i = 0; i < GLX_SLOT_CACHE; i++)
        if (slot_cache[i].slot == slot) {
            /* Not current on it: the context is put back on the output's
             * drawable after every picture. */
            glXDestroyPixmap(dpy, slot_cache[i].glx);
            slot_cache[i].slot = XCB_NONE;
            slot_cache[i].glx = None;
        }
}

/* The other direct method: the slot bound as a texture (texture-from-pixmap,
 * the same import the windows go through) and drawn into through a
 * framebuffer object -- an ordinary context flush, none of the front-buffer
 * handshake a GLX pixmap *drawable* gets. The default. */
static struct { xcb_pixmap_t slot; GLXPixmap glx; GLuint tex, fbo; } tfp_cache[GLX_SLOT_CACHE];
static int tfp_state;          /* 0 untested, 1 works, -1 does not */

static int tfp_entry(xcb_pixmap_t slot)
{
    int free_i = -1;
    for (int i = 0; i < GLX_SLOT_CACHE; i++) {
        if (tfp_cache[i].slot == slot)
            return i;
        if (!tfp_cache[i].slot && free_i < 0)
            free_i = i;
    }
    if (free_i < 0)
        return -1;
    TfpConfig *cfg = tfp_config_for_visual(comp.screen->root_visual, false);
    if (!cfg || !cfg->usable)
        return -1;
    const int attrs[] = {
        GLX_TEXTURE_TARGET_EXT, GLX_TEXTURE_2D_EXT,
        GLX_TEXTURE_FORMAT_EXT, cfg->rgba ? GLX_TEXTURE_FORMAT_RGBA_EXT : GLX_TEXTURE_FORMAT_RGB_EXT,
        None
    };
    GLXPixmap p = glXCreatePixmap(dpy, cfg->config, (Pixmap)slot, attrs);
    if (!p)
        return -1;
    tfp_cache[free_i].slot = slot;
    tfp_cache[free_i].glx = p;
    glGenTextures(1, &tfp_cache[free_i].tex);
    glBindTexture(GL_TEXTURE_2D, tfp_cache[free_i].tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glGenFramebuffers(1, &tfp_cache[free_i].fbo);
    return free_i;
}

static void tfp_forget(xcb_pixmap_t slot)
{
    for (int i = 0; i < GLX_SLOT_CACHE; i++)
        if (tfp_cache[i].slot == slot) {
            glDeleteFramebuffers(1, &tfp_cache[i].fbo);
            glDeleteTextures(1, &tfp_cache[i].tex);
            glXDestroyPixmap(dpy, tfp_cache[i].glx);
            memset(&tfp_cache[i], 0, sizeof tfp_cache[i]);
        }
}

static bool tfp_check(CompOutput *o, xcb_pixmap_t slot, bool y_down)
{
    int pts[3][2] = {
        { o->physical.w / 4, o->physical.h / 4 },
        { o->physical.w / 2, o->physical.h / 2 },
        { 3 * o->physical.w / 4, 3 * o->physical.h / 4 },
    };
    for (int i = 0; i < 3; i++) {
        unsigned char gl[4] = { 0 };
        int gy = y_down ? pts[i][1] : o->physical.h - 1 - pts[i][1];
        glReadPixels(pts[i][0], gy, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, gl);
        xcb_get_image_reply_t *im = xcb_get_image_reply(comp.conn,
            xcb_get_image(comp.conn, XCB_IMAGE_FORMAT_Z_PIXMAP, slot, (int16_t)pts[i][0],
                          (int16_t)pts[i][1], 1, 1, ~0u), NULL);
        if (!im)
            return false;
        const uint8_t *x = xcb_get_image_data(im);
        bool same = abs(x[2] - gl[0]) <= 2 && abs(x[1] - gl[1]) <= 2 && abs(x[0] - gl[2]) <= 2;
        free(im);
        if (!same)
            return false;
    }
    return true;
}

static bool tfp_render(CompOutput *o, CompScene *s, xcb_pixmap_t slot,
                       const CompCaptureStyle *style, const CompRegion *region)
{
    int e = tfp_entry(slot);
    if (e < 0)
        return false;
    TfpConfig *cfg = tfp_config_for_visual(comp.screen->root_visual, false);
    bool y_down = cfg->y_inverted;     /* the texture's first row is the pixmap's top one */
    glx_error_seen = false;
    double t0 = comp_now_ms();
    glBindTexture(GL_TEXTURE_2D, tfp_cache[e].tex);
    glXBindTexImageEXT(dpy, tfp_cache[e].glx, GLX_FRONT_LEFT_EXT, NULL);
    glBindFramebuffer(GL_FRAMEBUFFER, tfp_cache[e].fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tfp_cache[e].tex, 0);
    bool ok = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    if (ok) {
        CompRegion whole;
        region_clear(&whole);
        region_set_full(&whole);
        gl_capture_draw(o, s, style, tfp_state == 0 ? &whole : region, y_down);
    }
    double t1 = comp_now_ms();
    if (ok && tfp_state == 0) {
        glFinish();
        tfp_state = tfp_check(o, slot, y_down) ? 1 : -1;
        fprintf(stderr, "kicomp: capture: drawing into the slots through texture-from-pixmap %s\n",
                tfp_state > 0 ? "works" : "is not seen by the server here");
    } else if (ok) {
        glFlush();
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glXReleaseTexImageEXT(dpy, tfp_cache[e].glx, GLX_FRONT_LEFT_EXT);
    comp_capture_timing[0] = t1 - t0;
    comp_capture_timing[1] = comp_now_ms() - t1;
    return ok && tfp_state > 0 && !glx_error_seen;
}

static bool glx_capture_render(CompOutput *o, CompScene *s, xcb_pixmap_t slot,
                               const CompCaptureStyle *style, const CompRegion *region)
{
    GlxOutput *go = o->render_data;
    if (!go || !context)
        return false;

    /* texture-from-pixmap first (measured: the picture is ready in under a
     * millisecond), then the GLX pixmap drawable (same pixels, but ~6 ms in
     * the front-buffer flush), then the readback. KICOMP_CAPTURE_PATH=pixmap
     * skips the first. */
    static int path = -1;     /* 0 pixmap drawable, 1 tfp */
    if (path < 0) {
        const char *p = getenv("KICOMP_CAPTURE_PATH");
        path = p && !strcmp(p, "pixmap") ? 0 : 1;
    }
    if (path == 1 && tfp_state >= 0) {
        if (!glXMakeContextCurrent(dpy, go->drawable, go->drawable, context))
            return false;
        if (tfp_render(o, s, slot, style, region))
            return true;
        if (tfp_state < 0)
            path = 0;
    }

    static int use_flush = -1;
    if (use_flush < 0)
        use_flush = getenv("KICOMP_CAPTURE_FINISH") == NULL;
    if (capture_direct == 0 && getenv("KICOMP_CAPTURE_READBACK"))
        capture_direct = -1;

    if (capture_direct >= 0) {
        bool found;
        GLXFBConfig cfg = pixmap_config(comp.screen->root_depth, &found);
        if (!found) {
            capture_direct = -1;
        } else {
            glx_error_seen = false;
            double t0 = comp_now_ms();
            GLXPixmap target = slot_glx_pixmap(cfg, slot);
            double t1 = comp_now_ms(), t2 = t1;
            bool drawn = false;
            if (target && glXMakeContextCurrent(dpy, target, target, context)) {
                /* The first picture ever is drawn whole, so it can be checked. */
                CompRegion whole;
                region_clear(&whole);
                region_set_full(&whole);
                gl_capture_draw(o, s, style, capture_direct == 0 ? &whole : region, false);
                t2 = comp_now_ms();
                /* Before FRAME says it is there: the server reads this buffer
                 * through another connection. A flush is enough where the
                 * kernel orders work on a shared buffer (implicit sync, as
                 * DRI3 drivers do); KICOMP_CAPTURE_FINISH=1 waits for the GPU
                 * instead. The very first picture always waits: it is the
                 * one checked. */
                if (use_flush && capture_direct > 0)
                    glFlush();
                else
                    glFinish();
                drawn = true;
                if (capture_direct == 0) {
                    capture_direct = direct_check(o, slot) ? 1 : -1;
                    fprintf(stderr, "kicomp: capture: drawing into the slots %s\n",
                            capture_direct > 0 ? "directly (GLX pixmap)"
                                               : "off-screen, copied in (the server does not see GLX pixmaps here)");
                }
            }
            glXMakeContextCurrent(dpy, go->drawable, go->drawable, context);
            comp_capture_timing[0] = t2 - t1;               /* draw (submit) */
            comp_capture_timing[1] = comp_now_ms() - t2;    /* flush/finish */
            comp_capture_timing[2] = t1 - t0;               /* GLX pixmap */
            if (drawn && capture_direct > 0 && !glx_error_seen)
                return true;
            if (glx_error_seen)
                capture_direct = -1;
        }
    }

    /* Drawn off-screen and copied in. */
    if (!glXMakeContextCurrent(dpy, go->drawable, go->drawable, context))
        return false;
    return gl_capture_render(o, s, slot, style, region);
}

/* A sourced output's window is the scanout source itself. */
static xcb_drawable_t glx_output_source(const CompOutput *o)
{
    const GlxOutput *go = o->render_data;
    return (go && o->sourced) ? (xcb_drawable_t)go->window : XCB_NONE;
}

static const CompRenderer glx_renderer = {
    .name       = "glx",
    .projective         = true,
    .scanout_source     = true,
    .output_source      = glx_output_source,
    .init       = glx_init,
    .destroy    = glx_destroy,
    .begin      = glx_begin,
    .draw_scene = glx_draw_scene,
    .end        = glx_end,

    .window_invalidate  = gl_window_invalidate,
    .window_shape_invalidate = gl_window_shape_invalidate,
    .window_density_invalidate = gl_window_density_invalidate,
    .window_density_sources_invalidate = gl_window_density_sources_invalidate,
    .window_free        = gl_window_free,
    .window_has_content = gl_window_has_content,
    .window_pixmap      = gl_window_pixmap,

    .window_stash       = gl_window_stash,
    .window_has_stash   = gl_window_has_stash,
    .window_stash_rect  = gl_window_stash_rect,
    .stash_hold         = gl_stash_hold,
    .stash_release      = gl_stash_release,
    .stash_drop_unheld  = gl_stash_drop_unheld,
    .shutdown           = glx_shutdown,

    .capture_render     = glx_capture_render,
    .capture_slot_freed = glx_capture_slot_freed,
};

const CompRenderer *renderer_glx(void)
{
    return &glx_renderer;
}
