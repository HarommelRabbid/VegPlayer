/* vdec.c - H.264 (sceAvcdec) and MPEG-4 Part 2 (sceM4vdec) through the Vita's hardware decoders into the frame cache.
 *
 * sceM4vdec isn't in any SDK header; its interface, from the kernel side (SceAvcodec) and probing on hardware:
 *  - codec type 0x1002; the library is set up with sceVideodecInitLibraryInternal (the public call only takes AVC),
 *    same 0x14-byte struct as AVC's {size, width, height, refs, streams}: width 64..1280, height 64..720, streams <= 4
 *  - the decoder query/create struct is AVC's {width, height, x} but x is the largest access unit in bytes,
 *    2048..0x17C000 (not a reference count); width and height multiples of 16, within the library's
 *  - control, access unit and picture structs as AVC's (same sizes copied in and out by the kernel).
 *
 * Only the frames the project actually shows are kept (Sparta remixes reuse a few seconds of a source thousands
 * of times), so playback never has to seek a decoder: every visible frame is already a GPU texture.
 * Frames come out in display order; each access unit carries its display index as PTS. */
#include "common.h"
#include "media.h"
#include "framesel.h"
#include "mp4.h"
#include "shrink.h"

#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <psp2/kernel/clib.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/sysmodule.h>
#include <psp2/videodec.h>

/* in the SceVideodec stub but not in vita-headers' videodec.h */
int sceAvcdecDecodeStop(const SceAvcdecCtrl *decoder, SceAvcdecArrayPicture *array_picture);
/* MPEG-4 Part 2: prototypes modelled on the AVC twins */
int sceM4vdecQueryDecoderMemSize(uint32_t type, const SceAvcdecQueryDecoderInfo *q, SceAvcdecDecoderInfo *info);
int sceM4vdecCreateDecoder(uint32_t type, SceAvcdecCtrl *ctrl, const SceAvcdecQueryDecoderInfo *q);
int sceM4vdecDeleteDecoder(SceAvcdecCtrl *ctrl);
int sceM4vdecDecode(const SceAvcdecCtrl *ctrl, const SceAvcdecAu *au, SceAvcdecArrayPicture *pics);
int sceM4vdecDecodeStop(const SceAvcdecCtrl *ctrl, SceAvcdecArrayPicture *pics);
#define TYPE_M4V 0x1002u

typedef struct {
    const char *name;
    uint32_t type;
    int (*del)(SceAvcdecCtrl *);
    int (*decode)(const SceAvcdecCtrl *, const SceAvcdecAu *, SceAvcdecArrayPicture *);
    int (*stop)(const SceAvcdecCtrl *, SceAvcdecArrayPicture *);
} Codec;
static const Codec AVC = { "H.264", SCE_VIDEODEC_TYPE_HW_AVCDEC, sceAvcdecDeleteDecoder, sceAvcdecDecode, sceAvcdecDecodeStop };
static const Codec M4V = { "MPEG-4", TYPE_M4V, sceM4vdecDeleteDecoder, sceM4vdecDecode, sceM4vdecDecodeStop };

#define ALIGN16(x) (((x) + 15) & ~15)
#define ALIGN_MB(x) (((x) + 0xFFFFF) & ~0xFFFFF)

static int g_vdec_inited;
static int g_max_w, g_max_h, g_max_refs;
/* decoder work memory and the output picture are reserved once, for the largest source, before the frame-cache
 * arenas take what is left of the RAM */
static SceUID g_dec_mem = -1, g_pic_mem = -1;
static void *g_dec_base; static uint8_t *g_pic_base;
static size_t g_dec_size;

/* decoder memory: from the 26 MB contiguous pool, or from video memory when that is short. The decoder library itself
 * can only use the pool, and so does a screen recorder running next to the app; the decoder takes its pictures from
 * either (its own default is video memory). The frame buffer must be aligned to 1 MB. */
