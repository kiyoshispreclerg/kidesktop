/*
 * The GL drawing shared by every GL platform (GLX today, EGL next).
 *
 * A GL compositor is two separable things: *getting* a context, a
 * target per output and each window's pixels as a texture -- which is
 * where GLX and EGL differ in every line -- and *drawing* the scene with
 * them, which is the same shaders, the same matrices, the same scissor
 * boxes and the same damage history whichever way the texture arrived.
 * This file is the second half. A platform (renderer-glx.c) makes a
 * context current, hands each output a GlOutput and each window a
 * texture through the GlPlatform ops, and the scene gets drawn.
 *
 * What this file deliberately does not know: how the texture behind a
 * window is bound (texture-from-pixmap, a dma-buf EGLImage), what the
 * output's drawable is, or how old the buffer being drawn into is. The
 * platform answers that last one as a number in gl_begin(), because the
 * answer is the whole difference between "repaint what changed" and the
 * black-and-red flashing the first GLX version had: a buffer that is
 * `age` presentations old is missing the damage of every frame since,
 * and nothing else.
 */
#include "renderer-gl.h"
#include "animation.h"
#include "region.h"
#include "output.h"
#include "window.h"
#include "density.h"
#include "shadow.h"
#include "text.h"
#include "transform.h"

#include <xcb/shape.h>

#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* The platform's ops, from gl_setup(). */
static const GlPlatform *platform;


/* What the screen is cleared to where nothing is drawn. */
#define GROUND_GREY 0.109f

/* The window program, as variants of fragment_source with only the
 * features a draw uses compiled in (FEAT_*): one shader that tests a
 * uniform for each of them still samples the mask and works the corner
 * distance out for every pixel on a GPU that can't skip either. `program`
 * is the plain variant, built up front; the rest are built on first use.
 *
 * The u_* below are not locations but indices into a copy of the
 * program's uniforms (wu_*), since each variant has its own: a value is
 * set on the bound variant and kept, and a variant bound later gets them
 * all. use_mask, use_corners and use_hole are not uniforms at all any
 * more -- setting them is what picks the variant. */
static GLuint program;
enum {
    u_projection, u_transform, u_opacity, u_texture, u_y_flip, u_use_uv,
    u_mask, u_corner_radii, u_corner_size, u_hole, u_mask_adjust, u_under,
    WU_UNIFORMS,
    u_use_mask = WU_UNIFORMS, u_use_corners, u_use_hole, u_use_under,
};
static GLuint quad_vbo;
static GLuint mesh_vbo;
static GLuint shadow_mesh_vbo;

/* draw_mesh_node/draw_shadow_mesh are called once per scissor piece a
 * window's clip happens to be split into, and again for every rect a
 * frame's damage (or buffer-age history) carries -- often several times
 * for the same mesh in the same frame. The tessellated vertices only
 * change when the effect rebuilds them (CompSceneMesh.generation, bumped
 * in scene.h/wobbly.c), so a call that sees the same (mesh, generation)
 * as the last one skips rebuilding the vertex array on the CPU and
 * re-uploading it, and just redraws what is already sitting in the VBO
 * from the previous call. Kept separate from the shadow's cache because
 * the two draw into different buffers and would otherwise evict each
 * other on the calls that use both. */
static const CompSceneMesh *mesh_cache_mesh;
static unsigned mesh_cache_generation;
static int mesh_cache_vcount;
static int mesh_cache_opaque;     /* how many of those floats are opaque cells */
static const CompSceneMesh *shadow_cache_mesh;
static unsigned shadow_cache_generation;
static int shadow_cache_vcount;

/* The shadow program, and the profile texture it reads (see shadow.h:
 * one dimension, 2*radius alpha texels, the same numbers XRender builds
 * its tiles from). */
static GLuint shadow_program;
static GLint su_projection, su_transform, su_color, su_size, su_span,
             su_hole, su_profile, su_use_uv, su_mask, su_use_mask,
             su_radii, su_use_round;
static GLuint shadow_texture;
static int shadow_texture_radius;


/* The rectangle currently being repainted, in root coordinates.
 * Everything drawn is scissored to it (and to whatever else it is
 * already clipped by), so one pass over the scene per rectangle covers
 * exactly the damage and nothing else. */
static CompRect repaint_rect;

/* The output being painted, from gl_begin() to gl_end(): the projection
 * and the scissor boxes need to know which way up its target is. */
static const GlOutput *frame_target;

/* Only while gl_capture_draw() is drawing a censored picture (capture.h):
 * how the excluded windows are substituted, and, for the node being drawn,
 * whether it is one to draw flat. The flat colour is a one-texel texture
 * through the very same shader, like the backdrop and the solids: shape,
 * clip, transform, mesh and opacity are the window's own, only the pixels
 * are not. */
static const CompCaptureStyle *cap_style;
static bool cap_flat;
static GLuint flat_tex;
static uint32_t flat_rgb = 0xFFFFFFFFu;

static void bind_flat(void)
{
    if (!flat_tex) {
        glGenTextures(1, &flat_tex);
        glBindTexture(GL_TEXTURE_2D, flat_tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    } else {
        glBindTexture(GL_TEXTURE_2D, flat_tex);
    }
    if (flat_rgb != cap_style->color) {
        unsigned char px[4] = {
            (unsigned char)((cap_style->color >> 16) & 0xff),
            (unsigned char)((cap_style->color >> 8) & 0xff),
            (unsigned char)(cap_style->color & 0xff),
            255,
        };
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
        flat_rgb = cap_style->color;
    }
}

static GlWindow *windows;

/* ------------------------------------------------------------------ */
/* shaders                                                             */
/* ------------------------------------------------------------------ */

/* Deliberately the smallest thing that can draw a window: a textured
 * quad, a 4x4 transform, and one opacity multiplier. Everything the
 * effects do -- move, scale, fade -- is already expressed in those terms
 * (scene.h), which is what makes the effects backend-independent: not one
 * line of effects/ changes for this file to exist. */
static const char *vertex_source =
    "#version 120\n"
    "attribute vec2 position;\n"
    /* A second coordinate, used only for a mesh (scene.h): there the
     * position is a root-coordinate vertex, nowhere near 0..1, so the
     * texture coordinate cannot be derived from it as the quad path
     * does. `use_uv` picks between the two. */
    "attribute vec2 uv;\n"
    "uniform mat4 projection;\n"
    "uniform mat4 transform;\n"
    "uniform float y_flip;\n"
    "uniform float use_uv;\n"
    /* Where this quad sits inside the rectangle the mask describes, as
     * an offset and a growth of the quad's own 0..1 (so the default, all
     * zeros, is the quad itself): what lets a client's dense layer, a
     * quad of its own inside the frame, wear the frame's corners. */
    "uniform vec4 mask_adjust;\n"
    "varying vec2 texcoord;\n"
    "varying vec2 maskcoord;\n"
    "void main() {\n"
    "    vec2 uvc = mix(position, uv, use_uv);\n"
    "    texcoord = vec2(uvc.x,\n"
    "                    mix(uvc.y, 1.0 - uvc.y, y_flip));\n"
    /* The mask is built the way X measures a window -- y downwards --
     * so it is sampled by the quad's own coordinate and never by the
     * flipped one, whatever way up this driver hands over the pixmap.
     * For a mesh that coordinate is the vertex's place in the grid,
     * which is its place in the window: the silhouette then bends with
     * the window instead of being cut out of the screen. */
    "    maskcoord = mask_adjust.xy + uvc * (vec2(1.0) + mask_adjust.zw);\n"
    "    gl_Position = projection * transform * vec4(position, 0.0, 1.0);\n"
    "}\n";

static const char *fragment_source =
    "uniform sampler2D texture0;\n"
    "uniform sampler2D mask;\n"
    "uniform float opacity;\n"
    /* The analytic alternative to `mask`: kiwm's own corner radii
     * (_KIWM_CORNER_RADIUS), tl/tr/br/bl, in the same logical pixels as
     * corner_size (the quad's own w x h). Used instead of a rasterized
     * mask texture wherever the radii are known -- draw_dense()'s
     * decoration layer today -- so the round corners of a density-scaled
     * frame come out exactly as round as the screen has pixels for,
     * rather than a magnified 1x stair-step. */
    "uniform vec4 corner_radii;\n"
    "uniform vec2 corner_size;\n"
    /* A rectangle of the quad (in the same 0..1 coordinates as maskcoord,
     * x0 y0 x1 y1) this draw leaves alone: where an X-DENSITY layer is
     * about to cover the window anyway, or is itself transparent -- see
     * draw_node(). Discarded before anything is sampled or blended. */
    "uniform vec4 hole;\n"
    "uniform vec4 under;\n"
    "varying vec2 texcoord;\n"
    "varying vec2 maskcoord;\n"
    /* A rounded box's signed distance, one independent radius per corner
     * (Inigo Quilez's formulation): p relative to the box's centre,
     * b its half-size. r picks the corner p is actually in. */
    "float rounded_box_sdf(vec2 p, vec2 b, vec4 r) {\n"
    "    float rr = (p.x < 0.0)\n"
    "        ? ((p.y < 0.0) ? r.x : r.w)\n"
    "        : ((p.y < 0.0) ? r.y : r.z);\n"
    "    vec2 q = abs(p) - b + rr;\n"
    "    return min(max(q.x, q.y), 0.0) + length(max(q, vec2(0.0))) - rr;\n"
    "}\n"
    "void main() {\n"
    "#ifdef FEAT_HOLE\n"
    "    if (all(greaterThanEqual(maskcoord, hole.xy)) &&\n"
    "        all(lessThan(maskcoord, hole.zw)))\n"
    "        discard;\n"
    "#endif\n"
    "    vec4 c = texture2D(texture0, texcoord);\n"
    /* Premultiplied, so the silhouette multiplies the whole texel --
     * colour and alpha together -- rather than the alpha alone. */
    "#ifdef FEAT_MASK\n"
    "    c *= texture2D(mask, maskcoord).a;\n"
    "#endif\n"
    "#ifdef FEAT_CORNERS\n"
    "    vec2 local = maskcoord * corner_size;\n"
    "    float dist = rounded_box_sdf(local - corner_size * 0.5,\n"
    "                                 corner_size * 0.5, corner_radii);\n"
    /* fwidth(dist) is how much the distance changes over one screen
     * pixel -- in logical units that shrink as density grows -- so this
     * band is always about one screen pixel wide, at any scale. */
    "    float aa = max(fwidth(dist), 0.0001);\n"
    "    c *= 1.0 - smoothstep(-aa, aa, dist);\n"
    "#endif\n"
    /* Over a ground of one known colour (draw_pass's under), the
     * blend done here instead, with blending off: no read of the
     * framebuffer for the first thing drawn over it. */
    "#ifdef FEAT_UNDER\n"
    "    gl_FragColor = c * opacity + under * (1.0 - c.a * opacity);\n"
    "#else\n"
    "    gl_FragColor = c * opacity;\n"
    "#endif\n"
    "}\n";

/* A shadow is a blurred rectangle, and the blur of a rectangle is
 * separable: the alpha at any point is the horizontal profile times the
 * vertical one. So instead of XRender's nine composited tiles this is one
 * quad and two texture lookups per fragment -- the same shape, expressed
 * the way the hardware here is happy to draw it.
 *
 * `span` is 2*radius, the width of the fade. For a rectangle narrower
 * than two fades the two ends overlap, and P(d) + P(size-d) - 1 is what
 * the convolution actually gives there -- the naive min() of the two
 * would leave a shadow that is too dark down the middle of a thin window.
 *
 * `hole` is the window's own rectangle in the same local pixels: the
 * shadow is not drawn behind it, because a translucent window would
 * otherwise have its own shadow showing through it. */
static const char *shadow_vertex_source =
    "#version 120\n"
    "attribute vec2 position;\n"
    /* For a bent shadow (draw_shadow_mesh): the vertex's place inside the
     * shadow's own rectangle, which is what the profile below is measured
     * in. The position is then free to be anywhere -- that is what lets a
     * blurred rectangle be painted onto a sheet that is not one. */
    "attribute vec2 uv;\n"
    /* Also only a bent shadow's: the same vertex's place in the window
     * itself (0..1 over its rectangle, y down as X measures it -- see
     * maskcoord in vertex_source above, which this mirrors so the same
     * mask texture reads the same way in both shaders). Unused, and left
     * at the driver's default, on every other draw through this
     * program. */
    "attribute vec2 maskuv;\n"
    "uniform mat4 projection;\n"
    "uniform mat4 transform;\n"
    "uniform vec2 size;\n"
    "uniform float use_uv;\n"
    "varying vec2 local;\n"
    "varying vec2 v_maskuv;\n"
    "void main() {\n"
    "    local = mix(position, uv, use_uv) * size;\n"
    "    v_maskuv = maskuv;\n"
    "    gl_Position = projection * transform * vec4(position, 0.0, 1.0);\n"
    "}\n";

static const char *shadow_fragment_source =
    "#version 120\n"
    "uniform sampler2D profile;\n"
    "uniform sampler2D mask;\n"
    "uniform float use_mask;\n"
    "uniform vec4 color;\n"
    "uniform vec2 size;\n"
    "uniform float span;\n"
    "uniform vec4 hole;\n"
    /* Rounded corners (tl, tr, br, bl) for a window whose corners are cut
     * away in its own alpha (xispanel): the shadow follows the curve
     * instead of a rectangle. Both the blurred body and the hole are
     * rounded rectangles of these radii. */
    "uniform vec4 radii;\n"
    "uniform float use_round;\n"
    "varying vec2 local;\n"
    "varying vec2 v_maskuv;\n"
    "float rrect(vec2 p, vec4 rect) {\n"
    "    vec2 half_size = rect.zw * 0.5;\n"
    "    vec2 q = p - (rect.xy + half_size);\n"
    "    float rad = q.x > 0.0 ? (q.y > 0.0 ? radii.z : radii.y)\n"
    "                          : (q.y > 0.0 ? radii.w : radii.x);\n"
    "    vec2 d = abs(q) - half_size + rad;\n"
    "    return min(max(d.x, d.y), 0.0) + length(max(d, 0.0)) - rad;\n"
    "}\n"
    "float edge(float d) {\n"
    "    return texture2D(profile, vec2(clamp(d / span, 0.0, 1.0), 0.5)).a;\n"
    "}\n"
    "float band(float p, float len) {\n"
    "    return clamp(edge(p) + edge(len - p) - 1.0, 0.0, 1.0);\n"
    "}\n"
    "void main() {\n"
    /* Two ways to know what the window covers, so the shadow can leave a
     * silhouette-shaped hole rather than a rectangular one: `hole` for a
     * window that hasn't moved off its own rectangle (the common case,
     * cheap), and the same rounded-corner mask the window's own body
     * already samples (renderer-gl.c's shape_mask_texture) wherever the
     * shadow has been bent to a mesh and cannot say the silhouette as one
     * rectangle any more. Outside the window's own 0..1, the mask has
     * nothing to say -- there is no bend to a shadow's blur margin that
     * a texel beyond the window's own edge could answer for, so it cuts
     * nothing there and the blur reaches past the corner exactly as it
     * does past a straight edge. */
    "    float cut;\n"
    "    if (use_mask > 0.5) {\n"
    "        cut = (v_maskuv.x >= 0.0 && v_maskuv.x <= 1.0 &&\n"
    "               v_maskuv.y >= 0.0 && v_maskuv.y <= 1.0)\n"
    "              ? texture2D(mask, v_maskuv).a : 0.0;\n"
    "    } else {\n"
    "        cut = (local.x >= hole.x && local.x < hole.x + hole.z &&\n"
    "               local.y >= hole.y && local.y < hole.y + hole.w)\n"
    "              ? 1.0 : 0.0;\n"
    "    }\n"
    "    if (use_round > 0.5) {\n"
    "        float span2 = span * 0.5;\n"
    "        float body = rrect(local, vec4(span2, span2, size.x - span, size.y - span));\n"
    "        float win = rrect(local, hole);\n"
    "        float aa = max(fwidth(win), 0.0001);\n"
    "        cut = 1.0 - smoothstep(-aa, aa, win);\n"
    "        float a = edge(span2 - body) * (1.0 - cut);\n"
    "        gl_FragColor = vec4(color.rgb * color.a * a, color.a * a);\n"
    "        return;\n"
    "    }\n"
    "    float a = band(local.x, size.x) * band(local.y, size.y) * (1.0 - cut);\n"
    "    gl_FragColor = vec4(color.rgb * color.a * a, color.a * a);\n"
    "}\n";

static GLuint compile(GLenum type, const char *source, const char *what)
{
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, NULL);
    glCompileShader(shader);

    GLint ok = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetShaderInfoLog(shader, sizeof(log), NULL, log);
        fprintf(stderr, "kicomp: glx: %s shader: %s\n", what, log);
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

/* Linked programs are kept on disk as program binaries, because Mesa's
 * GLSL front end never gives back what it builds the first time anything
 * is compiled: the IR of every GLSL builtin function, ~6.5 MB of heap for
 * the rest of the process, even when its own shader cache already knows
 * the shader. A program loaded with glProgramBinary never goes near that
 * front end. It is the same linked program, so nothing draws differently;
 * the driver turns down a binary from another driver build, and then
 * this compiles from source as before and writes a fresh one. The source
 * pays the 6.5 MB once, on the first start after a kicomp or Mesa
 * update. */
static bool program_cache_dir(char *out, size_t outsz)
{
    const char *xdg = getenv("XDG_CACHE_HOME");
    const char *home = getenv("HOME");
    char base[3584];
    if (xdg && *xdg)
        snprintf(base, sizeof(base), "%s", xdg);
    else if (home && *home)
        snprintf(base, sizeof(base), "%s/.cache", home);
    else
        return false;
    snprintf(out, outsz, "%s/kicomp", base);
    if (mkdir(base, 0700) < 0 && errno != EEXIST)
        return false;
    if (mkdir(out, 0700) < 0 && errno != EEXIST)
        return false;
    return true;
}

static uint64_t fnv1a(uint64_t h, const char *s)
{
    for (; s && *s; s++)
        h = (h ^ (unsigned char)*s) * 0x100000001b3ull;
    return (h ^ 0xff) * 0x100000001b3ull;
}

/* Named after everything that makes up the program, the driver included,
 * so an edited shader or another GPU never even tries a stale file. */
static void program_cache_path(char *out, size_t outsz, const char *what,
                               const char *vsrc, const char *fsrc,
                               const char *const *attribs)
{
    char dir[3600];
    if (!program_cache_dir(dir, sizeof(dir))) {
        out[0] = '\0';
        return;
    }
    uint64_t h = 0xcbf29ce484222325ull;
    h = fnv1a(h, vsrc);
    h = fnv1a(h, fsrc);
    for (int i = 0; attribs[i]; i++)
        h = fnv1a(h, attribs[i]);
    h = fnv1a(h, (const char *)glGetString(GL_VENDOR));
    h = fnv1a(h, (const char *)glGetString(GL_RENDERER));
    h = fnv1a(h, (const char *)glGetString(GL_VERSION));
    snprintf(out, outsz, "%s/%s-%016llx.bin", dir, what, (unsigned long long)h);
}

static bool program_binary_supported(void)
{
    if (epoxy_gl_version() < 41 &&
        !epoxy_has_gl_extension("GL_ARB_get_program_binary"))
        return false;
    GLint formats = 0;
    glGetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &formats);
    return formats > 0;
}

static GLuint program_load_binary(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return 0;

    GLuint prog = 0;
    uint32_t format = 0;
    long size = 0;
    void *data = NULL;
    if (fread(&format, sizeof(format), 1, f) != 1 ||
        fseek(f, 0, SEEK_END) < 0 || (size = ftell(f)) <= (long)sizeof(format) ||
        fseek(f, sizeof(format), SEEK_SET) < 0)
        goto out;
    size -= (long)sizeof(format);
    data = malloc((size_t)size);
    if (!data || fread(data, 1, (size_t)size, f) != (size_t)size)
        goto out;

    prog = glCreateProgram();
    glProgramBinary(prog, format, data, (GLsizei)size);
    GLint ok = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        glDeleteProgram(prog);
        prog = 0;
    }
out:
    free(data);
    fclose(f);
    return prog;
}

static void program_save_binary(GLuint prog, const char *path)
{
    GLint size = 0;
    glGetProgramiv(prog, GL_PROGRAM_BINARY_LENGTH, &size);
    if (size <= 0)
        return;
    void *data = malloc((size_t)size);
    if (!data)
        return;
    GLenum format = 0;
    GLsizei got = 0;
    glGetProgramBinary(prog, size, &got, &format, data);

    /* Written beside and renamed over, so a kicomp killed halfway never
     * leaves a short file for the next start to trip on. */
    char tmp[4200];
    snprintf(tmp, sizeof(tmp), "%s.%ld.tmp", path, (long)getpid());
    FILE *f = got > 0 ? fopen(tmp, "wb") : NULL;
    if (f) {
        uint32_t fmt = format;
        bool ok = fwrite(&fmt, sizeof(fmt), 1, f) == 1 &&
                  fwrite(data, 1, (size_t)got, f) == (size_t)got;
        if (fclose(f) != 0)
            ok = false;
        if (!ok || rename(tmp, path) < 0)
            unlink(tmp);
    }
    free(data);
}

