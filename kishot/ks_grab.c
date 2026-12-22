/* ks_grab.c - which rectangle an area means, and a still grab of it.
 *
 * Screenshots read the root window with a plain GetImage (through
 * gdk-pixbuf): one frame costs nothing worth optimising, and XiS servers
 * already make GetImage see per-CRTC flips. The pointer is drawn from
 * XFixes' cursor image, since GetImage never includes it. */
#include "ks.h"
#include <X11/Xlib-xcb.h>
#include <gdk/gdkx.h>
#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/extensions/Xfixes.h>
#include <X11/extensions/Xrender.h>
#include <X11/extensions/Xrandr.h>
#include <string.h>
#include <stdlib.h>
#include <xcb/xfixes.h>

gboolean ks_rect_clip_to_screen(KsRect *r)
{
    GdkScreen *scr = gdk_screen_get_default();
    int sw = gdk_screen_get_width(scr), sh = gdk_screen_get_height(scr);
    int x1 = MAX(r->x, 0), y1 = MAX(r->y, 0);
    int x2 = MIN(r->x + r->w, sw), y2 = MIN(r->y + r->h, sh);
    if (x2 <= x1 || y2 <= y1)
        return FALSE;
    r->x = x1;
    r->y = y1;
    r->w = x2 - x1;
    r->h = y2 - y1;
    return TRUE;
}

static Window active_window(Display *dpy)
{
    Atom prop = XInternAtom(dpy, "_NET_ACTIVE_WINDOW", False);
    Atom type;
    int fmt;
    unsigned long n, after;
    unsigned char *data = NULL;
    Window w = None;
    if (XGetWindowProperty(dpy, DefaultRootWindow(dpy), prop, 0, 1, False, XA_WINDOW,
                           &type, &fmt, &n, &after, &data) == Success && data) {
        if (n == 1 && fmt == 32)
            w = *(Window *)data;
        XFree(data);
    }
    return w;
}

/* The child of the root that contains w (the WM frame when reparented). */
static Window toplevel_of(Display *dpy, Window w)
{
    Window root = DefaultRootWindow(dpy);
    for (;;) {
        Window r, parent, *kids = NULL;
        unsigned int n;
        if (!XQueryTree(dpy, w, &r, &parent, &kids, &n))
            return None;
        if (kids)
            XFree(kids);
        if (parent == root || parent == None)
            return w;
        w = parent;
    }
}

static gboolean window_rect(Display *dpy, Window w, KsRect *out)
{
    XWindowAttributes a;
    Window child;
    int x, y;
    if (!XGetWindowAttributes(dpy, w, &a))
        return FALSE;
    XTranslateCoordinates(dpy, w, DefaultRootWindow(dpy), 0, 0, &x, &y, &child);
    out->x = x;
    out->y = y;
    out->w = a.width;
    out->h = a.height;
    return TRUE;
}

int ks_monitor_count(void)
{
    return gdk_screen_get_n_monitors(gdk_screen_get_default());
}

/* Monitor names come from RandR 1.5 ("DP-1", "HDMI-1", or what
 * `xrandr --setmonitor` named them): GDK2 gives no connector names. The
 * GDK monitor is matched to its RandR one by geometry; without RandR 1.5 a
 * monitor is "Monitor N", N counting from 1 in GDK's order. */
char *ks_monitor_name(int i)
{
    GdkScreen *scr = gdk_screen_get_default();
    Display *dpy = GDK_DISPLAY_XDISPLAY(gdk_display_get_default());
    GdkRectangle g;
    char *name = NULL;
    gdk_screen_get_monitor_geometry(scr, i, &g);
    int n = 0;
    XRRMonitorInfo *mi = XRRGetMonitors(dpy, DefaultRootWindow(dpy), True, &n);
    for (int k = 0; mi && k < n && !name; k++)
        if (mi[k].x == g.x && mi[k].y == g.y && mi[k].width == g.width && mi[k].height == g.height) {
            char *an = XGetAtomName(dpy, mi[k].name);
            if (an) {
                name = g_strdup(an);
                XFree(an);
            }
        }
    if (mi)
        XRRFreeMonitors(mi);
    return name ? name : g_strdup_printf("Monitor %d", i + 1);
}

