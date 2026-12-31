/* shrink.h - decoded frames are made smaller on other cores while the decoder goes on with the next one */
#ifndef SHRINK_H
#define SHRINK_H
#include "media.h"

typedef struct Shrink Shrink;
/* frames of w x h, images of up to dw x dh. NULL: no memory, the caller does it itself */
Shrink *shrink_new(int w, int h, int dw, int dh);
/* copies the frame out of the decoder's (uncached) memory and queues it; waits while all buffers are in use */
void shrink_put(Shrink *s, const uint8_t *src, int pitch, GpuImage *full, GpuImage *quarter);
void shrink_free(Shrink *s);       /* finishes what is queued */
#endif
