/* avi.c - AVI demuxer. Fills the same tables as the MP4 one (mp4_open hands RIFF AVI files over), so the decoders, the
 * frame cache and the sound code don't know the difference. Portable C (stdio only).
 *  - index: OpenDML ('indx' -> 'ix##', files over 1 GB), else 'idx1', else a walk through the 'movi' lists
 *  - video: MPEG-4 Part 2 (Xvid, DivX 4+), Motion JPEG, H.264 (x264vfw), uncompressed RGB / YUV
 *  - audio: PCM, MP3, MS / IMA ADPCM */
#include "mp4.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#define FCC(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))
static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t le64(const uint8_t *p) { return (uint64_t)le32(p) | (uint64_t)le32(p + 4) << 32; }
static uint32_t cc(const uint8_t *p) { return FCC(p[0], p[1], p[2], p[3]); }

typedef struct { uint64_t off; uint32_t size; uint8_t key; } Chunk;
typedef struct { Chunk *c; uint32_t n, cap; } List;

typedef struct {
    uint32_t type;               /* 'vids' / 'auds' */
    uint32_t scale, rate, start;
    uint8_t *fmt; uint32_t fmt_len;
    uint8_t *indx; uint32_t indx_len;
    List l;
} Strm;

typedef struct {
    Mp4File *m;
    Strm s[16]; int ns;
    uint64_t movi[64], movi_end[64]; int nmovi;   /* first byte after the 'movi' fourcc */
    uint64_t idx1; uint32_t idx1_len;
    int nriff;
} Avi;

static int add(List *l, uint64_t off, uint32_t size, int key)
{
    if (l->n == l->cap) {
        uint32_t c = l->cap ? l->cap * 2 : 1024;
        Chunk *p = realloc(l->c, sizeof(Chunk) * c);
        if (!p) return -1;
        l->c = p; l->cap = c;
    }
    l->c[l->n++] = (Chunk){ off, size, (uint8_t)key };
    return 0;
}

static int rd(Mp4File *m, uint64_t off, void *b, size_t n)
{
    return off + n <= m->fsize && !mp4_seek(m, off) && fread(b, 1, n, m->f) == n ? 0 : -1;
}

static uint8_t *rd_alloc(Mp4File *m, uint64_t off, uint32_t n)
{
    if (!n || n > (64u << 20)) return NULL;
    uint8_t *p = malloc(n);
    if (p && rd(m, off, p, n) < 0) { free(p); p = NULL; }
    return p;
}

/* stream number of a data chunk id "NNxx" (-1: something else) */
static int stream_of(const uint8_t *id)
{
    int v = 0;
    for (int i = 0; i < 2; i++) {
        int c = tolower(id[i]);
        if (c >= '0' && c <= '9') v = v * 16 + c - '0';
        else if (c >= 'a' && c <= 'f') v = v * 16 + c - 'a' + 10;
        else return -1;
    }
    /* data only: db, dc, wb (and what odd writers use); not 'pc' palette changes, 'tx' text */
    int k = tolower(id[2]) << 8 | tolower(id[3]);
    return k == ('d' << 8 | 'b') || k == ('d' << 8 | 'c') || k == ('w' << 8 | 'b') || k == ('i' << 8 | 'v') ? v : -1;
}