/* A linked program from the two sources, with attribs[i] bound to
 * location i; 0 (and a log line) when it does not compile or link. */
static GLuint program_get(const char *what, const char *vsrc, const char *fsrc,
                          const char *const *attribs)
{
    bool cache = program_binary_supported();
    char path[4096] = "";
    if (cache) {
        program_cache_path(path, sizeof(path), what, vsrc, fsrc, attribs);
        if (path[0]) {
            GLuint prog = program_load_binary(path);
            if (prog)
                return prog;
        }
    }

    char label[64];
    snprintf(label, sizeof(label), "%s vertex", what);
    GLuint vs = compile(GL_VERTEX_SHADER, vsrc, label);
    snprintf(label, sizeof(label), "%s fragment", what);
    GLuint fs = compile(GL_FRAGMENT_SHADER, fsrc, label);
    if (!vs || !fs) {
        if (vs)
            glDeleteShader(vs);
        if (fs)
            glDeleteShader(fs);
        return 0;
    }

    GLuint prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    for (int i = 0; attribs[i]; i++)
        glBindAttribLocation(prog, (GLuint)i, attribs[i]);
    if (path[0])
        glProgramParameteri(prog, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);
    glLinkProgram(prog);
    glDeleteShader(vs);
    glDeleteShader(fs);

    GLint ok = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetProgramInfoLog(prog, sizeof(log), NULL, log);
        fprintf(stderr, "kicomp: glx: %s link: %s\n", what, log);
        glDeleteProgram(prog);
        return 0;
    }
    if (path[0])
        program_save_binary(prog, path);
    return prog;
}

#define FEAT_MASK    1u
#define FEAT_CORNERS 2u
#define FEAT_HOLE    4u
#define FEAT_UNDER   8u
#define FEAT_ALL     16u

static const char *const wu_names[WU_UNIFORMS] = {
    "projection", "transform", "opacity", "texture0", "y_flip", "use_uv",
    "mask", "corner_radii", "corner_size", "hole", "mask_adjust", "under",
};
/* How many floats each one is; 1i for the samplers, stored as floats. */
static const int wu_size[WU_UNIFORMS] = { 16, 16, 1, -1, 1, 1, -1, 4, 2, 4, 4, 4 };

static GLuint variants[FEAT_ALL];
static bool variant_failed[FEAT_ALL];
static GLint variant_loc[FEAT_ALL][WU_UNIFORMS];
static unsigned variant_synced[FEAT_ALL];
static float wu_value[WU_UNIFORMS][16];
static bool wu_known[WU_UNIFORMS];
static unsigned wu_serial = 1;      /* bumped by every change of a value */
static unsigned wu_feat;            /* what the use_* values ask for */
static int wu_bound = -1;           /* the variant in use, -1: another program */

static GLuint variant_get(unsigned feat)
{
    if (variants[feat] || variant_failed[feat])
        return variants[feat];

    static const char *const attribs[] = { "position", "uv", NULL };
    char what[16], head[128];
    snprintf(what, sizeof(what), "window-%u", feat);
    snprintf(head, sizeof(head), "#version 120\n%s%s%s%s",
             feat & FEAT_MASK ? "#define FEAT_MASK\n" : "",
             feat & FEAT_CORNERS ? "#define FEAT_CORNERS\n" : "",
             feat & FEAT_HOLE ? "#define FEAT_HOLE\n" : "",
             feat & FEAT_UNDER ? "#define FEAT_UNDER\n" : "");
    size_t n = strlen(head) + strlen(fragment_source) + 1;
    char *fsrc = malloc(n);
    if (!fsrc) {
        variant_failed[feat] = true;
        return 0;
    }
    snprintf(fsrc, n, "%s%s", head, fragment_source);
    GLuint p = program_get(what, vertex_source, fsrc, attribs);
    free(fsrc);
    if (!p) {
        variant_failed[feat] = true;
        return 0;
    }
    for (int i = 0; i < WU_UNIFORMS; i++)
        variant_loc[feat][i] = glGetUniformLocation(p, wu_names[i]);
    variant_synced[feat] = 0;
    variants[feat] = p;
    return p;
}

static void wu_send(unsigned v, int i)
{
    GLint loc = variant_loc[v][i];
    const float *f = wu_value[i];
    if (loc < 0)
        return;
    switch (wu_size[i]) {
    case -1: glUniform1i(loc, (GLint)f[0]); break;
    case 1:  glUniform1f(loc, f[0]); break;
    case 2:  glUniform2f(loc, f[0], f[1]); break;
    case 4:  glUniform4f(loc, f[0], f[1], f[2], f[3]); break;
    default: glUniformMatrix4fv(loc, 1, GL_FALSE, f); break;
    }
}

/* Binds the variant the use_* values ask for, bringing its uniforms up
 * to date; what every `glUseProgram(program)` of this file became. */
static void window_program_use(void)
{
    unsigned v = wu_feat;
    if (!variant_get(v))
        v = FEAT_ALL - 1;           /* everything in: right for any draw */
    if (!variant_get(v))
        return;
    glUseProgram(variants[v]);
    wu_bound = (int)v;
    if (variant_synced[v] != wu_serial) {
        for (int i = 0; i < WU_UNIFORMS; i++)
            if (wu_known[i])
                wu_send(v, i);
        variant_synced[v] = wu_serial;
    }
}

static void other_program_use(GLuint p)
{
    glUseProgram(p);
    wu_bound = -1;
}

static void wu_set(int i, const float *f, int n)
{
    if (i >= WU_UNIFORMS) {
        unsigned bit = i == u_use_mask ? FEAT_MASK
                     : i == u_use_corners ? FEAT_CORNERS
                     : i == u_use_hole ? FEAT_HOLE : FEAT_UNDER;
        unsigned feat = f[0] > 0.5f ? (wu_feat | bit) : (wu_feat & ~bit);
        if (feat != wu_feat) {
            wu_feat = feat;
            if (wu_bound >= 0)
                window_program_use();
        }
        return;
    }
    if (wu_known[i] && memcmp(wu_value[i], f, (size_t)n * sizeof(float)) == 0)
        return;
    memcpy(wu_value[i], f, (size_t)n * sizeof(float));
    wu_known[i] = true;
    bool in_sync = wu_bound >= 0 && variant_synced[wu_bound] == wu_serial;
    wu_serial++;
    if (wu_bound >= 0) {
        wu_send((unsigned)wu_bound, i);
        if (in_sync)
            variant_synced[wu_bound] = wu_serial;
    }
}

static void wu1f(int i, float a) { wu_set(i, &a, 1); }
static void wu1i(int i, GLint a) { float f = (float)a; wu_set(i, &f, 1); }
static void wu2f(int i, float a, float b) { const float f[2] = { a, b }; wu_set(i, f, 2); }
static void wu4f(int i, float a, float b, float c, float d)
{
    const float f[4] = { a, b, c, d };
    wu_set(i, f, 4);
}
static void wum4(int i, GLsizei count, GLboolean transpose, const float *m)
{
    (void)count;
    (void)transpose;
    wu_set(i, m, 16);
}

static bool program_build(void)
{
    program = variant_get(0);
    if (!program)
        return false;

    /* One unit quad, reused for every window: the transform is what makes
     * it the right size in the right place, which is the same thing the
     * scene node already says. */
    static const float quad[] = { 0, 0, 1, 0, 0, 1, 1, 1 };
    glGenBuffers(1, &quad_vbo);
    glBindBuffer(GL_ARRAY_BUFFER, quad_vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);

    /* Filled per frame for a mesh node (draw_mesh_node): interleaved
     * x,y (root coordinates) and u,v (place in the grid). */
    glGenBuffers(1, &mesh_vbo);
    glGenBuffers(1, &shadow_mesh_vbo);

    /* The shadow program is optional in the sense that failing to build
     * it costs shadows, not the session: everything else still draws. */
    static const char *const shadow_attribs[] = { "position", "uv", "maskuv", NULL };
    shadow_program = program_get("shadow", shadow_vertex_source,
                                 shadow_fragment_source, shadow_attribs);
    if (shadow_program) {
        su_projection = glGetUniformLocation(shadow_program, "projection");
        su_transform = glGetUniformLocation(shadow_program, "transform");
        su_color = glGetUniformLocation(shadow_program, "color");
        su_size = glGetUniformLocation(shadow_program, "size");
        su_span = glGetUniformLocation(shadow_program, "span");
        su_hole = glGetUniformLocation(shadow_program, "hole");
        su_use_uv = glGetUniformLocation(shadow_program, "use_uv");
        su_profile = glGetUniformLocation(shadow_program, "profile");
        su_mask = glGetUniformLocation(shadow_program, "mask");
        su_use_mask = glGetUniformLocation(shadow_program, "use_mask");
        su_radii = glGetUniformLocation(shadow_program, "radii");
        su_use_round = glGetUniformLocation(shadow_program, "use_round");
    }

    return true;
}

/* The blur profile as a 1-D texture, rebuilt when a different radius is
 * asked for. Two radii alternate in practice (focused and unfocused), and
 * a 2*radius byte upload is cheap enough that keeping one is enough. */
static bool shadow_profile_texture(int radius)
{
    if (shadow_texture && shadow_texture_radius == radius)
        return true;

    int n = radius * 2;
    uint8_t *profile = malloc((size_t)n);
    if (!profile)
        return false;
    shadow_profile(radius, profile);

    if (!shadow_texture)
        glGenTextures(1, &shadow_texture);
    glBindTexture(GL_TEXTURE_2D, shadow_texture);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_ALPHA, n, 1, 0, GL_ALPHA,
                 GL_UNSIGNED_BYTE, profile);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_2D, 0);

    free(profile);
    shadow_texture_radius = radius;
    return true;
}

/* ------------------------------------------------------------------ */
/* setup                                                               */
/* ------------------------------------------------------------------ */


/* ------------------------------------------------------------------ */
/* windows                                                             */
/* ------------------------------------------------------------------ */

static GlWindow *gl_window_find(xcb_window_t id)
{
    for (GlWindow *g = windows; g; g = g->next)
        if (g->id == id)
            return g;
    return NULL;
}

static GlWindow *gl_window_get(CompWindow *w)
{
    GlWindow *g = gl_window_find(w->id);
    if (g)
        return g;

    g = calloc(1, sizeof(*g));
    if (!g)
        return NULL;
    g->id = w->id;
    g->next = windows;
    windows = g;
    return g;
}

/* The texture a platform imports a window into, made on first use with
 * the sampling every window wants. */
GLuint gl_window_texture(GlWindow *g)
{
    if (!g->texture) {
        glGenTextures(1, &g->texture);
        glBindTexture(GL_TEXTURE_2D, g->texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glBindTexture(GL_TEXTURE_2D, 0);
    }
    return g->texture;
}

static void gl_shape_forget(GlWindow *g)
{
    if (g->shape_mask) {
        glDeleteTextures(1, &g->shape_mask);
        g->shape_mask = 0;
    }
    g->shape_mask_tried = false;

    free(g->shape_rects);
    g->shape_rects = NULL;
    g->shape_count = 0;
    g->shape_known = false;
}

/* ---- the stash: contents a resize replaced (renderer-gl.h) ---- */

static void gl_stash_free(GlWindow *g)
{
    free(g->stash_shape_rects);
    g->stash_shape_rects = NULL;
    g->stash_shape_count = 0;
    g->stash_shaped = false;

    if (!g->stash_platform && !g->stash_texture)
        return;

    /* The platform releases what it named through a GlWindow, so the
     * stash is handed to it as one: its own platform half and the texture
     * that half is bound into, and nothing else of this window's. */
    if (g->stash_platform) {
        GlWindow tmp;
        memset(&tmp, 0, sizeof(tmp));
        tmp.id = g->id;
        tmp.platform = g->stash_platform;
        tmp.texture = g->stash_texture;
        platform->window_unbind(&tmp);
        free(g->stash_platform);
        g->stash_platform = NULL;
    }
    if (g->stash_texture) {
        glDeleteTextures(1, &g->stash_texture);
        g->stash_texture = 0;
    }
    g->stash_holds = 0;
}

void gl_window_stash(CompWindow *w, const CompRect *was)
{
    GlWindow *g = gl_window_find(w->id);

    /* Nothing bound to stash. Whatever was there is still the most recent
     * thing this window ever looked like, so leave it. */
    if (!g || !g->platform || !g->content)
        return;

    /* An effect is drawing the stash right now: it keeps it. Replacing it
     * here would delete the texture mid-animation, and the node would
     * quietly fall back to the window's *live* contents while still being
     * drawn at the size the old ones were -- which for a shade is the
     * collapsed titlebar stretched over the whole window. A window that
     * resizes twice on its way into a shade (Qt sends more configures
     * than X clients usually do) is exactly how that happens, and the
     * first stash is the one the effect wanted anyway. */
    if (g->stash_holds > 0)
        return;

    /* Otherwise one stash at a time: nothing is holding the old one, and
     * the newest contents are the ones worth keeping. */
    gl_stash_free(g);

    /* Moved whole, not copied: the texture stays bound to the platform's
     * image, which stays bound to the pixmap we named -- and a named
     * pixmap is ours until we free it, whatever the window does next.
     * That is the entire trick, and why there is nothing to read back. */
    g->stash_platform = g->platform;
    g->stash_texture = g->texture;
    g->stash_y_inverted = g->y_inverted;
    /* The rectangle those pixels covered -- the *old* one. The window's
     * geometry is already the new size by the time this runs, which is
     * the trap: stashing window_rect(w) here records the size the
     * contents are not. */
    g->stash_rect = *was;
    g->stash_holds = 0;

    /* The silhouette those pixels were cut to, copied while it is still
     * the *old* one -- gl_shape_forget below moves shape_rects on to the
     * new geometry's shape, same as it always did. */
    g->stash_shaped = false;
    if (w->shaped && g->shape_known && g->shape_count > 0) {
        xcb_rectangle_t *copy = malloc(sizeof(*copy) * (size_t)g->shape_count);
        if (copy) {
            memcpy(copy, g->shape_rects, sizeof(*copy) * (size_t)g->shape_count);
            g->stash_shape_rects = copy;
            g->stash_shape_count = g->shape_count;
            g->stash_shaped = true;
        }
    }

    /* The live half starts over: the next bind names the new pixmap into
     * a new texture. */
    g->platform = NULL;
    g->texture = 0;
    g->content = false;
    g->width = g->height = 0;

    /* The silhouette belongs to the size that just changed. */
    gl_shape_forget(g);
}

bool gl_window_has_stash(const CompWindow *w)
{
    GlWindow *g = gl_window_find(w->id);
    return g && g->stash_platform != NULL;
}

CompRect gl_window_stash_rect(const CompWindow *w)
{
    GlWindow *g = gl_window_find(w->id);
    return g ? g->stash_rect : (CompRect){ 0, 0, 0, 0 };
}

void gl_stash_hold(CompWindow *w)
{
    GlWindow *g = gl_window_find(w->id);
    if (g)
        g->stash_holds++;
}

void gl_stash_release(CompWindow *w)
{
    GlWindow *g = gl_window_find(w->id);
    if (!g)
        return;
    if (g->stash_holds > 0)
        g->stash_holds--;
    if (g->stash_holds == 0)
        gl_stash_free(g);
}

void gl_stash_drop_unheld(CompWindow *w)
{
    GlWindow *g = gl_window_find(w->id);
    if (g && g->stash_holds == 0)
        gl_stash_free(g);
}

void gl_window_invalidate(CompWindow *w)
{
    GlWindow *g = gl_window_find(w->id);
    if (g) {
        platform->window_unbind(g);
        gl_shape_forget(g);
    }
}

void gl_window_shape_invalidate(CompWindow *w)
{
    GlWindow *g = gl_window_find(w->id);
    if (g)
        gl_shape_forget(g);
}

/* ---- X-DENSITY layers (renderer-gl.h's GlWindow::dense) ---- */

static void gl_dense_free(GlWindow **slot)
{
    GlWindow *d = *slot;
    if (!d)
        return;
    platform->window_unbind(d);
    free(d->platform);
    if (d->texture)
        glDeleteTextures(1, &d->texture);
    free(d);
    *slot = NULL;
}

void gl_window_density_invalidate(CompWindow *w, bool decoration)
{
    GlWindow *g = gl_window_find(w->id);
    if (!g)
        return;
    /* Republished under another XID, not withdrawn: dense_layer() swaps
     * the import when the new pixmap works, and until then the old layer
     * is a better picture than the window's own frozen 1x one. */
    if (decoration ? w->deco_density_pixmap : w->density_pixmap)
        return;
    gl_dense_free(&g->dense[decoration ? 1 : 0]);
    g->dense_failed[decoration ? 1 : 0] = 0;
}

void gl_window_density_sources_invalidate(CompWindow *w)
{
    GlWindow *g = gl_window_find(w->id);
    if (!g)
        return;
    for (int i = 0; i < DENSITY_MAX_AREAS; i++)
        gl_dense_free(&g->source[i]);
}

void gl_window_free(CompWindow *w)
{
    GlWindow **pp = &windows;
    while (*pp) {
        GlWindow *g = *pp;
        if (g->id != w->id) {
            pp = &g->next;
            continue;
        }
        *pp = g->next;
        platform->window_unbind(g);
        free(g->platform);
        if (g->texture)
            glDeleteTextures(1, &g->texture);
        /* Whatever an effect was still holding goes with it: the window
         * is gone, and so is anything that was drawing it. */
        gl_stash_free(g);
        gl_dense_free(&g->dense[0]);
        gl_dense_free(&g->dense[1]);
        for (int i = 0; i < DENSITY_MAX_AREAS; i++)
            gl_dense_free(&g->source[i]);
        /* The mask texture too, not just the rectangles: every shaped
         * window that was ever drawn transformed (open/close animations
         * included) had one, and it outlived the window -- w*h bytes of
         * VRAM per closed window, which is how a day's use grew the
         * process from ~60 MB to ~240 MB. */
        gl_shape_forget(g);
        free(g);
        return;
    }
}

/* ------------------------------------------------------------------ */
/* drawing                                                             */
/* ------------------------------------------------------------------ */

/* Logical root coordinates to clip space, for this output: the scale and
 * the output's origin folded into one matrix, so the rest of the drawing
 * works in the same coordinates everything above the renderer uses.
 * Column-major, as GL wants it. */
/* The output's lens (comp.h's view) as a magnification and an origin.
 * Always a scale about a point, which is all a zoom asks for. */
static float lens_of(const CompOutput *o, float *ox, float *oy)
{
    float k = o->view.m[0][0];
    if (k <= 0.0f)
        k = 1.0f;
    *ox = o->view.m[0][3];
    *oy = o->view.m[1][3];
    return k;
}

/* comp.h's scanout_rotation, RandR's bits: anything but ROTATE_0 alone
 * (or nothing at all) is a turned scanout. */
static bool rotated(uint16_t rotation)
{
    return rotation && rotation != GL_ROTATE_0;
}

void gl_rotate_point(uint16_t rotation, float uw, float uh,
                     float u, float v, float *x, float *y)
{
    /* RandR maps the CRTC to the root by rotating, then reflecting; going
     * back from the upright picture, the reflection comes off first. */
    if (rotation & GL_REFLECT_X)
        u = uw - u;
    if (rotation & GL_REFLECT_Y)
        v = uh - v;

    switch (rotation & 0xf) {
    case GL_ROTATE_90:  *x = v;      *y = uw - u; break;
    case GL_ROTATE_180: *x = uw - u; *y = uh - v; break;
    case GL_ROTATE_270: *x = uh - v; *y = u;      break;
    default:            *x = u;      *y = v;      break;
    }
}

/* The same mapping on the unit square, as an affine map:
 * x = r[0] u + r[1] v + r[2], y = r[3] u + r[4] v + r[5]. */
static void rotation_affine(uint16_t rotation, float r[6])
{
    float x0, y0, xu, yu, xv, yv;
    gl_rotate_point(rotation, 1.0f, 1.0f, 0.0f, 0.0f, &x0, &y0);
    gl_rotate_point(rotation, 1.0f, 1.0f, 1.0f, 0.0f, &xu, &yu);
    gl_rotate_point(rotation, 1.0f, 1.0f, 0.0f, 1.0f, &xv, &yv);
    r[0] = xu - x0; r[1] = xv - x0; r[2] = x0;
    r[3] = yu - y0; r[4] = yv - y0; r[5] = y0;
}

static void projection_for(const CompOutput *o, float m[16])
{
    float w = (float)o->rect.w;
    float h = (float)o->rect.h;
    if (w <= 0.0f) w = 1.0f;
    if (h <= 0.0f) h = 1.0f;

    /* The lens folds in here, once, and everything drawn through this
     * projection follows it: the windows, their shadows, the mesh and
     * the slices. A vertex arrives in root coordinates and is magnified
     * on its way to the screen, which is what a lens is. */
    float ox, oy;
    float k = lens_of(o, &ox, &oy);

    /* y grows downwards in X, upwards in GL -- unless the target's rows
     * are stored top-first, in which case GL's "up" is X's down and the
     * flip is not wanted. */
    float dir = frame_target && frame_target->y_down ? 1.0f : -1.0f;

    /* Root coordinates to the upright picture, as fractions of it
     * (origin top-left): nu = au X + bu, nv = av Y + bv. */
    float au = k / w, bu = (ox - (float)o->rect.x) / w;
    float av = k / h, bv = (oy - (float)o->rect.y) / h;

    /* Then into the scanout's orientation (identity when upright: a
     * frame turned for a rotated X-SCALE CRTC, never a capture), and onto
     * clip space: x = 2 nx - 1, y = -dir (1 - 2 ny). */
    float r[6];
    rotation_affine(frame_target ? frame_target->rotation : 0, r);

    memset(m, 0, sizeof(float) * 16);
    m[0] = 2.0f * r[0] * au;
    m[4] = 2.0f * r[1] * av;
    m[12] = 2.0f * (r[0] * bu + r[1] * bv + r[2]) - 1.0f;
    m[1] = 2.0f * dir * r[3] * au;
    m[5] = 2.0f * dir * r[4] * av;
    m[13] = 2.0f * dir * (r[3] * bu + r[4] * bv + r[5]) - dir;
    m[10] = 1.0f;
    m[15] = 1.0f;
}

/* The unit quad placed on a rectangle in root coordinates, then put
 * through a node's transform. Two callers: the window itself, and its
 * shadow -- which is a different rectangle carried by the same transform,
 * so that a window being slid or scaled by an effect takes its shadow
 * with it. */
static void rect_matrix(const CompRect *rect, const CompTransform *transform,
                        float m[16])
{
    /* quad (0..1) -> the rectangle */
    float place[16] = {
        (float)rect->w, 0, 0, 0,
        0, (float)rect->h, 0, 0,
        0, 0, 1, 0,
        (float)rect->x, (float)rect->y, 0, 1
    };

    /* The node's own transform (transform.h) is row-major 4x4 in root
     * coordinates; GL wants column-major, hence the transpose. */
    float t[16];
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++)
            t[c * 4 + r] = transform->m[r][c];

    /* m = t * place */
    for (int c = 0; c < 4; c++) {
        for (int r = 0; r < 4; r++) {
            float sum = 0.0f;
            for (int k = 0; k < 4; k++)
                sum += t[k * 4 + r] * place[c * 4 + k];
            m[c * 4 + r] = sum;
        }
    }
}

