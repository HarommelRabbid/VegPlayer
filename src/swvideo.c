/* swvideo.c - video whose every frame stands alone, decoded on the CPU straight into the frame cache: Motion JPEG
 * (libjpeg-turbo, NEON) and uncompressed RGB / YUV. Frames are decoded once, while the project loads, never during
 * playback, so the CPU is quick enough; JPEGs shown small are decoded at a reduced size (1/8 steps). */
#include "common.h"
#include "media.h"
#include "framesel.h"
#include "mp4.h"

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <jpeglib.h>

#define FCC(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))
#define C_MJPG FCC('M', 'J', 'P', 'G')

int swvideo_handles(const Mp4Track *t)
{
    switch (t->codec) {
    case C_MJPG: case FCC('R', 'G', 'B', ' '): case FCC('Y', 'U', 'Y', '2'): case FCC('U', 'Y', 'V', 'Y'):
    case FCC('I', '4', '2', '0'): case FCC('Y', 'V', '1', '2'): case FCC('N', 'V', '1', '2'): return 1;
    default: return 0;
    }
}

const char *swvideo_name(const Mp4Track *t) { return t->codec == C_MJPG ? "Motion JPEG" : "uncompressed"; }

/* ------------------------------------------------------------------ Motion JPEG */

typedef struct { struct jpeg_error_mgr m; jmp_buf jb; } Err;
static void on_error(j_common_ptr c) { longjmp(((Err *)c->err)->jb, 1); }
static void on_message(j_common_ptr c) { (void)c; }

/* the tables of the JPEG standard's annex K: most Motion JPEG leaves them out of its frames */
static const UINT8 DC_BITS[2][17] = { { 0, 0, 1, 5, 1, 1, 1, 1, 1, 1 }, { 0, 0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1 } };
static const UINT8 DC_VAL[12] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11 };
static const UINT8 AC_BITS[2][17] = { { 0, 0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d }, { 0, 0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77 } };
static const UINT8 AC_VAL[2][162] = { {
    0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71, 0x14, 0x32, 0x81,
    0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0, 0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16, 0x17, 0x18,
    0x19, 0x1a, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48,
    0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75,
    0x76, 0x77, 0x78, 0x79, 0x7a, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99,
    0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3,
    0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2, 0xe3, 0xe4, 0xe5,
    0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa }, {
    0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71, 0x13, 0x22, 0x32, 0x81, 0x08,
    0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0, 0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25,
    0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47,
    0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74,
    0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97,
    0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba,
    0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe2, 0xe3, 0xe4,
    0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa } };

static void std_tables(struct jpeg_decompress_struct *c)
{
    for (int i = 0; i < 2; i++) {
        if (!c->dc_huff_tbl_ptrs[i]) {
            JHUFF_TBL *h = c->dc_huff_tbl_ptrs[i] = jpeg_alloc_huff_table((j_common_ptr)c);
            memcpy(h->bits, DC_BITS[i], 17); memset(h->huffval, 0, sizeof h->huffval); memcpy(h->huffval, DC_VAL, sizeof DC_VAL);
        }
        if (!c->ac_huff_tbl_ptrs[i]) {
            JHUFF_TBL *h = c->ac_huff_tbl_ptrs[i] = jpeg_alloc_huff_table((j_common_ptr)c);
            memcpy(h->bits, AC_BITS[i], 17); memset(h->huffval, 0, sizeof h->huffval); memcpy(h->huffval, AC_VAL[i], sizeof AC_VAL[i]);
        }
    }
}

/* decode one frame into out (RGBA, w x h pixels of room); *dw, *dh: the size it came out at (maybe reduced, never below
 * cw x ch). Interlaced Motion JPEG stores a frame as two half-height pictures, one after the other: woven together. */
