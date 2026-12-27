/* gpu.c - see gpu.h */
#include "gpu.h"
#include "common.h"

#include <malloc.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <psp2/kernel/sysmem.h>
#include <vita2d.h>
#include <vitashark.h>

/* ------------------------------------------------------------------ arenas */

typedef struct { SceUID uid; uint8_t *base; size_t size, used; } Arena;
#define MAX_ARENAS 16
static Arena g_arenas[MAX_ARENAS];
static int g_narenas;
static Mutex g_arena_mtx = { -1 };

static int arena_new(SceKernelMemBlockType type, size_t size)
{
    if (g_narenas >= MAX_ARENAS) return -1;
    size_t align = type == SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW ? 256 * 1024 : 4096;
    size = (size + align - 1) & ~(align - 1);
    SceUID uid = sceKernelAllocMemBlock("vp_cache", type, size, NULL);
    if (uid < 0) return -1;
    void *base = NULL;
    if (sceKernelGetMemBlockBase(uid, &base) < 0 || sceGxmMapMemory(base, size, SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE) < 0) {
        sceKernelFreeMemBlock(uid);
        return -1;
    }
    Arena *a = &g_arenas[g_narenas++];
    a->uid = uid; a->base = base; a->size = size; a->used = 0;
    return 0;
}

size_t gpu_arena_reserve(size_t want)
{
    if (g_arena_mtx.id < 0) mutex_init(&g_arena_mtx, "vp_arena");
    size_t got = 0;
    /* CDRAM in 16 MB blocks while it lasts (leave room for vita2d), then uncached main RAM */
    const size_t chunk = 16u << 20;
    while (got < want && g_narenas < MAX_ARENAS) {
        size_t sz = MIN(chunk, want - got);
        if (arena_new(SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, sz) < 0) break;
        got += g_arenas[g_narenas - 1].size;
    }
    while (got < want && g_narenas < MAX_ARENAS) {
        size_t sz = MIN(chunk, want - got);
        if (arena_new(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, sz) < 0) {
            if (sz > (4u << 20) && arena_new(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, 4u << 20) == 0) { got += g_arenas[g_narenas - 1].size; continue; }
            break;
        }
        got += g_arenas[g_narenas - 1].size;
    }
    LOG("gpu: reserved %u KB in %d arenas (wanted %u KB)", (unsigned)(got >> 10), g_narenas, (unsigned)(want >> 10));
    return got;
}

void gpu_arena_release(void)
{
    for (int i = 0; i < g_narenas; i++) {
        sceGxmUnmapMemory(g_arenas[i].base);
        sceKernelFreeMemBlock(g_arenas[i].uid);
    }
    g_narenas = 0;
}

void *gpu_arena_alloc(size_t size, size_t align)
{
    void *r = NULL;
    mutex_lock(&g_arena_mtx);
    for (int i = 0; i < g_narenas && !r; i++) {
        Arena *a = &g_arenas[i];
        size_t off = (a->used + align - 1) & ~(align - 1);
        if (off + size <= a->size) { r = a->base + off; a->used = off + size; }
    }
    mutex_unlock(&g_arena_mtx);
    return r;
}

size_t gpu_arena_capacity(void) { size_t s = 0; for (int i = 0; i < g_narenas; i++) s += g_arenas[i].size; return s; }
size_t gpu_arena_used(void) { size_t s = 0; for (int i = 0; i < g_narenas; i++) s += g_arenas[i].used; return s; }

int gpu_image_wrap(GpuImage *img, void *data, int w, int h, int bpp)
{
    img->data = data; img->w = w; img->h = h; img->bpp = bpp;
    img->stride = (w + 7) & ~7;
    SceGxmTextureFormat fmt = bpp == 2 ? SCE_GXM_TEXTURE_FORMAT_U5U6U5_RGB : SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR;
    if (sceGxmTextureInitLinear(&img->tex, data, fmt, (unsigned)w, (unsigned)h, 0) < 0) return -1;
    sceGxmTextureSetMinFilter(&img->tex, SCE_GXM_TEXTURE_FILTER_LINEAR);
    sceGxmTextureSetMagFilter(&img->tex, SCE_GXM_TEXTURE_FILTER_LINEAR);
    sceGxmTextureSetUAddrMode(&img->tex, SCE_GXM_TEXTURE_ADDR_CLAMP);
    sceGxmTextureSetVAddrMode(&img->tex, SCE_GXM_TEXTURE_ADDR_CLAMP);
    return 0;
}

int gpu_image_alloc(GpuImage *img, int w, int h, int bpp)
{
    int stride = (w + 7) & ~7;
    void *d = gpu_arena_alloc((size_t)stride * (size_t)h * (size_t)bpp, 256);
    if (!d) return -1;
    return gpu_image_wrap(img, d, w, h, bpp);
}

/* ------------------------------------------------------------------ shaders */

static const char VERTEX_SRC[] =
    "void main(float3 aPosition, float2 aTexcoord, uniform float4x4 wvp,\n"
    "          float4 out vPosition : POSITION, float2 out vTexcoord : TEXCOORD0)\n"
    "{\n"
    "    vPosition = mul(float4(aPosition.xy, 0.5f, 1.f), wvp) * aPosition.z;\n"
    "    vTexcoord = aTexcoord;\n"
    "}\n";

/* PASS_MATRIX: every affine colour effect (Invert, Black and White, HSL Adjust, Sepia, Brightness/Contrast,
 * Channel Blend, LAB Adjust, Color Corrector/Balance) folded on the CPU, in chain order, into one 3x4 matrix */
static const char FRAG_MATRIX_SRC[] =
    "float4 main(float2 vTexcoord : TEXCOORD0, uniform sampler2D tex,\n"
    "            uniform float4 uMatR, uniform float4 uMatG, uniform float4 uMatB, uniform float4 uTint) : COLOR\n"
    "{\n"
    "    float4 c = tex2D(tex, vTexcoord);\n"
    "    float4 p = float4(c.rgb, 1.0f);\n"
    "    float3 o = float3(dot(uMatR, p), dot(uMatG, p), dot(uMatB, p));\n"
    "    return float4(saturate(o), c.a) * uTint;\n"
    "}\n";

/* PASS_LUT: effects before the Gradient Map, the map itself (brightness -> 256x1 gradient, mixed by amount),
 * then the effects after it */
static const char FRAG_LUT_SRC[] =
    "float4 main(float2 vTexcoord : TEXCOORD0, uniform sampler2D tex, uniform sampler2D lut,\n"
    "            uniform float4 uMatR, uniform float4 uMatG, uniform float4 uMatB,\n"
    "            uniform float4 uPostR, uniform float4 uPostG, uniform float4 uPostB,\n"
    "            uniform float4 uTint, uniform float4 uLut) : COLOR\n"
    "{\n"
    "    float4 c = tex2D(tex, vTexcoord);\n"
    "    float4 p = float4(c.rgb, 1.0f);\n"
    "    float3 o = saturate(float3(dot(uMatR, p), dot(uMatG, p), dot(uMatB, p)));\n"
    "    float l = dot(o, float3(0.299f, 0.587f, 0.114f));\n"
    "    float3 g = tex2D(lut, float2(l * uLut.y + uLut.z, 0.5f)).rgb;\n"
    "    float4 q = float4(lerp(o, g, uLut.x), 1.0f);\n"
    "    o = float3(dot(uPostR, q), dot(uPostG, q), dot(uPostB, q));\n"
    "    return float4(saturate(o), c.a) * uTint;\n"
    "}\n";

/* PASS_BLUR: the 17-tap kernel along a line (Linear/Gaussian Blur: uDir.xy) or towards a centre (Radial Blur:
 * (texcoord - uDir.zw) * uRad.x), then the colour matrix. The 17 taps are fetched as 9: the centre, and each pair of
 * neighbours as one bilinear fetch between them (uOff: the pairs' offsets in tap units, uW0/uW1: their weights; the
 * same sums, at about half the cost). Taps outside the picture
 * count as transparent (the quad is enlarged so the blur spills past the edges, like Vegas); the sum is
 * un-premultiplied so soft edges keep their colour. */
/* Colours are averaged weighted by their opacity. uW1.y: the input's are already multiplied by it (0: this does it),
 * uW1.z: leave the result's so (0: divide it out again). Between the passes of one blur they stay multiplied: dividing
 * after each pass but averaging as if it hadn't been done brightened the edges with every pass */
