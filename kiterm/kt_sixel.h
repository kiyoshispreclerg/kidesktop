/* kt_sixel.h - minimal sixel decoder.
 *
 * Decodes a sixel payload (the part after "DCS ... q", without the
 * terminating ST) into an RGBA buffer.  No cairo/GTK dependency so it
 * can be unit-tested on its own. */
#ifndef KT_SIXEL_H
#define KT_SIXEL_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    int w, h;
    uint8_t *rgba; /* w*h*4, straight (non-premultiplied) alpha */
} KtSixelImage;

/* Returns 0 on success.  On failure img is left zeroed. */
int kt_sixel_decode(const char *data, size_t len, KtSixelImage *img);
void kt_sixel_image_free(KtSixelImage *img);

#endif
