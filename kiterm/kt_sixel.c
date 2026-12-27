/* kt_sixel.c - minimal sixel decoder.
 *
 * Handles: raster attributes ("Pan;Pad;Ph;Pv), colour definitions in
 * RGB (#n;2;r;g;b, components in percent) and DEC HLS (#n;1;h;l;s),
 * colour selection (#n), repeat (!n<data>), carriage return ($),
 * next band (-) and the sixel data bytes 0x3f..0x7e.
 * The canvas grows as needed; untouched pixels stay transparent.
 * Not handled: aspect-ratio correction (Pan/Pad are parsed and
 * ignored - modern encoders emit square pixels), opaque background
 * mode (DCS P2), and palettes beyond 256 registers.
 */
#include "kt_sixel.h"

#include <stdlib.h>
#include <string.h>

#define MAX_DIM 4096
#define NREGS 256

typedef struct {
    uint8_t r, g, b;
} Rgb;

/* DEC VT340 default palette (first 16 registers), so images that
 * never define colours still render as intended. */
static const Rgb kDefaultPalette[16] = {
    {0, 0, 0},       {51, 51, 204},   {204, 33, 33},   {51, 204, 51},
    {204, 51, 204},  {51, 204, 204},  {204, 204, 51},  {135, 135, 135},
    {66, 66, 66},    {84, 84, 153},   {153, 66, 66},   {84, 153, 84},
    {153, 84, 153},  {84, 153, 153},  {153, 153, 84},  {204, 204, 204},
};

typedef struct {
    KtSixelImage img;
    int cap_w, cap_h;
    Rgb regs[NREGS];
    int cur;      /* current colour register */
    int x, y;     /* cursor, in pixels; y is the top of the band */
    int max_x;    /* rightmost painted pixel + 1 */
    int max_y;    /* lowest painted pixel + 1 */
} Decoder;

static int ensure(Decoder *d, int w, int h)
{
    if (w > MAX_DIM || h > MAX_DIM)
        return -1;
    if (w <= d->cap_w && h <= d->cap_h)
        return 0;
    int nw = d->cap_w ? d->cap_w : 64;
    int nh = d->cap_h ? d->cap_h : 64;
    while (nw < w)
        nw *= 2;
    while (nh < h)
        nh *= 2;
    if (nw > MAX_DIM)
        nw = MAX_DIM;
    if (nh > MAX_DIM)
        nh = MAX_DIM;
    uint8_t *buf = calloc((size_t)nw * nh, 4);
    if (!buf)
        return -1;
    for (int row = 0; row < d->cap_h; row++)
        memcpy(buf + (size_t)row * nw * 4,
               d->img.rgba + (size_t)row * d->cap_w * 4,
               (size_t)d->cap_w * 4);
    free(d->img.rgba);
    d->img.rgba = buf;
    d->cap_w = nw;
    d->cap_h = nh;
    return 0;
}

static void plot(Decoder *d, int bits)
{
    if (!bits) {
        d->x++;
        return;
    }
    if (ensure(d, d->x + 1, d->y + 6) != 0) {
        d->x++;
        return;
    }
    Rgb c = d->regs[d->cur];
    for (int i = 0; i < 6; i++) {
        if (!(bits & (1 << i)))
            continue;
        uint8_t *px = d->img.rgba + ((size_t)(d->y + i) * d->cap_w + d->x) * 4;
        px[0] = c.r;
        px[1] = c.g;
        px[2] = c.b;
        px[3] = 255;
        if (d->y + i + 1 > d->max_y)
            d->max_y = d->y + i + 1;
    }
    if (d->x + 1 > d->max_x)
        d->max_x = d->x + 1;
    d->x++;
}

/* Parse up to `max` ';'-separated decimal params.  Returns the count;
 * missing/empty params read as -1.  Advances *pp past the params. */
static int parse_params(const char **pp, const char *end, int *out, int max)
{
    const char *p = *pp;
    int n = 0;
    while (n < max) {
        if (p >= end || (*p < '0' || *p > '9') ) {
            if (n == 0)
                break;
            out[n++] = -1;
        } else {
            long v = 0;
            while (p < end && *p >= '0' && *p <= '9') {
                v = v * 10 + (*p - '0');
                if (v > 100000)
                    v = 100000;
                p++;
            }
            out[n++] = (int)v;
        }
        if (p < end && *p == ';') {
            p++;
            if (n == max)
                break;
            continue;
        }
        break;
    }
    /* Skip any extra params we did not collect. */
    while (p < end && ((*p >= '0' && *p <= '9') || *p == ';'))
        p++;
    *pp = p;
    return n;
}

static uint8_t pct(int v)
{
    if (v < 0)
        v = 0;
    if (v > 100)
        v = 100;
    return (uint8_t)((v * 255 + 50) / 100);
}

