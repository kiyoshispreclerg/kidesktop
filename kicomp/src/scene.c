/* Per-output scene assembly (section 21).
 *
 * The rule this file exists to enforce: a window is never "on" an output,
 * it *intersects* one (section 26). A window straddling two monitors
 * produces one node in each output's scene, each with its own visible
 * rectangle -- and later its own transform and animation state.
 */
#include "scene.h"
#include "shadow.h"
#include "window.h"
#include "effect.h"
#include "region.h"
#include "renderer.h"

#include <string.h>

/* Is `inner` entirely inside `outer`? */
static bool rect_contains(const CompRect *outer, const CompRect *inner)
{
    return inner->x >= outer->x && inner->y >= outer->y &&
           inner->x + inner->w <= outer->x + outer->w &&
           inner->y + inner->h <= outer->y + outer->h;
}

/* The rules for whether a window belongs in an output's scene at all,
 * before any question of where it is. A function of its own because the
 * capture protocol asks the same thing -- which excluded windows
 * contribute pixels to an output -- and must not answer it differently. */
bool scene_wants_window(const CompWindow *w, const CompOutput *o)
{
    /* An unmapped window is still drawn while an effect holds it --
     * that is the whole point of the retain (window.h): a fade-out
     * has to keep painting something X has already taken away. */
    if ((!w->mapped && w->retain_count == 0 && !w->pending_disappear) ||
        w->input_only)
        return false;

    /* A window whose picture is merely being *kept* (comp.h's
     * keep_stowed: minimized, or on a desktop that isn't showing) is
     * not on screen and must not be drawn as though it were. It
     * joins the scene only while an effect is showing what isn't
     * there -- the expo grid -- and leaves it again the moment that
     * effect is done.
     *
     * "Merely" is the whole condition, and retain_count is what says
     * so: stowing takes exactly one retain of its own, so anything
     * above that is an effect still animating the window -- the
     * minimize shrinking it towards its taskbar button, a fade-out
     * seeing it off. Those have to keep being drawn, and leaving
     * this test at "is it stowed" is what stopped the minimize
     * animation from appearing at all: the window was marked the
     * instant it went, and the effect was left with nothing on
     * screen to animate. */
    if (w->stowed && comp.show_stowed_output != o->id &&
        w->retain_count <= 1 && !peek_shows_stowed(w))
        return false;

    /* And a window that is on screen *only* to be photographed
     * (comp.h's held) is the same case seen from the other side: X
     * has it mapped, but it belongs to a desktop nobody is showing
     * and it is up for the sake of whoever asked. Drawn outside that
     * -- in the second or so a hold outlives the grid that wanted it
     * -- it is a window from another desktop appearing on this one
     * and disappearing again. */
    if (w->held && comp.show_stowed_output != o->id &&
        w->retain_count <= (w->stowed ? 1 : 0) && !peek_shows_stowed(w))
        return false;
    if (w->opacity <= 0.0)
        return false;
    /* kiwm's own overlay layers (switcher, wireframe), left out when
     * the compositor means to draw its own version of them. kiwm is
     * never told: it keeps drawing them exactly as it does with no
     * compositor at all, they just never reach the scene. */
    if (comp.skip_wm_layers && w->wm_layer[0])
        return false;
    return true;
}

void scene_build(CompScene *s, CompOutput *o)
{
    s->output = o;
    s->count = 0;

    /* The lens starts clean every frame; an effect that wants one sets
     * it in apply(), which runs before anything is drawn. */
    comp_transform_identity(&o->view);
    s->chrome_count = 0;
    s->solid_count = 0;
    s->backdrop.rect = (CompRect){ 0, 0, 0, 0 };
    s->sky_count = 0;

    for (CompWindow *w = comp.stack; w; w = w->next) {
        if (!scene_wants_window(w, o))
            continue;

        CompRect geom = window_rect(w);

        /* Resized but not repainted yet (content_ready): the picture
         * that exists is the stash, at the size it was. Holding
         * (resize_behavior=hold, the default) draws the window at
         * that size and steps when the content lands, instead of
         * stretching the old picture over the new geometry for the
         * frames in between. A mesh effect overrides the node
         * anyway; this is the plain path. */
        /* A client that never paints the new size (hung, or content
         * that does not change with size) must not hold the old
         * geometry forever: past a second the live picture, gap and
         * all, is the honest one. */
        if (comp.resize_hold && !w->content_ready &&
            comp_now_ms() - w->resize_wait_since < 1000.0 &&
            renderer_window_has_stash(w)) {
            CompRect was = renderer_window_stash_rect(w);
            if (was.w > 0 && was.h > 0)
                geom = was;
        }

        CompRect vis;
        if (!rect_intersect(&geom, &o->rect, &vis)) {
            /* Off this output -- unless something is animating, in which
             * case an effect may still be drawing it here (a window
             * sliding in from the neighbouring monitor). Keep the node
             * with an empty visible rect and let the effect fill it in;
             * the renderer skips nodes nothing claimed. */
            if (!effects_active())
                continue;
            vis = (CompRect){ 0, 0, 0, 0 };
        }

        if (s->count >= MAX_SCENE_NODES)
            break;

        CompSceneNode *n = &s->nodes[s->count];
        n->win = w;
        n->geometry = geom;
        n->visible_rect = vis;
        comp_transform_identity(&n->transform);
        n->mesh = NULL;
        n->use_stash = false;
        n->no_shadow = false;
        n->opacity = (float)w->opacity;
        n->z = s->count;
        s->count++;
    }

}