static const char FRAG_BLUR_SRC[] =
    "float inside(float2 t) { float2 s = step(float2(0.0f, 0.0f), t) * step(t, float2(1.0f, 1.0f)); return s.x * s.y; }\n"
    "float4 tap(float4 c, float2 t, float w, float pre) { c.rgb *= lerp(c.a, 1.0f, pre); return c * (w * inside(t)); }\n"
    "float4 main(float2 vTexcoord : TEXCOORD0, uniform sampler2D tex,\n"
    "            uniform float4 uMatR, uniform float4 uMatG, uniform float4 uMatB, uniform float4 uTint,\n"
    "            uniform float4 uDir, uniform float4 uRad, uniform float4 uW0, uniform float4 uW1, uniform float4 uOff) : COLOR\n"
    "{\n"
    "    float2 d = (uDir.xy + (vTexcoord - uDir.zw) * uRad.x) * 0.125f;\n"
    "    float4 c = tap(tex2D(tex, vTexcoord), vTexcoord, uW0.x, uW1.y);\n"
    "    float2 t;\n"
    "    t = vTexcoord - uOff.x * d; c += tap(tex2D(tex, t), t, uW0.y, uW1.y);\n"
    "    t = vTexcoord + uOff.x * d; c += tap(tex2D(tex, t), t, uW0.y, uW1.y);\n"
    "    t = vTexcoord - uOff.y * d; c += tap(tex2D(tex, t), t, uW0.z, uW1.y);\n"
    "    t = vTexcoord + uOff.y * d; c += tap(tex2D(tex, t), t, uW0.z, uW1.y);\n"
    "    t = vTexcoord - uOff.z * d; c += tap(tex2D(tex, t), t, uW0.w, uW1.y);\n"
    "    t = vTexcoord + uOff.z * d; c += tap(tex2D(tex, t), t, uW0.w, uW1.y);\n"
    "    t = vTexcoord - uOff.w * d; c += tap(tex2D(tex, t), t, uW1.x, uW1.y);\n"
    "    t = vTexcoord + uOff.w * d; c += tap(tex2D(tex, t), t, uW1.x, uW1.y);\n"
    "    float4 p = float4(c.rgb / lerp(max(c.a, 0.0001f), 1.0f, uW1.z), 1.0f);\n"
    "    float3 o = float3(dot(uMatR, p), dot(uMatG, p), dot(uMatB, p));\n"
    "    return float4(saturate(o), c.a) * uTint;\n"
    "}\n";

/* Linear and Gaussian Blur (a fixed direction): the same 9 taps, their texcoords worked out in the vertex program and
 * passed as varyings, so the GPU fetches them without waiting on the fragment program (much faster on this GPU than
 * texcoords computed per pixel) */
static const char VERTEX_BLURD_SRC[] =
    "void main(float3 aPosition, float2 aTexcoord, uniform float4x4 wvp, uniform float4 uDir, uniform float4 uOff,\n"
    "          float4 out vPosition : POSITION, float2 out t0 : TEXCOORD0,\n"
    "          float2 out t1 : TEXCOORD1, float2 out t2 : TEXCOORD2, float2 out t3 : TEXCOORD3, float2 out t4 : TEXCOORD4,\n"
    "          float2 out t5 : TEXCOORD5, float2 out t6 : TEXCOORD6, float2 out t7 : TEXCOORD7, float2 out t8 : TEXCOORD8)\n"
    "{\n"
    "    vPosition = mul(float4(aPosition.xy, 0.5f, 1.f), wvp) * aPosition.z;\n"
    "    float2 d = uDir.xy * 0.125f;\n"
    "    t0 = aTexcoord;\n"
    "    t1 = aTexcoord - uOff.x * d; t2 = aTexcoord + uOff.x * d;\n"
    "    t3 = aTexcoord - uOff.y * d; t4 = aTexcoord + uOff.y * d;\n"
    "    t5 = aTexcoord - uOff.z * d; t6 = aTexcoord + uOff.z * d;\n"
    "    t7 = aTexcoord - uOff.w * d; t8 = aTexcoord + uOff.w * d;\n"
    "}\n";

static const char FRAG_BLURD_SRC[] =
    "float inside(float2 t) { float2 s = step(float2(0.0f, 0.0f), t) * step(t, float2(1.0f, 1.0f)); return s.x * s.y; }\n"
    "float4 tap(float4 c, float2 t, float w, float pre) { c.rgb *= lerp(c.a, 1.0f, pre); return c * (w * inside(t)); }\n"
    "float4 main(float2 t0 : TEXCOORD0, float2 t1 : TEXCOORD1, float2 t2 : TEXCOORD2, float2 t3 : TEXCOORD3,\n"
    "            float2 t4 : TEXCOORD4, float2 t5 : TEXCOORD5, float2 t6 : TEXCOORD6, float2 t7 : TEXCOORD7,\n"
    "            float2 t8 : TEXCOORD8, uniform sampler2D tex,\n"
    "            uniform float4 uMatR, uniform float4 uMatG, uniform float4 uMatB, uniform float4 uTint,\n"
    "            uniform float4 uW0, uniform float4 uW1) : COLOR\n"
    "{\n"
    "    float4 c = tap(tex2D(tex, t0), t0, uW0.x, uW1.y);\n"
    "    c += tap(tex2D(tex, t1), t1, uW0.y, uW1.y) + tap(tex2D(tex, t2), t2, uW0.y, uW1.y);\n"
    "    c += tap(tex2D(tex, t3), t3, uW0.z, uW1.y) + tap(tex2D(tex, t4), t4, uW0.z, uW1.y);\n"
    "    c += tap(tex2D(tex, t5), t5, uW0.w, uW1.y) + tap(tex2D(tex, t6), t6, uW0.w, uW1.y);\n"
    "    c += tap(tex2D(tex, t7), t7, uW1.x, uW1.y) + tap(tex2D(tex, t8), t8, uW1.x, uW1.y);\n"
    "    float4 p = float4(c.rgb / lerp(max(c.a, 0.0001f), 1.0f, uW1.z), 1.0f);\n"
    "    float3 o = float3(dot(uMatR, p), dot(uMatG, p), dot(uMatB, p));\n"
    "    return float4(saturate(o), c.a) * uTint;\n"
    "}\n";

/* PASS_SHADOW: Track Motion 2D Shadow / Glow. The shape is the picture's alpha (4 taps, a little softened); its
 * edges get the exact box-blurred rectangle ramp over +-uSoft.zw (texcoords), so one draw makes the soft shadow. */
static const char FRAG_SHADOW_SRC[] =
    "float4 main(float2 vTexcoord : TEXCOORD0, uniform sampler2D tex, uniform float4 uTint, uniform float4 uSoft) : COLOR\n"
    "{\n"
    "    float2 t = vTexcoord;\n"
    "    float2 r = saturate((t + uSoft.zw) * uSoft.xy) - saturate((t - 1.0f + uSoft.zw) * uSoft.xy);\n"
    "    float2 h = uSoft.zw * 0.5f;\n"
    "    float a = tex2D(tex, saturate(t + h)).a + tex2D(tex, saturate(t - h)).a +\n"
    "              tex2D(tex, saturate(t + float2(h.x, -h.y))).a + tex2D(tex, saturate(t + float2(-h.x, h.y))).a;\n"
    "    return float4(uTint.rgb, uTint.a * 0.25f * a * r.x * r.y);\n"
    "}\n";


/* the non-linear colour passes share this frame: pre-matrix, the effect on o, post-matrix */
#define NL_HEAD \
    "float4 main(float2 vTexcoord : TEXCOORD0, uniform sampler2D tex,\n" \
    "            uniform float4 uMatR, uniform float4 uMatG, uniform float4 uMatB,\n" \
    "            uniform float4 uPostR, uniform float4 uPostG, uniform float4 uPostB,\n" \
    "            uniform float4 uTint, uniform float4 uFx0, uniform float4 uFx1, uniform float4 uFx2) : COLOR\n" \
    "{\n" \
    "    float4 c = tex2D(tex, vTexcoord);\n" \
    "    float4 p = float4(c.rgb, 1.0f);\n" \
    "    float3 o = saturate(float3(dot(uMatR, p), dot(uMatG, p), dot(uMatB, p)));\n"
#define NL_TAIL \
    "    float4 q2 = float4(saturate(o), 1.0f);\n" \
    "    o = float3(dot(uPostR, q2), dot(uPostG, q2), dot(uPostB, q2));\n" \
    "    return float4(saturate(o), c.a) * uTint;\n" \
    "}\n"