static int mjpeg_frame(const uint8_t *p, size_t len, uint8_t *out, int w, int h, int cw, int ch, int *dw, int *dh)
{
    struct jpeg_decompress_struct c;
    Err e;
    volatile size_t at = 0;
    volatile int field = 0, first_line = 0, rows = 0;
    c.err = jpeg_std_error(&e.m);
    e.m.error_exit = on_error; e.m.output_message = on_message;
    jpeg_create_decompress(&c);
    if (setjmp(e.jb)) {   /* broken data: keep what was decoded if it's most of the picture */
        jpeg_destroy_decompress(&c);
        return field || rows > *dh / 2 ? 0 : -1;
    }
    *dw = w; *dh = h;
    for (;;) {
        while (at + 2 < len && !(p[at] == 0xFF && p[at + 1] == 0xD8)) at++;
        if (at + 4 >= len) break;
        jpeg_mem_src(&c, (unsigned char *)(uintptr_t)(p + at), (unsigned long)(len - at));
        jpeg_save_markers(&c, JPEG_APP0, 16);
        jpeg_read_header(&c, TRUE);
        std_tables(&c);
        int inter = (int)c.image_height * 2 <= h + 16 && h > 288;
        if (field && !inter) break;
        if (!field && inter && c.marker_list && c.marker_list->data_length >= 5 && !memcmp(c.marker_list->data, "AVI1", 4))
            first_line = c.marker_list->data[4] == 2;    /* 2: the even lines' field comes first */
        c.out_color_space = JCS_EXT_RGBA;
        c.dct_method = JDCT_ISLOW;
        if (!inter) {
            for (int s = 1; s <= 8; s++) {
                c.scale_num = (unsigned)s; c.scale_denom = 8;
                jpeg_calc_output_dimensions(&c);
                if ((int)c.output_width >= cw && (int)c.output_height >= ch) break;
            }
        }
        jpeg_start_decompress(&c);
        if ((int)c.output_width > w || c.output_width * 4 > (unsigned)w * 4) { jpeg_destroy_decompress(&c); return -1; }
        int pitch = w * 4;
        *dw = (int)c.output_width;
        if (!inter) *dh = (int)c.output_height < h ? (int)c.output_height : h;
        while (c.output_scanline < c.output_height) {
            int y = inter ? (int)c.output_scanline * 2 + (first_line ^ field) : (int)c.output_scanline;
            if (y >= h) break;
            JSAMPROW row = out + (size_t)y * (size_t)pitch;
            if (inter && !field && y + 1 < h) {   /* also into the other field's line, in case that one is missing */
                jpeg_read_scanlines(&c, &row, 1);
                memcpy(out + (size_t)(y ^ 1) * (size_t)pitch, row, (size_t)c.output_width * 4);
            } else jpeg_read_scanlines(&c, &row, 1);
            rows = y;
        }
        size_t used = (size_t)(len - at) - c.src->bytes_in_buffer;
        jpeg_abort_decompress(&c);
        if (!inter || field) break;
        field = 1;
        at += used > 2 ? used - 2 : 2;
    }
    jpeg_destroy_decompress(&c);
    return rows ? 0 : -1;
}

/* ------------------------------------------------------------------ uncompressed */

static inline uint8_t clip(int v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }
static inline void yuv(uint8_t *o, int y, int u, int v)   /* BT.601, TV range (what AVI codecs mean) */
{
    int c = 298 * (y - 16) + 128; u -= 128; v -= 128;
    o[0] = clip((c + 409 * v) >> 8); o[1] = clip((c - 100 * u - 208 * v) >> 8); o[2] = clip((c + 516 * u) >> 8); o[3] = 255;
}