static void walk(Avi *a, uint64_t off, uint64_t end, int depth, Strm *cur)
{
    Mp4File *m = a->m;
    uint8_t h[12];
    while (off + 8 <= end && !rd(m, off, h, 8)) {
        uint64_t size = le32(h + 4), body = off + 8;
        uint32_t id = cc(h);
        if (body + size > end) size = end - body;      /* cut-off file: what there is */
        if (id == FCC('R', 'I', 'F', 'F') || id == FCC('L', 'I', 'S', 'T')) {
            if (size >= 4 && !rd(m, body, h, 4)) {
                uint32_t t = cc(h);
                if (id == FCC('R', 'I', 'F', 'F')) a->nriff++;
                if (t == FCC('m', 'o', 'v', 'i')) {
                    /* writers that crashed leave size 0: then it runs to the end of the file */
                    if (size <= 4) size = end - body;
                    if (a->nmovi < 64) { a->movi[a->nmovi] = body + 4; a->movi_end[a->nmovi++] = body + size; }
                } else if (t == FCC('s', 't', 'r', 'l')) {
                    Strm *s = a->ns < 16 ? &a->s[a->ns++] : NULL;
                    if (s) walk(a, body + 4, body + size, depth + 1, s);
                } else if (depth < 6 && (t == FCC('A', 'V', 'I', ' ') || t == FCC('A', 'V', 'I', 'X') || t == FCC('h', 'd', 'r', 'l')))
                    walk(a, body + 4, body + size, depth + 1, NULL);
            }
        } else if (cur && id == FCC('s', 't', 'r', 'h') && size >= 36) {
            uint8_t b[36];
            if (!rd(m, body, b, 36)) { cur->type = cc(b); cur->scale = le32(b + 20); cur->rate = le32(b + 24); cur->start = le32(b + 28); }
        } else if (cur && id == FCC('s', 't', 'r', 'f') && !cur->fmt) {
            cur->fmt = rd_alloc(m, body, (uint32_t)size); cur->fmt_len = cur->fmt ? (uint32_t)size : 0;
        } else if (cur && id == FCC('i', 'n', 'd', 'x') && !cur->indx) {
            cur->indx = rd_alloc(m, body, (uint32_t)size); cur->indx_len = cur->indx ? (uint32_t)size : 0;
        } else if (id == FCC('i', 'd', 'x', '1') && !a->idx1) { a->idx1 = body; a->idx1_len = (uint32_t)size; }
        off = body + size + (size & 1);
    }
}

/* one OpenDML index of chunks (the part after the chunk header) */
static void std_index(Avi *a, Strm *s, const uint8_t *p, uint32_t len)
{
    if (len < 24 || p[3] != 1) return;
    uint32_t step = le16(p) * 4u, n = le32(p + 4);
    uint64_t base = le64(p + 12);
    if (step < 8) return;
    for (uint32_t i = 0; i < n && 24 + (uint64_t)(i + 1) * step <= len; i++) {
        const uint8_t *e = p + 24 + i * step;
        uint32_t sz = le32(e + 4);
        uint64_t off = base + le32(e);
        if (off + (sz & 0x7FFFFFFF) <= a->m->fsize) add(&s->l, off, sz & 0x7FFFFFFF, !(sz >> 31));
    }
}

static void odml_index(Avi *a, Strm *s)
{
    const uint8_t *p = s->indx;
    if (!p || s->indx_len < 24) return;
    if (p[3] == 1) { std_index(a, s, p, s->indx_len); return; }
    if (p[3] != 0) return;
    uint32_t n = le32(p + 4);
    for (uint32_t i = 0; i < n && 24 + (uint64_t)(i + 1) * 16 <= s->indx_len; i++) {
        const uint8_t *e = p + 24 + i * 16;
        uint64_t off = le64(e);
        uint32_t sz = le32(e + 8);
        uint8_t *x = off && sz > 8 ? rd_alloc(a->m, off, sz) : NULL;
        if (x) std_index(a, s, x + 8, sz - 8);
        free(x);
    }
}

static void idx1_index(Avi *a)
{
    uint8_t *x = a->nmovi ? rd_alloc(a->m, a->idx1, a->idx1_len & ~15u) : NULL;
    if (!x) return;
    uint32_t n = a->idx1_len / 16;
    /* offsets count from the 'movi' fourcc, or (some writers) from the start of the file: see where the first fits */
    uint64_t base = a->movi[0] - 4;
    for (uint32_t i = 0; i < n; i++) {
        uint8_t h[4];
        if (stream_of(x + 16 * i) < 0) continue;
        uint32_t o = le32(x + 16 * i + 8);
        if (rd(a->m, base + o, h, 4) || memcmp(h, x + 16 * i, 4)) {
            if (!rd(a->m, o, h, 4) && !memcmp(h, x + 16 * i, 4)) base = 0;
        }
        break;
    }
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *e = x + 16 * i;
        int k = stream_of(e);
        if (k < 0 || k >= a->ns) continue;
        uint64_t off = base + le32(e + 8) + 8;
        uint32_t sz = le32(e + 12);
        if (off + sz <= a->m->fsize) add(&a->s[k].l, off, sz, (le32(e + 4) & 0x10) != 0);
    }
    free(x);
}