/* PASS_HSL: HSL Adjust as VEGAS does it, through HSL (checked within 1/255 on its presets): hue + uFx0.x (turns),
 * saturation x uFx0.y, lightness x uFx0.z */
static const char FRAG_HSL_SRC[] = NL_HEAD
    "    float4 K = float4(0.0f, -1.0f / 3.0f, 2.0f / 3.0f, -1.0f);\n"
    "    float4 a = lerp(float4(o.bg, K.wz), float4(o.gb, K.xy), step(o.b, o.g));\n"
    "    float4 q = lerp(float4(a.xyw, o.r), float4(o.r, a.yzx), step(a.x, o.r));\n"
    "    float mn = min(q.w, q.y), d = q.x - mn;\n"
    "    float h = abs(q.z + (q.w - q.y) / (6.0f * d + 0.000001f));\n"
    "    float l = (q.x + mn) * 0.5f;\n"
    "    float s = d / max(1.0f - abs(2.0f * l - 1.0f), 0.00001f);\n"
    "    h = h + uFx0.x; s = saturate(s * uFx0.y); l = saturate(l * uFx0.z);\n"
    "    float C = (1.0f - abs(2.0f * l - 1.0f)) * s;\n"
    "    float3 hr = saturate(abs(frac(h + float3(1.0f, 2.0f / 3.0f, 1.0f / 3.0f)) * 6.0f - 3.0f) - 1.0f);\n"
    "    o = l + C * (hr - 0.5f);\n"
    NL_TAIL;

/* PASS_THRESH: Threshold, each channel 0 or 1 at uFx0.x */
static const char FRAG_THRESH_SRC[] = NL_HEAD
    "    o = step(uFx0.xxx, o);\n"
    NL_TAIL;

/* PASS_SECCC: Color Corrector (Secondary). Mask: luminance (BT.601 Y x 255) rising over uFx1.yz, falling over uFx1.w..uFx2.x;
 * hue (atan2(Cr, Cb), turns) within uFx2.z of uFx2.y, fading out by uFx2.w; both smoothstep-edged. Inside: (Cb, Cr) turned and
 * scaled by uFx0.xy, then RGB ^ uFx0.z (1 / gamma) x uFx0.w (gain) + uFx1.x (offset) */
static const char FRAG_SECCC_SRC[] =
    "float ss(float a, float b, float x) { float t = saturate((x - a) / max(b - a, 0.0001f)); return t * t * (3.0f - 2.0f * t); }\n"
    NL_HEAD
    "    float y = dot(o, float3(0.299f, 0.587f, 0.114f));\n"
    "    float cb = (o.b - y) / 1.772f, cr = (o.r - y) / 1.402f;\n"
    "    float Y = y * 255.0f;\n"
    "    float m = ss(uFx1.y, uFx1.z, Y) * (1.0f - ss(uFx1.w, uFx2.x, Y));\n"
    "    float hue = atan2(cr, cb) * 0.15915494f;\n"
    "    float dd = abs(frac(hue - uFx2.y + 0.5f) - 0.5f);\n"
    "    m = m * (1.0f - ss(uFx2.z, uFx2.w, dd));\n"
    "    float cb2 = uFx0.x * cb - uFx0.y * cr, cr2 = uFx0.y * cb + uFx0.x * cr;\n"
    "    float r = y + 1.402f * cr2, b = y + 1.772f * cb2;\n"
    "    float3 n = float3(r, (y - 0.299f * r - 0.114f * b) / 0.587f, b);\n"
    "    n = pow(saturate(n), uFx0.zzz) * uFx0.w + uFx1.x;\n"
    "    o = lerp(o, n, m);\n"
    NL_TAIL;

#define WARP_HEAD \
    "float4 main(float2 vTexcoord : TEXCOORD0, uniform sampler2D tex,\n" \
    "            uniform float4 uMatR, uniform float4 uMatG, uniform float4 uMatB, uniform float4 uTint,\n" \
    "            uniform float4 uFx0, uniform float4 uFx1, uniform float4 uFx2, uniform float4 uFx3) : COLOR\n" \
    "{\n"
#define WARP_TAIL \
    "    float4 p = float4(c.rgb, 1.0f);\n" \
    "    float3 o = float3(dot(uMatR, p), dot(uMatG, p), dot(uMatB, p));\n" \
    "    return float4(saturate(o), c.a) * uTint;\n" \
    "}\n"

/* PASS_SWIRL: the picture turned around uFx0.xy by uFx1.x * (1 - r)^2 radians, r = distance / uFx0.zw (elliptical, the
 * swirl's reach); measured on VEGAS renders: uFx1.x = -15 x amount, reach = the scale (1 = the whole picture) */
static const char FRAG_SWIRL_SRC[] = WARP_HEAD
    "    float2 d = (vTexcoord - uFx0.xy) / uFx0.zw;\n"
    "    float f = saturate(1.0f - length(d));\n"
    "    float th = uFx1.x * f * f;\n"
    "    float cs = cos(th), sn = sin(th);\n"
    "    float2 t = saturate(uFx0.xy + float2(cs * d.x - sn * d.y, sn * d.x + cs * d.y) * uFx0.zw);\n"
    "    float4 c = tex2D(tex, t);\n"
    WARP_TAIL;

/* PASS_WAVE: x moved by uFx0.z * sin(uFx0.x * y + uFx1.x), y by uFx0.w * sin(uFx0.y * x + uFx1.y) (texcoords; edges stretch) */
static const char FRAG_WAVE_SRC[] = WARP_HEAD
    "    float2 v = vTexcoord;\n"
    "    float2 t = saturate(v + float2(uFx0.z * sin(uFx0.x * v.y + uFx1.x), uFx0.w * sin(uFx0.y * v.x + uFx1.y)));\n"
    "    float4 c = tex2D(tex, t);\n"
    WARP_TAIL;

/* PASS_DEFORM: Deform maps the picture through a Coons patch: corners uFx0 (TL, TR), uFx1 (BL, BR), edge bulges uFx2 (top, bottom
 * in y; left, right in x, times 4u(1-u)), then shear uFx3.xy. Each pixel's source is found by 5 Newton steps; pixels no source
 * lands on are transparent. */
static const char FRAG_DEFORM_SRC[] = WARP_HEAD
    "    float2 xy = vTexcoord, uv = xy, P = xy;\n"
    "    for (int i = 0; i < 6; i++) {\n"
    "        float2 t0 = lerp(uFx0.xy, uFx0.zw, uv.x), b0 = lerp(uFx1.xy, uFx1.zw, uv.x);\n"
    "        float2 q = lerp(t0, b0, uv.y);\n"
    "        float2 du = lerp(uFx0.zw - uFx0.xy, uFx1.zw - uFx1.xy, uv.y), dv = b0 - t0;\n"
    "        float bu = 4.0f * uv.x * (1.0f - uv.x), bv = 4.0f * uv.y * (1.0f - uv.y);\n"
    "        float kv = lerp(uFx2.x, uFx2.y, uv.y), ku = lerp(uFx2.z, uFx2.w, uv.x);\n"
    "        q = q + float2(ku * bv, kv * bu);\n"
    "        du = du + float2((uFx2.w - uFx2.z) * bv, kv * (4.0f - 8.0f * uv.x));\n"
    "        dv = dv + float2(ku * (4.0f - 8.0f * uv.y), (uFx2.y - uFx2.x) * bu);\n"
    "        P = float2(q.x + uFx3.x * (q.y - 0.5f), q.y + uFx3.y * (q.x - 0.5f));\n"
    "        float j00 = du.x + uFx3.x * du.y, j01 = dv.x + uFx3.x * dv.y, j10 = du.y + uFx3.y * du.x, j11 = dv.y + uFx3.y * dv.x;\n"
    "        float det = j00 * j11 - j01 * j10;\n"
    "        det = abs(det) < 0.000001f ? 0.000001f : det;\n"
    "        float2 r = xy - P;\n"
    "        if (i < 5) uv = uv + clamp(float2(j11 * r.x - j01 * r.y, -j10 * r.x + j00 * r.y) / det, -0.5f, 0.5f);\n"
    "    }\n"
    "    float2 e = abs(P - xy);\n"
    "    float ok = step(e.x, 0.002f) * step(e.y, 0.002f) * step(0.0f, uv.x) * step(uv.x, 1.0f) * step(0.0f, uv.y) * step(uv.y, 1.0f);\n"
    "    float4 c = tex2D(tex, saturate(uv));\n"
    "    c.a = c.a * ok;\n"
    WARP_TAIL;