gboolean ks_monitor_rect_by_name(const char *name, KsRect *out)
{
    GdkScreen *scr = gdk_screen_get_default();
    if (!name)
        return FALSE;
    for (int i = 0; i < gdk_screen_get_n_monitors(scr); i++) {
        char *n = ks_monitor_name(i);
        /* "Monitor N" also matches by position: what older configs saved */
        char *legacy = g_strdup_printf("Monitor %d", i + 1);
        gboolean hit = !strcmp(n, name) || !strcmp(legacy, name);
        g_free(n);
        g_free(legacy);
        if (hit) {
            GdkRectangle g;
            gdk_screen_get_monitor_geometry(scr, i, &g);
            *out = (KsRect){ g.x, g.y, g.width, g.height };
            return TRUE;
        }
    }
    return FALSE;
}

gboolean ks_area_rect(KsArea area, gboolean decorations, KsRect *out)
{
    return ks_area_rect_except(area, decorations, 0, out);
}

gboolean ks_area_rect_except(KsArea area, gboolean decorations, unsigned long except, KsRect *out)
{
    GdkScreen *scr = gdk_screen_get_default();
    switch (area) {
    case KS_AREA_MONITOR: {
        int px, py;
        gdk_display_get_pointer(gdk_display_get_default(), NULL, &px, &py, NULL);
        GdkRectangle g;
        gdk_screen_get_monitor_geometry(scr, gdk_screen_get_monitor_at_point(scr, px, py), &g);
        *out = (KsRect){ g.x, g.y, g.width, g.height };
        return TRUE;
    }
    case KS_AREA_WINDOW: {
        Display *dpy = GDK_DISPLAY_XDISPLAY(gdk_display_get_default());
        gdk_error_trap_push();
        Window w = active_window(dpy);
        gboolean ok = FALSE;
        if (w && w != except) {
            Window top = decorations ? toplevel_of(dpy, w) : w;
            ok = top && window_rect(dpy, top, out);
        }
        gdk_flush();
        gdk_error_trap_pop();
        if (ok && ks_rect_clip_to_screen(out))
            return TRUE;
        /* no active window (desktop focused): fall back to the monitor */
        return ks_area_rect(KS_AREA_MONITOR, decorations, out);
    }
    case KS_AREA_FULL:
    case KS_AREA_REGION:
    default:
        *out = (KsRect){ 0, 0, gdk_screen_get_width(scr), gdk_screen_get_height(scr) };
        return TRUE;
    }
}

/* Whether XFixesHideCursor has the pointer hidden. Nothing in the cursor image
 * says so; the fork's XFixes sends a CursorNotify of subtype 1 (selected with
 * mask bit 1) when that changes, and once on selecting. A connection of its
 * own, opened on the first use, collects them: asking is a poll of a socket
 * that is almost always empty, never a request. A server without the
 * extension refuses the bit, and the pointer is then always drawn. */
static gboolean pointer_hidden(void)
{
    static xcb_connection_t *c;
    static gboolean tried, active;
    static gboolean hidden;
    static uint8_t first_event;

    if (!tried) {
        tried = TRUE;
        c = xcb_connect(NULL, NULL);
        const xcb_query_extension_reply_t *xf =
            xcb_connection_has_error(c) ? NULL : xcb_get_extension_data(c, &xcb_xfixes_id);
        if (xf && xf->present) {
            free(xcb_xfixes_query_version_reply(c, xcb_xfixes_query_version(c, 4, 0), NULL));
            xcb_screen_t *scr = xcb_setup_roots_iterator(xcb_get_setup(c)).data;
            xcb_generic_error_t *e = xcb_request_check(c,
                xcb_xfixes_select_cursor_input_checked(c, scr->root, 1u << 1));
            if (e)
                free(e);
            else {
                active = TRUE;
                first_event = xf->first_event;
                free(xcb_get_input_focus_reply(c, xcb_get_input_focus(c), NULL));   /* the state event is in by now */
            }
        }
    }
    if (!active)
        return FALSE;
    xcb_generic_event_t *ev;
    while ((ev = xcb_poll_for_event(c))) {
        if ((ev->response_type & 0x7f) == first_event + XCB_XFIXES_CURSOR_NOTIFY)
            hidden = ((xcb_xfixes_cursor_notify_event_t *)ev)->cursor_serial != 0;
        free(ev);
    }
    return hidden;
}