static void scan_movi(Avi *a, uint64_t off, uint64_t end, int depth)
{
    uint8_t h[8];
    while (off + 8 <= end && !rd(a->m, off, h, 8)) {
        uint32_t sz = le32(h + 4);
        if (cc(h) == FCC('L', 'I', 'S', 'T')) {   /* 'rec ' groups */
            uint64_t e = off + 8 + sz;
            if (depth < 2) scan_movi(a, off + 12, e < end ? e : end, depth + 1);
        } else {
            int k = stream_of(h);
            if (k < 0) {
                int ok = 1;   /* index, junk, palette... any readable id; else the data is broken from here */
                for (int i = 0; i < 4; i++) if (h[i] < 32 || h[i] > 126) ok = 0;
                if (!ok) return;
            } else if (off + 8 + sz > end) return;
            else if (k < a->ns) add(&a->s[k].l, off + 8, sz, 1);
        }
        off += 8 + (uint64_t)sz + (sz & 1);
    }
}

/* ------------------------------------------------------------------ video */

static int in_list(uint32_t c, const char *l)
{
    for (; *l; l += 4) if (c == cc((const uint8_t *)l)) return 1;
    return 0;
}

static int push(Mp4Track *t, uint32_t *cap, uint64_t off, uint32_t size, int64_t slot, int64_t step, int key)
{
    if (t->n == *cap) {
        uint32_t c = *cap ? *cap * 2 : 1024;
        Mp4Sample *p = realloc(t->s, sizeof(Mp4Sample) * c);
        if (!p) return -1;
        t->s = p; *cap = c;
    }
    t->s[t->n++] = (Mp4Sample){ off, size, slot * step, slot * step, (uint8_t)key };
    return 0;
}

/* next MPEG-4 VOP start code (00 00 01 B6) from q; n if none */
static uint32_t next_vop(const uint8_t *p, uint32_t n, uint32_t q)
{
    for (; q + 5 <= n; q++) if (!p[q] && !p[q + 1] && p[q + 2] == 1 && p[q + 3] == 0xB6) return q;
    return n;
}

/* MPEG-4 Part 2: AVI has no display times. With B-frames, chunk order is decode order: a reference picture is shown when
 * the next reference comes, B pictures right away. "Packed" streams (DivX, Xvid's default) put a reference and its first
 * B picture in one chunk and an empty picture in a later one, which is dropped. An empty picture anywhere else (and an
 * empty chunk) repeats the one before: its time passes, nothing is stored. */
static int build_mpeg4(Avi *a, Strm *s, Mp4Track *t)
{
    Mp4File *m = a->m;
    uint32_t cap = 0, bcap = 0;
    uint8_t *b = NULL;
    int64_t slot = s->start;
    int extra = 0, packed = 0;
    int anchor = -1;    /* sample waiting for its display time */
#define SHOW(i) (t->s[i].cts = slot++ * (int64_t)t->sample_step)
    for (uint32_t i = 0; i < s->l.n; i++) {
        Chunk *c = &s->l.c[i];
        if (!c->size) { if (extra) extra--; else { if (anchor >= 0) SHOW(anchor); anchor = -1; slot++; } continue; }
        /* the whole chunk while looking for a packed stream or the headers, else just its beginning */
        uint32_t want = packed || i < 60 || c->size < 512 ? c->size : 512;
        if (want > bcap) { free(b); bcap = want + 4096; b = malloc(bcap); if (!b) return -1; }
        if (rd(m, c->off, b, want)) continue;
        uint32_t v = next_vop(b, want, 0);
        if (v == want) {
            if (want < c->size) { if (push(t, &cap, c->off, c->size, 0, 1, c->key)) break; if (anchor >= 0) SHOW(anchor); anchor = (int)t->n - 1; }
            continue;
        }
        if (!t->dsi && v > 8) {   /* VOS / VOL headers, for keyframes that come without them */
            t->dsi = malloc(v);
            if (t->dsi) { memcpy(t->dsi, b, v); t->dsi_len = (int)v; }
        }
        uint32_t from = 0;
        int coded = 0;
        while (v < want) {
            uint32_t nx = want < c->size ? want : next_vop(b, want, v + 4);
            uint32_t end = nx >= want ? c->size : nx;
            if (end - v <= 10) {          /* not coded: a placeholder or a repeat */
                if (extra) extra--;
                else { if (anchor >= 0) SHOW(anchor); anchor = -1; slot++; }
            } else {
                int type = b[v + 4] >> 6;     /* 0 I, 1 P, 2 B, 3 S */
                if (push(t, &cap, c->off + from, end - from, 0, 1, type == 0)) break;
                if (++coded > 1) { extra++; packed = 1; }
                if (type == 2) SHOW(t->n - 1);
                else { if (anchor >= 0) SHOW(anchor); anchor = (int)t->n - 1; }
            }
            from = end; v = nx;
        }
    }
    if (anchor >= 0) SHOW(anchor);
#undef SHOW
    free(b);
    return 0;
}