/* PASS_COOKIE: Cookie Cutter. uFx0: picture size (pixels), repeats; uFx1: centre (texcoords), shape radius (pixels; the
 * rectangle: Size), border width (pixels); uFx2: feather sigma (pixels), shape, method (0 keep the inside, 1 cut it out);
 * uFx3: border colour. Coverage of the edge: a Gaussian (logistic approximation). */
static const char FRAG_COOKIE_SRC[] = WARP_HEAD
    "    float4 c = tex2D(tex, vTexcoord);\n"
    "    float2 l = (vTexcoord - (uFx1.xy - 0.5f)) * uFx0.zw;\n"
    "    float2 cell = clamp(floor(l), float2(0.0f, 0.0f), uFx0.zw - 1.0f);\n"
    "    float2 cs = uFx0.xy / uFx0.zw;\n"
    "    float2 d = (l - cell - 0.5f) * cs;\n"
    "    float R = uFx1.z, sh = uFx2.y;\n"
    "    float2 a = abs(d);\n"
    /* every shape's distance, then the chosen one picked arithmetically (no branches, no uninitialised variables) */
    "    float d0 = length(d) - R;\n"
    "    float d1 = (length(d / float2(1.511f, 1.084f)) - R) * 1.084f;\n"
    "    float d2 = (length(d / float2(1.084f, 1.511f)) - R) * 1.084f;\n"
    "    float d3 = (max(a.x / cs.x, a.y / cs.y) - R) * min(cs.x, cs.y);\n"
    "    float d4 = (a.x + a.y - R * 1.3445f) * 0.70710678f;\n"
    "    float d5 = max(a.x, a.y) - R * 0.8862f;\n"
    "    float d6 = max(d.y, max(0.8660254f * d.x - 0.5f * d.y, -0.8660254f * d.x - 0.5f * d.y)) - R * 1.02715f;\n"
    "    float dist = d0;\n"
    "    dist = lerp(dist, d1, step(0.5f, sh));\n"
    "    dist = lerp(dist, d2, step(1.5f, sh));\n"
    "    dist = lerp(dist, d3, step(2.5f, sh));\n"
    "    dist = lerp(dist, d4, step(3.5f, sh));\n"
    "    dist = lerp(dist, d5, step(4.5f, sh));\n"
    "    dist = lerp(dist, d6, step(5.5f, sh));\n"
    "    float k = 1.702f / uFx2.x;\n"
    "    float inner = 1.0f / (1.0f + exp(clamp((dist + uFx1.w) * k, -60.0f, 60.0f)));\n"
    "    float outer = 1.0f / (1.0f + exp(clamp(dist * k, -60.0f, 60.0f)));\n"
    "    float ring = saturate(outer - inner);\n"
    "    float4 p = float4(c.rgb, 1.0f);\n"
    "    float3 o = saturate(float3(dot(uMatR, p), dot(uMatG, p), dot(uMatB, p)));\n"
    "    float cut = step(0.5f, uFx2.z);\n"
    "    float al = lerp(outer, 1.0f - inner, cut);\n"
    "    float3 keep = (o * inner + uFx3.rgb * ring) / max(outer, 0.0001f);\n"
    "    float3 hole = (o * (1.0f - outer) + uFx3.rgb * ring) / max(1.0f - inner, 0.0001f);\n"
    "    o = lerp(keep, hole, cut);\n"
    "    return float4(saturate(o), c.a * al) * uTint;\n"
    "}\n";

/* PASS_RADIAL: Spherize (uFx1.y = 1) and Pinch/Punch (2). Inside the ellipse of radii uFx0.zw around uFx0.xy, a point
 * at elliptical radius r reads the picture at (1 - uFx1.x cos(pi r / 2)^uFx1.y) times its offset from the centre;
 * fitted to VEGAS renders of every preset of both (uFx1.x = 0.8 x amount; within 0.2-0.8/255 on average) */
static const char FRAG_RADIAL_SRC[] = WARP_HEAD
    "    float2 d = vTexcoord - uFx0.xy;\n"
    "    float r = length(d / uFx0.zw);\n"
    "    float h = r < 1.0f ? cos(1.5707963f * r) : 0.0f;\n"
    "    if (uFx1.y > 1.5f) h = h * h;\n"
    "    float2 t = saturate(uFx0.xy + d * (1.0f - uFx1.x * h));\n"
    "    float4 c = tex2D(tex, t);\n"
    WARP_TAIL;

/* PASS_MIRROR: the picture reflected across the line through uFx0.xy whose normal is uFx0.zw (measured in pixels:
 * uFx1.x = width / height); the side the normal points to shows the other side's reflection. Reads outside the
 * picture show the background colour uFx2 */
static const char FRAG_MIRROR_SRC[] = WARP_HEAD
    "    float2 a = float2(uFx1.x, 1.0f);\n"
    "    float s = dot((vTexcoord - uFx0.xy) * a, uFx0.zw);\n"
    "    float2 t = vTexcoord - step(0.0f, s) * 2.0f * s * uFx0.zw / a;\n"
    "    float2 ins = step(float2(0.0f, 0.0f), t) * step(t, float2(1.0f, 1.0f));\n"
    "    float4 c = lerp(uFx2, tex2D(tex, saturate(t)), ins.x * ins.y);\n"
    WARP_TAIL;

/* PASS_TV: TV Simulator, fitted to VEGAS renders of its presets. A screen of 150 x 90 cells over the picture, each with a
 * red, a green and a blue stripe and a dark line; every other row of cells darkened (interlacing); a bright band running
 * down (scan phasing); a glow added on top (phosphorescence); rows pushed sideways by smooth noise (line sync) and the
 * picture rolling (vertical sync). uFx0: cells = uv * zw + xy; uFx1: grille, interlacing, phosphorescence, band position;
 * uFx2: row shift, roll, noise seeds now / next; uFx3: blend between them, static, pattern contrast (fades where the
 * cells get smaller than the screen's pixels), band strength */
static const char FRAG_TV_SRC[] =
    "float hs(float n) { float p = frac(n * 0.1031f); p = p * (p + 33.33f); p = p * (p + p); return frac(p); }\n"
    "float4 main(float2 vTexcoord : TEXCOORD0, uniform sampler2D tex,\n"
    "            uniform float4 uMatR, uniform float4 uMatG, uniform float4 uMatB,\n"
    "            uniform float4 uPostR, uniform float4 uPostG, uniform float4 uPostB,\n"
    "            uniform float4 uTint, uniform float4 uFx0, uniform float4 uFx1, uniform float4 uFx2, uniform float4 uFx3) : COLOR\n"
    "{\n"
    "    float2 v = vTexcoord;\n"
    "    float n = v.y * 12.0f, n0 = floor(n), nf = n - n0;\n"
    "    float a0 = lerp(hs(n0 + uFx2.z), hs(n0 + 1.0f + uFx2.z), nf);\n"
    "    float a1 = lerp(hs(n0 + uFx2.w), hs(n0 + 1.0f + uFx2.w), nf);\n"
    "    float2 t = frac(v + float2(uFx2.x * (1.0f - 2.0f * lerp(a0, a1, uFx3.x)), uFx2.y));\n"
    "    float4 c = tex2D(tex, t);\n"
    "    float4 p = float4(c.rgb, 1.0f);\n"
    "    float3 o = saturate(float3(dot(uMatR, p), dot(uMatG, p), dot(uMatB, p)));\n"
    "    float3 sc = o;\n"
    "    float2 g = v * uFx0.zw + uFx0.xy;\n"
    "    float3 d = abs(frac(g.x + float3(0.23f, 0.5f, 0.74f)) - 0.5f);\n"
    "    float3 on = lerp(float3(0.37f, 0.37f, 0.37f), saturate(1.35f - 4.6f * d), uFx3.z);\n"
    "    float3 off = 1.0f - uFx1.x * (1.15f - 0.4f * o);\n"
    "    float3 tile = lerp(off, float3(1.0f, 1.0f, 1.0f) * (1.0f + 0.46f * uFx1.x), on);\n"
    "    float ln = lerp(0.22f, saturate(1.0f - 4.5f * abs(frac(g.y + 0.03f) - 0.5f)), uFx3.z);\n"
    "    float il = lerp(0.43f, saturate(1.15f - 3.03f * abs(frac(g.y * 0.5f + 0.5055f) - 0.5f)), uFx3.z);\n"
    "    float bd = saturate(1.03f - 5.81f * abs(frac(v.y * uFx0.w / 90.0f - uFx1.w + 0.5f) - 0.5f));\n"
    "    float k = 1.05f * (1.0f - 0.57f * uFx1.x * ln) * (1.0f - uFx1.y * il) * (1.0f + uFx3.w * bd);\n"
    "    float3 i = 1.0f - o;\n"
    "    float3 glow = float3(0.15f * o.r * o.r, 0.33f * (1.0f - i.g * i.g), 0.39f * (1.0f - i.b * i.b * i.b));\n"
    "    o = o * tile * k + uFx1.z * glow;\n"
    "    if (uFx3.y > 0.0f) {\n"   /* static: a little dimmer, plus noise new in every frame, 430 x 192 points, smooth downwards */
    "        float2 q = float2(floor(v.x * 430.0f), v.y * 192.0f);\n"
    "        float q0 = floor(q.y), s = uFx2.z + 37.0f * uFx3.x;\n"
    "        float r = lerp(hs(q.x + 97.0f * hs(q0 + s)), hs(q.x + 97.0f * hs(q0 + 1.0f + s)), q.y - q0);\n"
    "        o = o * (1.0f - 0.35f * uFx3.y * sqrt(uFx3.y)) + (4.2f * r - 2.1f) * uFx3.y * uFx3.y * (0.24f + 1.38f * sc);\n"
    "    }\n"
    NL_TAIL;

