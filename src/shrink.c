/* shrink.c - see shrink.h */
#include "shrink.h"
#include "common.h"

#include <stdlib.h>
#include <string.h>

#define BUFS 4
#define WORKERS 2

enum { FREE = 0, READY, BUSY };
typedef struct { uint8_t *pix; GpuImage *full, *quarter; volatile int state; } Buf;
struct Shrink {
    int w, h, nbuf;
    Buf b[BUFS];
    uint8_t *scratch[WORKERS];
    int th[WORKERS];
    volatile int quit;
};
typedef struct { Shrink *s; int k; } Arg;

static int worker(unsigned argc, void *argp)
{
    (void)argc;
    Arg a = *(Arg *)argp;
    free(argp);
    Shrink *s = a.s;
    for (;;) {
        int quit = __atomic_load_n(&s->quit, __ATOMIC_ACQUIRE), did = 0;
        for (int i = 0; i < s->nbuf; i++) {
            int want = READY;
            if (!__atomic_compare_exchange_n(&s->b[i].state, &want, BUSY, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) continue;
            Buf *b = &s->b[i];
            downscale_cached(b->pix, s->w * 4, s->w, s->h, b->full, s->scratch[a.k]);
            if (b->quarter) downscale_cached(b->pix, s->w * 4, s->w, s->h, b->quarter, s->scratch[a.k]);
            __atomic_store_n(&b->state, FREE, __ATOMIC_RELEASE);
            did = 1;
        }
        if (did) continue;
        if (quit) break;             /* it was set before nothing was found: nothing is left */
        sleep_us(500);
    }
    return 0;
}

Shrink *shrink_new(int w, int h, int dw, int dh)
{
    static const int CORE[WORKERS] = { 0x20000, 0x40000 };
    Shrink *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->w = w; s->h = h;
    for (int k = 0; k < WORKERS; k++) s->th[k] = -1;
    for (int i = 0; i < BUFS; i++) {
        uint8_t *p = malloc((size_t)w * (size_t)h * 4);
        if (!p) break;
        s->b[s->nbuf++].pix = p;
    }
    int n = 0;
    for (int k = 0; k < WORKERS && s->nbuf >= 2; k++) {
        Arg *a = malloc(sizeof *a);
        s->scratch[k] = malloc(downscale_scratch_size(w, h, dw, dh));
        if (!a || !s->scratch[k]) { free(a); break; }
        a->s = s; a->k = k;
        s->th[k] = thread_start("vp_shrink", worker, a, 0x10000100, 32 * 1024, CORE[k]);
        if (s->th[k] < 0) { free(a); break; }
        n++;
    }
    if (!n) { shrink_free(s); return NULL; }
    return s;
}

void shrink_put(Shrink *s, const uint8_t *src, int pitch, GpuImage *full, GpuImage *quarter)
{
    Buf *b = NULL;
    while (!b) {
        for (int i = 0; i < s->nbuf && !b; i++) if (__atomic_load_n(&s->b[i].state, __ATOMIC_ACQUIRE) == FREE) b = &s->b[i];
        if (!b) sleep_us(500);
    }
    for (int y = 0; y < s->h; y++) memcpy(b->pix + (size_t)y * s->w * 4, src + (size_t)y * (size_t)pitch, (size_t)s->w * 4);
    b->full = full; b->quarter = quarter;
    __atomic_store_n(&b->state, READY, __ATOMIC_RELEASE);
}

void shrink_free(Shrink *s)
{
    if (!s) return;
    __atomic_store_n(&s->quit, 1, __ATOMIC_RELEASE);
    for (int k = 0; k < WORKERS; k++) if (s->th[k] >= 0) thread_join(s->th[k]);
    for (int k = 0; k < WORKERS; k++) free(s->scratch[k]);
    for (int i = 0; i < s->nbuf; i++) free(s->b[i].pix);
    free(s);
}