static int raw_frame(const Mp4Track *t, const uint8_t *p, size_t len, uint8_t *out)
{
    int w = t->width, h = t->height;
    if (t->codec == FCC('R', 'G', 'B', ' ')) {
        int bpp = t->raw_bits / 8;
        size_t pitch = ((size_t)w * (size_t)bpp + 3) & ~(size_t)3;
        if (len < pitch * (size_t)h) { pitch = (size_t)w * (size_t)bpp; if (len < pitch * (size_t)h) return -1; }
        for (int y = 0; y < h; y++) {
            const uint8_t *s = p + pitch * (size_t)(t->top_down ? y : h - 1 - y);
            uint8_t *o = out + (size_t)y * (size_t)w * 4;
            for (int x = 0; x < w; x++, s += bpp, o += 4) {
                if (bpp >= 3) { o[0] = s[2]; o[1] = s[1]; o[2] = s[0]; }
                else if (bpp == 1) { const uint8_t *q = t->dsi ? t->dsi + s[0] * 4 : NULL; o[0] = q ? q[2] : s[0]; o[1] = q ? q[1] : s[0]; o[2] = q ? q[0] : s[0]; }
                else {
                    int v = s[0] | s[1] << 8, r, g, b = v & 31;
                    if (t->raw_565) { r = v >> 11 & 31; g = v >> 5 & 63; o[1] = (uint8_t)(g << 2 | g >> 4); }
                    else { r = v >> 10 & 31; g = v >> 5 & 31; o[1] = (uint8_t)(g << 3 | g >> 2); }
                    o[0] = (uint8_t)(r << 3 | r >> 2); o[2] = (uint8_t)(b << 3 | b >> 2);
                }
                o[3] = 255;
            }
        }
        return 0;
    }
    size_t cw = (size_t)(w + 1) / 2, chh = (size_t)(h + 1) / 2;
    if (t->codec == FCC('Y', 'U', 'Y', '2') || t->codec == FCC('U', 'Y', 'V', 'Y')) {
        int uy = t->codec == FCC('U', 'Y', 'V', 'Y');
        size_t pitch = cw * 4;
        if (len < pitch * (size_t)h) return -1;
        for (int y = 0; y < h; y++) {
            const uint8_t *s = p + pitch * (size_t)y;
            uint8_t *o = out + (size_t)y * (size_t)w * 4;
            for (int x = 0; x < w; x++) { const uint8_t *q = s + x / 2 * 4; yuv(o + x * 4, q[(x & 1) * 2 + uy], q[1 - uy], q[3 - uy]); }
        }
        return 0;
    }
    size_t ys = (size_t)w * (size_t)h;
    if (len < ys + 2 * cw * chh) return -1;
    int nv = t->codec == FCC('N', 'V', '1', '2');
    const uint8_t *u = p + ys, *v = u + cw * chh;
    if (t->codec == FCC('Y', 'V', '1', '2')) { const uint8_t *x = u; u = v; v = x; }
    for (int y = 0; y < h; y++) {
        uint8_t *o = out + (size_t)y * (size_t)w * 4;
        for (int x = 0; x < w; x++) {
            size_t c = (size_t)(y / 2) * cw + (size_t)(x / 2);
            yuv(o + x * 4, p[(size_t)y * (size_t)w + (size_t)x], nv ? p[ys + 2 * c] : u[c], nv ? p[ys + 2 * c + 1] : v[c]);
        }
    }
    return 0;
}

int swvideo_fill_cache(Mp4File *mf, VideoCache *vc, const uint8_t *need, volatile float *progress, volatile int *cancel, char *err, size_t errlen)
{
    Mp4Track *t = &mf->video;
    int w = t->width, h = t->height, n = (int)t->n, total = 0, done = 0, errors = 0, next[2] = { 0, vc->nfull }, kept = 0;
    uint32_t mx = 0;
    for (int k = 0; k < n; k++) if (need[k]) { total++; if (t->s[k].size > mx) mx = t->s[k].size; }
    uint8_t *raw = malloc((size_t)mx + 64), *rgba = calloc((size_t)w * (size_t)h, 4);
    uint8_t *scratch = malloc(downscale_scratch_size(w, h, vc->cache_w, vc->cache_h));
    if (!raw || !rgba || !scratch) { free(raw); free(rgba); free(scratch); snprintf(err, errlen, "out of memory"); return -1; }
    for (int k = 0; k < n && !*cancel; k++) {   /* every frame stands alone: file order = display order */
        if (!need[k]) continue;
        int low = (need[k] & NEED_LOW) != 0, slot = next[low];
        if (slot >= (low || vc->nimg < vc->nfull ? vc->nimg : vc->nfull)) continue;
        int dw = w, dh = h, r = mp4_read_sample(mf, t, (uint32_t)k, raw);
        if (r == 0) {
            memset(raw + t->s[k].size, 0, 64);
            r = t->codec == C_MJPG ? mjpeg_frame(raw, t->s[k].size, rgba, w, h, vc->cache_w, vc->cache_h, &dw, &dh) : raw_frame(t, raw, t->s[k].size, rgba);
        }
        done++;
        if (progress) *progress = (float)done / (float)total;
        if (r < 0) { if (errors++ < 8) LOG("swvideo: frame %d is damaged", k); continue; }
        downscale_rgba(rgba, w * 4, dw, dh, &vc->img[slot], 0, scratch);
        if (vc->imgq && vc->imgq[slot].data) downscale_rgba(rgba, w * 4, dw, dh, &vc->imgq[slot], 0, scratch);
        vc->slot[k] = slot; next[low]++; kept++;
    }
    free(raw); free(rgba); free(scratch);
    LOG("swvideo: %s: kept %d of %d needed frames (%d errors)", swvideo_name(t), kept, total, errors);
    if (!kept) { snprintf(err, errlen, "no frames could be decoded"); return -1; }
    return 0;
}