#define SHADER_VERSION 9   /* bump when a shader's source changes (new shaders just get compiled once) */

typedef struct {
    const char *name, *src;
    SceGxmProgram *gxp;
    SceGxmShaderPatcherId id;
    unsigned fp_failed;   /* blend variants that couldn't be made */
    SceGxmFragmentProgram *fp[BLEND_COUNT];
    const SceGxmProgramParameter *mat[3], *post[3], *tint, *lutp, *dir, *rad, *w[5], *soft, *fxu[4], *off;
    int tex_unit, lut_unit;
    int ok;
    SceGxmProgram *vgxp;   /* the vertex program its varyings come from (NULL: the common one) */
} FProg;

static FProg g_fp[PASS_COUNT] = {
    { .name = "layer", .src = FRAG_MATRIX_SRC },
    { .name = "lut", .src = FRAG_LUT_SRC },
    { .name = "blur", .src = FRAG_BLUR_SRC },
    { .name = "shadow", .src = FRAG_SHADOW_SRC },
    { .name = "hsl", .src = FRAG_HSL_SRC },
    { .name = "thresh", .src = FRAG_THRESH_SRC },
    { .name = "seccc", .src = FRAG_SECCC_SRC },
    { .name = "swirl", .src = FRAG_SWIRL_SRC },
    { .name = "wave", .src = FRAG_WAVE_SRC },
    { .name = "deform", .src = FRAG_DEFORM_SRC },
    { .name = "cookie", .src = FRAG_COOKIE_SRC },
    { .name = "radial", .src = FRAG_RADIAL_SRC },
    { .name = "mirror", .src = FRAG_MIRROR_SRC },
    { .name = "tvsim", .src = FRAG_TV_SRC },
};
/* Linear / Gaussian Blur with fetches set up in the vertex program (an extra pass, not in g_fp: chosen at draw time) */
static FProg g_blurd = { .name = "blurd", .src = FRAG_BLURD_SRC };
static SceGxmProgram *g_bv_gxp;
static SceGxmShaderPatcherId g_bv_id;
static SceGxmVertexProgram *g_bv_prog;
static const SceGxmProgramParameter *g_bv_wvp, *g_bv_dir, *g_bv_off;
static SceGxmProgram *g_vprog_gxp;
static SceGxmShaderPatcherId g_vid;
static SceGxmVertexProgram *g_vprog;
static const SceGxmProgramParameter *g_wvp;
static float g_ortho[16];
static int g_shaders_ok;
static char g_status[160] = "not initialised";

static SceGxmProgram *load_gxp(const char *path)
{
    size_t len = 0;
    uint8_t *d = file_read_all(path, &len, 16);
    if (!d) return NULL;
    if (len < 32 || memcmp(d, "GXP", 3) || sceGxmProgramCheck((SceGxmProgram *)d) < 0) { free(d); return NULL; }
    return (SceGxmProgram *)d;
}

static void save_gxp(const char *path, const SceGxmProgram *p, uint32_t size)
{
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fwrite(p, 1, size, f);
    fclose(f);
}

static void shark_log(const char *msg, shark_log_level lvl, int line)
{
    LOG("shark[%d] line %d: %s", (int)lvl, line, msg);
}

static SceGxmProgram *compile_one(const char *src, shark_type type, const char *path)
{
    uint32_t sz = (uint32_t)strlen(src);
    SceGxmProgram *p = shark_compile_shader(src, &sz, type), *out = NULL;
    if (p) {
        out = memalign(16, sz);
        if (out) { memcpy(out, p, sz); save_gxp(path, p, sz); }
    }
    shark_clear_output();
    return out;
}

static void gxp_path(char *out, size_t n, const char *name, char kind)
{
    snprintf(out, n, SHADER_DIR "/%s_%c%d.gxp", name, kind, SHADER_VERSION);
}

/* cached .gxp first; the missing ones are compiled with vitaShaRK (ur0:data/libshacccg.suprx) */
static int load_or_compile(void)
{
    char path[160];
    gxp_path(path, sizeof path, "layer", 'v');
    g_vprog_gxp = load_gxp(path);
    int missing = !g_vprog_gxp;
    for (int i = 0; i < PASS_COUNT; i++) {
        gxp_path(path, sizeof path, g_fp[i].name, 'f');
        g_fp[i].gxp = load_gxp(path);
        if (!g_fp[i].gxp) missing = 1;
    }
    gxp_path(path, sizeof path, "blurd", 'v'); g_bv_gxp = load_gxp(path);
    gxp_path(path, sizeof path, "blurd", 'f'); g_blurd.gxp = load_gxp(path);
    if (!g_bv_gxp || !g_blurd.gxp) missing = 1;
    if (!missing) return 0;
    int r = shark_init(NULL);
    if (r < 0) {
        snprintf(g_status, sizeof g_status, "no shader compiler (ur0:data/libshacccg.suprx missing, 0x%08X)", r);
        return g_vprog_gxp && g_fp[PASS_MATRIX].gxp ? 0 : -1;   /* an older cache can still cover the basics */
    }
    shark_install_log_cb(shark_log);
    shark_set_warnings_level(SHARK_WARN_LOW);
    if (!g_vprog_gxp) { gxp_path(path, sizeof path, "layer", 'v'); g_vprog_gxp = compile_one(VERTEX_SRC, SHARK_VERTEX_SHADER, path); }
    for (int i = 0; i < PASS_COUNT; i++) {
        if (g_fp[i].gxp) continue;
        gxp_path(path, sizeof path, g_fp[i].name, 'f');
        g_fp[i].gxp = compile_one(g_fp[i].src, SHARK_FRAGMENT_SHADER, path);
        if (!g_fp[i].gxp) LOG("gpu: the %s shader failed to compile", g_fp[i].name);
    }
    if (!g_bv_gxp) { gxp_path(path, sizeof path, "blurd", 'v'); g_bv_gxp = compile_one(VERTEX_BLURD_SRC, SHARK_VERTEX_SHADER, path); }
    if (!g_blurd.gxp) { gxp_path(path, sizeof path, "blurd", 'f'); g_blurd.gxp = compile_one(FRAG_BLURD_SRC, SHARK_FRAGMENT_SHADER, path); }
    if (!g_bv_gxp || !g_blurd.gxp) LOG("gpu: the blurd shaders failed to compile (blurs use the general pass)");
    shark_end();
    LOG("gpu: shaders compiled and cached in " SHADER_DIR);
    if (!g_vprog_gxp || !g_fp[PASS_MATRIX].gxp) { snprintf(g_status, sizeof g_status, "shader compilation failed (see log)"); return -1; }
    return 0;
}

static void ortho(float *m, float left, float right, float bottom, float top, float n, float f)
{
    memset(m, 0, 16 * sizeof(float));
    m[0x0] = 2.0f / (right - left);  m[0xC] = -(right + left) / (right - left);
    m[0x5] = 2.0f / (top - bottom);  m[0xD] = -(top + bottom) / (top - bottom);
    m[0xA] = -2.0f / (f - n);        m[0xE] = (f + n) / (f - n);
    m[0xF] = 1.0f;
}