static SceUID dec_mem_alloc(const char *name, size_t size)
{
    SceUID uid = sceKernelAllocMemBlock(name, SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW, size, NULL);
    if (uid >= 0) return uid;
    SceKernelAllocMemBlockOpt opt;
    memset(&opt, 0, sizeof opt);
    opt.size = sizeof opt;
    opt.attr = 4;   /* has an alignment */
    opt.alignment = 1u << 20;
    SceUID v = sceKernelAllocMemBlock(name, SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, size, &opt);
    LOG("vdec: %s: %u KB: contiguous pool 0x%08X, video memory %s0x%08X", name, (unsigned)(size >> 10), (unsigned)uid,
        v < 0 ? "too: " : "used: ", (unsigned)v);
    return v;
}

static int g_m4v_inited;

/* the MPEG-4 library set-up: the public sceVideodecInitLibrary refuses type 0x1002 (0x80620802), the Internal one
 * takes it */
/* (bound by symbol name: newer vita-headers declare it for AVC's struct only) */
int videodec_init_internal(uint32_t type, const void *init) __asm__("sceVideodecInitLibraryInternal");

static void m4v_lib_init(int w, int h)
{
    uint32_t v[8] = { 0x14, (uint32_t)ALIGN16(w), (uint32_t)ALIGN16(h), 2, 1 };
    int r = videodec_init_internal(TYPE_M4V, v);
    if (r < 0) LOG("vdec: MPEG-4 library set-up (%ux%u) failed: 0x%08X", (unsigned)v[1], (unsigned)v[2], (unsigned)r);
    if (r >= 0) g_m4v_inited = 1;
}

static int g_per_file;     /* the library is set up anew for each source (no size it takes holds them all) */

static void avc_lib_close(void)
{
    if (g_vdec_inited) sceVideodecTermLibrary(SCE_VIDEODEC_TYPE_HW_AVCDEC);
    g_vdec_inited = 0;
}

/* AVC library for pictures up to w x h with this many references. It takes 3600 macroblocks at most (1280x720,
 * 960x960, 832x1088), at most 1920 wide and 1088 high, and refuses more as an invalid parameter: measured by others over
 * every size with 5 references, and 1080x1080 is refused with 3 as well. */
static int avc_lib_open(int w, int h, int refs)
{
    SceVideodecQueryInitInfoHwAvcdec init;
    memset(&init, 0, sizeof init);
    init.size = sizeof init;
    init.horizontal = (uint32_t)ALIGN16(w);
    init.vertical = (uint32_t)ALIGN16(h);
    init.numOfRefFrames = (uint32_t)refs;
    init.numOfStreams = 1;
    int r = sceVideodecInitLibrary(SCE_VIDEODEC_TYPE_HW_AVCDEC, &init);
    if (r < 0) {
        SceKernelFreeMemorySizeInfo fm;
        memset(&fm, 0, sizeof fm);
        fm.size = sizeof fm;
        sceKernelGetFreeMemorySize(&fm);
        LOG("vdec: sceVideodecInitLibrary(%dx%d, refs %d) refused: 0x%08X (contiguous memory free: %d KB)", w, h, refs, r, fm.size_phycont >> 10);
        return r;
    }
    g_vdec_inited = 1;
    g_max_w = ALIGN16(w); g_max_h = ALIGN16(h); g_max_refs = refs;
    return 0;
}

/* work memory a decoder of the library's size needs */
static int avc_mem(size_t *out)
{
    SceAvcdecQueryDecoderInfo q;
    memset(&q, 0, sizeof q);
    q.horizontal = (uint32_t)g_max_w; q.vertical = (uint32_t)g_max_h; q.numOfRefFrames = (uint32_t)g_max_refs;
    SceAvcdecDecoderInfo info;
    memset(&info, 0, sizeof info);
    int r = sceAvcdecQueryDecoderMemSize(SCE_VIDEODEC_TYPE_HW_AVCDEC, &q, &info);
    if (r < 0) { LOG("vdec: size query failed 0x%08X", r); return r; }
    *out = ALIGN_MB(info.frameMemSize);
    return 0;
}