void scene_move_node(CompScene *s, int from, int to)
{
    if (from == to || from < 0 || to < 0 || from >= s->count || to >= s->count)
        return;

    CompSceneNode moved = s->nodes[from];

    if (to < from)
        memmove(&s->nodes[to + 1], &s->nodes[to],
                sizeof(CompSceneNode) * (size_t)(from - to));
    else
        memmove(&s->nodes[from], &s->nodes[from + 1],
                sizeof(CompSceneNode) * (size_t)(to - from));

    s->nodes[to] = moved;

    /* z is the node's own record of its depth; the array order is what
     * the renderer draws by. Keep the two saying the same thing. */
    for (int i = 0; i < s->count; i++)
        s->nodes[i].z = i;
}

void scene_add_chrome(CompScene *s, struct CompTextImage *image,
                      const CompRect *rect, float opacity)
{
    if (!s || !image || !rect || s->chrome_count >= MAX_SCENE_CHROME)
        return;
    if (rect->w <= 0 || rect->h <= 0 || opacity <= 0.0f)
        return;

    CompSceneChrome *c = &s->chrome[s->chrome_count++];
    c->image = image;
    c->rect = *rect;
    c->opacity = opacity;
}

void scene_add_sky(CompScene *s, struct CompTextImage *image,
                   const CompRect *rect, float opacity)
{
    if (!s || !image || !rect || s->sky_count >= MAX_SCENE_SKY)
        return;
    if (rect->w <= 0 || rect->h <= 0 || opacity <= 0.0f)
        return;

    CompSceneSky *k = &s->sky[s->sky_count++];
    k->image = image;
    k->rect = *rect;
    k->opacity = opacity > 1.0f ? 1.0f : opacity;
}

void scene_add_solid(CompScene *s, const CompRect *rect,
                     const CompTransform *transform,
                     float r, float g, float b, float opacity, float z)
{
    if (!s || !rect || s->solid_count >= MAX_SCENE_SOLIDS)
        return;
    if (rect->w <= 0 || rect->h <= 0 || opacity <= 0.0f)
        return;

    /* Sorted by z as they arrive: the renderers walk the nodes and the
     * solids together in one pass and need this list already in order.
     * Insertion, because a scene has a handful of these and they are
     * usually added in order anyway. */
    int at = s->solid_count;
    while (at > 0 && s->solids[at - 1].z > z) {
        s->solids[at] = s->solids[at - 1];
        at--;
    }

    CompSceneSolid *q = &s->solids[at];
    q->rect = *rect;
    if (transform)
        q->transform = *transform;
    else
        comp_transform_identity(&q->transform);
    q->r = r;
    q->g = g;
    q->b = b;
    q->opacity = opacity > 1.0f ? 1.0f : opacity;
    q->z = z;
    s->solid_count++;
}

void scene_set_backdrop(CompScene *s, const CompRect *rect,
                        float r, float g, float b, float opacity)
{
    if (opacity <= 0.0f || rect->w <= 0 || rect->h <= 0) {
        s->backdrop.rect = (CompRect){ 0, 0, 0, 0 };
        return;
    }

    s->backdrop.rect = *rect;
    s->backdrop.r = r;
    s->backdrop.g = g;
    s->backdrop.b = b;
    s->backdrop.opacity = opacity > 1.0f ? 1.0f : opacity;
}

