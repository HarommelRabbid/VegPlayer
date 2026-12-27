/* aacpos.h - where each decoded AAC frame goes: at its packet's own timestamp in the file (edit list already applied by
 * mp4.c) instead of right after the frame before it. Gaps and unreadable packets then no longer pull the rest of the
 * sound earlier. Kept apart from adec.c so it can be tested on the host. */
#ifndef AACPOS_H
#define AACPOS_H

#include <stdint.h>

#define AACPOS_RING 16

typedef struct {
    int on;
    int64_t tol;                /* differences up to this many samples are rounding: the sound stays continuous */
    int64_t due[AACPOS_RING];   /* packets given to the decoder whose sound hasn't come out yet: their positions */
    int head, count;
    int checked;
    int moves; int64_t largest; /* for the log */
} AacPos;

/* scale: output samples per timescale unit */
static inline void aacpos_init(AacPos *p, int on, double scale)
{
    *p = (AacPos){ 0 };
    p->on = on;
    p->tol = 32 + (int64_t)(2 * scale);
}

/* a packet goes into the decoder; at: its position in output samples */
static inline void aacpos_feed(AacPos *p, int64_t at)
{
    if (p->count == AACPOS_RING) { p->head = (p->head + 1) % AACPOS_RING; p->count--; }
    p->due[(p->head + p->count++) % AACPOS_RING] = at;
}

/* `frames` samples came out (the oldest waiting packet's, so a decoder that starts a packet late is fine). pos: where
 * they would go when simply appended; nominal: samples per packet by the file. Returns where they go */
static inline int64_t aacpos_place(AacPos *p, int64_t pos, int frames, int64_t nominal)
{
    if (frames <= 0 || !p->count) return pos;
    int64_t at = p->due[p->head];
    p->head = (p->head + 1) % AACPOS_RING; p->count--;
    if (!p->checked) {   /* packets longer or shorter than the file says (unsignalled HE-AAC): the times can't be used */
        p->checked = 1;
        if (nominal > 0 && (frames > nominal + nominal / 2 || frames < nominal - nominal / 4)) p->on = 0;
    }
    int64_t d = at - pos, a = d < 0 ? -d : d;
    if (!p->on || a <= p->tol) return pos;
    p->moves++;
    if (a > p->largest) p->largest = a;
    return at;
}

#endif