static void node_matrix(const CompSceneNode *n, float m[16])
{
    rect_matrix(&n->geometry, &n->transform, m);
}

/* The window's bounding shape, in window-local pixels. An unshaped
 * window answers with its whole rectangle, which is exactly the answer
 * that needs no clipping at all -- so shape_count == 0 means "draw it
 * whole" and costs nothing per frame. */
static void shape_fetch(CompWindow *w, GlWindow *g);

static void shape_fetch(CompWindow *w, GlWindow *g)
{
    if (g->shape_known)
        return;
    g->shape_known = true;

    free(g->shape_rects);
    g->shape_rects = NULL;
    g->shape_count = 0;

    if (!comp.caps.shape)
        return;

    /* Whether the window is shaped at all, and where that shape is, has
     * to be asked here rather than read off the window: CompWindow::shaped
     * and ::shape_extents are filled in by whichever backend looks, and
     * the XRender one is not running. Trusting a flag nobody set is why
     * the first version of this drew every frame with square corners
     * while insisting it was clipping them.
     *
     * The extents are worth the same round trip: the shadow is cast
     * around them (draw_shadow), and a window whose rectangle is far
     * bigger than what it draws -- VirtualBox's mini-toolbar -- would
     * otherwise get a shadow the size of the screen. */
    xcb_shape_query_extents_reply_t *ext = xcb_shape_query_extents_reply(comp.conn,
        xcb_shape_query_extents(comp.conn, w->id), NULL);
    if (ext) {
        w->shaped = ext->bounding_shaped;
        w->shape_extents.x = ext->bounding_shape_extents_x;
        w->shape_extents.y = ext->bounding_shape_extents_y;
        w->shape_extents.w = ext->bounding_shape_extents_width;
        w->shape_extents.h = ext->bounding_shape_extents_height;
        free(ext);
    }
    if (!w->shaped)
        return;

    xcb_shape_get_rectangles_reply_t *r = xcb_shape_get_rectangles_reply(comp.conn,
        xcb_shape_get_rectangles(comp.conn, w->id, XCB_SHAPE_SK_BOUNDING), NULL);
    if (!r)
        return;

    int n = xcb_shape_get_rectangles_rectangles_length(r);
    if (n > 0) {
        g->shape_rects = malloc(sizeof(xcb_rectangle_t) * (size_t)n);
        if (g->shape_rects) {
            memcpy(g->shape_rects, xcb_shape_get_rectangles_rectangles(r),
                   sizeof(xcb_rectangle_t) * (size_t)n);
            g->shape_count = n;
        }
    }
    free(r);
}

/* A box of target pixels (output_target_*, counted from the top-left)
 * as the scissor, which is counted from the *bottom* of the drawable --
 * neither the unit the rest of this file works in nor the direction X
 * counts in. */
static void scissor_px(const CompOutput *o, const CompRect *b)
{
    int px = b->x, py = b->y, pw = b->w, ph = b->h;
    int target_h = o->physical.h;

    /* A turned scanout: the box where the CRTC scans those pixels out */
    if (frame_target && rotated(frame_target->rotation)) {
        float ax, ay, bx, by;
        gl_rotate_point(frame_target->rotation, (float)o->physical.w,
                        (float)o->physical.h, (float)px, (float)py, &ax, &ay);
        gl_rotate_point(frame_target->rotation, (float)o->physical.w,
                        (float)o->physical.h, (float)(px + pw), (float)(py + ph),
                        &bx, &by);
        px = (int)(ax < bx ? ax : bx);
        py = (int)(ay < by ? ay : by);
        pw = (int)(ax < bx ? bx - ax : ax - bx);
        ph = (int)(ay < by ? by - ay : ay - by);
        target_h = frame_target->scan_h;
    }

    if (frame_target && frame_target->y_down)
        glScissor(px, py, pw, ph);
    else
        glScissor(px, target_h - (py + ph), pw, ph);
}

/* A repainted area (the repaint rectangle, a piece of the ground): every
 * pixel it touches, through the lens as well -- under a lens a box is
 * not where it is in root coordinates, which is exactly what once
 * clipped a magnified window's rounded corners to the place the window
 * would have been. Rounded outwards, as the presenter rounds what it
 * copies (output_target_cover): a pixel short here is a pixel of an
 * older buffer put on screen, along the right and bottom edges of
 * whatever changed. */
static void scissor_for(const CompOutput *o, int x, int y, int w, int h)
{
    CompRect r = { x, y, w, h };
    CompRect b = output_target_cover(o, &r);
    scissor_px(o, &b);
}

/* Defined below, once the repaint rectangle exists: a drawn piece,
 * intersected with what this frame is allowed to touch. */
static bool scissor_to(const CompOutput *o, const CompRect *r);

/* The shadow box minus the window's silhouette, as scissor rectangles.
 *
 * The shader can punch one rectangle out of the shadow, and a rectangle
 * is the wrong shape: it leaves a notch of missing shadow at each rounded
 * corner -- inside the rectangle, outside the window, so neither the
 * window nor its shadow is drawn there and the desktop shows through.
 * Cutting the real silhouette is what lets the shadow reach into the
 * corner, which is what the XRender backend does with an XFixes
 * subtraction it gets for three asynchronous requests. Here the shape is
 * already in hand as rectangles, so the complement is arithmetic.
 *
 * X hands shape rectangles back Y-banded: sorted by y, bands of equal
 * height, no overlaps. So one walk emits the gaps -- the rows between
 * bands, and within a band the spans the shape does not cover.
 *
 * Returns the number written, or -1 to say "too many, use the rectangle"
 * -- a pathologically shaped window is not worth hundreds of draws for a
 * shadow nobody is looking at that closely. */
#define SHADOW_CUT_MAX 64

static int shadow_cut_rects(const CompRect *box, const CompWindow *w,
                            const GlWindow *g, int dx, int dy, CompRect *out)
{
    int n = 0;
    int box_r = box->x + box->w;
    int box_b = box->y + box->h;
    int y = box->y;

    /* Emits one rectangle, clipped to the box and dropped if empty. */
    #define EMIT(ex, ey, ew, eh) do {                                     \
        CompRect r_ = { (ex), (ey), (ew), (eh) };                         \
        CompRect hit_;                                                    \
        if (rect_intersect(&r_, box, &hit_)) {                            \
            if (n >= SHADOW_CUT_MAX) return -1;                           \
            out[n++] = hit_;                                              \
        }                                                                 \
    } while (0)

    for (int i = 0; i < g->shape_count; ) {
        int band_y = w->y + dy + g->shape_rects[i].y;
        int band_h = g->shape_rects[i].height;

        /* Everything above this band is shadow. */
        if (band_y > y)
            EMIT(box->x, y, box->w, band_y - y);

        /* And within it, whatever the shape's spans leave over. */
        int x = box->x;
        while (i < g->shape_count &&
               w->y + dy + g->shape_rects[i].y == band_y &&
               g->shape_rects[i].height == band_h) {
            int sx = w->x + dx + g->shape_rects[i].x;
            if (sx > x)
                EMIT(x, band_y, sx - x, band_h);
            int end = sx + g->shape_rects[i].width;
            if (end > x)
                x = end;
            i++;
        }
        if (x < box_r)
            EMIT(x, band_y, box_r - x, band_h);

        y = band_y + band_h;
    }

    if (y < box_b)
        EMIT(box->x, y, box->w, box_b - y);

    #undef EMIT
    return n;
}

/* The shadow: one quad, the profile texture, and the window's own
 * silhouette left out of it (see the shader above). The rectangle it is
 * cast around is what can be *seen* of the window -- its shape extents
 * where it has them, never larger than the window itself, the same clamp
 * the XRender backend needs and for the same reason (a shape belongs to
 * the size the window had when it was set). */
static void draw_shadow(const CompOutput *o, const CompSceneNode *n,
                        CompWindow *w, const GlWindow *g,
                        const float projection[16])
{
    CompShadowStyle st;
    if (n->no_shadow || !shadow_program || !shadow_for_window(w, &st))
        return;
    if (st.opacity <= 0.0f || st.radius <= 0)
        return;

    CompRect base = n->geometry;
    if (w->shaped && w->shape_extents.w > 0 && w->shape_extents.h > 0) {
        CompRect ext = { w->x + w->shape_extents.x, w->y + w->shape_extents.y,
                         w->shape_extents.w, w->shape_extents.h };
        CompRect clamped;
        if (rect_intersect(&ext, &n->geometry, &clamped))
            base = clamped;
    }

    int r = st.radius;
    if (!shadow_profile_texture(r))
        return;

    CompRect box = { base.x + st.offset_x - r, base.y + st.offset_y - r,
                     base.w + r * 2, base.h + r * 2 };

    float m[16];
    rect_matrix(&box, &n->transform, m);

    other_program_use(shadow_program);
    glUniformMatrix4fv(su_projection, 1, GL_FALSE, projection);
    glUniformMatrix4fv(su_transform, 1, GL_FALSE, m);
    glUniform4f(su_color, st.r, st.g, st.b, st.opacity * n->opacity);
    glUniform2f(su_size, (float)box.w, (float)box.h);
    glUniform1f(su_span, (float)(r * 2));
    glUniform1i(su_profile, 0);
    /* The mask path is draw_shadow_mesh's alone (a rectangle can already
     * say its own hole precisely, in scissor boxes below); left set from
     * a previous bent shadow this frame otherwise, since the program and
     * its uniforms are shared. */
    glUniform1f(su_use_mask, 0.0f);
    glBindTexture(GL_TEXTURE_2D, shadow_texture);

    /* A window that cuts its own corners in its alpha (not in a SHAPE: a
     * shaped one has its silhouette from the scissor boxes below) says so
     * with _KIWM_CORNER_RADIUS, and its shadow follows the curve. */
    bool round_shadow = w->corner_radii_known && !w->shaped &&
                        (w->corner_tl | w->corner_tr | w->corner_br | w->corner_bl) > 0;
    glUniform1f(su_use_round, round_shadow ? 1.0f : 0.0f);
    if (round_shadow) {
        float cap = (float)(base.w < base.h ? base.w : base.h) * 0.5f;
        float rd[4] = { (float)w->corner_tl, (float)w->corner_tr,
                        (float)w->corner_br, (float)w->corner_bl };
        for (int i = 0; i < 4; i++)
            if (rd[i] > cap)
                rd[i] = cap;
        glUniform4f(su_radii, rd[0], rd[1], rd[2], rd[3]);
    }

    /* The silhouette, where the window has one and is where it says it
     * is -- a scissor box lives in screen pixels, so it can follow a
     * move but not a scale (the same limit the clipping of the window
     * itself has). Anything else falls back to the rectangle, which is
     * only visibly wrong on a rounded corner, and a window mid-scale
     * doesn't have its corners where they will end up anyway. */
    CompRect cut[SHADOW_CUT_MAX];
    int cuts = -1;
    /* A shaped window is drawn through its silhouette, one scissor
     * box per rectangle: rounded corners are the everyday case here,
     * since kiwm rounds every frame it draws, and without this the
     * corners come back square with whatever the pixmap holds
     * outside them.
     *
     * Only while the window is where it says it is, or is being
     * moved: a scissor box is in screen pixels, so it can follow a
     * translation but not a scale or a rotation. A window mid-scale
     * is drawn whole for those frames, which is what the XRender
     * backend does with the same reasoning. */
    float tdx = 0.0f, tdy = 0.0f;
    bool move_only = comp_transform_is_identity(&n->transform) ||
                     comp_transform_is_translation(&n->transform, &tdx, &tdy);

    if (g && g->shape_count > 0 && move_only) {
        /* Where the shadow is being *drawn*, which during a move is not
         * where the window is: the quad's matrix carries the transform,
         * so the scissor boxes have to be carried the same distance. */
        CompRect moved = { box.x + (int)tdx, box.y + (int)tdy, box.w, box.h };
        cuts = shadow_cut_rects(&moved, w, g, (int)tdx, (int)tdy, cut);
    }

    if (cuts >= 0) {
        /* No hole in the shader: the scissor boxes *are* the hole. */
        glUniform4f(su_hole, 0.0f, 0.0f, 0.0f, 0.0f);
        for (int i = 0; i < cuts; i++)
            if (scissor_to(o, &cut[i]))
                glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    } else {
        float hx = (float)(base.x - box.x), hy = (float)(base.y - box.y);
        glUniform4f(su_hole, hx, hy, (float)base.w, (float)base.h);
        scissor_for(o, repaint_rect.x, repaint_rect.y,
                    repaint_rect.w, repaint_rect.h);

        /* Where the hole leaves nothing, left out of the quad rather than
         * blended as zero: the box as a frame of four strips around it.
         * A rounded hole is whole only inside its corners' reach. */
        float in = 0.0f;
        if (round_shadow) {
            int rmax = w->corner_tl;
            if (w->corner_tr > rmax) rmax = w->corner_tr;
            if (w->corner_br > rmax) rmax = w->corner_br;
            if (w->corner_bl > rmax) rmax = w->corner_bl;
            in = (float)rmax + 1.0f;
        }
        float x0 = (hx + in) / (float)box.w, x1 = (hx + (float)base.w - in) / (float)box.w;
        float y0 = (hy + in) / (float)box.h, y1 = (hy + (float)base.h - in) / (float)box.h;
        if (x1 > x0 && y1 > y0) {
            const float r[4][4] = {
                { 0.0f, 0.0f, 1.0f, y0 }, { 0.0f, y1, 1.0f, 1.0f },
                { 0.0f, y0, x0, y1 },     { x1, y0, 1.0f, y1 },
            };
            float verts[4 * 6 * 2];
            int v = 0;
            for (int i = 0; i < 4; i++) {
                const float xs[6] = { r[i][0], r[i][2], r[i][0], r[i][2], r[i][2], r[i][0] };
                const float ys[6] = { r[i][1], r[i][1], r[i][3], r[i][1], r[i][3], r[i][3] };
                for (int k = 0; k < 6; k++) {
                    verts[v++] = xs[k];
                    verts[v++] = ys[k];
                }
            }
            glBindBuffer(GL_ARRAY_BUFFER, shadow_mesh_vbo);
            glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STREAM_DRAW);
            shadow_cache_mesh = NULL;
            glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, NULL);
            glDrawArrays(GL_TRIANGLES, 0, 4 * 6);
            glBindBuffer(GL_ARRAY_BUFFER, quad_vbo);
            glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, NULL);
        } else {
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        }
    }
}

/* Everything this frame is drawn through the scissor, so a rectangle
 * that is empty after being clipped is a rectangle nobody has to draw.
 * `r` is in root coordinates; the scissor is in physical pixels counted
 * from the bottom of the drawable. */
static bool scissor_to(const CompOutput *o, const CompRect *r)
{
    /* The piece by pixel centres, the rule GL rasterizes a quad by, so
     * neighbouring pieces (shape rows, the opaque split) tile exactly:
     * no pixel left out between them, none blended twice. Then cut to
     * the repaint area, which is rounded outwards. */
    CompRect piece = output_target_inside(o, r);
    CompRect area = output_target_cover(o, &repaint_rect);
    CompRect hit;
    if (!rect_intersect(&piece, &area, &hit))
        return false;

    scissor_px(o, &hit);
    return true;
}

/* What the back buffer is missing, and therefore what this frame has to
 * draw.
 *
 * The buffer age answers the one question that makes partial repainting
 * safe: how many presentations ago this buffer was last shown. Age 1 is
 * the frame just shown, which needs nothing but this frame's damage; age
 * n is missing the last n - 1 frames' damage, and nothing else -- one
 * frame more is a frame's worth of drawing for nothing. Age 0 means
 * the platform is not saying -- a resized drawable, a fresh one, a
 * driver that discards, no GLX_EXT_buffer_age at all -- and the honest
 * answer to that is to redraw everything.
 *
 * Getting this wrong doesn't look like a small mistake: it is the black
 * and red flashing and the misplaced pieces of window that the first
 * version of this file had, because the parts nobody repainted were
 * showing a frame from two swaps ago or memory nobody had written. */
static void repaint_region_for(GlOutput *go, const CompRegion *damage,
                               unsigned age, CompRegion *copy)
{
    region_clear(copy);
    if (region_is_full(damage)) {
        region_set_full(&go->repaint);
        return;
    }

    if (age == 0 || (int)age - 1 > go->history_len) {
        region_set_full(&go->repaint);
        return;
    }

    /* With the last frame at hand (GlOutput's previous), what the older
     * frames changed is copied from it -- one opaque pass, where drawing
     * it means the whole scene there again -- and only this frame's
     * damage is drawn. Copying more than that is still right: outside
     * the damage the last frame is this one. */
    go->repaint = *damage;
    for (unsigned i = 0; i + 1 < age; i++) {
        const CompRegion *past = &go->history[i];
        if (region_is_full(past)) {
            region_clear(copy);
            region_set_full(&go->repaint);
            return;
        }
        for (int k = 0; k < past->count; k++)
            region_add(go->previous ? copy : &go->repaint, &past->rects[k]);
    }
    for (int k = 0; k < damage->count; k++)
        region_subtract_rect(copy, &damage->rects[k]);
}

/* `copy` out of the last frame's texture, pixel for pixel: a quad over
 * the whole target, through the scissor. */
static void copy_previous(const CompOutput *o, const GlOutput *go,
                          const CompRegion *copy)
{
    static const float identity[16] = { 1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1 };
    static const float to_clip[16] = { 2,0,0,0, 0,2,0,0, 0,0,1,0, -1,-1,0,1 };

    window_program_use();
    wum4(u_projection, 1, GL_FALSE, identity);
    wum4(u_transform, 1, GL_FALSE, to_clip);
    wu1i(u_texture, 0);
    wu1f(u_opacity, 1.0f);
    wu1f(u_y_flip, 0.0f);
    wu1f(u_use_uv, 0.0f);
    wu1f(u_use_mask, 0.0f);
    wu1f(u_use_hole, 0.0f);
    wu1f(u_use_corners, 0.0f);
    wu4f(u_mask_adjust, 0.0f, 0.0f, 0.0f, 0.0f);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, go->previous);
    glBindBuffer(GL_ARRAY_BUFFER, quad_vbo);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, NULL);
    glDisable(GL_BLEND);
    glEnable(GL_SCISSOR_TEST);

    for (int i = 0; i < copy->count; i++) {
        CompRect r;
        if (!rect_intersect(&copy->rects[i], &o->rect, &r))
            continue;
        scissor_for(o, r.x, r.y, r.w, r.h);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }

    glDisable(GL_SCISSOR_TEST);
    glDisableVertexAttribArray(0);
    glBindTexture(GL_TEXTURE_2D, 0);
}

/* The damage as the history wants it: a rectangle list, with "everything"
 * spelled as the output's own rectangle rather than as the flag. As a
 * flag it would say "this frame is dirty" for ever after; as a rectangle
 * it says "all of it changed then", which ages out of the window like
 * any other entry. */