int vdec_global_init(VdecSource *v, int n)
{
    if (g_vdec_inited) return 0;
    sceSysmoduleLoadModule(SCE_SYSMODULE_AVCDEC);   /* not required on every firmware; harmless */
    int w = 0, h = 0, refs = 2, mw = 0, mh = 0;
    for (int i = 0; i < n; i++) {
        w = MAX(w, v[i].w); h = MAX(h, v[i].h);
        if (v[i].m4v) { mw = MAX(mw, v[i].w); mh = MAX(mh, v[i].h); }
        else refs = MAX(refs, MIN(v[i].refs + 1, 16));
        v[i].ok = 1;
    }
    size_t dec = 0, psz = 0;
    g_per_file = 0;
    int r = avc_lib_open(w, h, refs);
    if (r >= 0) {
        psz = ALIGN_MB((size_t)g_max_w * (size_t)g_max_h * 4);
        if ((r = avc_mem(&dec)) < 0) { vdec_global_term(); return r; }
    } else {
        /* no set-up for all of them: one for each, with a reference to spare or without */
        int good = 0;
        g_per_file = 1;
        for (int i = 0; i < n; i++) {
            size_t need = 0;
            int most = MIN(MAX(v[i].refs + 1, 2), 16), least = v[i].refs > 0 ? MIN(v[i].refs, 16) : 2;
            v[i].ok = 0;
            for (int k = most; k >= least && !v[i].ok; k--)
                if (avc_lib_open(v[i].w, v[i].h, k) >= 0) {
                    if (avc_mem(&need) >= 0) { v[i].ok = 1; v[i].lib_refs = k; }
                    avc_lib_close();
                }
            if (!v[i].ok) continue;
            good++;
            dec = MAX(dec, need);
            psz = MAX(psz, ALIGN_MB((size_t)ALIGN16(v[i].w) * (size_t)ALIGN16(v[i].h) * 4));
            LOG("vdec: %dx%d is set up on its own (%d refs, %u KB)", v[i].w, v[i].h, v[i].lib_refs, (unsigned)(need >> 10));
        }
        if (!good) return r;
    }
    g_dec_size = dec;
    g_dec_mem = dec_mem_alloc("vp_avcdec", g_dec_size);
    g_pic_mem = dec_mem_alloc("vp_avcpic", psz);
    if (g_dec_mem < 0 || g_pic_mem < 0) {
        LOG("vdec: no memory for the decoder (%u KB + %u KB)", (unsigned)(g_dec_size >> 10), (unsigned)(psz >> 10));
        vdec_global_term();
        for (int i = 0; i < n; i++) v[i].ok = 0;
        return -1;
    }
    sceKernelGetMemBlockBase(g_dec_mem, &g_dec_base);
    sceKernelGetMemBlockBase(g_pic_mem, (void **)&g_pic_base);
    if (!g_per_file) LOG("vdec: hardware AVC decoder ready (%dx%d, %d refs, %u KB)", g_max_w, g_max_h, g_max_refs, (unsigned)(g_dec_size >> 10));
    if (mw && !g_m4v_inited) m4v_lib_init(mw, mh);
    return 0;
}

/* before a source is decoded: the library set up for it, when each has its own */
int vdec_use(const VdecSource *v)
{
    if (!g_per_file) return 0;
    if (!v->ok) return -1;
    if (g_vdec_inited && g_max_w == ALIGN16(v->w) && g_max_h == ALIGN16(v->h) && g_max_refs == v->lib_refs) return 0;
    avc_lib_close();
    return avc_lib_open(v->w, v->h, v->lib_refs);
}

void vdec_global_term(void)
{
    if (g_dec_mem >= 0) sceKernelFreeMemBlock(g_dec_mem);
    if (g_pic_mem >= 0) sceKernelFreeMemBlock(g_pic_mem);
    g_dec_mem = g_pic_mem = -1;
    if (g_m4v_inited) sceVideodecTermLibrary(TYPE_M4V);
    g_m4v_inited = 0;
    avc_lib_close();
    g_per_file = 0;
}