static const char *video_track(Avi *a, Strm *s, Mp4Track *t)
{
    static char why[96];
    const uint8_t *f = s->fmt;
    if (!f || s->fmt_len < 40) return "AVI video without a format";
    int32_t h = (int32_t)le32(f + 8);
    uint32_t comp = le32(f + 16);
    int bits = le16(f + 14);
    t->width = (int32_t)le32(f + 4); t->height = h < 0 ? -h : h;
    t->top_down = h < 0;
    t->raw_bits = bits;
    char u[5] = { 0 };
    for (int i = 0; i < 4; i++) u[i] = (char)toupper(f[16 + i]);
    uint32_t c = cc((const uint8_t *)u);
    if (t->width <= 0 || t->height <= 0 || t->width > 4096 || t->height > 4096) return "AVI video with a bad size";
    if (comp == 0 || comp == 3 || in_list(c, "DIB RGB RAW ")) {
        if (bits != 8 && bits != 16 && bits != 24 && bits != 32) return "uncompressed AVI with an unusual bit depth";
        t->codec = FCC('R', 'G', 'B', ' ');
        if (comp == 3 && s->fmt_len >= 52 && bits == 16) t->raw_565 = le32(f + 44) == 0x7E0;
        if (bits == 8) {   /* palette: B, G, R, 0 */
            t->dsi = calloc(1, 1024);
            uint32_t hs = le32(f) >= 40 && le32(f) < s->fmt_len ? le32(f) : 40, n = s->fmt_len - hs;
            if (t->dsi) memcpy(t->dsi, f + hs, n < 1024 ? n : 1024);
            t->dsi_len = 1024;
        }
    } else if (in_list(c, "YUY2YUYVYUNV")) t->codec = FCC('Y', 'U', 'Y', '2');
    else if (in_list(c, "UYVYUYNVHDYC")) t->codec = FCC('U', 'Y', 'V', 'Y');
    else if (in_list(c, "I420IYUV")) t->codec = FCC('I', '4', '2', '0');
    else if (c == FCC('Y', 'V', '1', '2') || c == FCC('N', 'V', '1', '2')) t->codec = c;
    else if (in_list(c, "MJPGAVRNDMB1IJPGJPEGJPGLACDVSLMJCJPGQIVG")) t->codec = FCC('M', 'J', 'P', 'G');
    else if (in_list(c, "XVIDDIVXDX50FMP4MP4VMP4S3IV2BLZ0M4S2RMP4DXGMHDX4UMP4SEDGSMP4WV1FFFDSDM4VEM4AEPHV"))
        t->codec = FCC('m', 'p', '4', 'v');
    else if (in_list(c, "H264X264AVC1DAVCVSSH")) t->codec = FCC('a', 'v', 'c', '1');
    else {
        const char *nm = in_list(c, "DIV3DIV4DIV5DIV6MP43MP42MP41MPG4COL1AP41") ? "DivX 3 / MS-MPEG4" : in_list(c, "DVSDDVHDDVSLDV25DV50CDVC") ? "DV" : NULL;
        for (int i = 0; i < 4; i++) if (u[i] < 32 || u[i] > 126) u[i] = '?';
        snprintf(why, sizeof why, "AVI codec %s%s%s%s isn't supported", nm ? nm : u, nm ? " (" : "", nm ? u : "", nm ? ")" : "");
        return why;
    }
    t->timescale = s->rate ? s->rate : 25;
    t->sample_step = s->rate && s->scale ? s->scale : 1;
    t->full_range = t->matrix = -1;
    if (t->codec == FCC('m', 'p', '4', 'v')) {
        t->oti = 0x20;
        if (build_mpeg4(a, s, t) < 0) return "out of memory";
    } else {
        uint32_t cap = 0;
        int h264 = t->codec == FCC('a', 'v', 'c', '1');
        for (uint32_t i = 0; i < s->l.n; i++)   /* an empty chunk repeats the picture before: its time passes */
            if (s->l.c[i].size && push(t, &cap, s->l.c[i].off, s->l.c[i].size, (int64_t)s->start + i, t->sample_step, h264 ? s->l.c[i].key : 1)) return "out of memory";
        if (h264 && t->n) {
            t->s[0].sync = 1;
            t->decode_order = 1;     /* no display times: the pictures' own order (vdec.c) */
            uint32_t n = t->s[0].size < 65536 ? t->s[0].size : 65536;
            uint8_t *b = rd_alloc(a->m, t->s[0].offset, n);
            for (uint32_t q = 0; b && q + 5 < n; q++)
                if (!b[q] && !b[q + 1] && b[q + 2] == 1 && (b[q + 3] & 31) == 7) {
                    t->max_ref_frames = h264_sps_parse(b + q + 3, (int)(n - q - 3), &t->full_range, &t->matrix);
                    break;
                }
            free(b);
        }
    }
    if (!t->n) return "AVI without video frames";
    t->duration = t->s[t->n - 1].cts + t->sample_step;
    t->present = 1;
    return NULL;
}