static void frame_damage_of(const CompOutput *o, const CompRegion *damage,
                            CompRegion *out)
{
    if (region_is_full(damage)) {
        region_clear(out);
        region_add(out, &o->rect);
        return;
    }
    *out = *damage;
}

/* The platform has made this output's target current; `age` is how many
 * presentations old the buffer is (0: unknown, and the frame is drawn
 * whole). */
void gl_begin(CompOutput *o, GlOutput *go, const CompRegion *damage,
              unsigned age)
{
    frame_target = go;
    text_gl_upload_pending();
    if (rotated(go->rotation))
        glViewport(0, 0, go->scan_w, go->scan_h);
    else
        glViewport(0, 0, o->physical.w, o->physical.h);

    CompRegion copy;
    repaint_region_for(go, damage, age, &copy);
    frame_damage_of(o, damage, &go->frame_damage);
    if (program && copy.count > 0)
        copy_previous(o, go, &copy);

    glClearColor(GROUND_GREY, GROUND_GREY, GROUND_GREY, 1.0f);

    if (region_is_full(&go->repaint) && o->covered.count == 0) {
        glDisable(GL_SCISSOR_TEST);
        glClear(GL_COLOR_BUFFER_BIT);
        return;
    }

    /* Only the ground that is about to be redrawn. Clearing the whole
     * buffer here would throw away precisely the pixels the buffer age
     * just told us are still good.
     *
     * And not under an opaque window (CompOutput's covered): the window
     * replaces those pixels a moment later, so clearing them first is a
     * pass over the buffer for nothing. */
    CompRegion ground = go->repaint;
    region_intersect_rect(&ground, &o->rect);
    for (int i = 0; i < o->covered.count; i++)
        region_subtract_rect(&ground, &o->covered.rects[i]);

    glEnable(GL_SCISSOR_TEST);
    for (int i = 0; i < ground.count; i++) {
        const CompRect *r = &ground.rects[i];
        scissor_for(o, r->x, r->y, r->w, r->h);
        glClear(GL_COLOR_BUFFER_BIT);
    }
    glDisable(GL_SCISSOR_TEST);
}

/* What the pass has painted so far, while that is still one flat colour
 * over all of repaint_rect: the clear, and an effect's backdrop on it.
 * The first node drawn over it is blended in the shader against that
 * colour (FEAT_UNDER) with blending off -- `under_on` while it is drawn,
 * which also keeps the node's own blend toggles (blend_on) from turning
 * blending back on halfway. */
static bool under_known;
static float under_rgb[3];
static bool under_on;

static void blend_on(void)
{
    if (!under_on)
        glEnable(GL_BLEND);
}

static void wu1f(int i, float a);

static void under_end(void)
{
    if (!under_on)
        return;
    under_on = false;
    wu1f(u_use_under, 0.0f);
    glEnable(GL_BLEND);
}

/* An effect's own ground, under every window (scene.h): one quad in a
 * flat colour, through the same shader everything else goes through. A
 * 1x1 texture rather than a shader of its own -- the fragment program
 * here is a texel times an opacity, and a texel is exactly what a colour
 * is. */
static void draw_backdrop(CompOutput *o, const CompScene *s,
                          const float projection[16])
{
    const CompSceneBackdrop *b = &s->backdrop;
    if (b->rect.w <= 0 || b->rect.h <= 0)
        return;

    CompRect ignored;
    if (!rect_intersect(&b->rect, &repaint_rect, &ignored))
        return;

    /* Over the whole pass and on the plain clear, it is just a darker
     * clear: one flat colour with no read of what is under it, and the
     * ground stays one colour for the first node (under_known). */
    bool covers = b->rect.x <= repaint_rect.x && b->rect.y <= repaint_rect.y &&
                  b->rect.x + b->rect.w >= repaint_rect.x + repaint_rect.w &&
                  b->rect.y + b->rect.h >= repaint_rect.y + repaint_rect.h;
    if (under_known && covers) {
        float a = b->opacity;
        for (int i = 0; i < 3; i++) {
            float c = (i == 0 ? b->r : i == 1 ? b->g : b->b);
            /* The texel the quad would sample, so the colour matches it. */
            c = (float)(int)(c * 255.0f + 0.5f) / 255.0f;
            under_rgb[i] = c * a + under_rgb[i] * (1.0f - a);
        }
        glClearColor(under_rgb[0], under_rgb[1], under_rgb[2], 1.0f);
        scissor_for(o, repaint_rect.x, repaint_rect.y,
                    repaint_rect.w, repaint_rect.h);
        glClear(GL_COLOR_BUFFER_BIT);
        return;
    }
    under_known = false;

    static GLuint tex;
    if (!tex) {
        glGenTextures(1, &tex);
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    } else {
        glBindTexture(GL_TEXTURE_2D, tex);
    }

    unsigned char px[4] = {
        (unsigned char)(b->r * 255.0f + 0.5f),
        (unsigned char)(b->g * 255.0f + 0.5f),
        (unsigned char)(b->b * 255.0f + 0.5f),
        255,
    };
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA,
                 GL_UNSIGNED_BYTE, px);

    CompTransform identity;
    comp_transform_identity(&identity);
    float m[16];
    rect_matrix(&b->rect, &identity, m);

    window_program_use();
    wu1f(u_use_mask, 0.0f);
    wum4(u_projection, 1, GL_FALSE, projection);
    wu1i(u_texture, 0);
    wu1f(u_y_flip, 0.0f);
    wum4(u_transform, 1, GL_FALSE, m);
    wu1f(u_opacity, b->opacity);

    scissor_for(o, repaint_rect.x, repaint_rect.y,
                repaint_rect.w, repaint_rect.h);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

/* One pass over the scene, everything clipped to `repaint_rect`. Called
 * once per damaged rectangle, so a frame where two small things changed
 * costs two small passes instead of one screen-sized one. */
/* The bound quad through one scissor rectangle -- split around the
 * window's opaque rectangle when there is one: what falls inside it is
 * drawn with blending off, the rest (up to four rectangles) blended.
 * Each part is still intersected with repaint_rect by scissor_to(). */
static void draw_piece(const CompOutput *o, const CompRect *piece,
                       const CompRect *opaque)
{
    CompRect solid;
    if (opaque->w <= 0 || opaque->h <= 0 ||
        !rect_intersect(piece, opaque, &solid)) {
        if (scissor_to(o, piece))
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        return;
    }

    if (scissor_to(o, &solid)) {
        glDisable(GL_BLEND);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        blend_on();
    }

    CompRegion rest;
    region_clear(&rest);
    region_add(&rest, piece);
    region_subtract_rect(&rest, &solid);
    for (int k = 0; k < rest.count; k++)
        if (scissor_to(o, &rest.rects[k]))
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

/* ------------------------------------------------------------------ */
/* X-DENSITY: the client's own denser contents                         */
/* ------------------------------------------------------------------ */

/* The texture over one X-DENSITY layer of this window, bound and ready
 * to sample, or NULL when there is nothing to draw -- the GL side of what
 * renderer-xrender.c's density_picture() does with a Picture.
 *
 * Imported once per pixmap the client publishes, then bound again on
 * every draw through the platform's own op, which is what lets a GLX
 * driver that doesn't update a bound texture in place pick up a
 * republished frame (the same release/bind pair its window contents
 * get). The client's rectangle inside the frame is asked for alongside
 * the contents layer, since that pixmap holds the client's own pixels
 * with no decoration around them and the frame is where it is drawn.
 *
 * A pixmap the server no longer knows -- the publisher died, or freed it
 * before this got to look -- is forgotten (the XID zeroed) so it is not
 * asked about again every frame; the client republishing is what brings
 * it back (density_property_changed). */
static GlWindow *dense_layer(CompWindow *w, GlWindow *g, bool decoration)
{
    const int idx = decoration ? 1 : 0;
    GlWindow **slot = &g->dense[idx];
    xcb_pixmap_t *pixmap = decoration ? &w->deco_density_pixmap
                                      : &w->density_pixmap;

    if (!platform->pixmap_bind || *pixmap == 0)
        return NULL;
    if (!decoration && w->client == XCB_NONE)
        return NULL;

    GlWindow *d = *slot;
    GlWindow *old = NULL;

    /* Published under a new XID. Under a fast resize the client makes a
     * pixmap per step and frees it a step later, so this is often too late
     * to import the new one -- and dropping to the window's own pixmap
     * then, the frozen 1x copy with the video's 1x copy in it, is the
     * flash. The previous layer stays in the slot, and keeps being drawn,
     * until the new one imports. */
    if (d && d->id != *pixmap) {
        if (g->dense_failed[idx] == *pixmap) {
            glBindTexture(GL_TEXTURE_2D, d->texture);
            return d;
        }
        old = d;
        d = NULL;
    }

    if (!d) {
        xcb_get_geometry_cookie_t cc = { 0 };
        if (!decoration)
            cc = xcb_get_geometry(comp.conn, w->client);
        xcb_get_geometry_cookie_t pc = xcb_get_geometry(comp.conn, *pixmap);

        xcb_get_geometry_reply_t *cg = decoration ? NULL
                                      : xcb_get_geometry_reply(comp.conn, cc, NULL);
        xcb_get_geometry_reply_t *pg = xcb_get_geometry_reply(comp.conn, pc, NULL);

        if (!pg || (!decoration && !cg)) {
            free(cg);
            free(pg);
            goto failed;
        }

        d = calloc(1, sizeof(*d));
        if (!d) {
            free(cg);
            free(pg);
            return NULL;
        }
        d->id = *pixmap;
        d->width = pg->width;
        d->height = pg->height;
        d->argb = (pg->depth == 32);
        free(pg);

        /* The depth is only read on the first import; afterwards the
         * platform already has the pixmap and this is the per-draw bind. */
        if (!platform->pixmap_bind(*pixmap, d->width, d->height,
                                   d->argb ? 32 : 24, d)) {
            free(cg);
            gl_dense_free(&d);
            goto failed;
        }

        if (cg) {
            /* Only while there *is* a frame: xcb_get_geometry() answers in
             * the parent's coordinates, and an unframed window's parent is
             * the root -- so the reply carries its position on the desktop,
             * which used as an offset pushes the layer that far off the
             * window a second time (a panel at 1920,180 drew its dense
             * pixels at 3840,360, i.e. clipped away to nothing, and went
             * back to looking exactly as blurry as before -- silently, since
             * every step before this one succeeded). Such a window is its
             * own client with no decoration around it: the offset is zero. */
            bool framed = w->client != w->id;
            w->client_rect.x = framed ? cg->x + cg->border_width : 0;
            w->client_rect.y = framed ? cg->y + cg->border_width : 0;
            w->client_rect.w = cg->width;
            w->client_rect.h = cg->height;
            g->client_rect_of = window_rect(w);
        }
        free(cg);

        if (old)
            gl_dense_free(slot);
        *slot = d;
        g->dense_failed[idx] = 0;
        return d;
    }

    if (!platform->pixmap_bind(*pixmap, d->width, d->height,
                               d->argb ? 32 : 24, d)) {
        gl_dense_free(slot);
        *pixmap = 0;
        return NULL;
    }
    return d;

failed:
    if (old) {
        /* Not asked again every frame: the client republishing is what
         * brings the next one. */
        g->dense_failed[idx] = *pixmap;
        glBindTexture(GL_TEXTURE_2D, old->texture);
        return old;
    }
    *pixmap = 0;
    return NULL;
}

/* The client's rectangle inside the frame, as it is to be drawn now.
 * client_rect is read when the dense pixmap is imported -- at the size the
 * window had then -- and the client republishes the pixmap only when it
 * gets round to it, which under a fast resize is every few steps. Between
 * the two the window has a new size and client_rect is still the old
 * window's: the layer would cover the old area, and what is left of the
 * new one shows the window's own (unpainted, black) pixmap, shrinking only
 * when the next import comes. The frame around the client doesn't change
 * size, so the margins are what carry over: the client takes whatever the
 * frame has now, and the layer inside is stretched to it, as any texture
 * whose pixel size doesn't match its geometry is.
 * GlWindow::client_rect_of is the window size client_rect belongs to. */
static CompRect client_rect_now(const CompWindow *w)
{
    CompRect c = w->client_rect;
    const GlWindow *g = gl_window_find(w->id);
    CompRect wr = window_rect(w);
    if (!g || g->client_rect_of.w <= 0 || g->client_rect_of.h <= 0 ||
        wr.w <= 0 || wr.h <= 0 ||
        (wr.w == g->client_rect_of.w && wr.h == g->client_rect_of.h))
        return c;
    int right = g->client_rect_of.w - (c.x + c.w);
    int bottom = g->client_rect_of.h - (c.y + c.h);
    c.w = wr.w - c.x - right;
    c.h = wr.h - c.y - bottom;
    if (c.w < 1)
        c.w = 1;
    if (c.h < 1)
        c.h = 1;
    return c;
}

/* One X-DENSITY layer over the window already drawn: `area` is the
 * logical rectangle those pixels cover (the whole frame for the
 * decoration, the client's rectangle inside it for the contents), drawn
 * as one quad through the node's own transform. The density never
 * appears here: the texture simply has that many more texels across the
 * same logical rectangle, and the lens in the projection is what turns
 * them into more pixels on screen -- a 2x layer under a 2x zoom lands
 * one texel per pixel, which is the entire point of it.
 *
 * Blended unless the caller says the layer is opaque: the decoration's
 * pixmap is transparent everywhere the WM didn't paint, which is exactly
 * the hole the client's own contents show through. */
/* Sets the shader's hole (fragment_source) to `hole`, in the 0..1
 * coordinates of the quad drawn over `quad`; NULL turns it off. */
static void set_hole(const CompRect *quad, const CompRect *hole)
{
    if (!hole || quad->w <= 0 || quad->h <= 0) {
        wu1f(u_use_hole, 0.0f);
        return;
    }
    float qw = (float)quad->w, qh = (float)quad->h;
    wu4f(u_hole, (float)(hole->x - quad->x) / qw,
                (float)(hole->y - quad->y) / qh,
                (float)(hole->x + hole->w - quad->x) / qw,
                (float)(hole->y + hole->h - quad->y) / qh);
    wu1f(u_use_hole, 1.0f);
}

/* kiwm's answer for its own frame's corner radii (_KIWM_CORNER_RADIUS),
 * when draw_dense() should round its decoration layer analytically
 * instead of through a rasterized shape texture. NULL/unused fields mean
 * "not this corner" the same way a 0 radius does -- see corner_radii in
 * comp.h. */
typedef struct { int tl, tr, br, bl; } CornerRadii;

static void draw_dense(const CompOutput *o, const CompSceneNode *n,
                       const GlWindow *d, const CompRect *area, GLuint mask,
                       const CornerRadii *corners, bool opaque,
                       const CompRect *skip, int skip_count)
{
    /* Where this layer may draw. A node that stays put or is merely
     * moved is cropped to what is visible of it, in its own coordinates.
     * One an effect is scaling or turning has no such rectangle -- a
     * scissor box lives in screen pixels -- so it is clipped by the
     * repaint area alone, as the window's own draw is, and the quad
     * bounds the rest. */
    CompRect visible;
    float mdx, mdy;
    bool boxed = comp_transform_is_identity(&n->transform) ||
                 comp_transform_is_translation(&n->transform, &mdx, &mdy);
    if (boxed) {
        if (!rect_intersect(area, &n->visible_rect, &visible))
            return;
    } else {
        visible = repaint_rect;
    }

    /* Bound by dense_layer() before the window's own draw, which has
     * bound its texture since (draw_node). */
    glBindTexture(GL_TEXTURE_2D, d->texture);

    float m[16];
    rect_matrix(area, &n->transform, m);
    wum4(u_transform, 1, GL_FALSE, m);
    wu1f(u_y_flip, d->y_inverted ? 0.0f : 1.0f);

    /* Three ways to come out of this: kiwm's own radii, analytically
     * (the decoration layer, when they are known -- exact at any density,
     * see rounded_box_sdf in fragment_source), the rasterized shape
     * texture (the fallback: no radii published, an irregular client
     * shape, or a non-kiwm frame), or no masking at all (a client layer
     * that stays clear of the corners). Both mask forms
     * sample through maskcoord, which describes the whole frame
     * (n->geometry): for the decoration layer that is the quad's own 0..1
     * corners (vertex_source), same as the window's regular draw above,
     * and a client layer inside the frame gets mask_adjust to say where
     * in the frame its quad is. GL stretches whatever texture is bound
     * on unit 0 to fill the quad regardless of that texture's own size,
     * so the dense layer's different resolution changes nothing about
     * where the corners fall. */
    const CompRect *frame = &n->geometry;
    bool adjusted = (corners || mask) && frame->w > 0 && frame->h > 0 &&
                    (area->x != frame->x || area->y != frame->y ||
                     area->w != frame->w || area->h != frame->h);
    if (adjusted)
        wu4f(u_mask_adjust,
                    (float)(area->x - frame->x) / (float)frame->w,
                    (float)(area->y - frame->y) / (float)frame->h,
                    (float)area->w / (float)frame->w - 1.0f,
                    (float)area->h / (float)frame->h - 1.0f);

    if (corners) {
        wu1f(u_use_corners, 1.0f);
        wu4f(u_corner_radii, (float)corners->tl, (float)corners->tr,
                   (float)corners->br, (float)corners->bl);
        wu2f(u_corner_size, (float)frame->w, (float)frame->h);
        wu1f(u_use_mask, 0.0f);
    } else if (mask) {
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, mask);
        glActiveTexture(GL_TEXTURE0);
        wu1i(u_mask, 1);
        wu1f(u_use_mask, 1.0f);
        wu1f(u_use_corners, 0.0f);
    } else {
        wu1f(u_use_mask, 0.0f);
        wu1f(u_use_corners, 0.0f);
    }

    /* A layer with no alpha, over a window nothing is fading or
     * transforming, replaces what is under it: copied, not blended, the
     * same short cut the window's own opaque rectangle gets. */
    CompRect none = { 0, 0, 0, 0 };
    if (skip_count > 0 && boxed) {
        /* Its holes (density.h): nothing there but black, and
         * draw_holes() draws over them -- so they are left out. Through
         * a turn or a scale they are drawn and covered, a cost only
         * while an effect runs. */
        CompRegion pieces;
        region_clear(&pieces);
        region_add(&pieces, &visible);
        for (int k = 0; k < skip_count; k++)
            region_subtract_rect(&pieces, &skip[k]);
        for (int k = 0; k < pieces.count; k++)
            draw_piece(o, &pieces.rects[k], opaque ? &pieces.rects[k] : &none);
    } else {
        draw_piece(o, &visible, opaque ? &visible : &none);
    }

    /* use_corners is this function's own transient state -- nothing else
     * in the file sets it, so it must not survive past this draw the way
     * use_mask's callers are each trusted to manage their own. Left at
     * 1.0 here, the next unrelated draw (another window's, a shadow, a
     * solid) would sample corner_radii/corner_size as they stood for
     * *this* window. */
    if (corners)
        wu1f(u_use_corners, 0.0f);
    if (adjusted)
        wu4f(u_mask_adjust, 0.0f, 0.0f, 0.0f, 0.0f);
}

/* Does the client's rectangle (frame-relative) reach into any of the
 * frame's rounded corners? Only then is its dense layer worth masking:
 * under a titlebar it never does, and the mask would be a per-pixel cost
 * for nothing. Without published radii, a shaped frame whose client
 * touches two adjacent edges is taken to. */
static bool client_reaches_corners(const CompWindow *w, const CompRect *c,
                                   int fw, int fh)
{
    if (w->corner_radii_known) {
        const int r[4] = { w->corner_tl, w->corner_tr,
                           w->corner_br, w->corner_bl };
        const int cx[4] = { 0, fw, fw, 0 }, cy[4] = { 0, 0, fh, fh };
        for (int i = 0; i < 4; i++) {
            if (r[i] <= 0)
                continue;
            CompRect sq = { cx[i] ? fw - r[i] : 0, cy[i] ? fh - r[i] : 0,
                            r[i], r[i] }, hit;
            if (rect_intersect(c, &sq, &hit))
                return true;
        }
        return false;
    }
    if (!w->shaped)
        return false;
    bool left = c->x <= 0, top = c->y <= 0;
    bool right = c->x + c->w >= fw, bottom = c->y + c->h >= fh;
    return (left || right) && (top || bottom);
}

/* The window's silhouette as an alpha texture, in the pixmap's own
 * coordinates, made on first use and kept with the shape rectangles.
 *
 * Only ever needed by a node something is turning or scaling: a scissor
 * box is an axis-aligned rectangle in screen pixels, so it can follow a
 * window being slid but not one being rotated, and the shape has to
 * travel *with* the pixels instead of around them. Sampled through the
 * quad's own coordinate, which is the same space the rectangles are
 * measured in once the border is accounted for -- the pixmap starts at
 * (x - border, y - border) and a shape rectangle at (x, y).
 *
 * 0 when there is nothing to mask with, which the caller reads as "draw
 * it square", the same answer it had before this existed. */
