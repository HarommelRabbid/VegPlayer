/* veg.c - Vegas Pro .veg project reader. See veg.h.
 *
 * File layout: Wave64-style chunks (16-byte GUID + 64-bit size, 8-byte aligned) nested in "riff"/"list"
 * chunks (a list carries a 16-byte type GUID after its header). The project looks like this:
 *
 *   list 4d6c0748  track
 *     4d6c0749       track header (u32 @0x0c: 3 = video, 2 = audio)
 *     list 4d6c0749  events
 *       list 4d6c074a  event
 *         168d206a       event (start, length, rate, kind, level, fades)
 *         168d206d       take (in-point, media id, name)
 *         884bacff       Pan/Crop keyframes ("POSK")
 *         list 1af0e4e4  -> 1af0e4e6 video effect (legacy DXT or OFX)
 *         list d54ad82a  -> d54ad82a audio time stretch / pitch
 *         list b66a95ce  -> b66a95ce audio DirectX plug-in chain
 *     list 69d46c28 -> 69d46c29  video track compositing (Level @0x68)
 *     list 69d46c26 -> 69d46c27  audio track settings (volume @0x0c)
 *     list d24df987 -> cd6915d8  track motion
 *   list b28f2d5b -> b28f2d5d   media pool entries (id @0x3c, UTF-16 path @0x60)
 *   b28f2d5a                    project settings (sample rate @0x0c, fps @0x10, frame size)
 */
#include "veg.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ helpers */

static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | (uint64_t)rd32(p + 4) << 32; }
static double rdd(const uint8_t *p) { uint64_t v = rd64(p); double d; memcpy(&d, &v, 8); return d; }
static float rdf(const uint8_t *p) { uint32_t v = rd32(p); float f; memcpy(&f, &v, 4); return f; }

/* GUID as text, the way Python's uuid.UUID(bytes_le=...) prints it */
static void guid_str(const uint8_t *b, char out[37])
{
    static const char hx[] = "0123456789abcdef";
    static const int order[16] = { 3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15 };
    int o = 0;
    for (int i = 0; i < 16; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10) out[o++] = '-';
        out[o++] = hx[b[order[i]] >> 4];
        out[o++] = hx[b[order[i]] & 15];
    }
    out[o] = 0;
}

static const uint8_t *mem_find(const uint8_t *h, size_t hn, const void *needle, size_t nn)
{
    const uint8_t *n = needle;
    if (nn == 0 || hn < nn) return NULL;
    for (size_t i = 0; i + nn <= hn; i++)
        if (h[i] == n[0] && !memcmp(h + i, n, nn)) return h + i;
    return NULL;
}

static void put_utf8(char *out, size_t outsz, size_t *o, uint32_t c)
{
    char b[4]; int k;
    if (c < 0x80) { b[0] = (char)c; k = 1; }
    else if (c < 0x800) { b[0] = (char)(0xC0 | c >> 6); b[1] = (char)(0x80 | (c & 63)); k = 2; }
    else if (c < 0x10000) { b[0] = (char)(0xE0 | c >> 12); b[1] = (char)(0x80 | ((c >> 6) & 63)); b[2] = (char)(0x80 | (c & 63)); k = 3; }
    else { b[0] = (char)(0xF0 | c >> 18); b[1] = (char)(0x80 | ((c >> 12) & 63)); b[2] = (char)(0x80 | ((c >> 6) & 63)); b[3] = (char)(0x80 | (c & 63)); k = 4; }
    if (*o + (size_t)k + 1 > outsz) return;
    memcpy(out + *o, b, (size_t)k);
    *o += (size_t)k;
}

/* UTF-16LE (until NUL or nbytes) -> UTF-8 */
static void u16_utf8(const uint8_t *p, size_t nbytes, char *out, size_t outsz)
{
    size_t o = 0;
    for (size_t i = 0; i + 1 < nbytes; i += 2) {
        uint32_t c = (uint32_t)p[i] | (uint32_t)p[i + 1] << 8;
        if (c == 0) break;
        if (c >= 0xD800 && c < 0xDC00 && i + 3 < nbytes) {
            uint32_t d = (uint32_t)p[i + 2] | (uint32_t)p[i + 3] << 8;
            if (d >= 0xDC00 && d < 0xE000) { c = 0x10000 + ((c - 0xD800) << 10) + (d - 0xDC00); i += 2; }
            else continue;
        } else if (c >= 0xD800 && c < 0xE000) continue;
        put_utf8(out, outsz, &o, c);
    }
    out[o] = 0;
}

static void trim(char *s)
{
    size_t n = strlen(s), i = 0;
    while (n && isspace((unsigned char)s[n - 1])) s[--n] = 0;
    while (s[i] && isspace((unsigned char)s[i])) i++;
    if (i) memmove(s, s + i, strlen(s + i) + 1);
}

static int ci_contains(const char *h, const char *n)
{
    size_t nl = strlen(n);
    for (; *h; h++) {
        size_t k = 0;
        while (k < nl && h[k] && tolower((unsigned char)h[k]) == tolower((unsigned char)n[k])) k++;
        if (k == nl) return 1;
    }
    return 0;
}

static const char *ci_find(const char *h, const char *n)
{
    size_t nl = strlen(n);
    for (; *h; h++) {
        size_t k = 0;
        while (k < nl && h[k] && tolower((unsigned char)h[k]) == tolower((unsigned char)n[k])) k++;
        if (k == nl) return h;
    }
    return NULL;
}

const char *veg_basename(const char *path)
{
    const char *a = strrchr(path, '\\'), *b = strrchr(path, '/');
    const char *s = a > b ? a : b;
    return s ? s + 1 : path;
}

const char *veg_ext(const char *path)
{
    const char *b = veg_basename(path), *d = strrchr(b, '.');
    return (d && d != b) ? d : "";
}

#define GROW(arr, n, cap) do { if ((n) >= (cap)) { (cap) = (cap) ? (cap) * 2 : 16; \
    void *np_ = realloc((arr), sizeof(*(arr)) * (size_t)(cap)); if (!np_) return -1; (arr) = np_; } } while (0)

/* ------------------------------------------------------------------ GUIDs */

#define G_EVENT_LIST "4d6c074a-2316-11d2-86b0-00c04f8edb8a"
#define G_EVENT      "168d206a-2321-11d2-86b0-00c04f8edb8a"
#define G_TAKE       "168d206d-2321-11d2-86b0-00c04f8edb8a"
#define G_TRACK_HDR  "4d6c0749-2316-11d2-86b0-00c04f8edb8a"
#define G_MEDIA      "b28f2d5d-230f-11d2-86af-00c04f8edb8a"
#define G_PROJECT    "b28f2d5a"
#define G_PANCROP    "884bacff"
#define G_VFX        "1af0e4e6"
#define G_STRETCH    "d54ad82a"
#define G_AFX_CHAIN  "b66a95ce"
#define G_COMP       "69d46c29"
#define G_ACOMP      "69d46c27"   /* audio track settings: volume (float, linear) @0x0c */
#define G_TRACKMOTION "cd6915d8"
#define G_PARENT_MOTION "b12f5229"
static void track_motion_fx(const uint8_t *b, size_t bl, VegTrack *t);
static int tm_keys(const uint8_t *b, size_t bl, VegTmKey **keys, int *nkeys);
static double tm_base_of(const uint8_t *b);
#define G_TRACKFX    "f79298f4"   /* audio track FX chain (Track Noise Gate/EQ/Compressor + inserted plug-ins) */

typedef struct { char name[64]; double v[4]; int nv; int nk; float kt[8], kv[8]; int ki[8]; const uint8_t *raw; uint32_t rlen; } OfxParam;
static int ofx_params(const uint8_t *b, size_t bl, char *id, size_t idsz, OfxParam *out, int maxp);
static const OfxParam *ofx_find(const OfxParam *ps, int n, const char *name);
static double ofx_get(const OfxParam *ps, int n, const char *name, double dflt);
/* a2fc1a41-01f6-460e-ae5a-2be4af57b92e as stored */
static const uint8_t OFX_WRAP[16] = { 0x41,0x1a,0xfc,0xa2,0xf6,0x01,0x0e,0x46,0xae,0x5a,0x2b,0xe4,0xaf,0x57,0xb9,0x2e };
static const uint8_t SOLID_GEN[16] = { 0xfc,0x0d,0xdd,0xd9,0x4f,0x27,0xa7,0x45,0xb8,0x74,0x3d,0x2b,0xcf,0xa6,0x1f,0xe9 };
static const uint8_t TEXT_GEN[16]  = { 0x9d,0x78,0xe8,0x0f,0x47,0x0c,0x2a,0x44,0xaf,0xb0,0x0d,0xaf,0x97,0x66,0x93,0x17 };
static const uint8_t NOISE_NAME[6] = { 0xce,0x30,0xa4,0x30,0xba,0x30 };            /* "ノイズ" UTF-16LE */
static const uint8_t MEDIA_ID_MARK[8] = { 0xff,0xff,0xff,0xff,0,0,0,0 };
static const uint8_t PRESET_MARK[12] = { 0x0b,0,0,0, 0x06,0x01,0,0, 0x01,0,0,0 };

#define FX_BW_GUID     "e87674d5-e8f2-11d1-9aa9-00a0c99b12c5"   /* Sony Black and White (DXT) */
#define FX_INVERT_GUID "c3062be7-e69d-11d1-9aa9-00a0c99b12c5"   /* Sony Invert (DXT) */
#define FX_OFX_GUID    "a2fc1a41-01f6-460e-ae5a-2be4af57b92e"   /* OFX host wrapper: the effect is named by an Svfx id */
#define FX_CHANBLEND_GUID "0bc15b73-83b9-11d4-9f67-00485481bd31" /* Sony Channel Blend (DXT) */
#define FX_GRADMAP_GUID   "300f2f5f-d7c7-48be-b796-90fc740b654e" /* Sony Gradient Map (DXT) */
#define FX_LINBLUR_GUID   "8dbe8301-d9a5-4fd5-8901-1d8bf4d3a6c0" /* Sony Linear Blur (DXT, Vegas 8) */
#define FX_HSL_GUID       "b432972d-e08d-11d2-bf8a-006097c9ebf7" /* Sony HSL Adjust (DXT, up to Vegas 10; OFX from 11) */
#define FX_THRESH_GUID    "c3062be8-e69d-11d1-9aa9-00a0c99b12c5" /* Sony Threshold (DXT) */
#define FX_DEFORM_GUID    "f4205ab4-e8c1-468f-9ad2-4feb8df04538" /* Sony Deform (DXT) */
#define FX_SWIRL_GUID     "b3a8c4cf-e5ad-4b2f-a603-2f0fcb3b546e" /* Sony Swirl (DXT) */
#define FX_WAVE_GUID      "ec1a2314-0c38-11d2-9aac-00a0c99b12c5" /* Sony Wave (DXT) */
#define FX_PINCH_GUID     "c8e20570-4059-4edf-9cae-eef966df3b19" /* Sony Pinch/Punch (DXT) */
#define FX_COOKIE_GUID    "d76643c7-95bd-4519-9718-4115c692ea7d" /* Sony Cookie Cutter (DXT, up to Vegas 10) */
#define FX_GBLUR_GUID     "1485b954-eb62-11d1-9aa9-00a0c99b12c5" /* Sony Gaussian Blur (DXT, up to Vegas 10) */
#define FX_TVSIM_GUID     "b892d510-9487-4022-b261-738123b55e47" /* Sony TV Simulator (DXT) */
#define AFX_PITCH_GUID "ed1b4100-93be-11d0-aebc-00a0c9053912"   /* Sony Pitch Shift (DirectX) */
#define AFX_REVERB_GUID "607682e0-6e21-11d0-aebc-00a0c9053912"  /* Sony Reverb (DirectX) */

/* ------------------------------------------------------------------ chunk iteration */

typedef struct { size_t off, sz; int islist; char g[37]; size_t body, blen; } Chunk;

/* next chunk in [*pos, end). For lists g is the list *type* and body points at the children. */
static int next_chunk(const uint8_t *d, size_t *pos, size_t end, Chunk *c)
{
    size_t off = *pos;
    if (off + 24 > end) return 0;
    uint64_t sz = rd64(d + off + 16);
    if (sz < 24 || sz > end - off) return 0;
    c->off = off;
    c->sz = (size_t)sz;
    c->islist = !memcmp(d + off, "riff", 4) || !memcmp(d + off, "list", 4);
    if (c->islist) {
        if (sz < 40) return 0;
        guid_str(d + off + 24, c->g);
        c->body = off + 40; c->blen = (size_t)sz - 40;
    } else {
        guid_str(d + off, c->g);
        c->body = off + 24; c->blen = (size_t)sz - 24;
    }
    *pos = off + (((size_t)sz + 7) & ~(size_t)7);
    return 1;
}

static int gpre(const Chunk *c, const char *prefix) { return !strncmp(c->g, prefix, strlen(prefix)); }

/* ------------------------------------------------------------------ parse state */

typedef struct {
    const uint8_t *d; size_t n;
    VegProject *p;
    int evcap, mcap;
    int cur;            /* event receiving sub-chunks, -1 if none */
    int track;          /* current track */
    int in_pmotion;     /* inside a track's Parent Motion list */
    char unk[1024];
} St;

static void note_unknown(St *s, const char *what)
{
    if (strstr(s->unk, what)) return;
    size_t l = strlen(s->unk);
    if (l + strlen(what) + 3 < sizeof s->unk) {
        if (l) strcat(s->unk, ", ");
        strcat(s->unk, what);
    }
}

/* ------------------------------------------------------------------ project settings & media */