/* The pointer, scaled like the image (1.0 for a real shot). Sampled
 * nearest-neighbour from the cursor image, walking the destination. */
static void draw_pointer(GdkPixbuf *pb, const KsRect *r, double scale)
{
    Display *dpy = GDK_DISPLAY_XDISPLAY(gdk_display_get_default());
    int ev, err;
    if (!XFixesQueryExtension(dpy, &ev, &err) || pointer_hidden())
        return;
    XFixesCursorImage *ci = XFixesGetCursorImage(dpy);
    if (!ci)
        return;
    double sx = scale, sy = scale;
    int ox = (int)((ci->x - r->x) * scale - ci->xhot * sx), oy = (int)((ci->y - r->y) * scale - ci->yhot * sy);
    int cw = MAX(1, (int)(ci->width * sx)), ch = MAX(1, (int)(ci->height * sy));
    int W = gdk_pixbuf_get_width(pb), H = gdk_pixbuf_get_height(pb);
    int nch = gdk_pixbuf_get_n_channels(pb), stride = gdk_pixbuf_get_rowstride(pb);
    guchar *px = gdk_pixbuf_get_pixels(pb);
    for (int y = 0; y < ch; y++) {
        int dy = oy + y;
        if (dy < 0 || dy >= H)
            continue;
        int srow = MIN((int)(y / sy), ci->height - 1);
        for (int x = 0; x < cw; x++) {
            int dx = ox + x;
            if (dx < 0 || dx >= W)
                continue;
            int scol = MIN((int)(x / sx), ci->width - 1);
            /* XFixes pixels are premultiplied ARGB in an unsigned long */
            unsigned long p = ci->pixels[srow * ci->width + scol];
            unsigned a = (p >> 24) & 0xff;
            if (!a)
                continue;
            guchar *d = px + dy * stride + dx * nch;
            unsigned sr = (p >> 16) & 0xff, sg = (p >> 8) & 0xff, sb = p & 0xff;
            d[0] = sr + d[0] * (255 - a) / 255;
            d[1] = sg + d[1] * (255 - a) / 255;
            d[2] = sb + d[2] * (255 - a) / 255;
        }
    }
    XFree(ci);
}

GdkPixbuf *ks_grab_rect(const KsRect *r, gboolean pointer)
{
    GdkWindow *root = gdk_get_default_root_window();
    xcb_connection_t *xc = ks_capture_gdk_connection();
    KsCapView cv = { 0 };
    if (ks_capture_acquire())
        ks_capture_view(xc, r, &cv);
    GdkPixbuf *pb = gdk_pixbuf_get_from_drawable(NULL, root, NULL, r->x, r->y, 0, 0, r->w, r->h);
    /* Where something hidden shows, the compositor's censored picture is
     * read instead of the screen. Where nothing does, the screen is the
     * censored picture -- its word, checked again after the copy. */
    KsCapSlot slots[KS_CAP_MAX_OUT];
    int nslots = 0;
    gboolean slots_ok = TRUE;
    if (pb && cv.ok && cv.n_slot)
        slots_ok = ks_capture_fetch(&cv, slots, &nslots) &&
                   ks_capture_copy_pixbuf(slots, nslots, r, pb);
    ks_capture_return(slots, nslots);        /* the read above was synchronous */
    gboolean clear = pb && slots_ok && ks_capture_unchanged(xc, &cv);
    ks_capture_note(&cv, clear, cv.n_slot > 0);
    ks_capture_release();
    if (!pb)
        return NULL;
    if (pointer)
        draw_pointer(pb, r, 1.0);
    if (!clear) {
        ks_censor_refresh();
        ks_censor_paint(pb, r);
    }
    return pb;
}

/* A small copy of r for the live preview. The server copies the area into a
 * pixmap of ours (CopyArea, the way GPU recording does: on XiS it sees what
 * the compositor flipped to each CRTC, which a Render picture of the root
 * does not -- that stays black) and Render scales that, so only the
 * thumbnail crosses the wire. */