static GLuint shape_mask_texture(CompWindow *w, GlWindow *g)
{
    if (g->shape_mask_tried)
        return g->shape_mask;
    g->shape_mask_tried = true;

    if (!w->shaped || g->shape_count <= 0)
        return 0;

    CompRect wr = window_rect(w);
    if (wr.w <= 0 || wr.h <= 0 || wr.w > 8192 || wr.h > 8192)
        return 0;

    unsigned char *bits = calloc((size_t)wr.w * (size_t)wr.h, 1);
    if (!bits)
        return 0;

    for (int i = 0; i < g->shape_count; i++) {
        const xcb_rectangle_t *sr = &g->shape_rects[i];
        int x0 = sr->x + w->border;
        int y0 = sr->y + w->border;
        int x1 = x0 + (int)sr->width;
        int y1 = y0 + (int)sr->height;

        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x1 > wr.w) x1 = wr.w;
        if (y1 > wr.h) y1 = wr.h;

        for (int y = y0; y < y1; y++)
            memset(bits + (size_t)y * (size_t)wr.w + x0, 0xff, (size_t)(x1 - x0));
    }

    /* Built on unit 1, where it is going to be sampled from -- and, more
     * to the point, NOT on unit 0: both callers have already bound the
     * window's own texture there by the time they ask for the mask, and
     * building it through unit 0 (as this used to) left that unit empty
     * for the draw that followed. The window then came out black for
     * every frame the mask was (re)made on: the first frame of any
     * transformed effect, and every single step of a wobbly resize,
     * since kiwm reshapes the frame -- and so discards the mask -- on
     * each one. Only a shaped frame ever gets here, which is why a theme
     * with border_radius= showed it and a square one never did. */
    GLuint tex = 0;
    glGenTextures(1, &tex);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_ALPHA, wr.w, wr.h, 0,
                 GL_ALPHA, GL_UNSIGNED_BYTE, bits);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glActiveTexture(GL_TEXTURE0);

    free(bits);
    g->shape_mask = tex;
    return tex;
}

/* A rectangle measured in the window's own coordinates -- a shape
 * rectangle, the shape's extents -- placed where the node is actually
 * being drawn.
 *
 * The two are not the same place. A shape is measured against the
 * window's real rectangle, which is where the window *is*; the node's
 * geometry is where it is being *shown*, and an effect is free to make
 * that somewhere else and a different size (an expo cell, a cover in a
 * row). Reading the shape at the window's real position and then
 * applying the node's transform to it asks the transform a question
 * about a rectangle it was never built to move, and the scissor that
 * comes out has nothing to do with the node. */
static CompRect in_node_space(const CompSceneNode *n, const CompWindow *w,
                              int rx, int ry, int rw, int rh)
{
    CompRect wr = window_rect(w);
    if (wr.w <= 0 || wr.h <= 0)
        return (CompRect){ n->geometry.x + rx, n->geometry.y + ry, rw, rh };

    float sx = (float)n->geometry.w / (float)wr.w;
    float sy = (float)n->geometry.h / (float)wr.h;

    return (CompRect){
        n->geometry.x + (int)((float)rx * sx),
        n->geometry.y + (int)((float)ry * sy),
        (int)((float)rw * sx + 0.5f),
        (int)((float)rh * sy + 0.5f),
    };
}

/* The same idea as in_node_space, for a shape rectangle that belongs to
 * the *stash* rather than the live window -- there is no window_rect(w)
 * to measure it against, since by the time from_stash is set the window
 * has already resized out from under it. `src` is the rectangle those
 * shape rectangles were captured at (GlWindow::stash_rect), which is the
 * source size to scale from instead. Shade never actually rescales
 * (its geometry is always the stash's own size, node unmoved), so this
 * is a 1:1 copy there in practice -- kept general on the offhand chance
 * another effect ever draws a stash somewhere else. */
static CompRect in_stash_space(const CompSceneNode *n, const CompRect *src,
                               int rx, int ry, int rw, int rh)
{
    if (src->w <= 0 || src->h <= 0)
        return (CompRect){ n->geometry.x + rx, n->geometry.y + ry, rw, rh };

    float sx = (float)n->geometry.w / (float)src->w;
    float sy = (float)n->geometry.h / (float)src->h;

    return (CompRect){
        n->geometry.x + (int)((float)rx * sx),
        n->geometry.y + (int)((float)ry * sy),
        (int)((float)rw * sx + 0.5f),
        (int)((float)rh * sy + 0.5f),
    };
}

/* A point of a mesh at (u, v), where 0..1 spans the window -- bilinear
 * inside, and *extrapolated* outside, which is the whole reason this
 * exists: the shadow's rectangle reaches past the window by the blur
 * radius, so bending it means asking the mesh where it would be a little
 * beyond its own edge. Clamping the cell and letting the weights run past
 * 0..1 continues the boundary cell's own slope, so the shadow leaves the
 * window's edge in the direction that edge is actually leaning. */
static void mesh_sample(const CompSceneMesh *mesh, float u, float v,
                        float *out_x, float *out_y)
{
    int cols = mesh->cols, rows = mesh->rows;

    float fu = u * (float)cols;
    float fv = v * (float)rows;

    int i0 = (int)floorf(fu);
    int j0 = (int)floorf(fv);
    if (i0 < 0) i0 = 0;
    if (i0 > cols - 1) i0 = cols - 1;
    if (j0 < 0) j0 = 0;
    if (j0 > rows - 1) j0 = rows - 1;

    float tu = fu - (float)i0;
    float tv = fv - (float)j0;

    int stride = cols + 1;
    int a = j0 * stride + i0;
    int b = a + 1;
    int c = a + stride;
    int d = c + 1;

    float top_x = mesh->x[a] + (mesh->x[b] - mesh->x[a]) * tu;
    float top_y = mesh->y[a] + (mesh->y[b] - mesh->y[a]) * tu;
    float bot_x = mesh->x[c] + (mesh->x[d] - mesh->x[c]) * tu;
    float bot_y = mesh->y[c] + (mesh->y[d] - mesh->y[c]) * tu;

    *out_x = top_x + (bot_x - top_x) * tv;
    *out_y = top_y + (bot_y - top_y) * tv;
}

/* Adds v to a sorted list of breaks unless it is already there. */
static void add_break(float *b, int *n, float v)
{
    int i = 0;
    while (i < *n && b[i] < v)
        i++;
    if (i < *n && fabsf(b[i] - v) < 1e-6f)
        return;
    memmove(&b[i + 1], &b[i], (size_t)(*n - i) * sizeof(float));
    b[i] = v;
    (*n)++;
}

/* The part of the window (window-local pixels, inside `want`) where its
 * silhouette is whole, so a mask sampled there would read 1 everywhere:
 * all of `want` for an unshaped window, else its overlap with the shape
 * rectangle that overlaps it most -- for kiwm's rounded frame, the band
 * between the corners. One pixel in from the edges that a shape cuts, so
 * filtering cannot reach a texel outside. False when nothing is whole. */
static bool shape_whole_rect(const CompWindow *w, const GlWindow *g,
                             const CompRect *want, CompRect *out)
{
    if (!w->shaped) {
        *out = *want;
        return want->w > 0 && want->h > 0;
    }
    if (!g || g->shape_count <= 0)
        return false;

    long best_area = 0;
    for (int k = 0; k < g->shape_count; k++) {
        const xcb_rectangle_t *sr = &g->shape_rects[k];
        CompRect r = { sr->x + 1, sr->y + 1, sr->width - 2, sr->height - 2 };
        CompRect hit;
        if (r.w <= 0 || r.h <= 0 || !rect_intersect(&r, want, &hit))
            continue;
        long area = (long)hit.w * (long)hit.h;
        if (area > best_area) {
            best_area = area;
            *out = hit;
        }
    }
    return best_area > 0;
}

/* The shadow of a window that is not a rectangle any more.
 *
 * A shadow is a blurred rectangle and cannot be bent by its own shader --
 * but it does not have to be. The blur profile and the hole are measured
 * in the shadow rectangle's own coordinates, which the vertex shader now
 * takes as a per-vertex `uv` (shadow_vertex_source), so the rectangle can
 * be *painted onto* whatever geometry it is given. Here that geometry is
 * the window's own mesh, sampled over the part of itself the shadow box
 * covers -- past its edges included (mesh_sample) -- so the shadow leans
 * and curves with the window instead of sitting under it as a rectangle
 * the bend has left behind. */
static void draw_shadow_mesh(const CompOutput *o, const CompSceneNode *n,
                             CompWindow *w, GlWindow *g,
                             const float projection[16])
{
    const CompSceneMesh *mesh = n->mesh;

    CompShadowStyle st;
    if (!shadow_program || !shadow_for_window(w, &st))
        return;
    if (st.opacity <= 0.0f || st.radius <= 0)
        return;

    int r = st.radius;
    if (!shadow_profile_texture(r))
        return;

    /* The window's rectangle as the mesh's 0..1 stands for, and the
     * shadow's box around it -- the same box the rectangular path builds,
     * so a window that stops bending keeps the shadow it had. */
    CompRect base = n->geometry;
    if (base.w <= 0 || base.h <= 0)
        return;
    CompRect box = { base.x + st.offset_x - r, base.y + st.offset_y - r,
                     base.w + r * 2, base.h + r * 2 };

    /* The same rounded-corner mask the window's own body wears
     * (shape_mask_texture, GL_TEXTURE1) -- built once per reshape and
     * cached there already, so reusing it here for the hole costs one
     * more sample per shadow pixel and nothing to build. Without it a
     * bent shadow can only punch a rectangular hole (below), which
     * leaves a notch of neither-window-nor-shadow at each rounded
     * corner once the window is bent instead of sitting still. */
    GLuint mask = w->shaped ? shape_mask_texture(w, g) : 0;

    int cols = mesh->cols, rows = mesh->rows;
    static float verts[(MESH_MAX_COLS + 3) * (MESH_MAX_ROWS + 3) * 6 * 6];
    int v;

    bool cached = shadow_cache_mesh == mesh &&
                  shadow_cache_generation == mesh->generation;

    if (cached) {
        v = shadow_cache_vcount;
    } else {
        v = 0;
        /* The shadow box in the window's own 0..1 -- outside it wherever
         * the box reaches past. Also exactly the mask's own texture
         * coordinate (shape_mask_texture is built over the same window
         * rectangle, y down the same way). */
        float bx0 = (float)(box.x - base.x) / (float)base.w;
        float bx1 = (float)(box.x + box.w - base.x) / (float)base.w;
        float by0 = (float)(box.y - base.y) / (float)base.h;
        float by1 = (float)(box.y + box.h - base.y) / (float)base.h;

        float us[MESH_MAX_COLS + 3], vs[MESH_MAX_ROWS + 3];
        int nu = 0, nv = 0;
        for (int i = 0; i <= cols; i++)
            us[nu++] = bx0 + (bx1 - bx0) * (float)i / (float)cols;
        for (int i = 0; i <= rows; i++)
            vs[nv++] = by0 + (by1 - by0) * (float)i / (float)rows;

        /* Where the shader's hole would leave nothing (cut = 1, a = 0):
         * the window's rectangle, or the part of it a mask reads as
         * whole. Cut along its edges and left out of the sheet, since a
         * blended zero is still a read and a write per pixel -- for most
         * of the box, the window's whole area. */
        CompRect wr = window_rect(w);
        CompRect all = { 0, 0, wr.w, wr.h }, whole;
        float hu0 = 0.0f, hv0 = 0.0f, hu1 = 0.0f, hv1 = 0.0f;
        /* A shaped window without its mask has the rectangular hole in
         * the shader, and nothing here is known to be whole: no g. */
        if (wr.w > 0 && wr.h > 0 &&
            shape_whole_rect(w, mask ? g : NULL, &all, &whole)) {
            /* Kept inside the box: an offset past the radius puts a
             * window edge outside it. */
            hu0 = fmaxf((float)whole.x / (float)wr.w, bx0);
            hv0 = fmaxf((float)whole.y / (float)wr.h, by0);
            hu1 = fminf((float)(whole.x + whole.w) / (float)wr.w, bx1);
            hv1 = fminf((float)(whole.y + whole.h) / (float)wr.h, by1);
        }
        if (hu1 > hu0 && hv1 > hv0) {
            add_break(us, &nu, hu0);
            add_break(us, &nu, hu1);
            add_break(vs, &nv, hv0);
            add_break(vs, &nv, hv1);
        }

        for (int j = 0; j + 1 < nv; j++) {
            for (int i = 0; i + 1 < nu; i++) {
                float cu = (us[i] + us[i + 1]) * 0.5f;
                float cv = (vs[j] + vs[j + 1]) * 0.5f;
                if (cu > hu0 && cu < hu1 && cv > hv0 && cv < hv1)
                    continue;

                /* Each corner twice over: where it is in the shadow's own
                 * rectangle (for the profile) and where the window's mesh
                 * puts that place (for the screen). */
                const int di[6] = { 0, 1, 0, 1, 1, 0 };
                const int dj[6] = { 0, 0, 1, 0, 1, 1 };
                for (int k = 0; k < 6; k++) {
                    float mu = us[i + di[k]], mv = vs[j + dj[k]];
                    float px, py;
                    mesh_sample(mesh, mu, mv, &px, &py);
                    verts[v++] = px;
                    verts[v++] = py;
                    verts[v++] = (mu - bx0) / (bx1 - bx0);
                    verts[v++] = (mv - by0) / (by1 - by0);
                    verts[v++] = mu;
                    verts[v++] = mv;
                }
            }
        }
        shadow_cache_mesh = mesh;
        shadow_cache_generation = mesh->generation;
        shadow_cache_vcount = v;
    }

    float identity[16] = { 1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1 };

    other_program_use(shadow_program);
    glUniformMatrix4fv(su_projection, 1, GL_FALSE, projection);
    glUniformMatrix4fv(su_transform, 1, GL_FALSE, identity);
    glUniform4f(su_color, st.r, st.g, st.b, st.opacity * n->opacity);
    glUniform2f(su_size, (float)box.w, (float)box.h);
    glUniform1f(su_span, (float)(r * 2));
    glUniform1i(su_profile, 0);
    glUniform1f(su_use_uv, 1.0f);
    glUniform1f(su_use_round, 0.0f);

    if (mask) {
        glUniform1i(su_mask, 1);
        glUniform1f(su_use_mask, 1.0f);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, mask);
        glActiveTexture(GL_TEXTURE0);
    } else {
        glUniform1f(su_use_mask, 0.0f);
        /* Unshaped: the same rectangular hole the plain path uses. */
        glUniform4f(su_hole, (float)(base.x - box.x), (float)(base.y - box.y),
                    (float)base.w, (float)base.h);
    }
    glBindTexture(GL_TEXTURE_2D, shadow_texture);

    glBindBuffer(GL_ARRAY_BUFFER, shadow_mesh_vbo);
    if (!cached)
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)v * (GLsizeiptr)sizeof(float),
                     verts, GL_STREAM_DRAW);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 6 * sizeof(float), NULL);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 6 * sizeof(float),
                          (const void *)(2 * sizeof(float)));
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, 6 * sizeof(float),
                          (const void *)(4 * sizeof(float)));

    scissor_for(o, repaint_rect.x, repaint_rect.y, repaint_rect.w, repaint_rect.h);
    glDrawArrays(GL_TRIANGLES, 0, v / 6);

    glUniform1f(su_use_uv, 0.0f);
    glDisableVertexAttribArray(2);
}

/* A point of the bent sheet by its place in the window (0..1 each way):
 * bilinear inside the grid cell it falls in, which is what the cell's two
 * triangles approximate. What lets a rectangle inside the window -- the
 * client's dense layer -- follow the same bend as the window around it. */
static void mesh_point(const CompSceneMesh *m, float u, float v,
                       float *px, float *py)
{
    float fu = u * (float)m->cols, fv = v * (float)m->rows;
    int ix = (int)fu, iy = (int)fv;
    if (ix < 0) ix = 0;
    if (iy < 0) iy = 0;
    if (ix > m->cols - 1) ix = m->cols - 1;
    if (iy > m->rows - 1) iy = m->rows - 1;
    float tx = fu - (float)ix, ty = fv - (float)iy;
    int i00 = iy * (m->cols + 1) + ix, i10 = i00 + 1;
    int i01 = i00 + (m->cols + 1), i11 = i01 + 1;
    float top_x = m->x[i00] + (m->x[i10] - m->x[i00]) * tx;
    float top_y = m->y[i00] + (m->y[i10] - m->y[i00]) * tx;
    float bot_x = m->x[i01] + (m->x[i11] - m->x[i01]) * tx;
    float bot_y = m->y[i01] + (m->y[i11] - m->y[i01]) * tx;
    *px = top_x + (bot_x - top_x) * ty;
    *py = top_y + (bot_y - top_y) * ty;
}

/* A window handed over as a deformed grid (scene.h): two triangles per
 * cell, the vertices already in root coordinates so the transform is the
 * identity and the projection alone puts them on screen, and a texture
 * coordinate per vertex so the window's pixmap follows the bend. This is
 * the shape a matrix cannot say -- the magic lamp's genie neck, a wobbling
 * window's sheet -- and the one thing the quad path below cannot draw.
 *
 * The silhouette comes along: kiwm rounds every frame it draws, and the
 * mask is sampled by the vertex's place in the grid, so the corners stay
 * round and round *with* the bend rather than being cut out of the screen
 * where the window used to be.
 *
 * The shadow comes along only when the mesh asks for it (scene.h), and it
 * bends with the window rather than staying the rectangle underneath --
 * see draw_shadow_mesh. */
/* ---- X-DENSITY holes (density.h): passthrough areas and sources ---- */

/* The client's dense video windows' pixmaps (density.c named them),
 * imported like a dense layer and bound again on every draw; NULL where
 * there is nothing to draw. */
static void source_layers(CompWindow *w, GlWindow *g, GlWindow *out[DENSITY_MAX_AREAS])
{
    if (!platform->pixmap_bind)
        return;
    for (int i = 0; i < w->density_source_count; i++) {
        const CompDensitySource *s = &w->density_sources[i];
        GlWindow **slot = &g->source[i];
        if (*slot && (*slot)->id != s->pixmap)
            gl_dense_free(slot);
        if (!s->pixmap)
            continue;
        GlWindow *d = *slot;
        if (!d) {
            d = calloc(1, sizeof(*d));
            if (!d)
                continue;
            d->id = s->pixmap;
            d->width = s->width;
            d->height = s->height;
            d->argb = (s->depth == 32);
            *slot = d;
        }
        if (d->refused)
            continue;
        if (!platform->pixmap_bind(s->pixmap, d->width, d->height,
                                   d->argb ? 32 : 24, d)) {
            /* Not asked again every frame: a rename is what retries. */
            d->refused = true;
            continue;
        }
        out[i] = d;
    }
}

static bool rect_contains(const CompRect *outer, const CompRect *r)
{
    return r->x >= outer->x && r->y >= outer->y &&
           r->x + r->w <= outer->x + outer->w && r->y + r->h <= outer->y + outer->h;
}

/* A passthrough area a drawn source already covers. */
static bool through_filled(const CompWindow *w, GlWindow *const sources[],
                           const CompRect *t)
{
    for (int i = 0; i < w->density_source_count; i++)
        if (sources[i] && rect_contains(&w->density_sources[i].rect, t))
            return true;
    return false;
}

/* How much of a source's texture its rectangle shows: the rectangle at
 * the density, out of the pixmap it has -- one texel per dense pixel, the
 * pixmap's rounding to whole pixels cut off rather than stretched in. */
static void source_extent(const CompRect *r, const GlWindow *d, float density,
                          float *tu, float *tv)
{
    *tu = d->width > 0 ? (float)r->w * density / (float)d->width : 1.0f;
    *tv = d->height > 0 ? (float)r->h * density / (float)d->height : 1.0f;
    if (*tu > 1.0f)
        *tu = 1.0f;
    if (*tv > 1.0f)
        *tv = 1.0f;
}

/* A client-relative rectangle placed in the client's area of this node
 * (`client`, which carries an effect's stretch). */
static CompRect in_client(const CompRect *client, const CompWindow *w, const CompRect *r)
{
    /* `client` was built from client_rect_now(), so the stretch is measured
     * against that and not against the stored client_rect: with the stored
     * one a stale rectangle (a framed 557x330 for a client now 720x450)
     * scaled every source by 720/557, which is the enlarged video this was
     * found through. Equal when nothing is stale or stretched. */
    const CompRect cn = client_rect_now(w);
    float fx = cn.w > 0 ? (float)client->w / (float)cn.w : 1.0f;
    float fy = cn.h > 0 ? (float)client->h / (float)cn.h : 1.0f;
    return (CompRect){ client->x + (int)lroundf((float)r->x * fx),
                       client->y + (int)lroundf((float)r->y * fy),
                       (int)lroundf((float)r->w * fx), (int)lroundf((float)r->h * fy) };
}