/* ------------------------------------------------------------------ audio */

static const char *audio_track(Strm *s, Mp4Track *t)
{
    static char why[64];
    const uint8_t *f = s->fmt;
    if (!f || s->fmt_len < 14) return "AVI sound without a format";
    int tag = le16(f), block = le16(f + 12), bits = s->fmt_len >= 16 ? le16(f + 14) : 8;
    if (tag == 0xFFFE && s->fmt_len >= 26) tag = le16(f + 24);
    t->channels = le16(f + 2); t->sample_rate = (int)le32(f + 4);
    if (t->channels < 1 || t->sample_rate <= 0) return "AVI sound with a bad format";
    t->timescale = (uint32_t)t->sample_rate;
    t->block = block;
    if (tag == 1 || tag == 3) {
        t->codec = FCC('l', 'p', 'c', 'm');
        t->pcm_bits = bits; t->pcm_le = 1; t->pcm_float = tag == 3; t->pcm_unsigned = bits == 8;
        t->pcm_bpf = bits / 8 * t->channels;
        if (!t->pcm_bpf || (tag == 3 ? bits != 32 && bits != 64 : bits != 8 && bits != 16 && bits != 24 && bits != 32)) return "AVI sound with an unusual bit depth";
    } else if (tag == 0x55 || tag == 0x50) t->codec = FCC('m', 'p', '3', ' ');
    else if ((tag == 2 || tag == 0x11) && block > 0) t->codec = tag == 2 ? FCC('a', 'd', 'm', 's') : FCC('a', 'd', 'i', 'm');
    else { snprintf(why, sizeof why, "AVI sound format 0x%04X isn't supported", tag); return why; }
    uint32_t cap = 0;
    int64_t pos = 0;
    for (uint32_t i = 0; i < s->l.n; i++) {
        if (!s->l.c[i].size) continue;
        if (push(t, &cap, s->l.c[i].off, s->l.c[i].size, pos, 1, 1)) return "out of memory";
        pos += t->pcm_bpf ? s->l.c[i].size / (uint32_t)t->pcm_bpf : 0;
    }
    if (!t->n) return "AVI without sound data";
    t->duration = pos;
    t->present = 1;
    return NULL;
}

int avi_open(Mp4File *m)
{
    Avi *a = calloc(1, sizeof *a);
    if (!a) { snprintf(m->err, sizeof m->err, "out of memory"); return -1; }
    a->m = m;
    walk(a, 0, m->fsize, 0, NULL);
    int have = 0;
    for (int i = 0; i < a->ns; i++) { odml_index(a, &a->s[i]); have += a->s[i].l.n > 0; }
    if (!have && a->idx1 && a->nriff < 2) { idx1_index(a); for (int i = 0; i < a->ns; i++) have += a->s[i].l.n > 0; }
    if (!have) for (int k = 0; k < a->nmovi; k++) scan_movi(a, a->movi[k], a->movi_end[k], 0);
    const char *ev = NULL, *ea = NULL;
    for (int i = 0; i < a->ns; i++) {
        Strm *s = &a->s[i];
        if (s->type == FCC('v', 'i', 'd', 's') && !m->video.present && !ev) ev = video_track(a, s, &m->video);
        if (s->type == FCC('a', 'u', 'd', 's') && !m->audio.present && !ea) ea = audio_track(s, &m->audio);
    }
    for (int i = 0; i < a->ns; i++) { free(a->s[i].fmt); free(a->s[i].indx); free(a->s[i].l.c); }
    free(a);
    if (ev || ea) snprintf(m->err, sizeof m->err, "%s", ev ? ev : ea);
    if (m->video.present || m->audio.present) return 0;
    if (!m->err[0]) snprintf(m->err, sizeof m->err, "AVI without video or sound");
    return -1;
}