static void parse_project(St *s, const uint8_t *b, size_t bl)
{
    VegProject *p = s->p;
    if (bl >= 16) { uint32_t sr = rd32(b + 0x0c); if (sr >= 8000 && sr <= 192000) p->sample_rate = (int)sr; }
    if (bl >= 24) { double f = rdd(b + 16); if (f >= 1 && f <= 240) p->fps = f; }
    for (size_t k = 0; bl > 12 && k < bl - 12; k += 2) {
        uint32_t w = rd32(b + k), h = rd32(b + k + 4), tag = rd32(b + k + 8);
        if (tag == 0x1c && w >= 16 && w <= 16384 && h >= 16 && h <= 16384 && !(w & 1) && !(h & 1)) { p->width = (int)w; p->height = (int)h; break; }
    }
    /* UTF-16 strings in the chunk: the project's save path (ends in .veg / .vf) and the editor's settings folder */
    for (size_t k = 0; k + 16 <= bl; k += 2) {
        /* a run of UTF-16 characters (any alphabet): no NULs, no control characters */
        size_t n = 0;
        while (k + n + 1 < bl && (b[k + n] | b[k + n + 1]) && !(b[k + n + 1] == 0 && b[k + n] < 0x20)) n += 2;
        if (n < 12) continue;
        char str[512];
        u16_utf8(b + k, n, str, sizeof str);
        size_t L = strlen(str);
        if (!p->saved_path[0] && L > 4 && (ci_contains(str + L - 4, ".veg") || ci_contains(str + L - 3, ".vf")) && strchr(str, '\\'))
            snprintf(p->saved_path, sizeof p->saved_path, "%s", str);
        const char *ad = ci_find(str, "\\AppData\\Local\\");
        if (!ad) ad = ci_find(str, "\\Application Data\\");
        if (!p->app_dir[0] && ad) {
            snprintf(p->app_dir, sizeof p->app_dir, "%s", str);
            /* "...\Local\[Sony\]<product>\<version>\" */
            const char *q = strchr(ad + 1, '\\');
            q = q ? strchr(q + 1, '\\') : NULL;   /* after "AppData\" "Local\" */
            if (q) {
                char rest[256];
                snprintf(rest, sizeof rest, "%s", q + 1);
                char *parts[4] = { 0 }; int np = 0;
                for (char *t = strtok(rest, "\\"); t && np < 4; t = strtok(NULL, "\\")) parts[np++] = t;
                int sony = np && !strcmp(parts[0], "Sony");   /* Sony era: "Sony\\Vegas Pro\\11.0" */
                int pi = sony || (np && !strcmp(parts[0], "MAGIX")) ? 1 : 0;
                if (np > pi + 1)
                    snprintf(p->app_name, sizeof p->app_name, "%s %s%s", parts[pi], parts[pi + 1], sony ? " (Sony)" : "");
                else if (np > pi) snprintf(p->app_name, sizeof p->app_name, "%s", parts[pi]);
            }
        }
        k += n - 2;   /* (the loop adds 2) */
    }
}

/* ------------------------------------------------------------------ text generators */

void veg_text_free(VegText *t) { if (t) { free(t->cp); free(t->style); free(t->align); free(t); } }

/* Windows-1252's own characters at 0x80..0x9f */
static const uint16_t CP1252[32] = {
    0x20AC, 0x81, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021, 0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0x8D, 0x017D, 0x8F,
    0x90, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014, 0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x9D, 0x017E, 0x0178 };

/* The RTF both generators store: fonts from the font table, then text with size, bold, italic, underline and alignment.
 * n UTF-16 or 8-bit characters. Returns 0 if there is any text. */
static int rtf_parse(const uint8_t *b, size_t n, int wide, VegText *t)
{
#define RC(i) ((i) < n ? (wide ? (uint32_t)(b[2 * (i)] | b[2 * (i) + 1] << 8) : (uint32_t)b[i]) : 0u)
    typedef struct { int font, half, bold, ital, ul, align, dest, uc; } RSt;   /* dest: 0 text, 1 font table, 2 ignored */
    enum { MAXF = 32, MAXD = 16 };
    static const RSt first = { 0, 24, 0, 0, 0, 0, 0, 1 };
    RSt sk[MAXD], c = first;
    char (*fn)[96] = calloc(MAXF, 96);
    int fnum[MAXF], nf = 0, d = 0, skip = 0, over = 0;
    size_t fo = 0;
    t->cp = malloc((n + 1) * 4); t->style = malloc(n + 1); t->align = malloc(n + 1);
    if (!fn || !t->cp || !t->style || !t->align) { free(fn); return -1; }
    for (size_t i = 0; i < n; ) {
        uint32_t ch = RC(i);
        if (!ch) break;
        i++;
        if (ch == '{') { if (d < MAXD) sk[d] = c; else over = 1; d++; continue; }
        if (ch == '}') { if (--d < 0) break; if (d < MAXD) c = sk[d]; if (d == 0) break; continue; }
        if (ch == '\r' || ch == '\n') continue;
        uint32_t out = 0;
        if (ch == '\\') {
            uint32_t k = RC(i);
            if (k == '\'') {
                int v = 0;
                for (int q = 1; q <= 2; q++) { uint32_t h = RC(i + (size_t)q); v = v * 16 + (h >= 'a' ? (int)h - 'a' + 10 : h >= 'A' ? (int)h - 'A' + 10 : (int)h - '0'); }
                i += 3;
                v &= 255;
                if (skip > 0) { skip--; continue; }
                out = v >= 0x80 && v < 0xA0 ? CP1252[v - 0x80] : (uint32_t)v;
            } else if ((k | 32) >= 'a' && (k | 32) <= 'z') {
                char w[24]; int wn = 0, has = 0, neg = 0; long v = 0;
                while ((RC(i) | 32) >= 'a' && (RC(i) | 32) <= 'z') { if (wn < 23) w[wn++] = (char)RC(i); i++; }
                w[wn] = 0;
                if (RC(i) == '-') { neg = 1; i++; }
                while (RC(i) >= '0' && RC(i) <= '9') { if (v < 1000000) v = v * 10 + (long)(RC(i) - '0'); has = 1; i++; }
                if (RC(i) == ' ') i++;
                if (neg) v = -v;
                int on = !has || v != 0;
                if (!strcmp(w, "fonttbl")) c.dest = 1;
                else if (!strcmp(w, "colortbl") || !strcmp(w, "stylesheet") || !strcmp(w, "info") || !strcmp(w, "pict") || !strcmp(w, "generator")) c.dest = 2;
                else if (!strcmp(w, "f")) { c.font = (int)v; if (c.dest == 1 && nf < MAXF) { fnum[nf++] = (int)v; fo = 0; } }
                else if (!strcmp(w, "fs")) c.half = v > 0 && v < 4000 ? (int)v : 24;
                else if (!strcmp(w, "b")) c.bold = on;
                else if (!strcmp(w, "i")) c.ital = on;
                else if (!strcmp(w, "ul")) c.ul = on;
                else if (!strcmp(w, "ulnone")) c.ul = 0;
                else if (!strcmp(w, "plain")) { c.bold = c.ital = c.ul = 0; c.half = 24; }
                else if (!strcmp(w, "ql") || !strcmp(w, "pard") || !strcmp(w, "qj")) c.align = 0;
                else if (!strcmp(w, "qc")) c.align = 1;
                else if (!strcmp(w, "qr")) c.align = 2;
                else if (!strcmp(w, "uc")) c.uc = v < 0 ? 0 : v > 8 ? 8 : (int)v;
                else if (!strcmp(w, "par") || !strcmp(w, "line")) out = '\n';
                else if (!strcmp(w, "tab")) out = ' ';
                else if (!strcmp(w, "emdash")) out = 0x2014;
                else if (!strcmp(w, "endash")) out = 0x2013;
                else if (!strcmp(w, "bullet")) out = 0x2022;
                else if (!strcmp(w, "lquote")) out = 0x2018;
                else if (!strcmp(w, "rquote")) out = 0x2019;
                else if (!strcmp(w, "ldblquote")) out = 0x201C;
                else if (!strcmp(w, "rdblquote")) out = 0x201D;
                else if (!strcmp(w, "u")) { out = (uint32_t)(v < 0 ? v + 65536 : v); skip = c.uc; }
                if (!out) continue;
            } else {
                i++;
                if (k == '*') { c.dest = 2; continue; }
                if (k == '~') out = 0xA0;
                else if (k == '\\' || k == '{' || k == '}') out = k;
                else continue;
            }
        } else {
            if (skip > 0) { skip--; continue; }
            out = ch < 0x100 && ch >= 0x80 && ch < 0xA0 ? CP1252[ch - 0x80] : ch;
        }
        if (c.dest == 1) {
            if (nf && out != ';' && fo + 5 < 96) { put_utf8(fn[nf - 1], 96, &fo, out); fn[nf - 1][fo] = 0; }
            continue;
        }
        if (c.dest) continue;
        if (out >= 0xDC00 && out < 0xE000 && t->n && t->cp[t->n - 1] >= 0xD800 && t->cp[t->n - 1] < 0xDC00) {
            t->cp[t->n - 1] = 0x10000 + ((t->cp[t->n - 1] - 0xD800) << 10) + (out - 0xDC00);   /* \u sends surrogate pairs */
            continue;
        }
        VegTextStyle st;
        memset(&st, 0, sizeof st);
        for (int k = 0; k < nf; k++) if (fnum[k] == c.font) snprintf(st.font, sizeof st.font, "%s", fn[k]);
        st.pt = (float)c.half * 0.5f; st.bold = c.bold; st.italic = c.ital; st.underline = c.ul;
        int si = 0;
        while (si < t->nst && (strcmp(t->st[si].font, st.font) || t->st[si].pt != st.pt || t->st[si].bold != st.bold ||
                               t->st[si].italic != st.italic || t->st[si].underline != st.underline)) si++;
        if (si == t->nst) { if (t->nst < VEG_TEXT_STYLES) t->st[t->nst++] = st; else si = VEG_TEXT_STYLES - 1; }
        t->cp[t->n] = out; t->style[t->n] = (uint8_t)si; t->align[t->n] = (uint8_t)c.align; t->n++;
    }
    (void)over;
    free(fn);
    while (t->n && t->cp[t->n - 1] == '\n') t->n--;   /* every paragraph, the last one too, ends with \par */
    for (int i = 0; i < t->n; i++) if (t->cp[i] > ' ') return 0;
    return -1;
#undef RC
}

static float unit(double v) { return (float)(v < 0 ? 0 : v > 1 ? 1 : v); }
static double sane(double v, double lo, double hi, double dflt) { return v >= lo && v <= hi ? v : dflt; }

static void ofx_rgba(const OfxParam *ps, int np, const char *name, float *out)
{
    const OfxParam *c = ofx_find(ps, np, name);
    if (c && c->nv >= 3) for (int k = 0; k < 4; k++) out[k] = k < c->nv ? unit(c->v[k]) : 1;
}

/* Titles & Text (VEGAS 11+): named OFX parameters. The size is checked on a VEGAS 11 render: a point is 4/3 of 1/270 of
 * the frame's height, the lines centred on Location; the outline on a VEGAS 20 screenshot. The shadow's units are guesses. */
static VegText *text_ofx(const uint8_t *b, size_t bl)
{
    const uint8_t *g = mem_find(b, bl, OFX_WRAP, 16);
    if (!g || g - b < 4) return NULL;
    size_t at = (size_t)(g - b) - 4;   /* the effect layout's offsets count from 4 bytes before the GUID */
    OfxParam *ps = calloc(40, sizeof *ps);
    VegText *t = calloc(1, sizeof *t);
    char id[200];
    int np = ps && t ? ofx_params(b + at, bl - at, id, sizeof id, ps, 40) : 0;
    const OfxParam *tx = NULL;
    for (int i = 0; i < np; i++) if (!strcmp(ps[i].name, "Text")) tx = &ps[i];
    /* u32 length in bytes, then the RTF in UTF-16 */
    if (!tx || tx->rlen < 8 || rtf_parse(tx->raw + 4, (rd32(tx->raw) < tx->rlen - 4 ? rd32(tx->raw) : tx->rlen - 4) / 2, 1, t) < 0) { free(ps); veg_text_free(t); return NULL; }
    double scale = sane(ofx_get(ps, np, "Scale", 1), 0, 100, 1);
    t->em = 4.0 / 3.0 / 270.0 * scale;
    const OfxParam *loc = ofx_find(ps, np, "Location");
    t->x = loc && loc->nv >= 2 ? sane(loc->v[0], -20, 20, 0.5) : 0.5;
    t->y = loc && loc->nv >= 2 ? 1.0 - sane(loc->v[1], -20, 20, 0.5) : 0.5;   /* OFX y points up */
    t->anchor = (int)sane(ofx_get(ps, np, "Alignment", 4), 0, 8, 4);
    t->tracking = 1.0 + sane(ofx_get(ps, np, "Tracking", 0), -1, 20, 0);
    t->leading = sane(ofx_get(ps, np, "LineSpacing", 1), 0, 20, 1);
    for (int k = 0; k < 4; k++) t->rgba[k] = t->outline_rgba[k] = 1;
    t->shadow_rgba[3] = 1;
    ofx_rgba(ps, np, "TextColor", t->rgba);
    ofx_rgba(ps, np, "Background", t->bg);
    ofx_rgba(ps, np, "OutlineColor", t->outline_rgba);
    ofx_rgba(ps, np, "ShadowColor", t->shadow_rgba);
    t->outline_em = 0.5 * sane(ofx_get(ps, np, "OutlineWidth", 0), 0, 100, 0) / 100.0;   /* a pen of width % of the letters' size, centred on their edge */
    t->outline = t->outline_em > 0;
    t->shadow = ofx_get(ps, np, "ShadowEnable", 0) != 0;
    t->shadow_dx = 0.05 * sane(ofx_get(ps, np, "ShadowOffsetX", 0.2), -10, 10, 0.2);
    t->shadow_dy = 0.05 * sane(ofx_get(ps, np, "ShadowOffsetY", 0.2), -10, 10, 0.2);
    t->shadow_blur = 0.02 * sane(ofx_get(ps, np, "ShadowBlur", 0.4), 0, 10, 0.4);
    free(ps);
    return t;
}

/* The older generator, "(Legacy) Text": the DXT layout; 456 bytes of settings (0x0b, 0x1c8), then the RTF text. The first
 * copy can be stale, the keyframe's copy after it counts. Checked on a VEGAS render: the size (a point is 4/3 of 1/450 of
 * the frame's height), tracking (1.6 x its difference from 1), colour and opacity (BGRA), the shadow's place. */