/* What the dense layer leaves out, in the node's coordinates. */
static int hole_rects(const CompRect *client, const CompWindow *w,
                      GlWindow *const sources[], CompRect *out)
{
    int k = 0;
    for (int i = 0; i < w->density_through_count; i++)
        if (!through_filled(w, sources, &w->density_through[i]))
            out[k++] = in_client(client, w, &w->density_through[i]);
    for (int i = 0; i < w->density_source_count; i++)
        if (sources[i])
            out[k++] = in_client(client, w, &w->density_sources[i].rect);
    return k;
}

/* The bound texture's (u0, v0)-(u1, v1) over `area`, through the node's
 * transform: the plain quad with texture coordinates of its own. Boxed in
 * by scissors while the node only moves, `opaque` drawn unblended. */
static void draw_sub_quad(const CompOutput *o, const CompSceneNode *n,
                          const CompRect *area, float u0, float v0,
                          float u1, float v1, const CompRect *opaque)
{
    const float verts[16] = {
        0, 0, u0, v0,   1, 0, u1, v0,   0, 1, u0, v1,   1, 1, u1, v1,
    };
    glBindBuffer(GL_ARRAY_BUFFER, mesh_vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STREAM_DRAW);
    mesh_cache_mesh = NULL;   /* the buffer no longer holds a mesh's sheet */
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), NULL);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float),
                          (const void *)(2 * sizeof(float)));
    wu1f(u_use_uv, 1.0f);

    float m[16];
    rect_matrix(area, &n->transform, m);
    wum4(u_transform, 1, GL_FALSE, m);

    float mdx, mdy;
    CompRect piece, none = { 0, 0, 0, 0 };
    if (comp_transform_is_identity(&n->transform) ||
        comp_transform_is_translation(&n->transform, &mdx, &mdy)) {
        if (rect_intersect(area, &n->visible_rect, &piece))
            draw_piece(o, &piece, opaque ? opaque : &none);
    } else {
        draw_piece(o, &repaint_rect, &none);
    }

    glDisableVertexAttribArray(1);
    wu1f(u_use_uv, 0.0f);
    glBindBuffer(GL_ARRAY_BUFFER, quad_vbo);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, NULL);
}

/* What goes in the holes draw_dense() left: the window's own pixels in a
 * passthrough area (magnified -- the native child drew them at 1x, and
 * the window's own draw left them out with the rest of the client), a
 * source's own pixels, one for one, in its. */
static void draw_holes(const CompOutput *o, const CompSceneNode *n, CompWindow *w,
                       GlWindow *g, GlWindow *const sources[], const CompRect *client,
                       float density, const CompRect *window_opaque)
{
    wu1f(u_use_mask, 0.0f);
    wu1f(u_use_hole, 0.0f);
    wu1f(u_use_corners, 0.0f);
    wu4f(u_mask_adjust, 0.0f, 0.0f, 0.0f, 0.0f);

    const CompRect *geo = &n->geometry;
    for (int i = 0; i < w->density_through_count; i++) {
        const CompRect *t = &w->density_through[i];
        if (through_filled(w, sources, t) || geo->w <= 0 || geo->h <= 0)
            continue;
        CompRect area = in_client(client, w, t);
        glBindTexture(GL_TEXTURE_2D, g->texture);
        wu1f(u_y_flip, g->y_inverted ? 0.0f : 1.0f);
        draw_sub_quad(o, n, &area,
                      (float)(area.x - geo->x) / (float)geo->w,
                      (float)(area.y - geo->y) / (float)geo->h,
                      (float)(area.x + area.w - geo->x) / (float)geo->w,
                      (float)(area.y + area.h - geo->y) / (float)geo->h,
                      window_opaque);
    }

    for (int i = 0; i < w->density_source_count; i++) {
        const GlWindow *d = sources[i];
        if (!d)
            continue;
        const CompRect *r = &w->density_sources[i].rect;
        CompRect area = in_client(client, w, r);
        float tu, tv;
        source_extent(r, d, density, &tu, &tv);
        glBindTexture(GL_TEXTURE_2D, d->texture);
        wu1f(u_y_flip, d->y_inverted ? 0.0f : 1.0f);
        bool opaque = !d->argb && n->opacity >= 1.0f &&
                      comp_transform_is_identity(&n->transform);
        draw_sub_quad(o, n, &area, 0.0f, 0.0f, tu, tv, opaque ? &area : NULL);
    }
}

/* The mesh's sheet over the window's (u0, v0)-(u1, v1), into mesh_vbo,
 * bound: every vertex taken off the window's bent one (mesh_point), so
 * it bends exactly as the window around it does, with texture
 * coordinates (tu0, tv0)-(tu1, tv1) across it. Returns the floats
 * written (4 per vertex). */
static int mesh_sub_sheet(const CompSceneMesh *mesh, float u0, float v0,
                          float u1, float v1, float tu0, float tv0,
                          float tu1, float tv1)
{
    static float cverts[MESH_MAX_COLS * MESH_MAX_ROWS * 6 * 4];
    int cols = mesh->cols, rows = mesh->rows, cv = 0;
    for (int gy = 0; gy < rows; gy++) {
        for (int gx = 0; gx < cols; gx++) {
            const float us[6] = { 0, 1, 0, 1, 1, 0 };
            const float ts[6] = { 0, 0, 1, 0, 1, 1 };
            for (int k = 0; k < 6; k++) {
                float lu = ((float)gx + us[k]) / (float)cols;
                float lv = ((float)gy + ts[k]) / (float)rows;
                float px, py;
                mesh_point(mesh, u0 + (u1 - u0) * lu, v0 + (v1 - v0) * lv, &px, &py);
                cverts[cv++] = px;
                cverts[cv++] = py;
                cverts[cv++] = tu0 + (tu1 - tu0) * lu;
                cverts[cv++] = tv0 + (tv1 - tv0) * lv;
            }
        }
    }
    glBindBuffer(GL_ARRAY_BUFFER, mesh_vbo);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)cv * (GLsizeiptr)sizeof(float),
                 cverts, GL_STREAM_DRAW);
    /* The buffer no longer holds the window's sheet. */
    mesh_cache_mesh = NULL;
    return cv;
}

/* The whole sheet but its (hu0, hv0)-(hu1, hv1), into mesh_vbo, bound:
 * the decoration's layer without the client's rectangle it leaves
 * transparent. Cut along the mesh's own lines plus the hole's edges, so
 * the cells around the hole share every vertex and no seam opens where
 * the sheet bends. Texture coordinates are the window's own 0..1.
 * Returns the floats written (4 per vertex). */
static int mesh_frame_sheet(const CompSceneMesh *mesh, float hu0, float hv0,
                            float hu1, float hv1)
{
    static float fverts[(MESH_MAX_COLS + 3) * (MESH_MAX_ROWS + 3) * 6 * 4];
    float us[MESH_MAX_COLS + 3], vs[MESH_MAX_ROWS + 3];
    int nu = 0, nv = 0, fv = 0;
    for (int i = 0; i <= mesh->cols; i++)
        us[nu++] = (float)i / (float)mesh->cols;
    for (int i = 0; i <= mesh->rows; i++)
        vs[nv++] = (float)i / (float)mesh->rows;
    add_break(us, &nu, hu0);
    add_break(us, &nu, hu1);
    add_break(vs, &nv, hv0);
    add_break(vs, &nv, hv1);

    for (int j = 0; j + 1 < nv; j++) {
        for (int i = 0; i + 1 < nu; i++) {
            float cu = (us[i] + us[i + 1]) * 0.5f;
            float cv = (vs[j] + vs[j + 1]) * 0.5f;
            if (cu > hu0 && cu < hu1 && cv > hv0 && cv < hv1)
                continue;
            const int di[6] = { 0, 1, 0, 1, 1, 0 };
            const int dj[6] = { 0, 0, 1, 0, 1, 1 };
            for (int k = 0; k < 6; k++) {
                float u = us[i + di[k]], v = vs[j + dj[k]];
                float px, py;
                mesh_point(mesh, u, v, &px, &py);
                fverts[fv++] = px;
                fverts[fv++] = py;
                fverts[fv++] = u;
                fverts[fv++] = v;
            }
        }
    }
    glBindBuffer(GL_ARRAY_BUFFER, mesh_vbo);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)fv * (GLsizeiptr)sizeof(float),
                 fverts, GL_STREAM_DRAW);
    mesh_cache_mesh = NULL;
    return fv;
}

static void draw_mesh_node(CompOutput *o, CompSceneNode *n, CompWindow *w,
                           GlWindow *g, const float projection[16])
{
    const CompSceneMesh *mesh = n->mesh;
    int cols = mesh->cols, rows = mesh->rows;
    if (cols < 1 || rows < 1 || cols > MESH_MAX_COLS || rows > MESH_MAX_ROWS)
        return;

    /* Under the window, and before its texture is bound: the shadow
     * program has its own idea of what is in texture unit 0. */
    if (mesh->shadow)
        draw_shadow_mesh(o, n, w, g, projection);

    window_program_use();
    wum4(u_projection, 1, GL_FALSE, projection);
    wu1i(u_texture, 0);

    /* Same fallback as the plain quad path (draw_node): while a resize's
     * new pixmap sits unpainted (!w->content_ready, comp.h), draw the
     * last picture that was actually painted instead of binding and
     * reading back black -- which matters more here than anywhere else,
     * since a wobbling window keeps repainting every frame while the net
     * settles, long past the single repaint a plain resize step gets. */
    bool flat = cap_flat;
    bool from_stash = !flat && !w->content_ready && g->stash_platform && g->stash_texture;

    /* The X-DENSITY layers, as draw_node() has them -- looked up before
     * the window's texture is bound, for the same reason. Without them a
     * wobbling window shows its own pixmap, which stays frozen while the
     * client draws into its dense one. */
    GlWindow *dense_deco = NULL, *dense_client = NULL;
    GlWindow *sources[DENSITY_MAX_AREAS] = { 0 };
    float client_density = 1.0f;
    if (!flat) {
        float density;
        if (deco_density_active(w, &density))
            dense_deco = dense_layer(w, g, true);
        /* Before the layer and the sources read client_rect: it may be
         * the framed window's still (comp.h's client_rect_dirty). The
         * rectangle is then right for the window as it is now, which is
         * what client_rect_of says. */
        if (density_refresh_client_rect(w)) {
            GlWindow *gc = gl_window_find(w->id);
            if (gc)
                gc->client_rect_of = window_rect(w);
        }
        if (density_active(w, &client_density))
            dense_client = dense_layer(w, g, false);
        if (dense_client)
            source_layers(w, g, sources);
    }

    if (flat) {
        bind_flat();
    } else if (from_stash) {
        glBindTexture(GL_TEXTURE_2D, g->stash_texture);
    } else if (!platform->window_bind(w, g)) {
        return;
    }

    /* The part of the sheet known to be opaque and whole -- the client
     * inside the frame, between kiwm's rounded corners -- drawn with
     * blending and the mask off, as draw_node() draws a window's opaque
     * rectangle; only the rest is blended through the mask. In the
     * window's 0..1, one pixel in, since the bent sheet is filtered and
     * an edge texel would mix in the frame's alpha. Not under a dense
     * layer, whose own passes decide what this one draws. */
    float ou0 = 0.0f, ov0 = 0.0f, ou1 = 0.0f, ov1 = 0.0f;
    bool split = false;
    CompRect wr = window_rect(w);
    if (!flat && !from_stash && !dense_deco && !dense_client &&
        n->opacity >= 1.0f && wr.w > 0 && wr.h > 0) {
        CompRect op = window_opaque_rect(w), whole;
        CompRect local = { op.x - wr.x + 1, op.y - wr.y + 1, op.w - 2, op.h - 2 };
        if (op.w > 2 && op.h > 2 && shape_whole_rect(w, g, &local, &whole)) {
            ou0 = (float)whole.x / (float)wr.w;
            ov0 = (float)whole.y / (float)wr.h;
            ou1 = (float)(whole.x + whole.w) / (float)wr.w;
            ov1 = (float)(whole.y + whole.h) / (float)wr.h;
            split = true;
        }
    }

    static float verts[(MESH_MAX_COLS + 3) * (MESH_MAX_ROWS + 3) * 6 * 4];
    int v, v_opaque;

    bool cached = mesh_cache_mesh == mesh &&
                  mesh_cache_generation == mesh->generation;

    if (cached) {
        v = mesh_cache_vcount;
        v_opaque = mesh_cache_opaque;
    } else if (!split) {
        v = 0;
        for (int gy = 0; gy < rows; gy++) {
            for (int gx = 0; gx < cols; gx++) {
                int i00 = gy * (cols + 1) + gx;
                int i10 = i00 + 1;
                int i01 = i00 + (cols + 1);
                int i11 = i01 + 1;

                float u0 = (float)gx / (float)cols;
                float u1 = (float)(gx + 1) / (float)cols;
                float t0 = (float)gy / (float)rows;
                float t1 = (float)(gy + 1) / (float)rows;

                const int idx[6] = { i00, i10, i01, i10, i11, i01 };
                const float us[6]  = { u0, u1, u0, u1, u1, u0 };
                const float ts[6]  = { t0, t0, t1, t0, t1, t1 };
                for (int k = 0; k < 6; k++) {
                    verts[v++] = mesh->x[idx[k]];
                    verts[v++] = mesh->y[idx[k]];
                    verts[v++] = us[k];
                    verts[v++] = ts[k];
                }
            }
        }
        v_opaque = 0;
    } else {
        /* Cut along the mesh's own lines plus the opaque part's edges,
         * as mesh_frame_sheet() cuts around a hole, so both halves share
         * every vertex and no seam opens between them. The opaque cells
         * first, then the rest: two ranges of one buffer. */
        float us[MESH_MAX_COLS + 3], vs[MESH_MAX_ROWS + 3];
        int nu = 0, nv = 0;
        for (int i = 0; i <= cols; i++)
            us[nu++] = (float)i / (float)cols;
        for (int i = 0; i <= rows; i++)
            vs[nv++] = (float)i / (float)rows;
        add_break(us, &nu, ou0);
        add_break(us, &nu, ou1);
        add_break(vs, &nv, ov0);
        add_break(vs, &nv, ov1);

        v = 0;
        v_opaque = 0;
        for (int pass = 0; pass < 2; pass++) {
            for (int j = 0; j + 1 < nv; j++) {
                for (int i = 0; i + 1 < nu; i++) {
                    float cu = (us[i] + us[i + 1]) * 0.5f;
                    float cv = (vs[j] + vs[j + 1]) * 0.5f;
                    bool inside = cu > ou0 && cu < ou1 && cv > ov0 && cv < ov1;
                    if (inside != (pass == 0))
                        continue;
                    const int di[6] = { 0, 1, 0, 1, 1, 0 };
                    const int dj[6] = { 0, 0, 1, 0, 1, 1 };
                    for (int k = 0; k < 6; k++) {
                        float u = us[i + di[k]], t = vs[j + dj[k]];
                        float px, py;
                        mesh_point(mesh, u, t, &px, &py);
                        verts[v++] = px;
                        verts[v++] = py;
                        verts[v++] = u;
                        verts[v++] = t;
                    }
                }
            }
            if (pass == 0)
                v_opaque = v;
        }
    }
    if (!cached) {
        mesh_cache_mesh = mesh;
        mesh_cache_generation = mesh->generation;
        mesh_cache_vcount = v;
        mesh_cache_opaque = v_opaque;
    }

    float identity[16] = { 1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1 };
    wum4(u_transform, 1, GL_FALSE, identity);
    wu1f(u_opacity, n->opacity);
    wu1f(u_y_flip, (from_stash ? g->stash_y_inverted : g->y_inverted)
                              ? 0.0f : 1.0f);
    wu1f(u_use_uv, 1.0f);

    /* The silhouette, worn as a mask: a scissor box cannot follow a bend,
     * and every frame kiwm draws has rounded corners to keep. */
    GLuint shape = w->shaped ? shape_mask_texture(w, g) : 0;
    if (shape) {
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, shape);
        glActiveTexture(GL_TEXTURE0);
        wu1i(u_mask, 1);
        wu1f(u_use_mask, 1.0f);
    } else {
        wu1f(u_use_mask, 0.0f);
    }

    glBindBuffer(GL_ARRAY_BUFFER, mesh_vbo);
    if (!cached)
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)v * (GLsizeiptr)sizeof(float),
                     verts, GL_STREAM_DRAW);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), NULL);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float),
                          (const void *)(2 * sizeof(float)));

    /* Where the client's layer goes, in the window's 0..1 -- the mesh's
     * own texture coordinate, and so what maskcoord (and the hole) is
     * measured in on this path. The window's own pixels there are left
     * out, as draw_node() leaves them out (see client_covers there). */
    const CompRect cr = client_rect_now(w);
    bool client_layer = dense_client && wr.w > 0 && wr.h > 0 &&
                        cr.w > 2 && cr.h > 2;
    float cu0 = 0.0f, cv0 = 0.0f, cu1 = 0.0f, cv1 = 0.0f;
    float inset_u = 0.0f, inset_v = 0.0f;
    if (client_layer) {
        cu0 = (float)cr.x / (float)wr.w;
        cv0 = (float)cr.y / (float)wr.h;
        cu1 = (float)(cr.x + cr.w) / (float)wr.w;
        cv1 = (float)(cr.y + cr.h) / (float)wr.h;
        if (!dense_client->argb) {
            inset_u = 1.0f / (float)wr.w;
            inset_v = 1.0f / (float)wr.h;
        }
        wu4f(u_hole, cu0 + inset_u, cv0 + inset_v,
                    cu1 - inset_u, cv1 - inset_v);
        wu1f(u_use_hole, 1.0f);
    }

    /* The decoration's layer covers the whole frame but the client's
     * rectangle (or an opaque client's), which it leaves transparent. */
    float h0u = 0.0f, h0v = 0.0f, h1u = 0.0f, h1v = 0.0f;
    bool deco_hole = false;
    if (dense_deco && wr.w > 0 && wr.h > 0) {
        if (client_layer) {
            h0u = cu0; h0v = cv0; h1u = cu1; h1v = cv1;
            deco_hole = true;
        } else {
            CompRect op = window_opaque_rect(w);
            if (op.w > 2 && op.h > 2) {
                h0u = (float)(op.x - wr.x) / (float)wr.w;
                h0v = (float)(op.y - wr.y) / (float)wr.h;
                h1u = (float)(op.x - wr.x + op.w) / (float)wr.w;
                h1v = (float)(op.y - wr.y + op.h) / (float)wr.h;
                deco_hole = true;
            }
        }
    }

    /* Every cell is inside the mesh's bounding box, so one scissor to
     * what this pass repaints is all the clipping there is. Under the
     * decoration's layer the window's own sheet only shows inside its
     * hole, so it is drawn there alone -- or not at all, under a client
     * layer -- rather than as a second pass over the whole window. */
    scissor_for(o, repaint_rect.x, repaint_rect.y, repaint_rect.w, repaint_rect.h);
    if (!deco_hole || from_stash) {
        if (v_opaque > 0) {
            wu1f(u_use_mask, 0.0f);
            glDisable(GL_BLEND);
            glDrawArrays(GL_TRIANGLES, 0, v_opaque / 4);
            blend_on();
            wu1f(u_use_mask, shape ? 1.0f : 0.0f);
        }
        glDrawArrays(GL_TRIANGLES, v_opaque / 4, (v - v_opaque) / 4);
    } else if (!client_layer) {
        int bv = mesh_sub_sheet(mesh, h0u, h0v, h1u, h1v, h0u, h0v, h1u, h1v);
        glDrawArrays(GL_TRIANGLES, 0, bv / 4);
    }
    wu1f(u_use_hole, 0.0f);

    if (dense_deco && wr.w > 0 && wr.h > 0) {
        glBindTexture(GL_TEXTURE_2D, dense_deco->texture);
        wu1f(u_y_flip, dense_deco->y_inverted ? 0.0f : 1.0f);
        /* kiwm's radii when known, exact at any density (draw_dense);
         * otherwise the shape mask already bound above. */
        if (w->corner_radii_known) {
            wu1f(u_use_mask, 0.0f);
            wu1f(u_use_corners, 1.0f);
            wu4f(u_corner_radii, (float)w->corner_tl, (float)w->corner_tr,
                        (float)w->corner_br, (float)w->corner_bl);
            wu2f(u_corner_size, (float)wr.w, (float)wr.h);
        }
        /* The hole one pixel in, so the layers meet without a seam; left
         * out of the sheet rather than discarded pixel by pixel. */
        if (deco_hole) {
            float iu = 1.0f / (float)wr.w, iv = 1.0f / (float)wr.h;
            int dv = mesh_frame_sheet(mesh, h0u + iu, h0v + iv,
                                      h1u - iu, h1v - iv);
            glDrawArrays(GL_TRIANGLES, 0, dv / 4);
        } else {
            glDrawArrays(GL_TRIANGLES, 0, v / 4);
        }
        wu1f(u_use_corners, 0.0f);
        wu1f(u_use_mask, shape ? 1.0f : 0.0f);
    }

    /* The client's layer: a sheet of its own over just its rectangle,
     * every vertex taken off the window's bent one (mesh_point), so it
     * bends exactly as the window around it does. Its texture coordinate
     * is the layer's own 0..1; mask_adjust turns that back into the
     * window's, which is what the corners and the shape are measured
     * in. */
    if (client_layer) {
        int cv = mesh_sub_sheet(mesh, cu0, cv0, cu1, cv1, 0.0f, 0.0f, 1.0f, 1.0f);

        glBindTexture(GL_TEXTURE_2D, dense_client->texture);
        wu1f(u_y_flip, dense_client->y_inverted ? 0.0f : 1.0f);
        wu4f(u_mask_adjust, cu0, cv0, (cu1 - cu0) - 1.0f,
                    (cv1 - cv0) - 1.0f);

        CompRect in_frame = cr;
        bool round = client_reaches_corners(w, &in_frame, wr.w, wr.h);
        if (round && w->corner_radii_known) {
            wu1f(u_use_mask, 0.0f);
            wu1f(u_use_corners, 1.0f);
            wu4f(u_corner_radii, (float)w->corner_tl, (float)w->corner_tr,
                        (float)w->corner_br, (float)w->corner_bl);
            wu2f(u_corner_size, (float)wr.w, (float)wr.h);
        } else {
            wu1f(u_use_mask, (round && shape) ? 1.0f : 0.0f);
        }
        glDrawArrays(GL_TRIANGLES, 0, cv / 4);
        wu1f(u_use_corners, 0.0f);
        wu4f(u_mask_adjust, 0.0f, 0.0f, 0.0f, 0.0f);

        /* Its holes (density.h), as sheets of their own over it: the
         * layer has nothing there, so they are simply drawn on top. */
        wu1f(u_use_mask, 0.0f);
        float fu = (cu1 - cu0) / (float)cr.w;
        float fv = (cv1 - cv0) / (float)cr.h;
        for (int i = 0; i < w->density_through_count; i++) {
            const CompRect *t = &w->density_through[i];
            if (through_filled(w, sources, t))
                continue;
            float u0 = cu0 + (float)t->x * fu, v0 = cv0 + (float)t->y * fv;
            float u1 = u0 + (float)t->w * fu, v1 = v0 + (float)t->h * fv;
            int hv = mesh_sub_sheet(mesh, u0, v0, u1, v1, u0, v0, u1, v1);
            glBindTexture(GL_TEXTURE_2D, g->texture);
            wu1f(u_y_flip, g->y_inverted ? 0.0f : 1.0f);
            glDrawArrays(GL_TRIANGLES, 0, hv / 4);
        }
        for (int i = 0; i < w->density_source_count; i++) {
            const GlWindow *d = sources[i];
            if (!d)
                continue;
            const CompRect *r = &w->density_sources[i].rect;
            float tu, tv;
            source_extent(r, d, client_density, &tu, &tv);
            float u0 = cu0 + (float)r->x * fu, v0 = cv0 + (float)r->y * fv;
            int hv = mesh_sub_sheet(mesh, u0, v0, u0 + (float)r->w * fu,
                                    v0 + (float)r->h * fv, 0.0f, 0.0f, tu, tv);
            glBindTexture(GL_TEXTURE_2D, d->texture);
            wu1f(u_y_flip, d->y_inverted ? 0.0f : 1.0f);
            glDrawArrays(GL_TRIANGLES, 0, hv / 4);
        }
    }

    /* Back to the plain quad for whatever node is drawn next. */
    glDisableVertexAttribArray(1);
    wu1f(u_use_uv, 0.0f);
    glBindBuffer(GL_ARRAY_BUFFER, quad_vbo);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, NULL);
}

