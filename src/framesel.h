/* framesel.h - which frames of a video the project shows, and how large each has to be kept. Portable (host-tested) */
#ifndef FRAMESEL_H
#define FRAMESEL_H

#include <stdint.h>
#include "veg.h"

/* values in need[] (bit 1, value 2, is the decoder's mark for a frame it couldn't get) */
#define NEED_FULL 1
#define NEED_LOW 4       /* only ever seen strongly blurred, or not at all: a smaller copy looks the same */

typedef struct { int nfull, nlow; double low; } FrameSel;   /* low: size of the NEED_LOW frames, 0..1 of the full one */

/* pts: n display times (seconds, ascending); w x h: the size frames are cached at; blur_ok: blurs can be drawn */
void frames_select(const VegProject *p, int media, const float *pts, int n, double dur, int w, int h, int blur_ok, uint8_t *need, FrameSel *out);

int event_hidden(const VegProject *p, const VegEvent *e);

/* Sharing the frame cache between sources. Everything fits: all scales 1. Otherwise a source that needs little keeps its
 * full size, and the long ones shrink (down to a quarter, then only every step-th frame is kept) instead of all alike */
typedef struct { double full, low_bytes, low; double scale; int step; } CacheShare;   /* bytes of the full-size and low frames, size of the low ones; results */
void cache_share(CacheShare *c, int n, double avail);

#endif