GdkPixbuf *ks_grab_scaled(const KsRect *r, int dw, int dh, gboolean pointer)
{
    static Pixmap full;
    static int full_w, full_h;
    static GC gc;
    Display *dpy = GDK_DISPLAY_XDISPLAY(gdk_display_get_default());
    int ev, err;
    if (dw < 1 || dh < 1 || !XRenderQueryExtension(dpy, &ev, &err))
        return NULL;
    Window root = DefaultRootWindow(dpy);
    int depth = DefaultDepth(dpy, DefaultScreen(dpy));
    XRenderPictFormat *fmt = XRenderFindVisualFormat(dpy, DefaultVisual(dpy, DefaultScreen(dpy)));
    XRenderPictFormat *fmt24 = XRenderFindStandardFormat(dpy, PictStandardRGB24);
    if (!fmt || !fmt24)
        return NULL;
    gdk_error_trap_push();
    if (!gc) {
        XGCValues gv = { .subwindow_mode = IncludeInferiors, .graphics_exposures = False };
        gc = XCreateGC(dpy, root, GCSubwindowMode | GCGraphicsExposures, &gv);
    }
    if (!full || full_w != r->w || full_h != r->h) {
        if (full)
            XFreePixmap(dpy, full);
        full = XCreatePixmap(dpy, root, r->w, r->h, depth);
        full_w = r->w;
        full_h = r->h;
    }
    xcb_connection_t *xc = ks_capture_gdk_connection();
    KsCapView cv = { 0 };
    if (ks_capture_acquire())
        ks_capture_view(xc, r, &cv);
    XCopyArea(dpy, root, full, gc, r->x, r->y, r->w, r->h, 0, 0);
    KsCapSlot slots[KS_CAP_MAX_OUT];
    int nslots = 0;
    gboolean slots_ok = TRUE;
    if (cv.ok && cv.n_slot && (slots_ok = ks_capture_fetch(&cv, slots, &nslots)))
        ks_capture_copy_xlib(dpy, slots, nslots, r, full, gc);
    Picture src = XRenderCreatePicture(dpy, full, fmt, 0, NULL);
    Pixmap pm = XCreatePixmap(dpy, root, dw, dh, 24);
    Picture dst = XRenderCreatePicture(dpy, pm, fmt24, 0, NULL);
    double sx = (double)r->w / dw, sy = (double)r->h / dh;
    XTransform t = { {
        { XDoubleToFixed(sx), 0, 0 },
        { 0, XDoubleToFixed(sy), 0 },
        { 0, 0, XDoubleToFixed(1) },
    } };
    XRenderSetPictureTransform(dpy, src, &t);
    XRenderSetPictureFilter(dpy, src, FilterBilinear, NULL, 0);
    XRenderComposite(dpy, PictOpSrc, src, None, dst, 0, 0, 0, 0, 0, 0, dw, dh);
    XImage *img = XGetImage(dpy, pm, 0, 0, dw, dh, AllPlanes, ZPixmap);
    ks_capture_return(slots, nslots);        /* after the synchronous read above */
    gboolean clear = img && slots_ok && ks_capture_unchanged(xc, &cv);
    ks_capture_note(&cv, clear, cv.n_slot > 0);
    ks_capture_release();
    XRenderFreePicture(dpy, dst);
    XRenderFreePicture(dpy, src);
    XFreePixmap(dpy, pm);
    gdk_flush();
    if (gdk_error_trap_pop() || !img) {
        if (img)
            XDestroyImage(img);
        return NULL;
    }
    GdkPixbuf *pb = NULL;
    if (img->bits_per_pixel == 32) {
        pb = gdk_pixbuf_new(GDK_COLORSPACE_RGB, FALSE, 8, dw, dh);
        guchar *px = gdk_pixbuf_get_pixels(pb);
        int stride = gdk_pixbuf_get_rowstride(pb);
        for (int y = 0; y < dh; y++) {
            const uint32_t *s = (const uint32_t *)(img->data + y * img->bytes_per_line);
            guchar *d = px + y * stride;
            for (int x = 0; x < dw; x++, d += 3) {
                d[0] = s[x] >> 16;
                d[1] = s[x] >> 8;
                d[2] = s[x];
            }
        }
    }
    XDestroyImage(img);
    if (!pb)
        return NULL;
    double scale = (double)dw / r->w;
    if (pointer)
        draw_pointer(pb, r, scale);
    if (!clear) {
        ks_censor_refresh();
        ks_censor_paint_scaled(pb, r, scale);
    }
    return pb;
}