/* DEC HLS: hue 0 = blue, 120 = red, 240 = green; l/s in percent. */
static Rgb hls_to_rgb(int h, int l, int s)
{
    double hue = (h % 360 + 360 + 240) % 360; /* to standard HSL hue */
    double li = (l < 0 ? 0 : l > 100 ? 100 : l) / 100.0;
    double sa = (s < 0 ? 0 : s > 100 ? 100 : s) / 100.0;
    double c = (1.0 - (2.0 * li - 1.0 < 0 ? -(2.0 * li - 1.0) : 2.0 * li - 1.0)) * sa;
    double hp = hue / 60.0;
    double frac = hp - (int)hp;
    double x = c * ((int)hp % 2 ? 1.0 - frac : frac);
    double m = li - c / 2.0;
    double r = 0, g = 0, b = 0;
    switch ((int)hp % 6) {
    case 0: r = c; g = x; break;
    case 1: r = x; g = c; break;
    case 2: g = c; b = x; break;
    case 3: g = x; b = c; break;
    case 4: r = x; b = c; break;
    default: r = c; b = x; break;
    }
    Rgb out = {(uint8_t)((r + m) * 255 + 0.5),
               (uint8_t)((g + m) * 255 + 0.5),
               (uint8_t)((b + m) * 255 + 0.5)};
    return out;
}

int kt_sixel_decode(const char *data, size_t len, KtSixelImage *img)
{
    memset(img, 0, sizeof(*img));
    Decoder d;
    memset(&d, 0, sizeof(d));
    for (int i = 0; i < 16; i++)
        d.regs[i] = kDefaultPalette[i];
    /* Registers 16+ default to a grey ramp until defined. */
    for (int i = 16; i < NREGS; i++) {
        uint8_t v = (uint8_t)((i - 16) * 255 / (NREGS - 17));
        d.regs[i].r = d.regs[i].g = d.regs[i].b = v;
    }

    const char *p = data, *end = data + len;
    int raster_w = 0, raster_h = 0;
    while (p < end) {
        char ch = *p++;
        if (ch >= 0x3f && ch <= 0x7e) {
            plot(&d, ch - 0x3f);
        } else if (ch == '!') {
            int params[1];
            int n = parse_params(&p, end, params, 1);
            int count = n && params[0] > 0 ? params[0] : 1;
            if (p < end && *p >= 0x3f && *p <= 0x7e) {
                int bits = *p++ - 0x3f;
                for (int i = 0; i < count; i++)
                    plot(&d, bits);
            }
        } else if (ch == '#') {
            int params[5];
            int n = parse_params(&p, end, params, 5);
            if (n >= 1 && params[0] >= 0) {
                int reg = params[0] % NREGS;
                if (n >= 5 && params[1] == 2) {
                    d.regs[reg].r = pct(params[2]);
                    d.regs[reg].g = pct(params[3]);
                    d.regs[reg].b = pct(params[4]);
                } else if (n >= 5 && params[1] == 1) {
                    d.regs[reg] = hls_to_rgb(params[2], params[3], params[4]);
                }
                d.cur = reg;
            }
        } else if (ch == '"') {
            int params[4];
            int n = parse_params(&p, end, params, 4);
            if (n >= 4) {
                raster_w = params[2];
                raster_h = params[3];
            }
        } else if (ch == '$') {
            d.x = 0;
        } else if (ch == '-') {
            d.x = 0;
            d.y += 6;
        }
        /* Anything else (whitespace, stray bytes) is ignored. */
    }

    int w = raster_w > d.max_x ? raster_w : d.max_x;
    int h = raster_h > d.max_y ? raster_h : d.max_y;
    if (w <= 0 || h <= 0 || !d.img.rgba) {
        free(d.img.rgba);
        return -1;
    }
    if (w > MAX_DIM)
        w = MAX_DIM;
    if (h > MAX_DIM)
        h = MAX_DIM;
    if (ensure(&d, w, h) != 0) {
        free(d.img.rgba);
        return -1;
    }
    /* Compact from capacity stride to exact width. */
    uint8_t *out = calloc((size_t)w * h, 4);
    if (!out) {
        free(d.img.rgba);
        return -1;
    }
    for (int row = 0; row < h; row++)
        memcpy(out + (size_t)row * w * 4,
               d.img.rgba + (size_t)row * d.cap_w * 4, (size_t)w * 4);
    free(d.img.rgba);
    img->w = w;
    img->h = h;
    img->rgba = out;
    return 0;
}

void kt_sixel_image_free(KtSixelImage *img)
{
    free(img->rgba);
    img->rgba = NULL;
    img->w = img->h = 0;
}