static VegText *text_legacy(const uint8_t *b, size_t bl)
{
    static const uint8_t HEAD[8] = { 0x0b, 0, 0, 0, 0xc8, 1, 0, 0 };
    const uint8_t *g = mem_find(b, bl, TEXT_GEN, 16), *q = NULL;
    if (!g) return NULL;
    size_t at = (size_t)(g - b) + 16;
    for (int k = 0; k < 2 && at < bl; k++) {
        const uint8_t *h = mem_find(b + at, bl - at, HEAD, 8);
        if (!h || (size_t)(h - b) + 0x1d0 > bl) break;
        if (!memcmp(h + 0x1c8, "{\\rtf", 5)) q = h;
        at = (size_t)(h - b) + 8;
    }
    if (!q) return NULL;
    VegText *t = calloc(1, sizeof *t);
    size_t left = bl - (size_t)(q - b) - 0x1c8, len = rd32(q + 0x1c4);
    if (!t || rtf_parse(q + 0x1c8, len < left ? len : left, 0, t) < 0) { veg_text_free(t); return NULL; }
    t->legacy = 1;
    t->em = 4.0 / 3.0 / 450.0;
    t->x = 0.5 + 0.5 * sane(rdd(q + 0x1b4), -20, 20, 0);   /* taken as -1..1 across the frame, y up, like the other old effects */
    t->y = 0.5 - 0.5 * sane(rdd(q + 0x1bc), -20, 20, 0);
    t->anchor = 4;
    t->tracking = 1.0 + 1.6 * (sane(rdd(q + 0x84), 0, 20, 1) - 1.0);
    if (t->tracking < 0) t->tracking = 0;
    t->leading = sane(rdd(q + 0x8c), 0.01, 20, 1);
    for (int k = 0; k < 4; k++) {
        static const int BGRA[4] = { 8, 4, 0, 12 };
        t->rgba[k] = unit(rdf(q + 0x18c + BGRA[k]));
        t->shadow_rgba[k] = unit(rdf(q + 0xe0 + BGRA[k]));
        t->outline_rgba[k] = unit(rdf(q + 0x10c + BGRA[k]));
    }
    t->shadow = rd32(q + 0xac) == 1;
    t->shadow_dx = sane(rdf(q + 0xd8), -2, 2, 0); t->shadow_dy = sane(rdf(q + 0xdc), -2, 2, 0);
    t->shadow_blur = 0.05 * sane(rdf(q + 0xf0), 0, 2, 0.2);
    t->outline = rd32(q + 0x100) == 1;
    t->outline_w = 0.03 * sane(rdf(q + 0x11c), 0, 2, 0.05);
    return t;
}

static int parse_media(St *s, const uint8_t *b, size_t bl)
{
    VegProject *p = s->p;
    if (bl < 0x64) return 0;
    uint32_t id; size_t path_at;
    if (!memcmp(b + 0x30, MEDIA_ID_MARK, 8)) {
        id = rd32(b + 0x3c);
        /* the first word is the path's offset: 0x60 in most files, 0x80 in some, 0x50 in Vegas 8 */
        uint32_t po = rd32(b);
        path_at = po >= 0x40 && po < 0x200 && po < bl ? po : 0x60;
    }
    else {   /* older layout: search like vegtool did */
        const uint8_t *m = mem_find(b, bl, MEDIA_ID_MARK, 8);
        if (!m || (size_t)(m - b) + 16 > bl) return 0;
        id = rd32(m + 12); path_at = (size_t)(m - b) + 0x30;
        if (path_at >= bl) return 0;
    }
    int idx = -1;
    for (int i = 0; i < p->nmedia; i++) if (p->media[i].id == id) idx = i;   /* later entries win */
    if (idx < 0) {
        GROW(p->media, p->nmedia, s->mcap);
        idx = p->nmedia++;
        p->media[idx].text = NULL;
    }
    VegMedia *m = &p->media[idx];
    veg_text_free(m->text);
    memset(m, 0, sizeof *m);
    m->id = id;
    m->streams = (int)rd32(b + 0x38);
    u16_utf8(b + path_at, bl - path_at, m->path, sizeof m->path);
    snprintf(m->name, sizeof m->name, "%s", veg_basename(m->path));
    m->type = VEG_MEDIA_FILE;
    if (!strncmp(m->path, "META:", 5) || mem_find(b, bl, SOLID_GEN, 16) || mem_find(b, bl, TEXT_GEN, 16)) m->type = VEG_MEDIA_GENERATOR;
    if (mem_find(b, bl, SOLID_GEN, 16)) {
        /* Vegas 8-13 solid colour: four floats (B,G,R,A) after the preset name (vegtool) */
        const uint8_t *j = mem_find(b, bl, PRESET_MARK, 12);
        if (j && (size_t)(j - b) + 16 <= bl) {
            uint32_t n = rd32(j + 12);
            size_t jo = (size_t)(j - b);
            if (n < bl && jo + 32 + n <= bl) {
                m->type = VEG_MEDIA_SOLID;
                m->rgba[2] = rdf(j + 16 + n); m->rgba[1] = rdf(j + 20 + n);
                m->rgba[0] = rdf(j + 24 + n); m->rgba[3] = rdf(j + 28 + n);
                for (int k = 0; k < 4; k++) m->rgba[k] = m->rgba[k] < 0 ? 0 : m->rgba[k] > 1 ? 1 : m->rgba[k];
            }
        }
        if (m->type != VEG_MEDIA_SOLID) {
            /* Vegas 8 layout: the four floats (B, G, R, A) follow the generator GUID within ~0x60 bytes; take the
             * first run of four floats in 0..1 whose alpha is 1 */
            const uint8_t *g = mem_find(b, bl, SOLID_GEN, 16);
            for (size_t k = (size_t)(g - b) + 16; g && k + 16 <= bl && k < (size_t)(g - b) + 0x80; k += 2) {
                float c[4] = { rdf(b + k), rdf(b + k + 4), rdf(b + k + 8), rdf(b + k + 12) };
                int ok = c[3] == 1.0f;
                for (int q = 0; q < 3 && ok; q++) ok = c[q] >= 0 && c[q] <= 1 && (rd32(b + k + 4 * q) == 0 || rd32(b + k + 4 * q) > 0x30000000u);
                if (!ok) continue;
                m->type = VEG_MEDIA_SOLID;
                m->rgba[2] = c[0]; m->rgba[1] = c[1]; m->rgba[0] = c[2]; m->rgba[3] = 1;
                break;
            }
        }
    } else if (mem_find(b, bl, TEXT_GEN, 16) || ci_contains(m->path, "titlesandtext") || ci_contains(m->path, ":text}")) {
        m->type = VEG_MEDIA_TEXT;
    } else if (mem_find(b, bl, NOISE_NAME, 6) || ci_contains(m->path, "noisetexture")) {
        m->type = VEG_MEDIA_NOISE;
    } else if (ci_contains(m->path, "solidcolor")) {
        /* OFX solid colour (Vegas 14+, Movie Studio): an OFX block like the effects' (wrapper GUID, plug-in id,
         * preset name) with a "Color" parameter of four doubles, RGBA 0..1 */
        m->type = VEG_MEDIA_SOLID;
        m->rgba[0] = m->rgba[1] = m->rgba[2] = m->rgba[3] = 1;
        const uint8_t *g = mem_find(b, bl, OFX_WRAP, 16);
        if (g && g - b >= 4) {
            OfxParam ps[16];
            char id[128];
            const uint8_t *base = g - 4;   /* the effect layout's offsets count from 4 bytes before the GUID */
            int np = ofx_params(base, bl - (size_t)(base - b), id, sizeof id, ps, 16);
            const OfxParam *c = ofx_find(ps, np, "Color");
            if (c && c->nv >= 3) {
                for (int k = 0; k < 4; k++) {
                    double v = k < c->nv ? c->v[k] : 1.0;
                    m->rgba[k] = (float)(v < 0 ? 0 : v > 1 ? 1 : v);
                }
            }
        }
    }
    if (m->type == VEG_MEDIA_GENERATOR || m->type == VEG_MEDIA_TEXT || m->type == VEG_MEDIA_NOISE) {
        /* "META:\Video Generator\{Svfx:...} (3)": keep the generator id as the name */
        const char *br = strchr(m->path, '{');
        if (br) snprintf(m->name, sizeof m->name, "%s", br);
    }
    if (m->type == VEG_MEDIA_TEXT) {
        m->text = mem_find(b, bl, TEXT_GEN, 16) ? text_legacy(b, bl) : text_ofx(b, bl);
        if (m->text) {   /* named by what it says */
            size_t o = 0;
            put_utf8(m->name, sizeof m->name, &o, '"');
            for (int i = 0; i < m->text->n && o + 8 < sizeof m->name; i++) put_utf8(m->name, sizeof m->name, &o, m->text->cp[i] == '\n' ? ' ' : m->text->cp[i]);
            put_utf8(m->name, sizeof m->name, &o, '"');
            m->name[o] = 0;
        }
    }
    return 0;
}