/* ---- refresh rate --------------------------------------------------------- */

static int overlap_area(const KsRect *a, int x, int y, int w, int h)
{
    int x0 = MAX(a->x, x), y0 = MAX(a->y, y);
    int x1 = MIN(a->x + a->w, x + w), y1 = MIN(a->y + a->h, y + h);
    return x1 > x0 && y1 > y0 ? (x1 - x0) * (y1 - y0) : 0;
}

/* The refresh rate (Hz, rounded) of a CRTC's current mode, 0 if unknown. */
static int crtc_rate(XRRScreenResources *res, XRRCrtcInfo *ci)
{
    for (int m = 0; m < res->nmode; m++) {
        const XRRModeInfo *mi = &res->modes[m];
        if (mi->id != ci->mode || !mi->hTotal || !mi->vTotal)
            continue;
        double vt = mi->vTotal;
        if (mi->modeFlags & RR_DoubleScan)
            vt *= 2;
        if (mi->modeFlags & RR_Interlace)
            vt /= 2;
        return (int)(mi->dotClock / (mi->hTotal * vt) + 0.5);
    }
    return 0;
}

/* The refresh rate (Hz, rounded) of the screen a recording of `r` follows: the
 * one holding the most of it, or, for an area spanning several screens, the
 * one under the pointer. 0 when RandR does not say. */
int ks_refresh_rate_for_rect(const KsRect *r)
{
    Display *dpy = GDK_DISPLAY_XDISPLAY(gdk_display_get_default());
    Window root = DefaultRootWindow(dpy);
    XRRScreenResources *res = XRRGetScreenResourcesCurrent(dpy, root);
    if (!res)
        return 0;

    int whole = 0;          /* CRTCs lying entirely inside the area */
    for (int i = 0; i < res->ncrtc; i++) {
        XRRCrtcInfo *ci = XRRGetCrtcInfo(dpy, res, res->crtcs[i]);
        if (ci && ci->mode != None && overlap_area(r, ci->x, ci->y, ci->width, ci->height) ==
                                          (int)(ci->width * ci->height))
            whole++;
        if (ci)
            XRRFreeCrtcInfo(ci);
    }
    KsRect probe = *r;
    if (whole > 1) {
        Window rr, cw;
        int px, py, wx, wy;
        unsigned mask;
        if (XQueryPointer(dpy, root, &rr, &cw, &px, &py, &wx, &wy, &mask))
            probe = (KsRect){ px, py, 1, 1 };
    }

    int best = 0, best_area = 0;
    for (int i = 0; i < res->ncrtc; i++) {
        XRRCrtcInfo *ci = XRRGetCrtcInfo(dpy, res, res->crtcs[i]);
        if (ci && ci->mode != None) {
            int a = overlap_area(&probe, ci->x, ci->y, ci->width, ci->height);
            int rate = a > best_area ? crtc_rate(res, ci) : 0;
            if (rate) {
                best = rate;
                best_area = a;
            }
        }
        if (ci)
            XRRFreeCrtcInfo(ci);
    }
    XRRFreeScreenResources(res);
    return best;
}

/* The lowest refresh rate (Hz, rounded) of the screens `r` overlaps: what
 * the live preview's frame rate is a fraction of, so a recording spanning
 * a 144 Hz and a 60 Hz screen offers fractions of 60. 0 when RandR does
 * not say. */
int ks_lowest_refresh_rate_for_rect(const KsRect *r)
{
    Display *dpy = GDK_DISPLAY_XDISPLAY(gdk_display_get_default());
    XRRScreenResources *res = XRRGetScreenResourcesCurrent(dpy, DefaultRootWindow(dpy));
    if (!res)
        return 0;
    int lowest = 0;
    for (int i = 0; i < res->ncrtc; i++) {
        XRRCrtcInfo *ci = XRRGetCrtcInfo(dpy, res, res->crtcs[i]);
        if (ci && ci->mode != None && overlap_area(r, ci->x, ci->y, ci->width, ci->height)) {
            int rate = crtc_rate(res, ci);
            if (rate && (!lowest || rate < lowest))
                lowest = rate;
        }
        if (ci)
            XRRFreeCrtcInfo(ci);
    }
    XRRFreeScreenResources(res);
    return lowest;
}