static const SceGxmProgramParameter *par(const SceGxmProgram *p, const char *name)
{
    return sceGxmProgramFindParameterByName(p, name);
}

static int unit_of(const SceGxmProgram *p, const char *name)
{
    const SceGxmProgramParameter *q = par(p, name);
    return q ? (int)sceGxmProgramParameterGetResourceIndex(q) : -1;
}

/* register one fragment program and create its blend variants */
static int make_fp(FProg *f, int bl)
{
    static const struct { int src, dst, func; } BL[BLEND_COUNT] = {
        { SCE_GXM_BLEND_FACTOR_SRC_ALPHA, SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, SCE_GXM_BLEND_FUNC_ADD },   /* normal */
        { SCE_GXM_BLEND_FACTOR_SRC_ALPHA, SCE_GXM_BLEND_FACTOR_ONE, SCE_GXM_BLEND_FUNC_ADD },                   /* add */
        { SCE_GXM_BLEND_FACTOR_SRC_ALPHA, SCE_GXM_BLEND_FACTOR_ONE, SCE_GXM_BLEND_FUNC_REVERSE_SUBTRACT },      /* dst - src */
        { SCE_GXM_BLEND_FACTOR_DST_COLOR, SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, SCE_GXM_BLEND_FUNC_ADD },   /* multiply (premultiplied src) */
        { SCE_GXM_BLEND_FACTOR_ONE, SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_COLOR, SCE_GXM_BLEND_FUNC_ADD },         /* screen (premultiplied src) */
        { SCE_GXM_BLEND_FACTOR_ONE, SCE_GXM_BLEND_FACTOR_ONE, SCE_GXM_BLEND_FUNC_MAX },                         /* lighten (src towards black) */
        { SCE_GXM_BLEND_FACTOR_ONE, SCE_GXM_BLEND_FACTOR_ONE, SCE_GXM_BLEND_FUNC_MIN },                         /* darken (src towards white) */
        { SCE_GXM_BLEND_FACTOR_ZERO, SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, SCE_GXM_BLEND_FUNC_ADD },        /* cut: punch a hole */
        { SCE_GXM_BLEND_FACTOR_ONE, SCE_GXM_BLEND_FACTOR_ZERO, SCE_GXM_BLEND_FUNC_ADD },                        /* copy */
    };
    if (f->fp[bl]) return 1;
    if (f->fp_failed & (1u << bl)) return 0;
    SceGxmBlendInfo bi;
    memset(&bi, 0, sizeof bi);
    bi.colorMask = SCE_GXM_COLOR_MASK_ALL;
    bi.colorFunc = (uint8_t)BL[bl].func;
    bi.alphaFunc = SCE_GXM_BLEND_FUNC_ADD;
    bi.colorSrc = (uint8_t)BL[bl].src;
    bi.colorDst = (uint8_t)BL[bl].dst;
    bi.alphaSrc = SCE_GXM_BLEND_FACTOR_ONE;
    bi.alphaDst = bl == BLEND_COPY ? SCE_GXM_BLEND_FACTOR_ZERO : SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    if (sceGxmShaderPatcherCreateFragmentProgram(vita2d_get_shader_patcher(), f->id, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
                                                 SCE_GXM_MULTISAMPLE_NONE, &bi, f->vgxp ? f->vgxp : g_vprog_gxp, &f->fp[bl]) < 0) {
        f->fp[bl] = NULL;
        f->fp_failed |= 1u << bl;
        LOG("gpu: %s fragment program (blend %d) creation failed", f->name, bl);
        return 0;
    }
    return 1;
}

static int setup_fprog(FProg *f, SceGxmShaderPatcher *sp)
{
    if (!f->gxp || sceGxmProgramCheck(f->gxp) < 0 || sceGxmShaderPatcherRegisterProgram(sp, f->gxp, &f->id) < 0) return -1;
    static const char *MAT[3] = { "uMatR", "uMatG", "uMatB" }, *POST[3] = { "uPostR", "uPostG", "uPostB" }, *W[5] = { "uW0", "uW1", "uW2", "uW3", "uW4" };
    for (int k = 0; k < 3; k++) { f->mat[k] = par(f->gxp, MAT[k]); f->post[k] = par(f->gxp, POST[k]); }
    for (int k = 0; k < 5; k++) f->w[k] = par(f->gxp, W[k]);
    static const char *FXU[4] = { "uFx0", "uFx1", "uFx2", "uFx3" };
    for (int k = 0; k < 4; k++) f->fxu[k] = par(f->gxp, FXU[k]);
    f->off = par(f->gxp, "uOff");
    f->tint = par(f->gxp, "uTint"); f->lutp = par(f->gxp, "uLut"); f->dir = par(f->gxp, "uDir"); f->rad = par(f->gxp, "uRad"); f->soft = par(f->gxp, "uSoft");
    f->tex_unit = unit_of(f->gxp, "tex");
    f->lut_unit = unit_of(f->gxp, "lut");
    int shadow = f == &g_fp[PASS_SHADOW];
    if ((!shadow && (!f->mat[0] || !f->mat[1] || !f->mat[2])) || (shadow && !f->soft) || !f->tint || f->tex_unit < 0) return -1;
    /* the blend variants are made when first drawn (fp_for): all of them for every pass at once ran the shader
     * patcher out of room on the console (the 8th and later passes' programs failed). The plain one now, as a check */
    if (!make_fp(f, BLEND_NORMAL)) return -1;
    f->ok = 1;
    return 0;
}

int gpu_init(void)
{
    ortho(g_ortho, 0, SCREEN_W, SCREEN_H, 0, 0, 1);
    mkdir_p(SHADER_DIR);
    if (load_or_compile() < 0) { LOG("gpu: %s - effects run on the CPU", g_status); return -1; }
    SceGxmShaderPatcher *sp = vita2d_get_shader_patcher();
    if (sceGxmProgramCheck(g_vprog_gxp) < 0 || sceGxmShaderPatcherRegisterProgram(sp, g_vprog_gxp, &g_vid) < 0) {
        snprintf(g_status, sizeof g_status, "shader registration failed");
        return -1;
    }
    const SceGxmProgramParameter *pos = par(g_vprog_gxp, "aPosition"), *tc = par(g_vprog_gxp, "aTexcoord");
    g_wvp = par(g_vprog_gxp, "wvp");
    if (!pos || !tc || !g_wvp) { snprintf(g_status, sizeof g_status, "shader parameters not found"); return -1; }
    SceGxmVertexAttribute attr[2];
    SceGxmVertexStream stream;
    attr[0].streamIndex = 0; attr[0].offset = 0; attr[0].format = SCE_GXM_ATTRIBUTE_FORMAT_F32; attr[0].componentCount = 3;
    attr[0].regIndex = (unsigned short)sceGxmProgramParameterGetResourceIndex(pos);
    attr[1].streamIndex = 0; attr[1].offset = 12; attr[1].format = SCE_GXM_ATTRIBUTE_FORMAT_F32; attr[1].componentCount = 2;
    attr[1].regIndex = (unsigned short)sceGxmProgramParameterGetResourceIndex(tc);
    stream.stride = sizeof(vita2d_texture_vertex);
    stream.indexSource = SCE_GXM_INDEX_SOURCE_INDEX_16BIT;
    if (sceGxmShaderPatcherCreateVertexProgram(sp, g_vid, attr, 2, &stream, 1, &g_vprog) < 0) {
        snprintf(g_status, sizeof g_status, "vertex program creation failed");
        return -1;
    }
    if (setup_fprog(&g_fp[PASS_MATRIX], sp) < 0) { snprintf(g_status, sizeof g_status, "effect shader setup failed"); return -1; }
    for (int i = 1; i < PASS_COUNT; i++)
        if (setup_fprog(&g_fp[i], sp) < 0) LOG("gpu: %s shader unavailable (that effect falls back)", g_fp[i].name);
    /* the directional blur's own vertex program (same vertex layout) */
    if (g_bv_gxp && g_blurd.gxp && sceGxmProgramCheck(g_bv_gxp) >= 0 && sceGxmShaderPatcherRegisterProgram(sp, g_bv_gxp, &g_bv_id) >= 0) {
        const SceGxmProgramParameter *bp = par(g_bv_gxp, "aPosition"), *bt = par(g_bv_gxp, "aTexcoord");
        g_bv_wvp = par(g_bv_gxp, "wvp"); g_bv_dir = par(g_bv_gxp, "uDir"); g_bv_off = par(g_bv_gxp, "uOff");
        SceGxmVertexAttribute ba[2];
        memcpy(ba, attr, sizeof ba);
        if (bp && bt && g_bv_wvp && g_bv_dir && g_bv_off) {
            ba[0].regIndex = (unsigned short)sceGxmProgramParameterGetResourceIndex(bp);
            ba[1].regIndex = (unsigned short)sceGxmProgramParameterGetResourceIndex(bt);
            if (sceGxmShaderPatcherCreateVertexProgram(sp, g_bv_id, ba, 2, &stream, 1, &g_bv_prog) >= 0) {
                g_blurd.vgxp = g_bv_gxp;
                if (setup_fprog(&g_blurd, sp) < 0) LOG("gpu: blurd shader unavailable (blurs use the general pass)");
            }
        }
    }
    g_shaders_ok = 1;
    int nok = 0;
    for (int i = PASS_HSL; i < PASS_COUNT; i++) nok += g_fp[i].ok;
    snprintf(g_status, sizeof g_status, "GPU effect shaders ready (gradient map %s, blur %s, shadow/glow %s, %d of %d newer effects)",
             g_fp[PASS_LUT].ok ? "yes" : "no", g_fp[PASS_BLUR].ok ? "yes" : "no", g_fp[PASS_SHADOW].ok ? "yes" : "no", nok, PASS_COUNT - PASS_HSL);
    LOG("gpu: %s", g_status);
    return 0;
}