/* A transformed node's quad in parts, through the node's own matrix
 * (already in u_transform): the rectangle (u0, v0)-(u1, v1) of it, in
 * its 0..1, with blending and the mask off, then the ring around it
 * blended through whatever mask is set. What draw_piece() does with
 * scissor boxes for a window sitting still, cut in the quad's own space
 * instead so it follows any matrix. */
static void draw_quad_split(const CompOutput *o, float u0, float v0,
                            float u1, float v1, bool masked)
{
    const float r[5][4] = {
        { u0, v0, u1, v1 },                 /* the opaque middle */
        { 0.0f, 0.0f, 1.0f, v0 },           /* and the ring: top */
        { 0.0f, v1, 1.0f, 1.0f },           /* bottom */
        { 0.0f, v0, u0, v1 },               /* left */
        { u1, v0, 1.0f, v1 },               /* right */
    };
    float verts[5 * 6 * 4];
    int v = 0;
    for (int i = 0; i < 5; i++) {
        const float xs[6] = { r[i][0], r[i][2], r[i][0], r[i][2], r[i][2], r[i][0] };
        const float ys[6] = { r[i][1], r[i][1], r[i][3], r[i][1], r[i][3], r[i][3] };
        for (int k = 0; k < 6; k++) {
            verts[v++] = xs[k];
            verts[v++] = ys[k];
            verts[v++] = xs[k];
            verts[v++] = ys[k];
        }
    }

    glBindBuffer(GL_ARRAY_BUFFER, mesh_vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STREAM_DRAW);
    mesh_cache_mesh = NULL;   /* the buffer no longer holds a mesh's sheet */
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), NULL);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float),
                          (const void *)(2 * sizeof(float)));
    wu1f(u_use_uv, 1.0f);

    if (scissor_to(o, &repaint_rect)) {
        wu1f(u_use_mask, 0.0f);
        glDisable(GL_BLEND);
        glDrawArrays(GL_TRIANGLES, 0, 6);
        blend_on();
        wu1f(u_use_mask, masked ? 1.0f : 0.0f);
        glDrawArrays(GL_TRIANGLES, 6, 4 * 6);
    }

    glDisableVertexAttribArray(1);
    wu1f(u_use_uv, 0.0f);
    glBindBuffer(GL_ARRAY_BUFFER, quad_vbo);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, NULL);
}

/* Where the client's own pixels sit in this node, in root coordinates.
 * client_rect is in the window's own pixels; an effect may hand the node
 * a geometry that is not that size (cover switch gives it the cover's
 * rectangle, and the contents are stretched over it), so it goes through
 * the same stretch. For a node that is the window's own size this is
 * geometry + client_rect, as before. */
static CompRect dense_client_area(const CompSceneNode *n, const CompWindow *w)
{
    const CompRect cr = client_rect_now(w);
    CompRect c = { n->geometry.x + cr.x, n->geometry.y + cr.y, cr.w, cr.h };
    CompRect wr = window_rect(w);
    if (wr.w > 0 && wr.h > 0 && (n->geometry.w != wr.w || n->geometry.h != wr.h)) {
        float fx = (float)n->geometry.w / (float)wr.w;
        float fy = (float)n->geometry.h / (float)wr.h;
        c.x = n->geometry.x + (int)lroundf((float)cr.x * fx);
        c.y = n->geometry.y + (int)lroundf((float)cr.y * fy);
        c.w = (int)lroundf((float)cr.w * fx);
        c.h = (int)lroundf((float)cr.h * fy);
    }
    return c;
}

/* One node, inside repaint_rect -- which by the time this runs is one
 * piece of the node's own clip (scene.h) ∩ one damaged rectangle, so
 * every scissor box below is already inside both. */
static void draw_node(CompOutput *o, CompSceneNode *n, CompWindow *w,
                      GlWindow *g, const float projection[16])
{
    /* The shape first: the shadow is cast around the window's
     * silhouette, and both of them are about to want it. */
    shape_fetch(w, g);

    /* A deformed grid is its own path: no shadow, no shape mask, every
     * vertex already placed (scene.h). */
    if (n->mesh) {
        draw_mesh_node(o, n, w, g, projection);
        return;
    }

    /* Under the window, and before its texture is bound: the shadow
     * program has its own idea of what is in texture unit 0. */
    draw_shadow(o, n, w, g, projection);
    window_program_use();
    wum4(u_projection, 1, GL_FALSE, projection);
    wu1i(u_texture, 0);

    /* Two reasons to draw the stashed picture instead of the live one.
     * `use_stash` is an effect's own choice: the node's geometry describes
     * what the window looked like before its last resize (shade, rolling a
     * window up behind its own titlebar), not what it looks like now, so
     * the contents have to match. The other is nobody's choice: the live
     * pixmap exists but the client hasn't painted it yet
     * (!w->content_ready, comp.h) -- rather than bind that and read back
     * black, keep showing the last picture that was actually painted,
     * stretched to the node's current geometry same as any other texture
     * whose pixel size doesn't match it. Either way there is nothing to
     * bind and nothing to read back: the texture is already bound to the
     * pixmap that was named then. */
    bool flat = cap_flat;
    bool from_stash = !flat && (n->use_stash || !w->content_ready) &&
                       g->stash_platform && g->stash_texture;

    float tdx = 0.0f, tdy = 0.0f;
    bool move_only = comp_transform_is_identity(&n->transform) ||
                     comp_transform_is_translation(&n->transform, &tdx, &tdy);

    /* The client's own denser pixels, if it published any (density.h),
     * looked up before the window's texture is bound: binding one binds
     * texture unit 0, and knowing now which layers will be drawn is what
     * lets the window's own draw below leave out what they cover.
     *
     * Also while an effect scales or turns the node (expo, the cube,
     * cover switch...): sharpness aside, the window's own pixmap is
     * frozen for as long as the client draws into its dense one, so a
     * transformed window drawn from the pixmap alone shows an old frame.
     * Not for a stash an effect asked for (shade rolls up the picture from
     * before it), but yes while a resize's new pixmap is unpainted: the
     * dense pixmap is the client's, drawn before it publishes it, so it is
     * never the unpainted one -- and it is what the window looked like a
     * moment ago, where the stash is the frozen, blurry original. */
    GlWindow *dense_deco = NULL, *dense_client = NULL;
    GlWindow *sources[DENSITY_MAX_AREAS] = { 0 };
    float client_density = 1.0f;
    if (!n->use_stash && !flat) {
        float density;
        if (deco_density_active(w, &density))
            dense_deco = dense_layer(w, g, true);
        /* Before the layer and the sources read client_rect: it may be
         * the framed window's still (comp.h's client_rect_dirty). The
         * rectangle is then right for the window as it is now, which is
         * what client_rect_of says. */
        if (density_refresh_client_rect(w)) {
            GlWindow *gc = gl_window_find(w->id);
            if (gc)
                gc->client_rect_of = window_rect(w);
        }
        if (density_active(w, &client_density))
            dense_client = dense_layer(w, g, false);
        if (dense_client)
            source_layers(w, g, sources);
    }

    /* Where the client's dense layer goes (also what fills in
     * client_rect): the decoration's dense pixmap is a transparent hole
     * there, and an opaque client layer hides whatever the window's own
     * pixmap holds there. So both of those draws skip it -- a full pass
     * of blending each, over the largest part of the window. One pixel in
     * from every edge, so neither rounding nor filtering can open a seam
     * between the layer and what is drawn around it: the decoration
     * paints nothing in that ring, and the client layer covers it. Only
     * while the window sits still: the hole is cut in the quad's own
     * coordinates, but drawn through pieces of the screen. */
    CompRect client_hole = { 0, 0, 0, 0 };
    if (dense_client && client_rect_now(w).w > 2 && client_rect_now(w).h > 2 &&
        n->geometry.w > 0 && n->geometry.h > 0) {
        CompRect ca = dense_client_area(n, w);
        /* A translucent layer gets the exact rectangle instead: the ring
         * would show both copies stacked, a darker outline. The hole is a
         * per-pixel test against the same edges the layer's own quad is
         * rasterized to, so the two meet without a seam. */
        client_hole = dense_client->argb
                          ? ca
                          : (CompRect){ ca.x + 1, ca.y + 1, ca.w - 2, ca.h - 2 };
    }

    /* The decoration's dense pixmap is just as much a hole over a client
     * that publishes nothing dense, so its draw skips the client's
     * rectangle either way: an opaque client's (window.h's opaque, kept
     * up to date by the client's own ConfigureNotify) when there is no
     * client layer to say where it is. */
    CompRect deco_hole = client_hole;
    if (dense_deco && deco_hole.w <= 0) {
        CompRect op = window_opaque_rect(w);
        CompRect wr = window_rect(w);
        if (op.w > 2 && op.h > 2 && wr.w > 0 && wr.h > 0) {
            float fx = (float)n->geometry.w / (float)wr.w;
            float fy = (float)n->geometry.h / (float)wr.h;
            deco_hole = (CompRect){
                n->geometry.x + (int)lroundf((float)(op.x - wr.x) * fx) + 1,
                n->geometry.y + (int)lroundf((float)(op.y - wr.y) * fy) + 1,
                (int)lroundf((float)op.w * fx) - 2,
                (int)lroundf((float)op.h * fy) - 2 };
        }
    }

    if (flat) {
        bind_flat();
    } else if (from_stash) {
        glBindTexture(GL_TEXTURE_2D, g->stash_texture);
    } else if (!platform->window_bind(w, g)) {
        return;
    }

    /* The window itself reaches no further than the area the scene says
     * it covers. For an ordinary window that changes nothing -- the quad
     * is its rectangle and `clip` is that rectangle grown by the reach of
     * a shadow that has already been drawn. It is what makes a *crop*
     * work: shade shortens visible_rect and nothing else, and the picture
     * has to stop where it stops rather than spilling into the shadow's
     * margin. (XRender composites exactly this rectangle, which is why
     * the same effect has always cropped cleanly there.) */
    CompRect full_repaint = repaint_rect;
    CompRect body;
    if (!rect_intersect(&full_repaint, &n->visible_rect, &body))
        return;
    repaint_rect = body;

    float m[16];
    node_matrix(n, m);
    wum4(u_transform, 1, GL_FALSE, m);
    wu1f(u_opacity, n->opacity);
    /* GLX_Y_INVERTED_EXT *true* means the pixmap's first texture row
     * is its top one, which is already what the texture coordinates
     * here assume (they run downwards, like X's own y). It is the
     * *false* case -- GL's usual bottom-first convention -- that has
     * to be mirrored. Getting this backwards draws every window
     * upside down, which is worth stating plainly because the two
     * mistakes look identical until you try the other driver. */
    wu1f(u_y_flip, (from_stash ? g->stash_y_inverted : g->y_inverted)
                              ? 0.0f : 1.0f);

    /* The part of the window known to be opaque (window.h's opaque: the
     * client inside the frame, when it has no alpha and no shape) is
     * drawn with blending off, and only the rest -- the frame around it,
     * translucent under kiwm -- is blended. Blending reads the pixels it
     * is about to replace; on a video that is a full pass over the
     * client's area a frame, read for nothing. Only while the window is
     * where it says it is: the rectangle is in screen pixels. */
    CompRect opaque = { 0, 0, 0, 0 };
    if (!from_stash && comp_transform_is_identity(&n->transform) &&
        n->opacity >= 1.0f)
        opaque = window_opaque_rect(w);

    /* A node being turned or scaled cannot keep its silhouette as
     * scissor boxes, so it wears it as a mask instead -- which is what
     * makes an expo cell or a cover in a row keep the rounded corners
     * kiwm gave it. Built on the first frame that needs it, and only
     * ever for such a node: the ordinary case below stays exactly as
     * cheap as it was. */
    /* Not the *live* silhouette for the stash: shape_rects and the mask
     * alike describe the size the window is now, and these contents are
     * the size they were -- cutting the old picture with the new shape
     * is how a rolled-up window ends up with a bite taken out of it.
     * GlWindow::stash_shape_rects is the one captured for these pixels
     * (gl_window_stash), used below instead when there is one; a scaled
     * or rotated stash (nothing draws one that way today) still falls
     * through to the plain rectangle, same as an unshaped window. */
    GLuint mask = (!from_stash && !move_only && w->shaped)
                      ? shape_mask_texture(w, g) : 0;
    if (mask) {
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, mask);
        glActiveTexture(GL_TEXTURE0);
        wu1i(u_mask, 1);
        wu1f(u_use_mask, 1.0f);
    } else {
        wu1f(u_use_mask, 0.0f);
    }

    /* Under a client layer the window's own pixels are never wanted:
     * an opaque layer hides them, and a translucent one (an ARGB client,
     * kiterm) blended over them would stack its alpha on a second copy
     * of the same contents -- the window comes out nearly opaque, and
     * the copy underneath is the frozen 1x one besides. What should show
     * through is whatever is behind the window. */
    bool client_covers = client_hole.w > 0;
    set_hole(&n->geometry, client_covers ? &client_hole : NULL);

    /* Nor is the frame's own pixmap ever seen under the decoration's
     * dense layer, which covers all of it but the client's rectangle
     * (deco_hole, one pixel in): there the window's draw is cut to that
     * rectangle -- or to nothing, when a client layer covers it too --
     * instead of a second pass over the whole window. */
    bool draw_base = true;
    bool deco_cut = dense_deco && !from_stash && deco_hole.w > 0 &&
                    comp_transform_is_identity(&n->transform);
    if (deco_cut) {
        CompRect open = { deco_hole.x - 1, deco_hole.y - 1,
                          deco_hole.w + 2, deco_hole.h + 2 };
        CompRect cut;
        if (!client_covers && rect_intersect(&repaint_rect, &open, &cut))
            repaint_rect = cut;
        else
            draw_base = false;
    }

    /* Turned or scaled, the opaque rectangle cannot be a scissor box --
     * but it can be a part of the quad: the client between the rounded
     * corners, one pixel in so filtering never reaches the frame's alpha,
     * drawn unblended and unmasked (draw_quad_split). Not under a dense
     * layer, nor while the window fades. */
    float su0 = 0.0f, sv0 = 0.0f, su1 = 0.0f, sv1 = 0.0f;
    bool split = false;
    if (!move_only && !flat && !from_stash && !dense_deco && !dense_client &&
        n->opacity >= 1.0f && (mask || !w->shaped)) {
        CompRect wr = window_rect(w), op = window_opaque_rect(w), whole;
        CompRect local = { op.x - wr.x + 1, op.y - wr.y + 1, op.w - 2, op.h - 2 };
        if (wr.w > 0 && wr.h > 0 && op.w > 2 && op.h > 2 &&
            shape_whole_rect(w, g, &local, &whole)) {
            su0 = (float)whole.x / (float)wr.w;
            sv0 = (float)whole.y / (float)wr.h;
            su1 = (float)(whole.x + whole.w) / (float)wr.w;
            sv1 = (float)(whole.y + whole.h) / (float)wr.h;
            split = true;
        }
    }

    if (!draw_base) {
        /* all of it under the dense layers */
    } else if (split) {
        draw_quad_split(o, su0, sv0, su1, sv1, mask != 0);
    } else if (mask) {
        /* The mask cuts the silhouette, so the only clip left is the
         * part of the screen this pass is repainting. */
        draw_piece(o, &repaint_rect, &opaque);
    } else if (!from_stash && g->shape_count > 0 && move_only) {
        for (int k = 0; k < g->shape_count; k++) {
            const xcb_rectangle_t *sr = &g->shape_rects[k];
            CompRect piece = in_node_space(n, w, sr->x, sr->y,
                                           sr->width, sr->height);
            piece.x += (int)tdx;
            piece.y += (int)tdy;
            draw_piece(o, &piece, &opaque);
        }
    } else if (from_stash && g->stash_shaped && move_only) {
        for (int k = 0; k < g->stash_shape_count; k++) {
            const xcb_rectangle_t *sr = &g->stash_shape_rects[k];
            CompRect piece = in_stash_space(n, &g->stash_rect, sr->x, sr->y,
                                            sr->width, sr->height);
            piece.x += (int)tdx;
            piece.y += (int)tdy;
            draw_piece(o, &piece, &opaque);
        }
    } else if (!from_stash && !move_only && w->shaped &&
               w->shape_extents.w > 0 && w->shape_extents.h > 0) {
        /* Being scaled, so the silhouette cannot come along -- a
         * scissor box lives in screen pixels. Its *extents* can,
         * carried through the same transform, and for the window this
         * matters to they are nothing like its rectangle:
         * VirtualBox's mini-toolbar is a screen-sized window with a
         * small bar shaped out of it, and drawing the rectangle while
         * an effect shrinks it puts a screen-sized ghost of stale
         * contents in the middle of the grid. */
        CompRect ext = in_node_space(n, w, w->shape_extents.x,
                                     w->shape_extents.y,
                                     w->shape_extents.w, w->shape_extents.h);
        CompRect moved = comp_transform_rect(&n->transform, &ext);
        if (scissor_to(o, &moved))
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    } else {
        /* Unshaped, transformed past what a scissor box can follow, or a
         * stash with no silhouette of its own to draw through (an
         * unshaped window's, or one from before this existed): the
         * damage rectangle is the whole clip. */
        draw_piece(o, &repaint_rect, &opaque);
    }
    repaint_rect = body;

    /* And, over what was just drawn, the client's own denser pixels if it
     * published any (looked up above): the decoration first, then the
     * contents inside it -- the same order they sit in, and the same
     * order they were drawn in at logical size. Each is a separate
     * drawable published by a separate program (the WM's frame, the
     * app's window), and only what each one published is dense.
     *
     * The decoration layer covers the whole frame, corners included, and
     * (unlike the client's own contents) has no rounding of its own --
     * kiwm's rounding is the frame's X SHAPE, a window property, not
     * anything baked into the pixmap it draws. Without a mask of its own
     * it would paint square right over the round corners the base draw
     * just left underneath, so it wears kiwm's own published radii
     * (_KIWM_CORNER_RADIUS) as an analytic mask when they are known --
     * exactly round at any density, unlike stretching the 1x shape
     * texture -- and falls back to that texture otherwise (an irregular
     * client shape, or a frame that isn't kiwm's). It skips the client's
     * rectangle (deco_hole), which it leaves transparent. The client's
     * layer is masked the same way only where it reaches the corners. */
    if (dense_deco) {
        /* Its hole as pieces of the screen around it while the window
         * sits still -- per-pixel discards are still a fragment each on a
         * weak GPU -- and through the shader otherwise. */
        bool pieces = deco_hole.w > 0 &&
                      comp_transform_is_identity(&n->transform);
        set_hole(&n->geometry, deco_hole.w > 0 && !pieces ? &deco_hole : NULL);
        const CompRect *skip = pieces ? &deco_hole : NULL;
        int skip_count = pieces ? 1 : 0;
        CornerRadii radii = { w->corner_tl, w->corner_tr,
                              w->corner_br, w->corner_bl };
        if (w->corner_radii_known) {
            draw_dense(o, n, dense_deco, &n->geometry, 0, &radii, false,
                       skip, skip_count);
        } else {
            GLuint dmask = w->shaped ? shape_mask_texture(w, g) : 0;
            draw_dense(o, n, dense_deco, &n->geometry, dmask, NULL, false,
                       skip, skip_count);
        }
    }
    set_hole(&n->geometry, NULL);
    if (dense_client) {
        CompRect client = dense_client_area(n, w);
        /* A frame with no titlebar (an undecorated xisserve) has the
         * client reaching right into the rounded corners, so the layer
         * wears the frame's corners there, as the decoration's does. */
        CompRect in_frame = client_rect_now(w);
        CompRect wr = window_rect(w);
        bool round = client_reaches_corners(w, &in_frame, wr.w > 0 ? wr.w : n->geometry.w,
                                            wr.h > 0 ? wr.h : n->geometry.h);
        CornerRadii radii = { w->corner_tl, w->corner_tr,
                              w->corner_br, w->corner_bl };
        GLuint cmask = (round && !w->corner_radii_known)
                           ? shape_mask_texture(w, g) : 0;
        CompRect skip[2 * DENSITY_MAX_AREAS];
        int skip_count = hole_rects(&client, w, sources, skip);
        draw_dense(o, n, dense_client, &client, cmask,
                   round && w->corner_radii_known ? &radii : NULL,
                   !round && !dense_client->argb && n->opacity >= 1.0f &&
                   comp_transform_is_identity(&n->transform),
                   skip, skip_count);
        if (skip_count > 0)
            draw_holes(o, n, w, g, sources, &client, client_density, &opaque);
    }

    repaint_rect = full_repaint;
}