static int walk_media(St *s, size_t off, size_t end)
{
    Chunk c; size_t pos = off;
    while (next_chunk(s->d, &pos, end, &c)) {
        if (!c.islist && !strcmp(c.g, G_MEDIA)) { if (parse_media(s, s->d + c.body, c.blen) < 0) return -1; }
        else if (!c.islist && gpre(&c, G_PROJECT) && !s->p->fps) parse_project(s, s->d + c.body, c.blen);
        if (c.islist && walk_media(s, c.body, c.body + c.blen) < 0) return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------ video effects */

static void vfx_defaults(VegVfx *v)
{
    memset(v, 0, sizeof *v);
    v->amount = 1; v->sat = 1; v->lum = 1; v->lut = -1;
}

/* Legacy (DXT) effect: header 0x38, preset name (UTF-16, byte length @0x34), then parameter data.
 * The first double after the name is the parameter; a keyframe block after it ("u32 8" + double) holds the
 * value actually used when present. */
static double dxt_param(const uint8_t *b, size_t bl, double dflt)
{
    if (bl < 0x38) return dflt;
    uint32_t n = rd32(b + 0x34);
    if (n >= 400 || 0x38 + n + 8 > bl) return dflt;
    size_t q = 0x38 + n;
    double v = rdd(b + q);
    for (size_t k = q + 8; k + 12 <= bl; k += 2) {
        if (rd32(b + k) == 8) {
            double kv = rdd(b + k + 4);
            if (kv >= 0 && kv <= 1.0000001 && (kv != 0 || v == 0)) return kv;
        }
    }
    return (v >= 0 && v <= 1.0000001) ? v : dflt;
}

/* OFX effect: header 0x30; @0x28 id byte length, @0x2c preset byte length; id + preset (UTF-16);
 * then u32 block size, u32 count and entries { u32 value size, u32 name bytes, name (UTF-16), value }.
 * Doubles come first in a value (a 12-byte value is double + u32). */
static int ofx_params(const uint8_t *b, size_t bl, char *id, size_t idsz, OfxParam *out, int maxp)
{
    if (bl < 0x30) return 0;
    uint32_t idl = rd32(b + 0x28), prl = rd32(b + 0x2c);
    if (idl > 512 || prl > 512 || 0x30 + idl + prl + 8 > bl) return 0;
    u16_utf8(b + 0x30, idl, id, idsz);
    size_t q = 0x30 + idl + prl;
    uint32_t count = rd32(b + q + 4);
    q += 8;
    int np = 0;
    for (uint32_t i = 0; i < count && q + 8 <= bl && np < maxp; i++) {
        uint32_t vs = rd32(b + q), nl = rd32(b + q + 4);
        if (nl > 256 || vs > (1u << 20) || q + 8 + nl + vs > bl) break;
        OfxParam *pr = &out[np++];
        memset(pr, 0, sizeof *pr);
        u16_utf8(b + q + 8, nl, pr->name, sizeof pr->name);
        const uint8_t *v = b + q + 8 + nl;
        pr->raw = v; pr->rlen = vs;
        if (vs == 8) { pr->v[0] = (double)(int32_t)rd32(v); pr->nv = 1; }
        else if (vs >= 12 + 52 && (vs - 12) % 52 == 0 && rd32(v + 8) == (vs - 12) / 52) {
            /* an animated value: the value, u32 key count, then per key: double time (frames), u32 interpolation
             * (the stored keyframe type + 1), double value, 4 doubles of curve handles */
            pr->v[0] = rdd(v); pr->nv = 1;
            uint32_t n = rd32(v + 8);
            for (uint32_t k = 0; k < n && k < 8; k++) {
                const uint8_t *r = v + 12 + k * 52;
                pr->kt[k] = (float)rdd(r); pr->ki[k] = (int)rd32(r + 8); pr->kv[k] = (float)rdd(r + 12);
                pr->nk++;
            }
        }
        else for (uint32_t k = 0; k + 8 <= vs && pr->nv < 4; k += 8) pr->v[pr->nv++] = rdd(v + k);
        q += 8 + nl + vs;
    }
    return np;
}

static const OfxParam *ofx_find(const OfxParam *ps, int n, const char *name)
{
    for (int i = 0; i < n; i++) if (!strcmp(ps[i].name, name) || ci_contains(ps[i].name, name)) return &ps[i];
    return NULL;
}

static double ofx_get(const OfxParam *ps, int n, const char *name, double dflt)
{
    const OfxParam *p = ofx_find(ps, n, name);
    return p && p->nv ? p->v[0] : dflt;
}

/* DXT effects: after the preset name comes a static parameter block, then the keyframes. The first keyframe's copy
 * of the block holds the values Vegas actually uses (the static block can be stale): it starts with u32 28 placed
 * right after the static block, whose length is repeated 0x18 bytes later, followed by the copy itself. */
static const uint8_t *dxt_params(const uint8_t *b, size_t bl, size_t *len)
{
    if (bl < 0x38) return NULL;
    uint32_t n = rd32(b + 0x34);
    if (n >= 400 || 0x38 + n > bl) return NULL;
    size_t q = 0x38 + n;
    for (size_t k = q + 8; k + 0x1c <= bl; k += 4) {
        if (rd32(b + k) != 0x1c) continue;
        uint32_t S = rd32(b + k + 0x18);
        /* the copy has the static block's length (short static blocks, e.g. Linear Blur: 12 vs 16) */
        if ((S == k - q || (k - q < 32 && S >= 8 && S <= 64)) && k + 0x1c + S <= bl) { *len = S; return b + k + 0x1c; }
    }
    *len = bl - q;
    return b + q;
}

static void lab_or_blur_ofx(VegVfx *v, const char *id, const OfxParam *ps, int np)
{
    if (ci_contains(id, ":labadjust")) {
        v->type = VFX_LAB;
        v->lum = ofx_get(ps, np, "Lightness", 1);
        v->a = ofx_get(ps, np, "Channela", 0);
        v->b = ofx_get(ps, np, "Channelb", 0);
        v->invert = ofx_get(ps, np, "InvertLuminance", 0) != 0;
        v->desat = ofx_get(ps, np, "Desaturate", 0) != 0;
    } else if (ci_contains(id, ":linearblur")) {
        v->type = VFX_LINEARBLUR;
        v->angle = ofx_get(ps, np, "Angle", 0);
        v->amount = ofx_get(ps, np, "Amount", 0.05);
    } else if (ci_contains(id, ":radialblur")) {
        v->type = VFX_RADIALBLUR;
        v->amount = ofx_get(ps, np, "Amount", 0.1);
        const OfxParam *c = ofx_find(ps, np, "Center");
        v->cx = c && c->nv >= 2 ? c->v[0] : 0.5;
        v->cy = c && c->nv >= 2 ? 1.0 - c->v[1] : 0.5;   /* OFX y points up */
    } else if (ci_contains(id, ":mirror")) {
        v->type = VFX_MIRROR;
        const OfxParam *c = ofx_find(ps, np, "Center"), *bg = ofx_find(ps, np, "Background");
        v->prm[0] = (float)ofx_get(ps, np, "Angle", 0);
        v->prm[1] = c && c->nv >= 2 ? (float)c->v[0] : 0.5f;
        v->prm[2] = c && c->nv >= 2 ? (float)(1.0 - c->v[1]) : 0.5f;   /* OFX y points up */
        for (int k = 0; k < 4; k++) v->prm[3 + k] = bg && k < bg->nv ? (float)bg->v[k] : 0;
    } else if (ci_contains(id, ":spherize")) {
        v->type = VFX_SPHERIZE;
        const OfxParam *c = ofx_find(ps, np, "Center");
        v->prm[0] = (float)ofx_get(ps, np, "Amount", 1);
        v->prm[1] = c && c->nv >= 2 ? (float)c->v[0] : 0.5f;
        v->prm[2] = c && c->nv >= 2 ? (float)(1.0 - c->v[1]) : 0.5f;   /* OFX y points up */
        v->prm[3] = (float)ofx_get(ps, np, "ScalingHorizontal", 1);
        v->prm[4] = (float)ofx_get(ps, np, "ScalingVertical", 1);
        if (v->prm[0] == 0) v->type = VFX_NOOP;
    } else if (ci_contains(id, ":gaussianblur")) {
        v->type = VFX_GAUSSBLUR;
        v->a = ofx_get(ps, np, "HorizontalRange", 0);
        v->b = ofx_get(ps, np, "VerticalRange", 0);
        if (v->a <= 0 && v->b <= 0) v->type = VFX_NOOP;
    }
}

/* an OFX effect from its id and parameters (ps: the values at one time) */
static void ofx_effect(VegVfx *v, const char *id, const OfxParam *ps, int np)
{
    if (ci_contains(id, ":hsladjust")) {
        v->type = VFX_HSL;
        v->hue = ofx_get(ps, np, "AddToHue", 0);
        v->sat = ofx_get(ps, np, "Saturation", 1);
        v->lum = ofx_get(ps, np, "Luminance", 1);
        if (fabs(v->hue) < 1e-9 && fabs(v->sat - 1) < 1e-9 && fabs(v->lum - 1) < 1e-9) v->type = VFX_NOOP;
    } else if (ci_contains(id, ":invert")) {
        v->type = VFX_INVERT;
        v->amount = ofx_get(ps, np, "Amount", ofx_get(ps, np, "Blend", ofx_get(ps, np, "BlendAmount", 1)));
    } else if (ci_contains(id, ":channelblend")) {
        /* VEGAS 20 Channel Blend (OFX): "<OUT> weight R/G/B/A/Offset" for OUT = RED, GREEN, BLUE, ALPHA, and Normalize */
        static const char *OUT[3] = { "RED", "GREEN", "BLUE" }, *IN[4] = { "R", "G", "B", "Offset" };
        int norm = ofx_get(ps, np, "Normalize", 0) != 0;
        v->type = VFX_MATRIX;
        for (int o = 0; o < 3; o++) {
            double w[4], sum = 0;
            for (int k = 0; k < 4; k++) {
                char nm[48];
                snprintf(nm, sizeof nm, "%s weight %s", OUT[o], IN[k]);
                w[k] = ofx_get(ps, np, nm, k == o ? 1 : 0);
                if (!(w[k] > -16 && w[k] < 16)) w[k] = 0;
                if (k < 3) sum += w[k];
            }
            double d = norm && fabs(sum) > 1e-9 ? sum : 1;
            for (int k = 0; k < 3; k++) v->mtx[o * 4 + k] = (float)(w[k] / d);
            v->mtx[o * 4 + 3] = (float)w[3];
        }
    } else if (ci_contains(id, ":blackandwhite") || ci_contains(id, ":monochrome") || ci_contains(id, ":grayscale")) {
        v->type = VFX_GRAYSCALE;
        v->amount = ofx_get(ps, np, "Amount", ofx_get(ps, np, "Blend", 1));
    } else if (ci_contains(id, ":sepia")) {
        v->type = VFX_SEPIA;
        v->amount = ofx_get(ps, np, "Amount", ofx_get(ps, np, "Blend", 1));
        const OfxParam *c = ofx_find(ps, np, "Color");
        if (c || ofx_find(ps, np, "BlendingStrength")) {
            /* VEGAS's own Sepia: a tint colour, Blending Strength, Blending Falloff (scene.c has the model) */
            v->ip[0] = 1;
            for (int k = 0; k < 3; k++) v->prm[k] = c && k < c->nv ? (float)c->v[k] : 0.65f;
            v->prm[3] = (float)ofx_get(ps, np, "BlendingStrength", 0);
            v->prm[4] = (float)ofx_get(ps, np, "BlendingFalloff", 0);
            v->amount = fmin(1.0, 1.475 * v->prm[3]);   /* the lookup's mix (with Blending Falloff) */
            if (v->prm[3] <= 0) v->type = VFX_NOOP;   /* strength 0: the picture as it is (measured) */
        }
    } else if (ci_contains(id, ":brightnessandcontrast") || ci_contains(id, ":brightnesscontrast")) {
        v->type = VFX_BRICON;
        v->bright = ofx_get(ps, np, "Brightness", 0);
        v->contrast = ofx_get(ps, np, "Contrast", 0);
    } else if (ci_contains(id, ":labadjust") || ci_contains(id, ":linearblur") || ci_contains(id, ":radialblur") || ci_contains(id, ":gaussianblur") || ci_contains(id, ":spherize") ||
               ci_contains(id, ":mirror")) {
        lab_or_blur_ofx(v, id, ps, np);
    } else if (ci_contains(id, ":colorcorrectorsecondary")) {
        /* the mask: luminance (0..255: low, high, smooth), hue (degrees, as atan2(Cr, Cb) in BT.601 YCbCr: centre,
         * width, smooth), each smoothstep-edged; inside it: hue rotation and saturation in YCbCr, then gamma (1/g on
         * RGB), gain and offset. All checked against VEGAS renders of the presets (within 1/255 on average). The
         * saturation limit and Alpha are not applied. */
        float *q = v->prm;
        q[0] = (float)ofx_get(ps, np, "RotateHue", 0); q[1] = (float)ofx_get(ps, np, "Saturation", 1);
        q[2] = (float)ofx_get(ps, np, "Gamma", 1); q[3] = (float)ofx_get(ps, np, "Gain", 1); q[4] = (float)ofx_get(ps, np, "Offset", 0);
        int el = ofx_get(ps, np, "EnableLimitLuminance", 1) != 0, eh = ofx_get(ps, np, "EnableLimitHue", 1) != 0;
        q[5] = el ? (float)ofx_get(ps, np, "LimitLuminanceLow", 0) : 0; q[6] = el ? (float)ofx_get(ps, np, "LimitLuminanceHigh", 255) : 255;
        q[7] = el ? (float)ofx_get(ps, np, "LimitLuminanceSmooth", 0) : 0;
        q[8] = (float)ofx_get(ps, np, "LimitHueCenter", 180); q[9] = eh ? (float)ofx_get(ps, np, "LimitHueWidth", 360) : 360;
        q[10] = (float)ofx_get(ps, np, "LimitHueSmooth", 0);
        if (q[9] >= 360) q[9] = 1000;   /* every hue */
        int noop = fabsf(q[0]) < 1e-6f && fabsf(q[1] - 1) < 1e-6f && fabsf(q[2] - 1) < 1e-6f && fabsf(q[3] - 1) < 1e-6f && fabsf(q[4]) < 1e-6f;
        v->type = noop ? VFX_NOOP : VFX_SECCC;
    } else if (ci_contains(id, ":cookiecutter")) {
        /* Shape (0 circle, 1 oval, 2 portrait oval, 3 rectangle, 4 diamond, 5 square, 6 triangle), Method (0 keep the
         * inside, 1 cut it out), Feather, Border (+ Color, three doubles), RepeatX/Y, Size, Center (x right, y up).
         * Measured on VEGAS renders: the circle's radius is Size x the frame diagonal; the square has the circle's
         * area; the rectangle is Size x the frame; the border (Border x half the frame width) is drawn inside the
         * shape; the feather is a Gaussian edge (sigma = 0.1465 x Feather x half the width); repeats divide the frame
         * into cells and scale the shape with them. */
        float *q = v->prm;
        const OfxParam *col = ofx_find(ps, np, "Color"), *cen = ofx_find(ps, np, "Center");
        v->ip[0] = (int)ofx_get(ps, np, "Shape", 0); v->ip[1] = (int)ofx_get(ps, np, "Method", 0);
        q[0] = (float)ofx_get(ps, np, "Size", 0.25); q[1] = (float)ofx_get(ps, np, "Feather", 0); q[2] = (float)ofx_get(ps, np, "Border", 0);
        q[3] = (float)ofx_get(ps, np, "RepeatX", 1); q[4] = (float)ofx_get(ps, np, "RepeatY", 1);
        q[5] = cen && cen->nv >= 2 ? (float)cen->v[0] : 0.5f; q[6] = cen && cen->nv >= 2 ? (float)cen->v[1] : 0.5f;
        for (int k = 0; k < 3; k++) q[7 + k] = col && col->nv >= 3 ? (float)col->v[k] : 0;
        if (q[3] < 1) q[3] = 1;
        if (q[4] < 1) q[4] = 1;
        v->type = VFX_COOKIE;
    } else if (ci_contains(id, ":colorcorrector") && !ci_contains(id, "secondary")) {
        /* saturation around luma, then gain and offset; the colour wheels and gamma are not applied */
        double sat = ofx_get(ps, np, "Saturation", 1), gain = ofx_get(ps, np, "Gain", 1), off = ofx_get(ps, np, "Offset", 0);
        v->type = fabs(sat - 1) < 1e-6 && fabs(gain - 1) < 1e-6 && fabs(off) < 1e-6 ? VFX_NOOP : VFX_COLORCORR;
        const double L[3] = { 0.299, 0.587, 0.114 };
        for (int i = 0; i < 3; i++) {
            for (int j = 0; j < 3; j++) v->mtx[i * 4 + j] = (float)(gain * ((1 - sat) * L[j] + (i == j ? sat : 0)));
            v->mtx[i * 4 + 3] = (float)off;
        }
    } else if (ci_contains(id, ":colorbalance")) {
        double r = ofx_get(ps, np, "Red", 0), g = ofx_get(ps, np, "Green", 0), bb = ofx_get(ps, np, "Blue", 0);
        v->type = fabs(r) + fabs(g) + fabs(bb) < 1e-6 ? VFX_NOOP : VFX_COLORCORR;
        for (int i = 0; i < 12; i++) v->mtx[i] = i % 5 == 0 ? 1.0f : 0.0f;
        v->mtx[3] = (float)(r * 0.5); v->mtx[7] = (float)(g * 0.5); v->mtx[11] = (float)(bb * 0.5);   /* scale guessed */
    } else {
        v->type = VFX_UNKNOWN;
    }
}

static void parse_vfx_one(St *s, const uint8_t *b, size_t bl, VegVfx *v, int top)
{
    vfx_defaults(v);
    if (bl < 0x20) return;
    char plug[37];
    guid_str(b + 4, plug);
    if (!strcmp(plug, FX_OFX_GUID)) {
        char id[200] = "";
        OfxParam ps[48];
        int np = ofx_params(b, bl, id, sizeof id, ps, 48);
        snprintf(v->name, sizeof v->name, "%s", id);
        ofx_effect(v, id, ps, np);
    } else {
        uint32_t n = bl >= 0x38 ? rd32(b + 0x34) : 0;
        char preset[128] = "";
        if (n > 0 && n < 400 && 0x38 + n <= bl) u16_utf8(b + 0x38, n, preset, sizeof preset);
        if (!strcmp(plug, FX_INVERT_GUID)) {
            v->type = VFX_INVERT;
            v->amount = dxt_param(b, bl, 1.0);
            if (v->amount <= 0) v->amount = 1.0;   /* the default preset stores 0 here; Invert is all-or-nothing in practice */
        } else if (!strcmp(plug, FX_BW_GUID)) {
            v->type = VFX_GRAYSCALE;
            v->amount = dxt_param(b, bl, 1.0);
        } else if (!strcmp(plug, FX_CHANBLEND_GUID)) {
            /* 2 x 20 doubles; the first block: for each output channel (R,G,B,A) its weights from input R,G,B,A and
             * one more value. The weights are divided by their sum when it passes 1, alpha's included: "Red Only"
             * (1, 1, 1, 1) gives red = (R + G + B + A) / 4, "Grayscale" (1, 1, 1, 0) gives (R + G + B) / 3 (both
             * checked against VEGAS renders). Alpha is taken as 1 (the constant column). The second block stays
             * identity (not applied). */
            size_t pl;
            const uint8_t *pp = dxt_params(b, bl, &pl);
            if (pp && pl >= 20 * 8) {
                v->type = VFX_MATRIX;
                for (int o = 0; o < 3; o++) {
                    double row[4], sum = 0;
                    for (int in = 0; in < 4; in++) {
                        double w = rdd(pp + (size_t)(o * 5 + in) * 8);
                        row[in] = w > -16 && w < 16 ? w : 0;
                        sum += row[in];
                    }
                    double norm = sum > 1 ? sum : 1;   /* weights adding up past 1 are scaled back */
                    for (int in = 0; in < 3; in++) v->mtx[o * 4 + in] = (float)(row[in] / norm);
                    v->mtx[o * 4 + 3] = (float)(row[3] / norm);
                }
            } else v->type = VFX_UNKNOWN;
        } else if (!strcmp(plug, FX_COOKIE_GUID)) {
            /* floats: centre x, y, six values (zero in the projects seen; feather/border/colour not mapped), 1.0,
             * repeats x, y (u32), shape (u32, as the OFX one), u32, keep-inside flag (u32: 1 = Method 0), size. VEGAS 11
             * converts these to the OFX Cookie Cutter with the same numbers (checked on a project saved by both). */
            size_t pl;
            const uint8_t *pp = dxt_params(b, bl, &pl);
            v->type = VFX_UNKNOWN;
            if (pp && pl >= 60) {
                float *q = v->prm;
                q[0] = rdf(pp + 56); q[1] = 0; q[2] = 0;
                q[3] = (float)rd32(pp + 36); q[4] = (float)rd32(pp + 40);
                q[5] = rdf(pp); q[6] = rdf(pp + 4);
                v->ip[0] = (int)rd32(pp + 44); v->ip[1] = rd32(pp + 52) ? 0 : 1;
                if (q[3] < 1 || q[3] > 100) q[3] = 1;
                if (q[4] < 1 || q[4] > 100) q[4] = 1;
                if (v->ip[0] < 0 || v->ip[0] > 6) v->ip[0] = 0;
                if (q[0] >= 0 && q[0] <= 10) v->type = VFX_COOKIE;
            }
        } else if (!strcmp(plug, FX_GBLUR_GUID)) {
            /* double horizontal range, u32 x 4 (channels R, G, B, A), double vertical range: as the OFX Gaussian Blur */
            size_t pl;
            const uint8_t *pp = dxt_params(b, bl, &pl);
            v->type = VFX_UNKNOWN;
            if (pp && pl >= 32) {
                double h = rdd(pp), vv = rdd(pp + 24);
                if (h >= 0 && h <= 10 && vv >= 0 && vv <= 10) {
                    v->type = h > 0 || vv > 0 ? VFX_GAUSSBLUR : VFX_NOOP;
                    v->a = h; v->b = vv;
                }
            }
        } else if (!strcmp(plug, FX_THRESH_GUID)) {
            /* a float after the preset name (0..1), repeated in the keyframe (u32 4 + float): each channel becomes 1
             * where value >= threshold, else 0 (exact against VEGAS renders of the 25..75 % presets) */
            size_t q = 0x38 + (bl >= 0x38 ? rd32(b + 0x34) : 0);
            float t = q + 4 <= bl ? rdf(b + q) : 0.5f;
            for (size_t k = q + 4; k + 8 <= bl; k += 4) if (rd32(b + k) == 4) { float x = rdf(b + k + 4); if (x >= 0 && x <= 1) t = x; }
            v->type = VFX_THRESHOLD;
            v->amount = t >= 0 && t <= 1 ? t : 0.5;
        } else if (!strcmp(plug, FX_DEFORM_GUID) || !strcmp(plug, FX_SWIRL_GUID) || !strcmp(plug, FX_WAVE_GUID)) {
            /* doubles (Deform's second value is a u32 flag); see VegVfx.prm and scene.c for what they do */
            size_t pl;
            const uint8_t *pp = dxt_params(b, bl, &pl);
            int deform = !strcmp(plug, FX_DEFORM_GUID), swirl = !strcmp(plug, FX_SWIRL_GUID);
            int need = deform ? 14 : swirl ? 5 : 6;
            v->type = VFX_UNKNOWN;
            if (pp && pl >= (size_t)need * 8) {
                int ok = 1;
                for (int k = 0; k < need; k++) {
                    double x = deform && k == 1 ? (double)rd32(pp + 8) : rdd(pp + (size_t)k * 8);
                    if (!(x > -1000 && x < 1000)) ok = 0;
                    v->prm[k] = (float)x;
                }
                if (ok) {
                    v->type = deform ? VFX_DEFORM : swirl ? VFX_SWIRL : VFX_WAVE;
                    int zero = 1;
                    if (deform) { if (v->prm[0] == 0) zero = 1; else for (int k = 4; k < 14; k++) if (v->prm[k] != 0) zero = 0; }
                    else if (swirl) zero = v->prm[0] == 0;
                    else zero = (v->prm[2] == 0 || v->prm[0] == 0) && (v->prm[3] == 0 || v->prm[1] == 0);
                    if (zero) v->type = VFX_NOOP;
                }
            }
        } else if (!strcmp(plug, FX_PINCH_GUID)) {
            /* doubles: amount (-1 pinch .. 1 punch), centre offset x, y (taken like Swirl's: -1..1, y up; 0 in every
             * preset), scale x, y */
            size_t pl;
            const uint8_t *pp = dxt_params(b, bl, &pl);
            v->type = VFX_UNKNOWN;
            if (pp && pl >= 40) {
                double a = rdd(pp), cx = rdd(pp + 8), cy = rdd(pp + 16), sx = rdd(pp + 24), sy = rdd(pp + 32);
                if (a >= -10 && a <= 10 && fabs(cx) < 100 && fabs(cy) < 100 && fabs(sx) < 100 && fabs(sy) < 100) {
                    v->type = a == 0 ? VFX_NOOP : VFX_PINCH;
                    v->prm[0] = (float)a; v->prm[1] = (float)(0.5 + 0.5 * cx); v->prm[2] = (float)(0.5 - 0.5 * cy);
                    v->prm[3] = (float)sx; v->prm[4] = (float)sy;
                }
            }
        } else if (!strcmp(plug, FX_TVSIM_GUID)) {
            /* doubles, the sliders in order: detail zoom, aperture grille, interlacing, line sync, vertical sync, scan
             * phasing, phosphorescence, static ("Reset to None": 1 0 0 1 1 0 0 0) */
            static const float none[8] = { 1, 0, 0, 1, 1, 0, 0, 0 };
            size_t pl;
            const uint8_t *pp = dxt_params(b, bl, &pl);
            v->type = VFX_UNKNOWN;
            if (pp && pl >= 64) {
                int good = 1, diff = 0;
                for (int k = 0; k < 8; k++) {
                    double x = rdd(pp + 8 * k);
                    if (!(x >= -100 && x <= 100)) { good = 0; break; }
                    v->prm[k] = (float)x;
                    if (k && fabsf(v->prm[k] - none[k]) > 1e-5f) diff = 1;   /* the zoom alone shows nothing */
                }
                if (good) v->type = diff ? VFX_TVSIM : VFX_NOOP;
            }
        } else if (!strcmp(plug, FX_HSL_GUID)) {
            /* doubles: add to hue, saturation, luminance - what Vegas 11 turns into the OFX HSL Adjust's AddToHue,
             * Saturation and Luminance (checked on a project saved by both: the keyframe copy's saturation 0 became
             * Saturation 0, where the static block still said 1) */
            size_t pl;
            const uint8_t *pp = dxt_params(b, bl, &pl);
            v->type = VFX_UNKNOWN;
            if (pp && pl >= 24) {
                double h = rdd(pp), sa = rdd(pp + 8), lu = rdd(pp + 16);
                if (h > -100 && h < 100 && sa >= 0 && sa < 100 && lu >= 0 && lu < 100) {
                    v->type = VFX_HSL; v->hue = h; v->sat = sa; v->lum = lu;
                    if (fabs(h) < 1e-9 && fabs(sa - 1) < 1e-9 && fabs(lu - 1) < 1e-9) v->type = VFX_NOOP;
                }
            }
        } else if (!strcmp(plug, FX_LINBLUR_GUID)) {
            /* doubles: angle (degrees), amount (as the OFX version) */
            size_t pl;
            const uint8_t *pp = dxt_params(b, bl, &pl);
            v->type = VFX_LINEARBLUR;
            v->angle = 0; v->amount = 0.05;
            if (pp && pl >= 16) {
                double a = rdd(pp), am = rdd(pp + 8);
                if (a > -1000 && a < 1000) v->angle = a;
                if (am >= 0 && am <= 1) v->amount = am;
            }
        } else if (!strcmp(plug, FX_GRADMAP_GUID)) {
            /* double amount, u32 -, u32 stop count, then 32-byte stops: floats B,G,R,A, double position, double - */
            size_t pl;
            const uint8_t *pp = dxt_params(b, bl, &pl);
            uint32_t ns = pp && pl >= 0x10 ? rd32(pp + 0x0c) : 0;
            if (ns >= 1 && ns <= VFX_MAX_STOPS && 0x10 + (size_t)ns * 0x20 <= pl) {
                v->type = VFX_GRADIENT;
                double amt = rdd(pp);
                v->amount = amt >= 0 && amt <= 1 ? amt : 1.0;
                v->nstops = (int)ns;
                for (uint32_t i = 0; i < ns; i++) {
                    const uint8_t *st = pp + 0x10 + i * 0x20;
                    double pos = rdd(st + 16);
                    v->stop_pos[i] = (float)(pos >= 0 && pos <= 1 ? pos : (double)i / (ns > 1 ? ns - 1 : 1));
                    for (int c = 0; c < 3; c++) {
                        float x = rdf(st + 8 - c * 4);   /* stored B, G, R */
                        v->stop_rgb[i][c] = x < 0 ? 0 : x > 1 ? 1 : x;
                    }
                }
                for (int i = 1; i < v->nstops; i++)   /* keep stops sorted by position */
                    for (int j = i; j > 0 && v->stop_pos[j] < v->stop_pos[j - 1]; j--) {
                        float tp = v->stop_pos[j]; v->stop_pos[j] = v->stop_pos[j - 1]; v->stop_pos[j - 1] = tp;
                        for (int c = 0; c < 3; c++) { float t = v->stop_rgb[j][c]; v->stop_rgb[j][c] = v->stop_rgb[j - 1][c]; v->stop_rgb[j - 1][c] = t; }
                    }
            } else v->type = VFX_UNKNOWN;
        } else v->type = VFX_UNKNOWN;
        snprintf(v->name, sizeof v->name, "%s%s%.8s", preset, *preset ? " " : "", plug);
    }
    if (v->amount < 0) v->amount = 0;
    if (v->amount > 1) v->amount = 1;
    if (v->type == VFX_NOOP) return;
    if (v->type == VFX_UNKNOWN && top) { s->p->n_unknown_vfx++; note_unknown(s, v->name); }
}

/* ------------------------------------------------------------------ animated effects */

static double key_shape(int k, double u)
{
    switch (k) {
    case VEG_KEY_FAST:   return veg_fade_shape(VEG_CURVE_FAST, u);
    case VEG_KEY_SLOW:   return veg_fade_shape(VEG_CURVE_SLOW, u);
    case VEG_KEY_SMOOTH: return veg_fade_shape(VEG_CURVE_SMOOTH, u);
    case VEG_KEY_SHARP:  return veg_fade_shape(VEG_CURVE_SHARP, u);
    case VEG_KEY_HOLD:   return 0;
    default:             return u;
    }
}

static VegVfxKeys *keys_new(int n)
{
    VegVfxKeys *k = calloc(1, sizeof *k);
    if (!k) return NULL;
    k->t = calloc((size_t)n, sizeof(double)); k->curve = calloc((size_t)n, sizeof(int)); k->v = calloc((size_t)n, sizeof(VegVfx));
    if (!k->t || !k->curve || !k->v) { free(k->t); free(k->curve); free(k->v); free(k); return NULL; }
    k->n = n;
    return k;
}

/* Legacy (DXT) effect keyframes: after the static block, one block per keyframe: u32 28, i64 time (100 ns from the
 * event's start), u32 type (as Pan/Crop's), ..., u32 length @0x18, then a full copy of the parameters. Each copy is
 * read like the effect itself. */
static void dxt_keys(St *s, const uint8_t *b, size_t bl, VegVfx *v)
{
    uint32_t nn = rd32(b + 0x34);
    if (nn >= 400 || 0x38 + nn > bl) return;
    size_t q = 0x38 + nn, k0 = 0;
    uint32_t S = 0;
    for (size_t k = q + 4; k + 0x1c <= bl; k += 4)
        if (rd32(b + k) == 0x1c) { uint32_t L = rd32(b + k + 0x18); if (L >= 4 && L <= 4096 && k + 0x1c + L <= bl && (L == k - q || k - q < 32)) { k0 = k; S = L; break; } }
    if (!k0) return;
    int n = 0;
    for (size_t k = k0; k + 0x1c + S <= bl && rd32(b + k) == 0x1c && rd32(b + k + 0x18) == S && n < 64; k += 0x1c + S) n++;
    if (n < 2) return;
    VegVfxKeys *K = keys_new(n);
    uint8_t *buf = malloc(q + S);
    if (!K || !buf) { free(buf); if (K) { free(K->t); free(K->curve); free(K->v); free(K); } return; }
    memcpy(buf, b, q);
    size_t k = k0;
    for (int i = 0; i < n; i++, k += 0x1c + S) {
        K->t[i] = (double)(int64_t)rd64(b + k + 4) / 1e7;
        K->curve[i] = veg_key_type(rd32(b + k + 12));
        memcpy(buf + q, b + k + 0x1c, S);
        parse_vfx_one(s, buf, q + S, &K->v[i], 0);
    }
    free(buf);
    v->keys = K;
}

static float ofx_eval(const OfxParam *p, float t)
{
    if (t <= p->kt[0]) return p->kv[0];
    for (int i = 0; i + 1 < p->nk; i++)
        if (t <= p->kt[i + 1]) {
            double span = p->kt[i + 1] - p->kt[i], u = span > 1e-9 ? (t - p->kt[i]) / span : 1;
            u = key_shape(veg_key_type((uint32_t)(p->ki[i] > 0 ? p->ki[i] - 1 : 0)), u);
            return (float)(p->kv[i] + (p->kv[i + 1] - p->kv[i]) * u);
        }
    return p->kv[p->nk - 1];
}

/* OFX keyframes are per parameter: a snapshot at every parameter's key time (times in frames until the project's
 * frame rate is known, see veg_parse) */
static void ofx_keys(const uint8_t *b, size_t bl, VegVfx *v)
{
    char id[200] = "";
    OfxParam ps[48], tmp[48];
    int np = ofx_params(b, bl, id, sizeof id, ps, 48);
    float ts[64]; int nt = 0, curve0 = 0;
    for (int i = 0; i < np; i++)
        for (int k = 0; k < ps[i].nk; k++) {
            int dup = 0;
            for (int j = 0; j < nt; j++) if (fabsf(ts[j] - ps[i].kt[k]) < 1e-4f) dup = 1;
            if (!dup && nt < 64) ts[nt++] = ps[i].kt[k];
            if (!curve0 && ps[i].nk > 1) curve0 = ps[i].ki[0];
        }
    if (nt < 2) return;
    for (int i = 1; i < nt; i++) for (int j = i; j > 0 && ts[j] < ts[j - 1]; j--) { float x = ts[j]; ts[j] = ts[j - 1]; ts[j - 1] = x; }
    VegVfxKeys *K = keys_new(nt);
    if (!K) return;
    K->in_frames = 1;
    for (int i = 0; i < nt; i++) {
        memcpy(tmp, ps, sizeof(OfxParam) * (size_t)np);
        int ty = curve0;
        for (int j = 0; j < np; j++) if (tmp[j].nk) {
            tmp[j].v[0] = ofx_eval(&ps[j], ts[i]);
            for (int k = 0; k < ps[j].nk; k++) if (fabsf(ps[j].kt[k] - ts[i]) < 1e-4f) ty = ps[j].ki[k];
        }
        vfx_defaults(&K->v[i]);
        ofx_effect(&K->v[i], id, tmp, np);
        snprintf(K->v[i].name, sizeof K->v[i].name, "%s", id);
        K->t[i] = ts[i];
        K->curve[i] = veg_key_type((uint32_t)(ty > 0 ? ty - 1 : 0));
    }
    v->keys = K;
}

static void parse_vfx(St *s, const uint8_t *b, size_t bl, VegVfx *v)
{
    parse_vfx_one(s, b, bl, v, 1);
    v->keys = NULL;
    if (bl < 0x38) return;
    char plug[37];
    guid_str(b + 4, plug);
    if (!strcmp(plug, FX_OFX_GUID)) ofx_keys(b, bl, v);
    else dxt_keys(s, b, bl, v);
    if (v->keys && v->type == VFX_NOOP)   /* still at its defaults at the start, animated later */
        for (int i = 0; i < v->keys->n; i++) if (v->keys->v[i].type != VFX_NOOP && v->keys->v[i].type != VFX_UNKNOWN) { v->type = v->keys->v[i].type; break; }
}

static double lerpd(double a, double b, double u) { return a + (b - a) * u; }

const VegVfx *veg_vfx_at(const VegVfx *v, double t, VegVfx *tmp)
{
    const VegVfxKeys *K = v->keys;
    if (!K || K->n < 1) return v;
    int i = 0;
    if (t <= K->t[0]) { *tmp = K->v[0]; }
    else if (t >= K->t[K->n - 1]) { *tmp = K->v[K->n - 1]; }
    else {
        while (i + 1 < K->n && t > K->t[i + 1]) i++;
        const VegVfx *a = &K->v[i], *b = &K->v[i + 1];
        double span = K->t[i + 1] - K->t[i], u = span > 1e-9 ? key_shape(K->curve[i], (t - K->t[i]) / span) : 1;
        *tmp = *a;
        if (a->type == VFX_NOOP || a->type == VFX_UNKNOWN) tmp->type = b->type;
        tmp->amount = lerpd(a->amount, b->amount, u);
        tmp->hue = lerpd(a->hue, b->hue, u); tmp->sat = lerpd(a->sat, b->sat, u); tmp->lum = lerpd(a->lum, b->lum, u);
        tmp->bright = lerpd(a->bright, b->bright, u); tmp->contrast = lerpd(a->contrast, b->contrast, u);
        tmp->a = lerpd(a->a, b->a, u); tmp->b = lerpd(a->b, b->b, u);
        tmp->angle = lerpd(a->angle, b->angle, u); tmp->cx = lerpd(a->cx, b->cx, u); tmp->cy = lerpd(a->cy, b->cy, u);
        for (int k = 0; k < 12; k++) tmp->mtx[k] = (float)lerpd(a->mtx[k], b->mtx[k], u);
        for (int k = 0; k < 24; k++) tmp->prm[k] = (float)lerpd(a->prm[k], b->prm[k], u);
        if (a->nstops == b->nstops)
            for (int k = 0; k < a->nstops; k++) {
                tmp->stop_pos[k] = (float)lerpd(a->stop_pos[k], b->stop_pos[k], u);
                for (int c = 0; c < 3; c++) tmp->stop_rgb[k][c] = (float)lerpd(a->stop_rgb[k][c], b->stop_rgb[k][c], u);
            }
    }
    tmp->keys = NULL;
    tmp->lut = v->lut;
    /* a blur or effect that fades to zero: nothing to draw */
    if (tmp->type == VFX_GAUSSBLUR && tmp->a <= 0 && tmp->b <= 0) tmp->type = VFX_NOOP;
    return tmp;
}

void veg_vfx_free_keys(VegVfx *v, int n)
{
    for (int i = 0; i < n; i++) {
        VegVfxKeys *k = v[i].keys;
        if (!k) continue;
        free(k->t); free(k->curve); free(k->v); free(k);
        v[i].keys = NULL;
    }
}

/* ------------------------------------------------------------------ audio plug-in chain */

/* A plug-in entry inside the chain chunk looks like
 *   [CLSID 16][u32 0][u32 name bytes][UTF-16 name][CLSID 16 again][u32 n][u32 n][n bytes: format GUID 16 + params]
 * The repeated CLSID makes it easy to find without knowing the header layout. */
static int parse_afx_chain(St *s, const uint8_t *b, size_t bl, VegAfx **arr, int *narr)
{
    int cap = *narr;
    for (size_t i = 0; i + 24 <= bl; i++) {
        if (rd32(b + i + 16) != 0) continue;
        uint32_t nl = rd32(b + i + 20);
        if (nl < 4 || nl > 512 || (nl & 1)) continue;
        size_t j = i + 24 + nl;
        if (j + 24 > bl || memcmp(b + i, b + j, 16)) continue;
        if (!memcmp(b + i, "\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0", 16)) continue;
        uint32_t n1 = rd32(b + j + 16), n2 = rd32(b + j + 20);
        if (n1 != n2 || n1 < 16 || j + 24 + n1 > bl) continue;
        const uint8_t *data = b + j + 24 + 16;      /* skip the parameter-format GUID */
        size_t dl = n1 - 16;

        VegAfx a;
        memset(&a, 0, sizeof a);
        char clsid[37];
        guid_str(b + i, clsid);
        u16_utf8(b + i + 24, nl, a.name, sizeof a.name);
        /* "ピッチ シフト" = Pitch Shift, "ビブラート" = Vibrato (Japanese UI) */
        int is_pitch = !strcmp(clsid, AFX_PITCH_GUID) || ci_contains(a.name, "pitch shift") || strstr(a.name, "\xE3\x83\x94\xE3\x83\x83\xE3\x83\x81");
        int is_vib = ci_contains(a.name, "vibrato") || strstr(a.name, "\xE3\x83\x93\xE3\x83\x96\xE3\x83\xA9\xE3\x83\xBC\xE3\x83\x88");
        /* "リバーブ" = Reverb */
        int is_rev = !strcmp(clsid, AFX_REVERB_GUID) || ci_contains(a.name, "reverb") || strstr(a.name, "\xE3\x83\xAA\xE3\x83\x90\xE3\x83\xBC\xE3\x83\x96");
        /* every audio track carries these in their neutral state; Smooth/Enhance is subtle enough to skip */
        /* (by CLSID: the names are localised, e.g. "トラック EQ", "EQ piste") */
        int is_noop = !strcmp(clsid, "869419dd-501f-11d3-8cdc-00c04f6b8e4c") ||   /* Track Noise Gate */
                      !strcmp(clsid, "8cb69a0a-10e8-11d2-9b89-00104b8d13c2") ||   /* Track EQ */
                      !strcmp(clsid, "23c9f225-40ec-11d2-9d36-00c04f8edc1e") ||   /* Track Compressor */
                      !strcmp(clsid, "9e3e4540-8339-11d0-aebc-00a0c9053912");     /* Smooth/Enhance */
        if (is_pitch && dl >= 0x20) {
            /* params: i32 semitones, i32 cents, i32 accuracy, i32 preserve duration, i32 classic mode, i32 -, double ratio */
            int32_t semis = (int32_t)rd32(data), cents = (int32_t)rd32(data + 4);
            double ratio = rdd(data + 0x18);
            double from_int = semis + cents / 100.0;
            a.type = AFX_PITCH_SHIFT;
            if (ratio > 0.01 && ratio < 100) {
                double from_ratio = 12.0 * log2(ratio);
                a.semitones = fabs(from_ratio - from_int) < 0.05 ? from_int : from_ratio;
            } else a.semitones = from_int;
            a.preserve = rd32(data + 0x0c) != 0;
            a.mode = (int)rd32(data + 0x10);
        } else if (is_vib) {
            /* Sony Vibrato (d6802ba0-...), i32 params: output gain (centi-dB), semitones x 100 (the graph's +- range),
             * modulation frequency (mHz), blend graph edges, point count, then the graph's points (position in
             * thousandths of the cycle, height in percent of the range). Only `count` points are used, even when more
             * are stored (VEGAS's own "Triangle" preset keeps a third point it ignores: its pitch is 0 past the second).
             * Checked against VEGAS renders of every system preset: the pitch follows the curve, interpolated linearly
             * in semitones, from phase 0 at the event's start. */
            a.type = AFX_VIBRATO;
            a.rate_hz = 1.0; a.range = 12.0; a.gain_db = 0; a.npts = 0;
            if (dl >= 0x14) {
                int32_t g = (int32_t)rd32(data), semi = (int32_t)rd32(data + 4), mhz = (int32_t)rd32(data + 8), n = (int32_t)rd32(data + 16);
                if (g > -9600 && g <= 2400) a.gain_db = g / 100.0;
                if (semi >= 0 && semi <= 2400) a.range = semi / 100.0;
                if (mhz >= 1 && mhz <= 1000000) a.rate_hz = mhz / 1000.0;
                if (n > 32) n = 32;
                for (int k = 0; k < n && 0x14 + (size_t)k * 8 + 8 <= dl; k++) {
                    int32_t x = (int32_t)rd32(data + 0x14 + k * 8), y = (int32_t)rd32(data + 0x18 + k * 8);
                    if (x < 0 || x > 1000 || y < -100 || y > 100) break;
                    if (a.npts && x < a.px[a.npts - 1] * 1000) break;
                    a.px[a.npts] = x / 1000.0f; a.py[a.npts] = y / 100.0f; a.npts++;
                }
            }
            if (!a.npts || a.range <= 0) a.type = AFX_NOOP;
            else {
                int flat = 1;
                for (int k = 0; k < a.npts; k++) if (a.py[k] != 0) flat = 0;
                if (flat && a.px[a.npts - 1] >= 1.0f && fabs(a.gain_db) < 1e-9) a.type = AFX_NOOP;   /* the default preset */
            }
        } else if (is_rev && dl >= 44) {
            /* Sony Reverb, i32 params (guessed from scan.veg): dry out, reverb out, early out (centi-dB), -, mode,
             * decay (0.1 s), pre-delay (ms), -, low cut (Hz), high cut on, high cut (Hz) */
            a.type = AFX_REVERB;
            a.dry_db = (int32_t)rd32(data) / 100.0;
            a.wet_db = (int32_t)rd32(data + 4) / 100.0;
            a.early_db = (int32_t)rd32(data + 8) / 100.0;
            a.decay_s = (int32_t)rd32(data + 20) / 10.0;
            a.predelay_ms = (int32_t)rd32(data + 24);
            a.hicut_hz = rd32(data + 36) ? (int32_t)rd32(data + 40) : 0;
            if (!(a.decay_s > 0.05 && a.decay_s < 30)) a.decay_s = 2.0;
            if (!(a.predelay_ms >= 0 && a.predelay_ms <= 500)) a.predelay_ms = 20;
            if (a.dry_db < -100 || a.dry_db > 12) a.dry_db = 0;
            if (a.wet_db < -100 || a.wet_db > 12) a.wet_db = -6;
            if (a.early_db < -100 || a.early_db > 12) a.early_db = -6;
        } else if (is_rev) {
            a.type = AFX_REVERB;
            a.dry_db = 0; a.wet_db = -6; a.early_db = -6; a.decay_s = 2.0; a.predelay_ms = 20; a.hicut_hz = 12000;
        } else if (is_noop) {
            a.type = AFX_NOOP;
        } else {
            a.type = AFX_UNKNOWN;
            s->p->n_unknown_afx++;
            note_unknown(s, a.name);
        }
        GROW(*arr, *narr, cap);
        (*arr)[(*narr)++] = a;
        i = j + 24 + n1 - 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ events */

static int new_event(St *s, const uint8_t *b, size_t bl)
{
    VegProject *p = s->p;
    GROW(p->events, p->nevents, s->evcap);
    VegEvent *e = &p->events[p->nevents];
    memset(e, 0, sizeof *e);
    e->seq = p->nevents;
    e->track = s->track;
    e->media = -1;
    e->kind = bl > 71 ? (b[71] == 0x20 ? VEG_KIND_AUDIO : b[71] == 0x30 ? VEG_KIND_VIDEO : VEG_KIND_OTHER) : VEG_KIND_OTHER;
    /* flags @4: 0x10 selected, 0x100 always set, 0x200 Normalize (its gain follows the level); bit 1 as on tracks */
    e->mute = (rd32(b + 4) & 2) != 0;
    e->start = (double)rd64(b + 16) / VEG_TICKS;
    e->length = (double)rd64(b + 24) / VEG_TICKS;
    e->rate = rdd(b + 40);
    if (!(e->rate > 0.001 && e->rate < 1000)) e->rate = 1.0;
    e->level = 1.0f;
    /* two layouts: 184-byte chunks (newer Vegas / Movie Studio) and 160-byte ones (older Vegas) with the fields
     * after the kind byte 8 bytes earlier (no 8-byte block at 0x60). Offsets below are for the 184-byte layout. */
    int sh = bl >= 0xb8 ? 0 : 8;
    if (bl >= (size_t)(0x70 - sh)) {
        float lv = rdf(b + 0x6c - sh);
        if (lv >= 0 && lv <= 16) e->level = lv;
    }
    e->fade_in_curve = e->fade_out_curve = e->kind == VEG_KIND_VIDEO ? VEG_CURVE_SMOOTH : VEG_CURVE_LINEAR;
    if (bl >= (size_t)(0x7c - sh)) {
        int ci = (int32_t)rd32(b + 0x74 - sh), co = (int32_t)rd32(b + 0x78 - sh);
        if (ci == 1 || ci == 2 || ci == -2 || ci == 4 || ci == -4) e->fade_in_curve = ci;
        if (co == 1 || co == 2 || co == -2 || co == 4 || co == -4) e->fade_out_curve = co;
    }
    if (bl >= (size_t)(0x98 - sh) && (e->kind == VEG_KIND_AUDIO || e->kind == VEG_KIND_VIDEO)) {
        e->fade_in = (double)rd64(b + 0x88 - sh) / VEG_TICKS;
        e->fade_out = (double)rd64(b + 0x90 - sh) / VEG_TICKS;
        if (e->fade_in > e->length) e->fade_in = e->length;
        if (e->fade_out > e->length) e->fade_out = e->length;
    }
    s->cur = p->nevents++;
    return 0;
}

static int event_chunk(St *s, const Chunk *c)
{
    VegProject *p = s->p;
    const uint8_t *b = s->d + c->body;
    size_t bl = c->blen;
    VegEvent *e = s->cur >= 0 ? &p->events[s->cur] : NULL;

    if (!strcmp(c->g, G_TAKE) && e && bl >= 42) {
        if (e->has_take) return 0;          /* first take = active take */
        e->has_take = 1;
        e->offset = (double)rd64(b + 16) / VEG_TICKS;
        e->media_id = rd32(b + 36);
        u16_utf8(b + 42, bl - 42, e->take_name, sizeof e->take_name);
        trim(e->take_name);
    } else if (gpre(c, G_PANCROP) && e) {
        VegPanKey k[256];
        int n = 0;
        for (size_t q = 0; q + 8 <= bl && n < 256;) {
            const uint8_t *hit = mem_find(b + q, bl - q, "POSK", 4);
            if (!hit) break;
            q = (size_t)(hit - b);
            uint32_t s2 = rd32(b + q + 4);
            if (q + 8 + 80 <= bl && s2 >= 80) {
                const uint8_t *pl = b + q + 8;
                k[n].t = (double)(int64_t)rd64(pl) / VEG_TICKS;
                k[n].w = rdd(pl + 20); k[n].h = rdd(pl + 28);
                k[n].cx = rdd(pl + 36); k[n].cy = rdd(pl + 44);
                k[n].rot = rdd(pl + 52);
                uint32_t cv = rd32(pl + 16);   /* interpolation to the next keyframe */
                k[n].curve = veg_key_type(cv);
                if (isfinite(k[n].w) && isfinite(k[n].h) && isfinite(k[n].cx) && isfinite(k[n].cy) && isfinite(k[n].rot)) n++;
            }
            q += 4;
        }
        if (n) {
            free(e->pan);
            e->pan = malloc(sizeof(VegPanKey) * (size_t)n);
            if (!e->pan) return -1;
            memcpy(e->pan, k, sizeof(VegPanKey) * (size_t)n);
            e->npan = n;
            if (bl >= 72) {
                uint32_t fw = rd32(b + 64), fh = rd32(b + 68);
                if (fw >= 16 && fw <= 16384 && fh >= 16 && fh <= 16384) { e->pan_w = (int)fw; e->pan_h = (int)fh; }
            }
        }
    } else if (gpre(c, G_VFX) && e) {
        VegVfx v;
        parse_vfx(s, b, bl, &v);
        void *np = realloc(e->vfx, sizeof(VegVfx) * (size_t)(e->nvfx + 1));
        if (!np) return -1;
        e->vfx = np;
        e->vfx[e->nvfx++] = v;
    } else if (gpre(c, G_STRETCH) && e && bl >= 0x18) {
        /* @0x08 the method: 0 Classic, 8 elastique (None's value isn't known: could be 0 as well); @0x0c Classic's attribute, from 0
         * (2 = A03); then semitones (double) in Vegas 8 (24-byte chunk), or since elastique came (Vegas 9.0c) elastique's
         * attribute @0x10 (0 Pro, 1 Efficient, then the Soloist ones) and semitones @0x14. From the Vegas 8 project
         * known to use Classic A03 and what 21 others store */
        int v8 = bl < 0x1c;
        e->has_stretch = 1;
        uint32_t me = rd32(b + 0x08);
        e->stretch_method = me == 8 ? VEG_STRETCH_ELASTIQUE : me == 0 ? VEG_STRETCH_CLASSIC : VEG_STRETCH_NONE;
        e->stretch_attr = (int)rd32(b + (e->stretch_method == VEG_STRETCH_ELASTIQUE && !v8 ? 0x10 : 0x0c));
        double ps = rdd(b + (v8 ? 0x10 : 0x14));
        e->pitch_semis = (ps > -100 && ps < 100) ? ps : 0;
    } else if (gpre(c, G_AFX_CHAIN) && e) {
        if (parse_afx_chain(s, b, bl, &e->afx, &e->nafx) < 0) return -1;
    } else return 1;   /* not an event sub-chunk */
    return 0;
}

/* track compositing mode, from the compositing chunk: @0x64 a built-in mode (1 Add, 2 Subtract, 3 Multiply (Mask),
 * 4 Source Alpha, 12 3D Source Alpha, 1000 Custom), or -1 and the mode's plug-in id @0x6c: the other modes are
 * compositing plug-ins. All from a test project per mode saved by VEGAS Pro 11. */
static int comp_mode_of(int32_t v, const uint8_t *guid)
{
    switch (v) {
    case 1: return VEG_COMP_ADD;
    case 2: return VEG_COMP_SUBTRACT;
    case 3: return VEG_COMP_MULTIPLY;
    case 4: return VEG_COMP_SRCALPHA;
    case 12: return VEG_COMP_SRCALPHA3D;
    case -1: break;
    default: return v == 1000 ? VEG_COMP_CUSTOM : VEG_COMP_SRCALPHA;
    }
    static const struct { uint32_t d1; int mode; } PLUG[] = {   /* first GUID word of each plug-in */
        { 0x41bbf5a0, VEG_COMP_CUT },     { 0xff881323, VEG_COMP_SCREEN },  { 0x4d6f7103, VEG_COMP_OVERLAY },
        { 0x7d97a03f, VEG_COMP_HARDLIGHT }, { 0xc7dcb7e6, VEG_COMP_DODGE }, { 0xf7382d2c, VEG_COMP_BURN },
        { 0x12189503, VEG_COMP_DARKEN },  { 0x3e85b55c, VEG_COMP_LIGHTEN }, { 0xc8c5f00a, VEG_COMP_DIFFERENCE },
        { 0x7826f660, VEG_COMP_DIFFSQUARED },
    };
    uint32_t d1 = rd32(guid);
    for (size_t i = 0; i < sizeof PLUG / sizeof PLUG[0]; i++) if (PLUG[i].d1 == d1) return PLUG[i].mode;
    return VEG_COMP_CUSTOM;
}

static int walk_track(St *s, size_t off, size_t end, int in_event)
{
    VegProject *p = s->p;
    VegTrack *t = &p->tracks[s->track];
    Chunk c; size_t pos = off;
    while (next_chunk(s->d, &pos, end, &c)) {
        if (c.islist) {
            if (!strcmp(c.g, G_EVENT_LIST)) {
                int saved = s->cur;
                s->cur = -1;
                if (walk_track(s, c.body, c.body + c.blen, 1) < 0) return -1;
                s->cur = in_event ? saved : -1;
            } else {
                int pm = !strncmp(c.g, G_PARENT_MOTION, 8), saved = s->in_pmotion;
                if (pm) s->in_pmotion = 1;
                int r = walk_track(s, c.body, c.body + c.blen, in_event);
                s->in_pmotion = saved;
                if (r < 0) return -1;
            }
            continue;
        }
        const uint8_t *b = s->d + c.body;
        size_t bl = c.blen;
        if (!strcmp(c.g, G_EVENT) && bl >= 48) {
            if (new_event(s, b, bl) < 0) return -1;
        } else if (!strcmp(c.g, G_TRACK_HDR) && bl >= 16 && !in_event) {
            uint32_t ty = rd32(b + 0x0c);
            t->mute = (rd32(b + 4) & 2) != 0;   /* other bits seen: 0x10 selected, 0x80000 keyframes shown, 0x20000 beside this one */
            t->kind = ty == 3 ? VEG_KIND_VIDEO : ty == 2 ? VEG_KIND_AUDIO : VEG_KIND_OTHER;
        } else if (gpre(&c, G_COMP) && bl >= 0x84 && !in_event) {
            t->has_comp = 1; t->comp_a = rd32(b + 0x60); t->comp_b = (int32_t)rd32(b + 0x64);
            t->comp_flags = rd32(b + 0x0c);
            t->comp_mode = comp_mode_of(t->comp_b, b + 0x6c);
            float lv = rdf(b + 0x68);   /* track Level (opacity) */
            if (lv >= 0 && lv <= 1) t->level = lv;
        } else if (gpre(&c, G_ACOMP) && bl >= 0x10 && !in_event) {
            float vol = rdf(b + 0x0c);   /* linear gain: Vegas's -inf..+12 dB slider = 0..3.98 */
            if (vol >= 0 && vol <= 4.5f) t->level = vol;
        } else if (gpre(&c, G_TRACKMOTION) && bl >= 136 && !in_event && s->in_pmotion) {
            tm_keys(b, bl, &t->pmk, &t->npmk);
            t->pm_base = tm_base_of(b);
        } else if (gpre(&c, G_TRACKMOTION) && bl >= 136 && !in_event) {
            t->has_motion = 1;
            t->tm_x = rdd(b + 88); t->tm_y = rdd(b + 96); t->tm_w = rdd(b + 120); t->tm_h = rdd(b + 128);
            track_motion_fx(b, bl, t);
        } else if (!in_event && s->cur < 0 && gpre(&c, G_VFX)) {
            VegVfx v;   /* track-level video FX */
            parse_vfx(s, b, bl, &v);
            void *np = realloc(t->vfx, sizeof(VegVfx) * (size_t)(t->nvfx + 1));
            if (!np) return -1;
            t->vfx = np;
            t->vfx[t->nvfx++] = v;
        } else if (!in_event && s->cur < 0 && (gpre(&c, G_AFX_CHAIN) || gpre(&c, G_TRACKFX))) {
            if (parse_afx_chain(s, b, bl, &t->afx, &t->nafx) < 0) return -1;
        } else {
            int r = event_chunk(s, &c);   /* also covers old files whose events aren't wrapped in event lists */
            if (r < 0) return -1;
        }
    }
    return 0;
}

/* Track Motion chunk (cd6915d8): u32 @0x04 = enabled parts (1 position, 8 2D Shadow, 16 2D Glow), then three
 * keyframe lists from @0x24 (position, shadow, glow), each: u32 count, then per keyframe a u32 size (counting
 * itself) and the data. In a keyframe at s (its size field): x @s+0x30, y @+0x38, w @+0x50, h @+0x58 (doubles);
 * shadow/glow colour @+0xb0 (4 floats, B G R A) and blur @+0xc0 (double). Position keyframes also: interpolation
 * type @s+4 (VEG_KEY_*, as Pan/Crop), time @s+8 (u64, 100 ns, project timeline), rotation as a quaternion
 * (w @s+0x90, x, y, z @s+0xa8; only z turns a 2D track: angle = 2 atan2(z, w)). Shadow/glow: first keyframe only. */
/* Track Motion's unit width, a double @0x14 of the chunk: 1.78 in 16:9 projects, 1.40 in a test project whose track
 * was sized to an 860x615 picture (its moves across then go 1.27 times further than 1.78 would give), 1 for Parent
 * Motion */
static double tm_base_of(const uint8_t *b)
{
    double v = rdd(b + 0x14);
    return isfinite(v) && v > 0.05 && v < 20 ? v : 0;
}

/* the position keyframe list (the first of the three) into *keys */
static int tm_keys(const uint8_t *b, size_t bl, VegTmKey **keys, int *nkeys)
{
    size_t p = 0x24;
    if (p + 8 > bl) return 0;
    uint32_t n = rd32(b + p);
    p += 4;
    if (n == 0 || n >= 100000) return 0;
    free(*keys);
    *keys = calloc(n, sizeof(VegTmKey));
    *nkeys = 0;
    VegTmKey *K = *keys;
    int is3d = 0;
    for (uint32_t k = 0; k < n && K; k++) {
        uint32_t sz = rd32(b + p);
        if (sz < 8 || sz > bl - p) break;
        if (sz >= 0xb0) {
            VegTmKey key;
            const uint8_t *q = b + p;
            key.curve = veg_key_type(rd32(q + 4));   /* same numbering as Pan/Crop */
            key.t = (double)rd64(q + 8) * 1e-7;
            key.x = rdd(q + 0x30); key.y = rdd(q + 0x38); key.z = rdd(q + 0x40); key.w = rdd(q + 0x50); key.h = rdd(q + 0x58);
            for (int c = 0; c < 4; c++) key.q[c] = rdd(q + 0x90 + 8 * c);
            double qw = key.q[0], qz = key.q[3];
            int qok = 1;
            for (int c = 0; c < 4; c++) if (!isfinite(key.q[c]) || fabs(key.q[c]) > 2) qok = 0;
            if (!qok || (key.q[0] == 0 && key.q[1] == 0 && key.q[2] == 0 && key.q[3] == 0)) { key.q[0] = 1; key.q[1] = key.q[2] = key.q[3] = 0; qw = 1; qz = 0; }
            key.rot = 2.0 * atan2(qz, qw);
            if (!isfinite(key.z) || fabs(key.z) > 1000) key.z = 0;
            if (isfinite(key.t) && isfinite(key.x) && isfinite(key.y) && isfinite(key.w) && isfinite(key.h) &&
                fabs(key.x) < 1000 && fabs(key.y) < 1000 && fabs(key.w) < 1000 && fabs(key.h) < 1000) {
                if (key.z != 0 || fabs(key.q[1]) > 1e-6 || fabs(key.q[2]) > 1e-6) is3d = 1;
                K[(*nkeys)++] = key;
            }
        }
        p += sz;
    }
    /* time order (insertion sort: few keyframes) */
    for (int i = 1; i < *nkeys; i++)
        for (int j = i; j > 0 && K[j].t < K[j - 1].t; j--) { VegTmKey x = K[j]; K[j] = K[j - 1]; K[j - 1] = x; }
    if (!*nkeys) { free(*keys); *keys = NULL; }
    return is3d;
}

static void track_motion_fx(const uint8_t *b, size_t bl, VegTrack *t)
{
    uint32_t flags = rd32(b + 4);
    t->tm3d = tm_keys(b, bl, &t->tmk, &t->ntmk);
    t->tm_base = tm_base_of(b);
    size_t p = 0x24;
    for (int blk = 0; blk < 3; blk++) {
        if (p + 8 > bl) return;
        uint32_t n = rd32(b + p);
        p += 4;
        size_t s = p;   /* first keyframe */
        for (uint32_t k = 0; k < n; k++) {
            uint32_t sz = rd32(b + p);
            if (sz < 8 || sz > bl - p) return;
            p += sz;
        }
        if (blk == 0 || n == 0 || s + 0xc8 > bl || rd32(b + s) < 0xc8) continue;
        VegTmFx *f = blk == 1 ? &t->shadow : &t->glow;
        f->on = !!(flags & (blk == 1 ? 8u : 16u));
        f->x = rdd(b + s + 0x30); f->y = rdd(b + s + 0x38); f->w = rdd(b + s + 0x50); f->h = rdd(b + s + 0x58);
        f->rgba[2] = rdf(b + s + 0xb0); f->rgba[1] = rdf(b + s + 0xb4); f->rgba[0] = rdf(b + s + 0xb8); f->rgba[3] = rdf(b + s + 0xbc);
        f->blur = rdd(b + s + 0xc0);
        int ok = isfinite(f->x) && isfinite(f->y) && isfinite(f->w) && isfinite(f->h) && isfinite(f->blur) &&
                 fabs(f->x) < 100 && fabs(f->y) < 100 && fabs(f->w) < 100 && fabs(f->h) < 100 && f->blur >= 0 && f->blur < 100;
        for (int c = 0; c < 4; c++) { if (!isfinite(f->rgba[c])) ok = 0; else f->rgba[c] = f->rgba[c] < 0 ? 0 : f->rgba[c] > 1 ? 1 : f->rgba[c]; }
        if (!ok) memset(f, 0, sizeof *f);
    }
}

/* a track is a list whose first child is the track header chunk */
static int is_track_list(St *s, const Chunk *c)
{
    Chunk f; size_t p2 = c->body;
    return next_chunk(s->d, &p2, c->body + c->blen, &f) && !f.islist && !strcmp(f.g, G_TRACK_HDR);
}

static int find_tracks(St *s, size_t off, size_t end, int *tcap)
{
    VegProject *p = s->p;
    Chunk c; size_t pos = off;
    while (next_chunk(s->d, &pos, end, &c)) {
        if (!c.islist) continue;
        if (is_track_list(s, &c)) {
            GROW(p->tracks, p->ntracks, *tcap);
            VegTrack *t = &p->tracks[p->ntracks];
            memset(t, 0, sizeof *t);
            t->kind = VEG_KIND_OTHER;
            t->level = 1.0f;
            t->comp_mode = VEG_COMP_SRCALPHA;
            s->track = p->ntracks++;
            s->cur = -1;
            if (walk_track(s, c.body, c.body + c.blen, 0) < 0) return -1;
        } else if (find_tracks(s, c.body, c.body + c.blen, tcap) < 0) return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------ public */

const char *veg_comp_name(int mode)
{
    static const char *N[] = { "3D Source Alpha", "Add", "Subtract", "Cut", "Source Alpha", "Multiply", "Overlay", "Screen",
                               "Hard Light", "Dodge", "Burn", "Darken", "Lighten", "Difference", "Difference Squared" };
    if (mode == VEG_COMP_CUSTOM) return "Custom (plug-in)";
    return mode >= 0 && mode <= VEG_COMP_DIFFSQUARED ? N[mode] : "?";
}

int veg_key_type(uint32_t stored)
{
    static const int MAP[] = { VEG_KEY_LINEAR, VEG_KEY_HOLD, VEG_KEY_SLOW, VEG_KEY_FAST, VEG_KEY_SMOOTH, VEG_KEY_SHARP };
    return stored < 6 ? MAP[stored] : VEG_KEY_LINEAR;
}

/* Measured from a VEGAS Pro 11 render of a Pan/Crop keyframe of each type (60 fps, text position per frame): Fast,
 * Slow and Smooth match these to within 0.3 % of the move, Sharp (0.5 + 4 (u - 0.5)^3) to within 0.05 %. */
float veg_fade_shape(int curve, double u)
{
    if (u <= 0) return 0;
    if (u >= 1) return 1;
    switch (curve) {
    case VEG_CURVE_FAST:   return (float)(1 - (1 - u) * (1 - u));        /* rises quickly, then levels off */
    case VEG_CURVE_SLOW:   return (float)(u * u);                        /* starts slowly */
    case VEG_CURVE_SMOOTH: return (float)(u * u * (3 - 2 * u));          /* S-curve */
    case VEG_CURVE_SHARP:  { double v = u - 0.5; return (float)(0.5 + 4 * v * v * v); }   /* inverse S: fast, pause, fast */
    default:               return (float)u;
    }
}

static int cmp_ev(const void *a, const void *b)
{
    const VegEvent *x = a, *y = b;
    if (x->track != y->track) return x->track < y->track ? -1 : 1;
    if (x->start != y->start) return x->start < y->start ? -1 : 1;
    return x->seq < y->seq ? -1 : x->seq > y->seq;
}

int veg_parse(const uint8_t *data, size_t len, VegProject *p, char *err, size_t errlen)
{
    memset(p, 0, sizeof *p);
    if (len < 40 || (memcmp(data, "riff", 4) && memcmp(data, "RIFF", 4))) {
        snprintf(err, errlen, "not a Vegas project (no riff header)");
        return -1;
    }
    St s;
    memset(&s, 0, sizeof s);
    s.d = data; s.n = len; s.p = p; s.cur = -1;
    int tcap = 0;
    if (walk_media(&s, 0, len) < 0 || find_tracks(&s, 0, len, &tcap) < 0) {
        snprintf(err, errlen, "out of memory while reading the project");
        veg_free(p);
        return -1;
    }
    if (!p->ntracks) { snprintf(err, errlen, "no tracks found - unsupported Vegas version?"); veg_free(p); return -1; }
    if (!p->fps) p->fps = 29.97;
    /* OFX effect keyframe times are in frames */
    for (int pass = 0; pass < 2; pass++) {
        int n = pass ? p->ntracks : p->nevents;
        for (int i = 0; i < n; i++) {
            VegVfx *fx = pass ? p->tracks[i].vfx : p->events[i].vfx;
            int nf = pass ? p->tracks[i].nvfx : p->events[i].nvfx;
            for (int k = 0; k < nf; k++) if (fx[k].keys && fx[k].keys->in_frames) {
                for (int j = 0; j < fx[k].keys->n; j++) fx[k].keys->t[j] /= p->fps;
                fx[k].keys->in_frames = 0;
            }
        }
    }
    if (!p->width) { p->width = 1280; p->height = 720; }
    if (!p->sample_rate) p->sample_rate = 48000;
    /* compositing parents and children: a parent (flag 0x40) owns the video tracks right below it that are marked as
     * children (0x20); its Parent Motion moves them as a group */
    for (int i = 0, par = -1; i < p->ntracks; i++) {
        VegTrack *t = &p->tracks[i];
        t->parent = -1;
        if (t->kind != VEG_KIND_VIDEO) continue;
        if (t->comp_flags & 0x40) par = i;
        else if ((t->comp_flags & 0x20) && par >= 0) t->parent = par;
        else par = -1;
    }

    /* drop events without a take (empty events), resolve media, sort per track */
    int w = 0;
    for (int i = 0; i < p->nevents; i++) {
        VegEvent *e = &p->events[i];
        if (!e->has_take || e->length <= 0 || e->kind == VEG_KIND_OTHER) {
            veg_vfx_free_keys(e->vfx, e->nvfx);
            free(e->pan); free(e->vfx); free(e->afx);
            continue;
        }
        for (int m = 0; m < p->nmedia; m++) if (p->media[m].id == e->media_id) { e->media = m; break; }
        if (e->media < 0) {   /* fall back to the take name (file name without extension) */
            for (int m = 0; m < p->nmedia; m++) {
                char stem[256];
                snprintf(stem, sizeof stem, "%s", p->media[m].name);
                char *dot = strrchr(stem, '.');
                if (dot) *dot = 0;
                if (!strcmp(stem, e->take_name) || !strcmp(p->media[m].name, e->take_name)) { e->media = m; break; }
            }
        }
        p->events[w++] = *e;
    }
    p->nevents = w;
    qsort(p->events, (size_t)p->nevents, sizeof(VegEvent), cmp_ev);
    for (int t = 0; t < p->ntracks; t++) { p->tracks[t].first_event = 0; p->tracks[t].nevents = 0; }
    for (int i = 0; i < p->nevents; i++) {
        VegEvent *e = &p->events[i];
        VegTrack *t = &p->tracks[e->track];
        if (!t->nevents) t->first_event = i;
        t->nevents++;
        if (t->kind == VEG_KIND_OTHER) t->kind = e->kind;
        if (e->start + e->length > p->duration) p->duration = e->start + e->length;
        if (e->media >= 0) {
            VegMedia *m = &p->media[e->media];
            int k = e->kind == VEG_KIND_VIDEO ? 0 : 1;
            if (k == 0) m->used_video++; else m->used_audio++;
            double a = e->offset * e->rate, bnd = (e->offset + e->length) * e->rate;
            if ((k == 0 ? m->used_video : m->used_audio) == 1 || a < m->use_lo[k]) m->use_lo[k] = a;
            if ((k == 0 ? m->used_video : m->used_audio) == 1 || bnd > m->use_hi[k]) m->use_hi[k] = bnd;
        }
    }
    /* overlapping events on one track crossfade in Vegas: the later one fades in over the overlap */
    for (int t = 0; t < p->ntracks; t++) {
        VegTrack *tr = &p->tracks[t];
        for (int i = tr->first_event; i + 1 < tr->first_event + tr->nevents; i++) {
            VegEvent *a = &p->events[i], *b = &p->events[i + 1];
            double ov = a->start + a->length - b->start;
            if (ov > 1e-6 && b->start > a->start) {
                if (ov > b->length) ov = b->length;
                if (ov > b->xfade_in) b->xfade_in = ov;
                if (ov > a->xfade_out) a->xfade_out = ov;
            }
        }
    }
    snprintf(p->unknown_fx, sizeof p->unknown_fx, "%s", s.unk);
    return 0;
}

int veg_load_file(const char *path, VegProject *p, char *err, size_t errlen)
{
    FILE *f = fopen(path, "rb");
    if (!f) { snprintf(err, errlen, "can't open %s", path); return -1; }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0) { fclose(f); snprintf(err, errlen, "empty file"); return -1; }
    uint8_t *d = malloc((size_t)n);
    if (!d) { fclose(f); snprintf(err, errlen, "out of memory (%ld bytes)", n); return -1; }
    size_t got = fread(d, 1, (size_t)n, f);
    fclose(f);
    if (got != (size_t)n) { free(d); snprintf(err, errlen, "read error"); return -1; }
    int r = veg_parse(d, (size_t)n, p, err, errlen);
    free(d);
    return r;
}

void veg_free(VegProject *p)
{
    for (int i = 0; i < p->nevents; i++) { veg_vfx_free_keys(p->events[i].vfx, p->events[i].nvfx); free(p->events[i].pan); free(p->events[i].vfx); free(p->events[i].afx); }
    for (int t = 0; t < p->ntracks; t++) { veg_vfx_free_keys(p->tracks[t].vfx, p->tracks[t].nvfx); free(p->tracks[t].vfx); free(p->tracks[t].afx); free(p->tracks[t].tmk); free(p->tracks[t].pmk); }
    for (int i = 0; i < p->nmedia; i++) veg_text_free(p->media[i].text);
    free(p->events); free(p->tracks); free(p->media);
    memset(p, 0, sizeof *p);
}

int veg_track_seek(const VegProject *p, const VegTrack *t, double when)
{
    /* events are sorted by start; overlapping events are rare, so search on start and step back a little */
    int lo = t->first_event, hi = t->first_event + t->nevents;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (p->events[mid].start <= when) lo = mid + 1; else hi = mid;
    }
    int i = lo;
    /* walk back over events that started earlier but still play at `when` (bounded) */
    int k = i - 1, steps = 0;
    while (k >= t->first_event && steps < 64) {
        if (p->events[k].start + p->events[k].length > when) i = k;
        k--; steps++;
    }
    return i;
}