/* Leaves out what nobody can see.
 *
 * Called *after* the effects have had their say (main.c), and that
 * ordering is the whole of its correctness: an effect moves both what a
 * window covers and what covers it, so occlusion worked out from where
 * windows merely *are* answers a different question than the one being
 * drawn. Working it out too early is what made the desktop wall's
 * windows appear only once they had stopped sliding -- at rest they
 * overlap, so the ones underneath were culled for the entire animation
 * that was carrying them apart. */
void scene_cull_occluded(CompScene *s, CompOutput *o)
{
    /* Walking from the top down, each window that is certainly opaque
     * covers the ones below it. Each node's clip starts as its whole
     * visible rectangle -- grown by the shadow's reach, since a window
     * paints outside itself -- and has every cover above it cut out; a
     * node left with nothing is not drawn at all, and one left with less
     * than it started with is drawn only there. That is the difference
     * between a compositor that costs the same whatever is on screen and
     * one that costs what is visible: two maximized windows are the
     * everyday case, and the one beneath used to be composited in full
     * for every frame of a video playing in the one on top.
     *
     * Conservative in two ways: only untransformed, fully opaque nodes
     * cover anything, and only with the part of them we are sure about
     * (window.h's opaque -- the client inside a frame, never the frame
     * itself, which under kiwm is translucent). A window wrongly culled
     * disappears; a window wrongly kept merely costs what it costs
     * today. And where the pieces would not fit the region, the cut is
     * skipped rather than approximated (region.h) -- again too much,
     * never too little. */
    int reach = shadow_margin();
    CompRect cover[MAX_COVERS];
    int covers = 0;

    region_clear(&o->covered);

    for (int i = s->count - 1; i >= 0; i--) {
        CompSceneNode *n = &s->nodes[i];

        CompRect probe = n->visible_rect;
        probe.x -= reach;
        probe.y -= reach;
        probe.w += reach * 2;
        probe.h += reach * 2;

        region_clear(&n->clip);
        region_add(&n->clip, &probe);
        for (int c = 0; c < covers; c++)
            region_subtract_rect(&n->clip, &cover[c]);

        if (region_is_empty(&n->clip)) {
            /* Remembered on the window, not just dropped from the list:
             * damage.c uses it to stop answering damage nobody can see
             * (comp.h). Only when the window is wholly on this output,
             * since another one may still be showing it and this build
             * knows nothing about that. */
            CompRect whole = window_rect(n->win);
            if (rect_contains(&o->rect, &whole) &&
                comp_transform_is_identity(&n->transform))
                n->win->occluded = true;

            /* Out of the list entirely: the renderers never learn that a
             * window was left out, which is what keeps this in one
             * place. */
            memmove(&s->nodes[i], &s->nodes[i + 1],
                    sizeof(CompSceneNode) * (size_t)(s->count - i - 1));
            s->count--;
            continue;
        }

        n->win->occluded = false;
        n->win->cover_count = 0;

        /* What covers it, for the damage that has not happened yet
         * (comp.h). Two conditions, and the second is the one that was
         * missing:
         *
         * The window has to be wholly on this output, for the same
         * reason `occluded` needs it -- another monitor may be showing a
         * part this build knows nothing about.
         *
         * And nothing may be *transforming* it. Damage arrives in root
         * coordinates, where the window really is; an effect draws it
         * somewhere else entirely. Comparing the two is comparing a
         * change to a window with a rectangle covering where that window
         * is not, and dropping damage on that basis is a window that
         * stops repainting for the length of an animation -- which is
         * exactly what a desktop's windows sliding in do. */
        CompRect self = window_rect(n->win);
        if (rect_contains(&o->rect, &self) &&
            comp_transform_is_identity(&n->transform)) {
            for (int c = 0; c < covers; c++)
                n->win->cover[n->win->cover_count++] = cover[c];
        }

        if (covers < MAX_COVERS && n->opacity >= 1.0f &&
            comp_transform_is_identity(&n->transform)) {
            CompRect op = window_opaque_rect(n->win);
            CompRect vis;
            /* window_opaque_rect() answers for the window as it really
             * is, not as this node is being shown -- an effect like
             * shade crops what is actually drawn via visible_rect
             * without touching the window itself. Without this
             * intersection, a rolled-up window still claims to cover
             * its full pre-shade rectangle, and whatever is behind it
             * gets culled out of a screen area where nothing opaque is
             * actually on top any more. */
            if (op.w > 0 && op.h > 0 &&
                rect_intersect(&op, &n->visible_rect, &op) &&
                rect_intersect(&op, &o->rect, &vis)) {
                cover[covers++] = vis;
                region_add(&o->covered, &vis);
            }
        }
    }
}