/* One coloured quad (scene.h's CompSceneSolid). The same one-texel
 * texture the backdrop uses -- a flat colour is a texel, and going
 * through the window shader means a quad and a window are drawn by the
 * same code, so a cube's face and the windows above it cannot disagree
 * about perspective. */
static void draw_solid(const CompOutput *o, const CompSceneSolid *q,
                       const float projection[16])
{
    CompRect box;
    comp_transform_bbox(&q->transform, &q->rect, &box);
    CompRect ignored;
    if (!rect_intersect(&box, &repaint_rect, &ignored))
        return;

    static GLuint tex;
    if (!tex) {
        glGenTextures(1, &tex);
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    } else {
        glBindTexture(GL_TEXTURE_2D, tex);
    }

    unsigned char px[4] = {
        (unsigned char)(q->r * 255.0f + 0.5f),
        (unsigned char)(q->g * 255.0f + 0.5f),
        (unsigned char)(q->b * 255.0f + 0.5f),
        255,
    };
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA,
                 GL_UNSIGNED_BYTE, px);

    float m[16];
    rect_matrix(&q->rect, &q->transform, m);

    window_program_use();
    wu1f(u_use_mask, 0.0f);
    wum4(u_projection, 1, GL_FALSE, projection);
    wu1i(u_texture, 0);
    wu1f(u_y_flip, 0.0f);
    wum4(u_transform, 1, GL_FALSE, m);
    wu1f(u_opacity, q->opacity);

    scissor_for(o, repaint_rect.x, repaint_rect.y,
                repaint_rect.w, repaint_rect.h);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

static void draw_sky(CompOutput *o, const CompScene *s,
                     const float projection[16]);

static void draw_pass(CompOutput *o, CompScene *s, const float projection[16])
{
    /* gl_begin cleared all of the repaint to one colour, unless part of
     * it lies under an opaque window and was left for that window. */
    under_known = o->covered.count == 0;
    under_rgb[0] = under_rgb[1] = under_rgb[2] = GROUND_GREY;

    draw_backdrop(o, s, projection);
    if (s->sky_count > 0)
        under_known = false;
    draw_sky(o, s, projection);

    /* The rectangle this pass is repainting; each node narrows it to the
     * pieces of itself that are not under an opaque window, and puts it
     * back afterwards. */
    CompRect damaged = repaint_rect;

    /* Solids and nodes in one walk: a solid's z says where among the
     * nodes it is drawn (scene.h), which is what lets a cube's near face
     * come out in front of the windows floating above its far one. */
    int si = 0;

    for (int i = 0; i < s->count; i++) {
        CompSceneNode *n = &s->nodes[i];
        CompWindow *w = n->win;

        while (si < s->solid_count && s->solids[si].z <= (float)i) {
            under_known = false;
            draw_solid(o, &s->solids[si++], projection);
        }


        if (n->visible_rect.w <= 0 || n->visible_rect.h <= 0)
            continue;

        /* A censored picture: an excluded window is not drawn at all (nor
         * its shadow), or drawn flat. */
        int subst = cap_style ? comp_capture_kind(cap_style, w) : 0;
        if (subst == 2)
            continue;
        cap_flat = subst == 1;

        GlWindow *g = gl_window_get(w);
        if (!g) {
            cap_flat = false;
            continue;
        }

        /* Drawn at nothing, which an effect does to keep a pixmap named
         * (the cover switch's other desktops' grounds): named, then left
         * undrawn -- a quad at zero opacity changes no pixel, and costs a
         * blended pass over all of it. */
        if (n->opacity <= 0.0f) {
            if (!cap_flat)
                platform->window_bind(w, g);
            cap_flat = false;
            continue;
        }

        /* The first node over a ground of one colour is blended against
         * that colour in the shader instead (FEAT_UNDER) -- as long as it
         * covers each pixel once: no shadow under it, no bent sheet, no
         * dense layers over it. Whatever it is, after it the ground is
         * no longer one colour. */
        CompShadowStyle st;
        float dens;
        under_on = under_known && !n->mesh && !cap_flat &&
                   !(shadow_program && shadow_for_window(w, &st) &&
                     st.opacity > 0.0f && st.radius > 0) &&
                   !deco_density_active(w, &dens) && !density_active(w, &dens);
        under_known = false;
        if (under_on) {
            glDisable(GL_BLEND);
            wu4f(u_under, under_rgb[0], under_rgb[1], under_rgb[2], 1.0f);
            wu1f(u_use_under, 1.0f);
        }

        /* Only where the node shows *and* the pass is repainting. This
         * test is where the saving actually comes from: the scissor
         * would clip it anyway, but binding a pixmap and issuing draws
         * for a window nobody can see is the work worth not doing -- and
         * a maximized window under another one is drawn nowhere at all
         * for a frame whose damage is all inside the one on top. */
        if (region_is_full(&n->clip)) {
            draw_node(o, n, w, g, projection);
            cap_flat = false;
            under_end();
            continue;
        }
        for (int k = 0; k < n->clip.count; k++) {
            CompRect piece;
            if (!rect_intersect(&n->clip.rects[k], &damaged, &piece))
                continue;
            repaint_rect = piece;
            draw_node(o, n, w, g, projection);
        }
        repaint_rect = damaged;
        cap_flat = false;
        under_end();
    }

    while (si < s->solid_count)
        draw_solid(o, &s->solids[si++], projection);
}

/* An effect's labels (scene.h), over everything and never scaled. The
 * image is uploaded once and remembered in the image itself, because a
 * label outlives the frame that first drew it -- a filter box redrawn
 * every frame would be a Pango layout every frame. */
static void draw_image_quad(CompOutput *o, struct CompTextImage *image,
                            const CompRect *rect, float opacity)
{
    unsigned int tex = text_gl_texture(image);
    if (!tex)
        return;
    glBindTexture(GL_TEXTURE_2D, tex);

    CompTransform identity;
    comp_transform_identity(&identity);
    float m[16];
    rect_matrix(rect, &identity, m);

    wum4(u_transform, 1, GL_FALSE, m);
    wu1f(u_opacity, opacity);

    scissor_for(o, repaint_rect.x, repaint_rect.y,
                repaint_rect.w, repaint_rect.h);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

/* Sets up the window shader for a run of image quads. */
static void begin_image_quads(const float projection[16])
{
    window_program_use();
    wu1f(u_use_mask, 0.0f);
    wum4(u_projection, 1, GL_FALSE, projection);
    wu1i(u_texture, 0);
    /* The pixels came from Cairo, which lays out a row top-first, the
     * same way the texture coordinates here run. */
    wu1f(u_y_flip, 0.0f);
}

/* The effect's skybox (scene.h), under every window. */
static void draw_sky(CompOutput *o, const CompScene *s,
                     const float projection[16])
{
    if (s->sky_count == 0)
        return;

    begin_image_quads(projection);
    for (int i = 0; i < s->sky_count; i++) {
        const CompSceneSky *k = &s->sky[i];
        CompRect ignored;
        if (!rect_intersect(&k->rect, &repaint_rect, &ignored))
            continue;
        draw_image_quad(o, k->image, &k->rect, k->opacity);
    }
}

static void draw_chrome(CompOutput *o, const CompScene *s,
                        const float projection[16])
{
    if (s->chrome_count == 0)
        return;

    begin_image_quads(projection);
    for (int i = 0; i < s->chrome_count; i++) {
        const CompSceneChrome *c = &s->chrome[i];
        draw_image_quad(o, c->image, &c->rect, c->opacity);
    }
}

/* Drawn through the region gl_begin() worked out from the buffer age,
 * not the raw damage: what this buffer is missing is the damage of every
 * frame since it was last shown. */
void gl_draw_scene(CompOutput *o, GlOutput *go, CompScene *s)
{
    if (!program)
        return;

    float projection[16];
    projection_for(o, projection);

    window_program_use();
    wum4(u_projection, 1, GL_FALSE, projection);
    wu1i(u_texture, 0);
    wu1f(u_use_mask, 0.0f);

    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glActiveTexture(GL_TEXTURE0);

    glBindBuffer(GL_ARRAY_BUFFER, quad_vbo);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, NULL);

    /* Everything is drawn scissored, whether the frame is partial or
     * not: a full repaint is simply one rectangle the size of the
     * output, so there is one code path rather than two, and the one
     * that runs every frame is the one that has been tested. */
    glEnable(GL_SCISSOR_TEST);

    if (region_is_full(&go->repaint)) {
        repaint_rect = o->rect;
        draw_pass(o, s, projection);
    } else {
        for (int i = 0; i < go->repaint.count; i++) {
            repaint_rect = go->repaint.rects[i];
            draw_pass(o, s, projection);
        }
    }

    /* Chrome last, over every window, and inside the same scissor: a
     * label in a part of the screen this frame is not repainting would
     * be a label drawn onto a buffer nobody is showing. */
    if (region_is_full(&go->repaint)) {
        repaint_rect = o->rect;
        draw_chrome(o, s, projection);
    } else {
        for (int i = 0; i < go->repaint.count; i++) {
            repaint_rect = go->repaint.rects[i];
            draw_chrome(o, s, projection);
        }
    }

    glDisable(GL_SCISSOR_TEST);
    glDisableVertexAttribArray(0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindTexture(GL_TEXTURE_2D, 0);
    other_program_use(0);
    glDisable(GL_BLEND);
}

void gl_end(GlOutput *go)
{
    glDisable(GL_SCISSOR_TEST);
    glFlush();
    frame_target = NULL;

    /* Remembered for the frames that will inherit this buffer: in a few
     * swaps' time it comes back as the back buffer, and what it is
     * missing then is everything drawn since -- starting with this. */
    for (int i = GL_AGE_HISTORY - 1; i > 0; i--)
        go->history[i] = go->history[i - 1];
    go->history[0] = go->frame_damage;
    if (go->history_len < GL_AGE_HISTORY)
        go->history_len++;
}

/* The capture protocol's second assembly, into whatever the platform has
 * made current (a slot): the whole output, no history, no damage. A
 * GlOutput of its own, so the real output's buffer-age bookkeeping does not
 * see this pass. */
void gl_capture_draw(CompOutput *o, CompScene *s, const CompCaptureStyle *style,
                     const CompRegion *region, bool y_down)
{
    /* A one-frame history with nothing in it and an age of 1: gl_begin then
     * repaints exactly `region` -- what changed in this slot since it was
     * last brought up to date -- and leaves the rest of the target alone. */
    GlOutput tmp;
    memset(&tmp, 0, sizeof tmp);
    tmp.y_down = y_down;
    tmp.history_len = 1;
    region_clear(&tmp.history[0]);

    /* The real frame's "covered" says where the ground need not be cleared
     * because an opaque window will be drawn there -- true of that scene,
     * not of this one, where that window may not be drawn (hide). */
    CompRegion covered = o->covered;
    region_clear(&o->covered);

    cap_style = style;
    gl_begin(o, &tmp, region, 1);
    gl_draw_scene(o, &tmp, s);
    gl_end(&tmp);
    cap_style = NULL;
    cap_flat = false;
    o->covered = covered;
}

/* The pieces of `region` on `o`, in the output's physical pixels (rounded
 * outwards), top-left origin. Returns how many; a full region is the whole
 * output. */
static int capture_pieces(const CompOutput *o, const CompRegion *region, CompRect *out, int max)
{
    if (region_is_full(region)) {
        out[0] = (CompRect){ 0, 0, o->physical.w, o->physical.h };
        return 1;
    }
    float k = o->scale > 0.0f ? o->scale : 1.0f;
    int n = 0;
    for (int i = 0; i < region->count && n < max; i++) {
        CompRect hit;
        if (!rect_intersect(&region->rects[i], &o->rect, &hit))
            continue;
        int x0 = (int)((float)(hit.x - o->rect.x) * k);
        int y0 = (int)((float)(hit.y - o->rect.y) * k);
        int x1 = (int)((float)(hit.x + hit.w - o->rect.x) * k + 0.999f);
        int y1 = (int)((float)(hit.y + hit.h - o->rect.y) * k + 0.999f);
        if (x1 > o->physical.w) x1 = o->physical.w;
        if (y1 > o->physical.h) y1 = o->physical.h;
        if (x1 > x0 && y1 > y0)
            out[n++] = (CompRect){ x0, y0, x1 - x0, y1 - y0 };
    }
    return n;
}

static GLuint cap_fbo, cap_tex;
static int cap_w, cap_h;
static uint8_t *cap_pixels;

static void capture_buffer_free(void)
{
    if (cap_fbo)
        glDeleteFramebuffers(1, &cap_fbo);
    if (cap_tex)
        glDeleteTextures(1, &cap_tex);
    cap_fbo = cap_tex = 0;
    cap_w = cap_h = 0;
    free(cap_pixels);
    cap_pixels = NULL;
}

static bool capture_buffer(int w, int h)
{
    if (cap_fbo && cap_w == w && cap_h == h)
        return true;
    capture_buffer_free();

    glGenTextures(1, &cap_tex);
    glBindTexture(GL_TEXTURE_2D, cap_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glGenFramebuffers(1, &cap_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, cap_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, cap_tex, 0);
    bool ok = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    cap_pixels = malloc((size_t)w * (size_t)h * 4);
    if (!ok || !cap_pixels) {
        capture_buffer_free();
        return false;
    }
    cap_w = w;
    cap_h = h;
    return true;
}

bool gl_capture_render(CompOutput *o, CompScene *s, xcb_pixmap_t slot,
                       const CompCaptureStyle *style, const CompRegion *region)
{
    int w = o->physical.w, h = o->physical.h;
    if (w <= 0 || h <= 0 || !program)
        return false;
    if (!capture_buffer(w, h))
        return false;

    double t0 = comp_now_ms();
    glBindFramebuffer(GL_FRAMEBUFFER, cap_fbo);
    gl_capture_draw(o, s, style, region, true);   /* row 0 is the top, as the X pixmap's is */
    double t1 = comp_now_ms();

    /* Only what was redrawn goes back: the slot keeps the rest. B, G, R, A
     * bytes: a 32-bit ZPixmap of a depth-24 pixmap on a little-endian
     * server. glReadPixels waits for the drawing. */
    CompRect pieces[COMP_REGION_MAX];
    int np = capture_pieces(o, region, pieces, COMP_REGION_MAX);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    size_t off = 0;
    for (int i = 0; i < np; i++) {
        glReadPixels(pieces[i].x, pieces[i].y, pieces[i].w, pieces[i].h, GL_BGRA, GL_UNSIGNED_BYTE,
                     cap_pixels + off);
        off += (size_t)pieces[i].w * (size_t)pieces[i].h * 4;
        if (off > (size_t)w * (size_t)h * 4)
            break;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    double t2 = comp_now_ms();

    xcb_gcontext_t gc = xcb_generate_id(comp.conn);
    xcb_create_gc(comp.conn, gc, slot, 0, NULL);
    size_t max_bytes = (size_t)xcb_get_maximum_request_length(comp.conn) * 4 - 64;
    off = 0;
    for (int i = 0; i < np; i++) {
        const CompRect *p = &pieces[i];
        size_t stride = (size_t)p->w * 4;
        int band = (int)(max_bytes / stride);
        if (band < 1)
            band = 1;
        for (int y = 0; y < p->h; y += band) {
            int rows = p->h - y < band ? p->h - y : band;
            xcb_put_image(comp.conn, XCB_IMAGE_FORMAT_Z_PIXMAP, slot, gc, (uint16_t)p->w, (uint16_t)rows,
                          (int16_t)p->x, (int16_t)(p->y + y), 0, comp.screen->root_depth,
                          (uint32_t)(stride * (size_t)rows), cap_pixels + off + stride * (size_t)y);
        }
        off += stride * (size_t)p->h;
    }
    xcb_free_gc(comp.conn, gc);
    xcb_flush(comp.conn);
    comp_capture_timing[0] = t1 - t0;
    comp_capture_timing[1] = t2 - t1;
    comp_capture_timing[2] = comp_now_ms() - t2;
    return true;
}

bool gl_window_has_content(const CompWindow *w)
{
    GlWindow *g = gl_window_find(w->id);
    return g && g->content;
}

xcb_pixmap_t gl_window_pixmap(const CompWindow *w)
{
    GlWindow *g = gl_window_find(w->id);
    if (!g || !g->content || !platform || !platform->window_pixmap)
        return XCB_NONE;
    return platform->window_pixmap(g);
}

bool gl_setup(const GlPlatform *p)
{
    platform = p;
    return program || program_build();
}

/* Everything GL-side, with the platform's context still current. The
 * platform frees its own half of each window first through the same
 * unbind it uses for a resize. */
void gl_teardown(void)
{
    while (windows) {
        GlWindow *g = windows;
        windows = g->next;
        if (platform)
            platform->window_unbind(g);
        free(g->platform);
        if (g->texture)
            glDeleteTextures(1, &g->texture);
        if (platform) {
            gl_stash_free(g);
            gl_dense_free(&g->dense[0]);
            gl_dense_free(&g->dense[1]);
            for (int i = 0; i < DENSITY_MAX_AREAS; i++)
                gl_dense_free(&g->source[i]);
        }
        free(g->shape_rects);
        free(g);
    }

    if (shadow_texture) {
        glDeleteTextures(1, &shadow_texture);
        shadow_texture = 0;
        shadow_texture_radius = 0;
    }
    if (shadow_program) {
        glDeleteProgram(shadow_program);
        shadow_program = 0;
    }
    for (unsigned v = 0; v < FEAT_ALL; v++) {
        if (variants[v])
            glDeleteProgram(variants[v]);
        variants[v] = 0;
        variant_failed[v] = false;
    }
    program = 0;
    memset(wu_known, 0, sizeof(wu_known));
    wu_feat = 0;
    wu_bound = -1;
    capture_buffer_free();
    if (flat_tex) {
        glDeleteTextures(1, &flat_tex);
        flat_tex = 0;
        flat_rgb = 0xFFFFFFFFu;
    }
    if (quad_vbo) {
        glDeleteBuffers(1, &quad_vbo);
        quad_vbo = 0;
    }
    if (mesh_vbo) {
        glDeleteBuffers(1, &mesh_vbo);
        mesh_vbo = 0;
    }
    if (shadow_mesh_vbo) {
        glDeleteBuffers(1, &shadow_mesh_vbo);
        shadow_mesh_vbo = 0;
    }
    mesh_cache_mesh = NULL;
    shadow_cache_mesh = NULL;
    platform = NULL;
}