typedef struct {
    const Codec *codec;
    SceAvcdecCtrl ctrl;
    SceUID m4v_mem;         /* MPEG-4: its own decoder memory */
    uint8_t *pic;           /* RGBA8888 output picture (contiguous pool or video memory, uncached) */
    int pitch, fw, fh;      /* picture buffer pitch / size in pixels */
    int created;
    int w, h, refs;
    int csc;                /* SCE_AVCDEC_CSC_COEFFICIENT_* for the RGBA output (0 = decoder default) */
} Dec;

static void dec_destroy(Dec *d)
{
    if (d->created) d->codec->del(&d->ctrl);
    d->created = 0;
    if (d->m4v_mem > 0) sceKernelFreeMemBlock(d->m4v_mem);
    d->m4v_mem = 0;
}

static int dec_create(Dec *d, const Codec *codec, int w, int h, int refs, char *err, size_t errlen)
{
    memset(d, 0, sizeof *d);
    d->codec = codec;
    if (g_dec_mem < 0) { snprintf(err, errlen, "hardware decoder not initialised"); return -1; }
    SceAvcdecQueryDecoderInfo q;
    memset(&q, 0, sizeof q);
    q.horizontal = (uint32_t)ALIGN16(w);
    q.vertical = (uint32_t)ALIGN16(h);
    q.numOfRefFrames = (uint32_t)refs;
    int r;
    if (codec == &M4V) {
        SceAvcdecDecoderInfo info;
        memset(&info, 0, sizeof info);
        r = sceM4vdecQueryDecoderMemSize(TYPE_M4V, &q, &info);
        if (r < 0) { snprintf(err, errlen, "MPEG-4 decoder size query failed (0x%08X)", r); return -1; }
        size_t sz = ALIGN_MB(info.frameMemSize);
        d->m4v_mem = dec_mem_alloc("vp_m4vdec", sz);
        if (d->m4v_mem < 0) { snprintf(err, errlen, "no contiguous memory for the MPEG-4 decoder (0x%08X)", d->m4v_mem); d->m4v_mem = 0; return -1; }
        void *base = NULL;
        sceKernelGetMemBlockBase(d->m4v_mem, &base);
        d->ctrl.frameBuf.pBuf = base;
        d->ctrl.frameBuf.size = (uint32_t)sz;
        r = sceM4vdecCreateDecoder(TYPE_M4V, &d->ctrl, &q);
    } else {
        d->ctrl.frameBuf.pBuf = g_dec_base;
        d->ctrl.frameBuf.size = (uint32_t)g_dec_size;
        r = sceAvcdecCreateDecoder(SCE_VIDEODEC_TYPE_HW_AVCDEC, &d->ctrl, &q);
    }
    if (r < 0) { snprintf(err, errlen, "%s decoder creation failed (0x%08X)", codec->name, r); dec_destroy(d); return -1; }
    d->created = 1;
    d->pitch = ALIGN16(w); d->fw = ALIGN16(w); d->fh = ALIGN16(h);
    d->pic = g_pic_base;
    d->w = w; d->h = h; d->refs = refs;
    return 0;
}

static void pic_setup(Dec *d, SceAvcdecPicture *pic, SceAvcdecPicture **pp, SceAvcdecArrayPicture *arr)
{
    memset(pic, 0, sizeof *pic);
    memset(arr, 0, sizeof *arr);
    /* MPEG-4's picture is the AVC frame description with a shorter info block: the kernel wants size 0x5C exactly
     * (else 0x8062090E, invalid argument size) and fills only that much */
    pic->size = d->codec == &M4V ? 0x5C : sizeof *pic;
    pic->frame.pixelType = SCE_AVCDEC_PIXELFORMAT_RGBA8888;
    pic->frame.framePitch = (uint32_t)d->pitch;
    pic->frame.frameWidth = (uint32_t)d->fw;
    pic->frame.frameHeight = (uint32_t)d->fh;
    pic->frame.opt.rgba.alpha = 0xFF;
    pic->frame.opt.rgba.cscCoefficient = (uint8_t)d->csc;
    pic->frame.pPicture[0] = d->pic;
    *pp = pic;
    arr->numOfElm = 1;
    arr->pPicture = pp;
}

