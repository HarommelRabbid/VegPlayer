/* scale.c - box-filter downscaler from RGBA8888 (decoder output / decoded pictures) to a cache image.
 * Portable: only touches memory. Source rows in uncached memory (the hardware decoder writes there) are first copied into a
 * cached scratch buffer, because strided per-pixel reads are slow there. */
#include <math.h>
#include <stdint.h>
#include <string.h>
#include "media.h"

#define MAXK 4

size_t downscale_scratch_size(int sw, int sh, int dw, int dh)
{
    (void)sh; (void)dh;
    return (size_t)MAXK * (size_t)sw * 4 + (size_t)dw * MAXK * sizeof(int) + (size_t)dw * 4 + 64;
}

static inline int kfor(double span) { int k = (int)(span + 0.5); return k < 1 ? 1 : k > MAXK ? MAXK : k; }

/* from ordinary (cached) memory when `cached`, else through the scratch buffer */
static void downscale(const uint8_t *src, int pitch, int sw, int sh, GpuImage *dst, int keep_alpha, uint8_t *scratch, int cached)
{
    int dw = dst->w, dh = dst->h;
    double rx = (double)sw / dw, ry = (double)sh / dh;
    int kx = kfor(rx), ky = kfor(ry);
    int *xs = (int *)(((uintptr_t)(scratch + (size_t)MAXK * sw * 4) + 15) & ~(uintptr_t)15);
    uint32_t *line = (uint32_t *)(xs + dw * kx);      /* a finished row: the image's memory likes long writes */
    for (int x = 0; x < dw; x++)
        for (int j = 0; j < kx; j++) {
            int sx = (int)((x + (j + 0.5) / kx) * rx);
            xs[x * kx + j] = sx < 0 ? 0 : sx >= sw ? sw - 1 : sx;
        }
    const uint32_t inv = 65536u / (uint32_t)(kx * ky), solid = keep_alpha ? 0 : 255u << 24;
    for (int y = 0; y < dh; y++) {
        const uint32_t *row[MAXK];
        for (int j = 0; j < ky; j++) {
            int sy = (int)((y + (j + 0.5) / ky) * ry);
            sy = sy < 0 ? 0 : sy >= sh ? sh - 1 : sy;
            const uint8_t *s = src + (size_t)sy * (size_t)pitch;
            if (!cached) { uint8_t *r = scratch + (size_t)j * sw * 4; memcpy(r, s, (size_t)sw * 4); s = r; }
            row[j] = (const uint32_t *)s;
        }
        if (kx * ky == 1) for (int x = 0; x < dw; x++) line[x] = row[0][xs[x]] | solid;
        else for (int x = 0; x < dw; x++) {
            uint32_t rb = 0, ga = 0;         /* two channels in one word: at most 16 x 255 each */
            const int *xx = xs + x * kx;
            for (int j = 0; j < ky; j++)
                for (int i = 0; i < kx; i++) {
                    uint32_t p = row[j][xx[i]];
                    rb += p & 0xFF00FF; ga += p >> 8 & 0xFF00FF;
                }
            line[x] = ((rb & 0xFFFF) * inv >> 16) | ((ga & 0xFFFF) * inv >> 16) << 8 | ((rb >> 16) * inv >> 16) << 16 | ((ga >> 16) * inv >> 16) << 24 | solid;
        }
        uint8_t *out = (uint8_t *)dst->data + (size_t)y * (size_t)dst->stride * (size_t)dst->bpp;
        if (dst->bpp == 2) {
            uint16_t *o = (uint16_t *)line;   /* in place: half the size, never ahead of the reading */
            for (int x = 0; x < dw; x++) {
                uint32_t p;
                memcpy(&p, line + x, 4);
                uint16_t v = (uint16_t)((p >> 3 & 31) << 11 | (p >> 10 & 63) << 5 | (p >> 19 & 31));
                memcpy(o + x, &v, 2);
            }
        }
        memcpy(out, line, (size_t)dw * (size_t)dst->bpp);
    }
}

void downscale_rgba(const uint8_t *src, int pitch, int sw, int sh, GpuImage *dst, int keep_alpha, uint8_t *scratch)
{
    downscale(src, pitch, sw, sh, dst, keep_alpha, scratch, 0);
}

void downscale_cached(const uint8_t *src, int pitch, int sw, int sh, GpuImage *dst, uint8_t *scratch)
{
    downscale(src, pitch, sw, sh, dst, 0, scratch, 1);
}

/* ------------------------------------------------------------------ colour matrices */

void cm_identity(float m[12])
{
    static const float I[12] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0 };
    memcpy(m, I, sizeof I);
}

void cm_mul(float o[12], const float a[12], const float b[12])
{
    float r[12];
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++)
            r[i * 4 + j] = a[i * 4 + 0] * b[0 * 4 + j] + a[i * 4 + 1] * b[1 * 4 + j] + a[i * 4 + 2] * b[2 * 4 + j];
        r[i * 4 + 3] = a[i * 4 + 0] * b[3] + a[i * 4 + 1] * b[7] + a[i * 4 + 2] * b[11] + a[i * 4 + 3];
    }
    memcpy(o, r, sizeof r);
}

int cm_is_identity(const float m[12])
{
    float I[12];
    cm_identity(I);
    for (int i = 0; i < 12; i++) if (fabsf(m[i] - I[i]) > 1e-4f) return 0;
    return 1;
}