void gpu_fini(void)
{
    SceGxmShaderPatcher *sp = vita2d_get_shader_patcher();
    if (g_shaders_ok) {
        vita2d_wait_rendering_done();
        for (int k = 0; k < PASS_COUNT; k++) {
            FProg *f = &g_fp[k];
            for (int i = 0; i < BLEND_COUNT; i++) if (f->fp[i]) sceGxmShaderPatcherReleaseFragmentProgram(sp, f->fp[i]);
            if (f->gxp && f->id) sceGxmShaderPatcherUnregisterProgram(sp, f->id);
            f->ok = 0;
        }
        for (int i = 0; i < BLEND_COUNT; i++) if (g_blurd.fp[i]) sceGxmShaderPatcherReleaseFragmentProgram(sp, g_blurd.fp[i]);
        if (g_blurd.ok && g_blurd.id) sceGxmShaderPatcherUnregisterProgram(sp, g_blurd.id);
        g_blurd.ok = 0;
        if (g_bv_prog) sceGxmShaderPatcherReleaseVertexProgram(sp, g_bv_prog);
        if (g_bv_id) sceGxmShaderPatcherUnregisterProgram(sp, g_bv_id);
        if (g_vprog) sceGxmShaderPatcherReleaseVertexProgram(sp, g_vprog);
        sceGxmShaderPatcherUnregisterProgram(sp, g_vid);
    }
    g_shaders_ok = 0;
}

int gpu_shaders_ok(void) { return g_shaders_ok; }
int gpu_pass_ok(int pass) { return g_shaders_ok && pass >= 0 && pass < PASS_COUNT && g_fp[pass].ok; }
const char *gpu_status(void) { return g_status; }

/* ------------------------------------------------------------------ drawing */

static void draw_layer_v(const GpuLayer *L, vita2d_texture_vertex *v, int nv);

/* Deform as a mesh: a grid over the picture, each point moved where Deform puts it (its forward map: a few
 * multiplications a point, for a few hundred points), drawn with the plain pass. The old way inverted that map for every
 * pixel in the shader (6 Newton steps each), the slowest thing VegPlayer drew. One triangle strip, rows joined by
 * repeated points. */
#define DGX 32
#define DGY 18
#define DEFORM_NV (DGY * 2 * (DGX + 1) + 2 * (DGY - 1))

static int is_mesh(const GpuLayer *L)
{
    return g_shaders_ok && L->pass == PASS_DEFORM;
}

static int layer_nv(const GpuLayer *L)
{
    return is_mesh(L) ? DEFORM_NV + 4 : 4;   /* + a clearing quad (drawn into a render target) */
}

void gpu_draw_layer(const GpuLayer *L)
{
    int nv = layer_nv(L);
    vita2d_texture_vertex *v = vita2d_pool_memalign((unsigned)nv * sizeof(vita2d_texture_vertex), sizeof(vita2d_texture_vertex));
    if (v) draw_layer_v(L, v, nv);
}

/* the render-target passes' vertices: a mapped block of their own */
#define OWN_VB (512u << 10)
static SceUID g_own_uid = -1;
static uint8_t *g_own;
static size_t g_own_used;

void gpu_own_vertices_reset(void) { g_own_used = 0; }

void gpu_draw_layer_own(const GpuLayer *L)
{
    if (g_own_uid < 0) {
        g_own_uid = sceKernelAllocMemBlock("vp_vtx", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, OWN_VB, NULL);
        void *b = NULL;
        if (g_own_uid < 0 || sceKernelGetMemBlockBase(g_own_uid, &b) < 0 || sceGxmMapMemory(b, OWN_VB, SCE_GXM_MEMORY_ATTRIB_READ) < 0) {
            if (g_own_uid >= 0) sceKernelFreeMemBlock(g_own_uid);
            g_own_uid = -2;
            return;
        }
        g_own = b;
    }
    if (g_own_uid < 0) return;
    int nv = layer_nv(L);
    size_t need = (size_t)nv * sizeof(vita2d_texture_vertex);
    g_own_used = (g_own_used + 15) & ~(size_t)15;
    if (g_own_used + need > OWN_VB) return;
    vita2d_texture_vertex *v = (vita2d_texture_vertex *)(g_own + g_own_used);
    g_own_used += need;
    draw_layer_v(L, v, nv);
}

/* Deform's forward map (the parameters of scene.c's fx_params): picture texcoords (u, v) -> where they land, in the
 * same texcoords: the edge patch blended between its corners, the bowed edges, then the shear */
static void deform_at(const float *F, float u, float v, float *px, float *py)
{
    float t0x = F[0] + (F[2] - F[0]) * u, t0y = F[1] + (F[3] - F[1]) * u;
    float b0x = F[4] + (F[6] - F[4]) * u, b0y = F[5] + (F[7] - F[5]) * u;
    float qx = t0x + (b0x - t0x) * v, qy = t0y + (b0y - t0y) * v;
    float bu = 4.0f * u * (1.0f - u), bv = 4.0f * v * (1.0f - v);
    float kv = F[8] + (F[9] - F[8]) * v, ku = F[10] + (F[11] - F[10]) * u;
    qx += ku * bv; qy += kv * bu;
    *px = qx + F[12] * (qy - 0.5f);
    *py = qy + F[13] * (qx - 0.5f);
}

/* the mesh's vertices: texcoords on the grid, positions through the layer's own texcoord -> screen map (affine, from its
 * first three corners; the depth likewise) */
static void deform_mesh(const GpuLayer *L, vita2d_texture_vertex *v)
{
    float u0 = L->u[0], v0 = L->v[0], du1 = L->u[1] - u0, dv1 = L->v[1] - v0, du2 = L->u[2] - u0, dv2 = L->v[2] - v0;
    float det = du1 * dv2 - du2 * dv1;
    if (fabsf(det) < 1e-9f) det = 1e-9f;
    float q0 = L->q[0] > 0 ? L->q[0] : 1, q1 = L->q[1] > 0 ? L->q[1] : 1, q2 = L->q[2] > 0 ? L->q[2] : 1;
    int n = 0;
    for (int r = 0; r < DGY; r++) {
        if (r) { v[n] = v[n - 1]; n++; }   /* join rows: repeat the last point, then (below) this row's first */
        for (int c = 0; c <= DGX; c++)
            for (int k = 0; k < 2; k++) {
                float tu = (float)c / DGX, tv = (float)(r + k) / DGY, px, py;
                deform_at(L->fxp, tu, tv, &px, &py);
                /* screen point of texcoord (px, py): (px, py) = uv0 + a (uv1 - uv0) + b (uv2 - uv0) */
                float a = ((px - u0) * dv2 - (py - v0) * du2) / det, b = (du1 * (py - v0) - dv1 * (px - u0)) / det;
                vita2d_texture_vertex *o = &v[n++];
                o->x = L->x[0] + a * (L->x[1] - L->x[0]) + b * (L->x[2] - L->x[0]);
                o->y = L->y[0] + a * (L->y[1] - L->y[0]) + b * (L->y[2] - L->y[0]);
                o->z = q0 + a * (q1 - q0) + b * (q2 - q0);
                if (o->z < 0.05f) o->z = 0.05f;
                o->u = tu; o->v = tv;
                if (r && c == 0 && k == 0) { v[n] = *o; n++; }
            }
    }
}