typedef struct {
    VideoCache *vc;
    const uint8_t *need;
    int *pending; int npending;     /* display indices fed to the decoder, not yet output */
    int next_slot[2];               /* full-size frames, small ones */
    uint8_t *scratch;
    Shrink *shrink;                 /* does it on other cores, or NULL */
    uint64_t t_keep;                /* time spent handing frames over, us */
    int src_w, src_h;
    int produced;
    int by_order;                   /* the indices are only an order (H.264 in AVI): pictures take them as they come */
} Ctx;

static void pending_add(Ctx *c, int k)
{
    if (c->npending < 256) c->pending[c->npending++] = k;
}

/* a picture came out: figure out which display frame it is and keep it if needed */
static void got_picture(Ctx *c, Dec *d, const SceAvcdecPicture *pic)
{
    int k = -1, at = -1;
    uint32_t pts = pic->info.pts.lower;
    if (d->codec != &M4V && !c->by_order)   /* MPEG-4's info block isn't AVC's: its pictures are taken in display order (below) */
        for (int i = 0; i < c->npending; i++) if ((uint32_t)c->pending[i] == pts && pic->info.pts.upper == 0) { at = i; break; }
    if (at < 0) {   /* no usable PTS: pictures leave in display order, so it's the smallest pending index */
        for (int i = 0; i < c->npending; i++) if (at < 0 || c->pending[i] < c->pending[at]) at = i;
    }
    if (at < 0) return;
    k = c->pending[at];
    c->pending[at] = c->pending[--c->npending];
    VideoCache *vc = c->vc;
    if (k < 0 || k >= vc->nframes || !c->need[k] || vc->slot[k] >= 0) return;
    int low = (c->need[k] & NEED_LOW) != 0;
    if (c->next_slot[low] >= (low ? vc->nimg : MIN(vc->nfull, vc->nimg))) return;
    int s = c->next_slot[low]++;
    uint64_t t0 = time_us();
    GpuImage *q = vc->imgq && vc->imgq[s].data ? &vc->imgq[s] : NULL;
    if (c->shrink) shrink_put(c->shrink, d->pic, d->pitch * 4, &vc->img[s], q);
    else {
        downscale_rgba(d->pic, d->pitch * 4, c->src_w, c->src_h, &vc->img[s], 0, c->scratch);
        if (q) downscale_rgba(d->pic, d->pitch * 4, c->src_w, c->src_h, q, 0, c->scratch);
    }
    c->t_keep += time_us() - t0;
    vc->slot[k] = s;
    c->produced++;
}

/* end of a run of access units: get the pictures still held for reordering, then start a fresh decoder so the
 * next run can begin at any keyframe */
static void drain(Ctx *c, Dec *d)
{
    if (!d->created) return;
    for (int i = 0; i < 64; i++) {
        SceAvcdecPicture pic, *pp;
        SceAvcdecArrayPicture arr;
        pic_setup(d, &pic, &pp, &arr);
        int r = d->codec->stop(&d->ctrl, &arr);
        if (r < 0 || arr.numOfOutput == 0) break;
        got_picture(c, d, &pic);
    }
    c->npending = 0;
    int w = d->w, h = d->h, refs = d->refs;
    const Codec *codec = d->codec;
    int csc = d->csc;
    char err[96];
    dec_destroy(d);
    if (dec_create(d, codec, w, h, refs, err, sizeof err) < 0) LOG("vdec: re-create failed: %s", err);
    d->csc = csc;
}

int vdec_fill_cache(Mp4File *mf, VideoCache *vc, const uint8_t *need, volatile float *progress, volatile int *cancel, char *err, size_t errlen)
{
    Mp4Track *t = &mf->video;
    const Codec *codec = t->codec == 0x6D703476u ? &M4V : &AVC;   /* 'mp4v' */
    int w = t->width, h = t->height;
    if (w <= 0 || h <= 0) { snprintf(err, errlen, "bad video size"); return -1; }
    if (ALIGN16(w) > g_max_w || ALIGN16(h) > g_max_h) {
        snprintf(err, errlen, "%dx%d is above the hardware decoder's set-up size (%dx%d)", w, h, g_max_w, g_max_h);
        return -1;
    }
    /* display order <-> decode order */
    int n = (int)t->n;
    int *disp_of = malloc(sizeof(int) * (size_t)n), *samp_of = malloc(sizeof(int) * (size_t)n);
    int *pend = malloc(sizeof(int) * 256);
    uint8_t *es = memalign(64, 2u << 20);
    uint8_t *raw = malloc(2u << 20);
    Ctx c;
    memset(&c, 0, sizeof c);
    c.scratch = malloc(downscale_scratch_size(w, h, vc->cache_w, vc->cache_h));
    if (!disp_of || !samp_of || !pend || !es || !raw || !c.scratch) {
        free(disp_of); free(samp_of); free(pend); free(es); free(raw); free(c.scratch);
        snprintf(err, errlen, "out of memory");
        return -1;
    }
    /* display index = rank of cts; vc->pts already holds the sorted times, rebuild the mapping the same way */
    for (int i = 0; i < n; i++) samp_of[i] = i;
    for (int i = 1; i < n; i++) {   /* insertion sort by cts: input is nearly sorted */
        int x = samp_of[i], j = i - 1;
        while (j >= 0 && t->s[samp_of[j]].cts > t->s[x].cts) { samp_of[j + 1] = samp_of[j]; j--; }
        samp_of[j + 1] = x;
    }
    for (int k = 0; k < n; k++) disp_of[samp_of[k]] = k;

    int refs = t->max_ref_frames > 0 ? t->max_ref_frames + 1 : g_max_refs;
    if (refs > g_max_refs) refs = g_max_refs;
    if (codec == &M4V) {   /* "refs" is the largest access unit (the VOS/VOL headers + the biggest sample), 2 KB granules */
        uint32_t mx = 0;
        for (uint32_t i = 0; i < t->n; i++) if (t->s[i].size > mx) mx = t->s[i].size;
        mx += (uint32_t)(t->dsi_len > 0 ? t->dsi_len : 0) + 64;
        mx = (mx + 2047) & ~2047u;
        refs = (int)CLAMP(mx, 0x800u, 0x17C000u);
    }
    Dec d;
    if (dec_create(&d, codec, w, h, refs, err, errlen) < 0) {
        free(disp_of); free(samp_of); free(pend); free(es); free(raw); free(c.scratch);
        return -1;
    }
    /* H.264 colours: the stream's own signalling picks the RGB conversion (ITU-R BT.601 or BT.709, TV or full range);
     * unstated matrix: BT.709 from 720 lines up, BT.601 below (the usual convention). MPEG-4 keeps the decoder's
     * default, which already follows the stream. */
    if (codec == &AVC) {
        int m709 = t->matrix == 1 || (t->matrix != 5 && t->matrix != 6 && h >= 720);
        int full = t->full_range == 1;
        d.csc = m709 ? (full ? 4 : 2) : (full ? 3 : 1);   /* ITU709_FULL / ITU709 / ITU601_FULL / ITU601 */
        LOG("vdec: H.264 %dx%d colours: %s, %s range (stream: matrix %d, full range %d)", w, h, m709 ? "BT.709" : "BT.601",
            full ? "full" : "TV", t->matrix, t->full_range);
    }
    c.by_order = t->decode_order;
    c.next_slot[1] = vc->nfull;
    c.vc = vc; c.need = need; c.pending = pend; c.src_w = w; c.src_h = h;

    int total_need = 0;
    for (int k = 0; k < n; k++) total_need += need[k] ? 1 : 0;
    int pos = -1;          /* next sample to feed (decode order), -1 = not started */
    int errors = 0, result = 0, fed = 0;
    uint64_t t_start = time_us(), t_dec = 0;
    c.shrink = shrink_new(w, h, vc->cache_w, vc->cache_h);
    while (!*cancel) {
        /* next wanted frame */
        int kt = -1;
        for (int k = 0; k < n; k++) if (need[k] && vc->slot[k] < 0 && !(need[k] & 2)) { kt = k; break; }
        if (kt < 0) break;
        int st = samp_of[kt];
        int sync = st;
        while (sync > 0 && !t->s[sync].sync) sync--;
        if (pos < 0 || sync > pos || st < pos - 64) {   /* jump to the GOP that holds it */
            if (pos >= 0) drain(&c, &d);
            pos = sync;
        }
        /* decode until the wanted frame has come out (or the GOP ran out) */
        int fed_target = 0;
        while (pos < n && !*cancel) {
            if (t->s[pos].size > (2u << 20) - 1024) { pos++; continue; }
            if (mp4_read_sample(mf, t, (uint32_t)pos, raw) < 0) { errors++; pos++; continue; }
            int len;
            if (codec == &M4V) {   /* elementary stream as is; the VOS/VOL headers (esds) before each keyframe */
                uint32_t hl = t->s[pos].sync && t->dsi_len > 0 ? (uint32_t)t->dsi_len : 0;
                if (t->s[pos].size > 4 && !raw[0] && !raw[1] && raw[2] == 1 && (raw[3] == 0xB0 || raw[3] < 0x30)) hl = 0;   /* has them */
                if (hl + t->s[pos].size > (2u << 20)) { pos++; continue; }
                if (hl) memcpy(es, t->dsi, hl);
                memcpy(es + hl, raw, t->s[pos].size);
                len = (int)(hl + t->s[pos].size);
            } else if (!t->nal_len) {   /* AVI: a byte stream already */
                len = (int)t->s[pos].size;
                memcpy(es, raw, (size_t)len);
            } else len = mp4_avcc_to_annexb(t, raw, t->s[pos].size, es, 2u << 20, t->s[pos].sync);
            if (len <= 0) { pos++; continue; }
            SceAvcdecAu au;
            memset(&au, 0, sizeof au);
            au.pts.upper = 0; au.pts.lower = (uint32_t)disp_of[pos];
            au.dts.upper = 0xFFFFFFFF; au.dts.lower = 0xFFFFFFFF;
            au.es.pBuf = es; au.es.size = (uint32_t)len;
            SceAvcdecPicture pic, *pp;
            SceAvcdecArrayPicture arr;
            pic_setup(&d, &pic, &pp, &arr);
            pending_add(&c, disp_of[pos]);
            uint64_t t0 = time_us();
            int r = codec->decode(&d.ctrl, &au, &arr);
            t_dec += time_us() - t0;
            fed++;
            if (r < 0) {
                errors++;
                if (errors < 8) LOG("vdec: %s decode error 0x%08X at sample %d", codec->name, r, pos);
                c.npending--;   /* this AU produced nothing and never will */
            } else if (arr.numOfOutput) got_picture(&c, &d, &pic);
            if (pos == st) fed_target = 1;
            pos++;
            if (vc->slot[kt] >= 0) break;
            /* the target was fed a while ago and still nothing: give up on it (reordering never exceeds 16) */
            if (fed_target && pos > st + 20) break;
            if (pos < n && t->s[pos].sync && pos > st) break;   /* next GOP: drain decides */
        }
        if (vc->slot[kt] < 0) {
            drain(&c, &d);
            pos = -1;
            if (vc->slot[kt] < 0) ((uint8_t *)need)[kt] |= 2;   /* mark as failed so we don't loop */
        }
        if (progress) *progress = total_need ? (float)c.produced / (float)total_need : 1.0f;
        if (errors > 200) { snprintf(err, errlen, "too many decode errors"); result = -1; break; }
    }
    drain(&c, &d);
    dec_destroy(&d);
    shrink_free(c.shrink);
    LOG("vdec: %s: kept %d of %d needed frames (%d errors) in %.1f s: %d frames decoded in %.1f s, %.1f s to hand them over%s", codec->name, c.produced,
        total_need, errors, (double)(time_us() - t_start) / 1e6, fed, (double)t_dec / 1e6, (double)c.t_keep / 1e6, c.shrink ? "" : " (on one core)");
    free(disp_of); free(samp_of); free(pend); free(es); free(raw); free(c.scratch);
    if (!c.produced && result == 0) { snprintf(err, errlen, "no frames could be decoded"); result = -1; }
    return result;
}