static void draw_layer_v(const GpuLayer *L, vita2d_texture_vertex *v, int nv)
{
    /* a Deform layer cut into pieces (Pan/Crop window): its grid covers the whole picture, drawn with the first piece */
    if (is_mesh(L) && L->tex_prev) return;
    /* z carries the corner's perspective depth: the vertex program scales the whole clip position by it, so the
     * picture lands where it did and its texcoords are interpolated in perspective (3D Track Motion) */
    for (int i = 0; i < 4; i++) {
        v[i].x = L->x[i]; v[i].y = L->y[i]; v[i].z = g_shaders_ok && L->q[i] > 0 ? L->q[i] : (g_shaders_ok ? 1.0f : 0.5f);
        v[i].u = L->u[i]; v[i].v = L->v[i];
    }

    if (!g_shaders_ok) {
        /* vita2d's own textured program: transforms, opacity and add-blend only (effects were baked on the CPU) */
        vita2d_texture t;
        memset(&t, 0, sizeof t);
        t.gxm_tex = *L->tex;
        unsigned a = (unsigned)CLAMP(L->tint[3] * 255.0f + 0.5f, 0, 255);
        unsigned r = (unsigned)CLAMP(L->tint[0] * 255.0f + 0.5f, 0, 255);
        unsigned g = (unsigned)CLAMP(L->tint[1] * 255.0f + 0.5f, 0, 255);
        unsigned b = (unsigned)CLAMP(L->tint[2] * 255.0f + 0.5f, 0, 255);
        if (L->blend == BLEND_ADD) vita2d_set_blend_mode_add(1);
        vita2d_draw_array_textured(&t, SCE_GXM_PRIMITIVE_TRIANGLE_STRIP, v, 4, RGBA8(r, g, b, a));
        if (L->blend == BLEND_ADD) vita2d_set_blend_mode_add(0);
        return;
    }

    int mesh = is_mesh(L) && nv >= DEFORM_NV + 4;
    int pass = L->pass >= 0 && L->pass < PASS_COUNT && g_fp[L->pass].ok ? L->pass : PASS_MATRIX;
    if (pass == PASS_LUT && !L->lut) pass = PASS_MATRIX;
    if (mesh) pass = PASS_MATRIX;   /* the grid does the moving; the pixels just take the colour matrix */
    int bl = L->blend >= 0 && L->blend < BLEND_COUNT ? L->blend : BLEND_NORMAL;
    if (!make_fp(&g_fp[pass], bl)) {   /* no room for that variant: the effect without its pass, or the plain blend */
        if (make_fp(&g_fp[PASS_MATRIX], bl)) pass = PASS_MATRIX;
        else bl = BLEND_NORMAL;
    }
    /* the blur's 17 weights as 9 fetches: the centre, then each pair of neighbours (k, k+1) as one bilinear fetch at
     * their weighted position */
    float bw[8] = { 0 }, boff[4] = { 0 };
    int blurd = 0;
    if (pass == PASS_BLUR) {
        bw[0] = L->w[8];
        for (int j = 0; j < 4; j++) {
            float a = L->w[8 + 2 * j + 1], b = L->w[8 + 2 * j + 2], t = a + b;
            bw[1 + j] = t;
            boff[j] = t > 0 ? ((2 * j + 1) * a + (2 * j + 2) * b) / t : (float)(2 * j + 1);
        }
        bw[5] = L->w[17]; bw[6] = L->w[18];
        blurd = L->rad[0] == 0 && g_blurd.ok && g_bv_prog && make_fp(&g_blurd, bl);
    }
    const FProg *f = blurd ? &g_blurd : &g_fp[pass];
    SceGxmContext *ctx = vita2d_get_context();
    sceGxmSetVertexProgram(ctx, blurd ? g_bv_prog : g_vprog);
    sceGxmSetFragmentProgram(ctx, f->fp[bl]);
    void *vbuf, *fbuf;
    sceGxmReserveVertexDefaultUniformBuffer(ctx, &vbuf);
    if (blurd) {
        sceGxmSetUniformDataF(vbuf, g_bv_wvp, 0, 16, g_ortho);
        sceGxmSetUniformDataF(vbuf, g_bv_dir, 0, 4, L->dir);
        sceGxmSetUniformDataF(vbuf, g_bv_off, 0, 4, boff);
    } else sceGxmSetUniformDataF(vbuf, g_wvp, 0, 16, g_ortho);
    sceGxmReserveFragmentDefaultUniformBuffer(ctx, &fbuf);
    for (int k = 0; k < 3; k++) if (f->mat[k]) sceGxmSetUniformDataF(fbuf, f->mat[k], 0, 4, L->m + 4 * k);
    sceGxmSetUniformDataF(fbuf, f->tint, 0, 4, L->tint);
    if (pass == PASS_LUT) {
        for (int k = 0; k < 3; k++) if (f->post[k]) sceGxmSetUniformDataF(fbuf, f->post[k], 0, 4, L->m2 + 4 * k);
        if (f->lutp) sceGxmSetUniformDataF(fbuf, f->lutp, 0, 4, L->lutp);
        if (f->lut_unit >= 0) sceGxmSetFragmentTexture(ctx, (unsigned)f->lut_unit, L->lut);
    } else if (pass == PASS_BLUR) {
        if (f->dir) sceGxmSetUniformDataF(fbuf, f->dir, 0, 4, L->dir);
        if (f->rad) sceGxmSetUniformDataF(fbuf, f->rad, 0, 4, L->rad);
        if (f->off) sceGxmSetUniformDataF(fbuf, f->off, 0, 4, boff);
        for (int k = 0; k < 2; k++) if (f->w[k]) sceGxmSetUniformDataF(fbuf, f->w[k], 0, 4, bw + 4 * k);
    } else if (pass == PASS_SHADOW) {
        sceGxmSetUniformDataF(fbuf, f->soft, 0, 4, L->soft);
    } else if (pass >= PASS_HSL) {
        for (int k = 0; k < 3; k++) if (f->post[k]) sceGxmSetUniformDataF(fbuf, f->post[k], 0, 4, L->m2 + 4 * k);
        for (int k = 0; k < 4; k++) if (f->fxu[k]) sceGxmSetUniformDataF(fbuf, f->fxu[k], 0, 4, L->fxp + 4 * k);
    }
    sceGxmSetFragmentTexture(ctx, (unsigned)f->tex_unit, L->tex);
    if (mesh) {
        if (bl == BLEND_COPY) {
            /* into a render target: clear the layer's quad first (transparent), since the grid leaves parts uncovered */
            static const float zero[4] = { 0, 0, 0, 0 };
            sceGxmSetUniformDataF(fbuf, f->tint, 0, 4, zero);
            sceGxmSetVertexStream(ctx, 0, v);
            sceGxmDraw(ctx, SCE_GXM_PRIMITIVE_TRIANGLE_STRIP, SCE_GXM_INDEX_FORMAT_U16, vita2d_get_linear_indices(), 4);
            sceGxmReserveVertexDefaultUniformBuffer(ctx, &vbuf);
            sceGxmSetUniformDataF(vbuf, g_wvp, 0, 16, g_ortho);
            sceGxmReserveFragmentDefaultUniformBuffer(ctx, &fbuf);
            for (int k = 0; k < 3; k++) if (f->mat[k]) sceGxmSetUniformDataF(fbuf, f->mat[k], 0, 4, L->m + 4 * k);
            sceGxmSetUniformDataF(fbuf, f->tint, 0, 4, L->tint);
        }
        deform_mesh(L, v + 4);
        sceGxmSetVertexStream(ctx, 0, v + 4);
        sceGxmDraw(ctx, SCE_GXM_PRIMITIVE_TRIANGLE_STRIP, SCE_GXM_INDEX_FORMAT_U16, vita2d_get_linear_indices(), DEFORM_NV);
        return;
    }
    sceGxmSetVertexStream(ctx, 0, v);
    sceGxmDraw(ctx, SCE_GXM_PRIMITIVE_TRIANGLE_STRIP, SCE_GXM_INDEX_FORMAT_U16, vita2d_get_linear_indices(), 4);
}
