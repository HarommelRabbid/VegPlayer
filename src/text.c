/* text.c - see text.h. Letters are outlines from FreeType (or, without any font file, the console's own PVF fonts),
 * drawn into a coverage mask of the frame; the outline and the shadow are made from that mask. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <dirent.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_OUTLINE_H
#include FT_SFNT_NAMES_H
#include FT_TRUETYPE_IDS_H
#include FT_TRUETYPE_TABLES_H
#ifdef __vita__
#include <psp2/pvf.h>
#endif
#include "common.h"
#include "text.h"

/* ------------------------------------------------------------------ the font files */

#define MAX_FONTS 256
#define MAX_NAMES 10
typedef struct {
    char path[400], file[128];
    int index, bold, italic;
    char name[MAX_NAMES][80]; int nname;   /* simplified family and full names */
    char family[80];
    FT_Face face;
} Font;
typedef struct { char from[80], to[128]; } MapEnt;

static FT_Library g_ft;
static Font *g_fonts; static int g_nfonts;
static MapEnt g_map[64]; static int g_nmap;

/* names are compared without case, spaces, hyphens and underscores */
static void simplify(const char *s, char *out, size_t n)
{
    size_t o = 0;
    for (; *s && o + 1 < n; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == ' ' || c == '-' || c == '_' || c == '\t' || c == '\r' || c == '\n' || c == '"') continue;
        out[o++] = (char)(c < 0x80 ? tolower(c) : c);
    }
    out[o] = 0;
}

static void add_name(Font *f, const char *s)
{
    char k[80];
    simplify(s, k, sizeof k);
    if (!k[0]) return;
    for (int i = 0; i < f->nname; i++) if (!strcmp(f->name[i], k)) return;
    if (f->nname < MAX_NAMES) snprintf(f->name[f->nname++], sizeof f->name[0], "%s", k);
}

static void utf16be(const uint8_t *p, unsigned n, char *out, size_t sz)
{
    size_t o = 0;
    for (unsigned i = 0; i + 1 < n && o + 4 < sz; i += 2) {
        unsigned c = (unsigned)p[i] << 8 | p[i + 1];
        if (c >= 0xD800 && c < 0xE000) continue;
        if (c < 0x80) out[o++] = (char)c;
        else if (c < 0x800) { out[o++] = (char)(0xC0 | c >> 6); out[o++] = (char)(0x80 | (c & 63)); }
        else { out[o++] = (char)(0xE0 | c >> 12); out[o++] = (char)(0x80 | (c >> 6 & 63)); out[o++] = (char)(0x80 | (c & 63)); }
    }
    out[o] = 0;
}

static void add_file(const char *dir, const char *file)
{
    char path[400];
    if (snprintf(path, sizeof path, "%s/%s", dir, file) >= (int)sizeof path) return;
    for (int i = 0, n = 1; i < n && i < 32 && g_nfonts < MAX_FONTS; i++) {
        FT_Face fc;
        if (FT_New_Face(g_ft, path, i, &fc)) { if (!i) LOG("fonts: can't read %s", path); return; }
        n = (int)fc->num_faces;
        if (!FT_IS_SCALABLE(fc)) { FT_Done_Face(fc); continue; }
        Font *f = &g_fonts[g_nfonts];
        memset(f, 0, sizeof *f);
        snprintf(f->path, sizeof f->path, "%s", path);
        snprintf(f->file, sizeof f->file, "%s", file);
        f->index = i;
        f->bold = (fc->style_flags & FT_STYLE_FLAG_BOLD) != 0;
        f->italic = (fc->style_flags & FT_STYLE_FLAG_ITALIC) != 0;
        snprintf(f->family, sizeof f->family, "%s", fc->family_name ? fc->family_name : file);
        if (fc->family_name) add_name(f, fc->family_name);
        unsigned nn = FT_Get_Sfnt_Name_Count(fc);
        for (unsigned k = 0; k < nn; k++) {
            FT_SfntName sn;
            if (FT_Get_Sfnt_Name(fc, k, &sn) || sn.platform_id != TT_PLATFORM_MICROSOFT) continue;
            if (sn.name_id != 1 && sn.name_id != 4 && sn.name_id != 16) continue;
            char nm[160];
            utf16be(sn.string, sn.string_len, nm, sizeof nm);
            add_name(f, nm);
        }
        FT_Done_Face(fc);
        g_nfonts++;
    }
}

static void scan_dir(const char *dir)
{
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) && g_nfonts < MAX_FONTS)
        if (e->d_name[0] != '.' && (str_iends(e->d_name, ".ttf") || str_iends(e->d_name, ".otf") || str_iends(e->d_name, ".ttc")))
            add_file(dir, e->d_name);
    closedir(d);
}

static void read_map(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) return;
    char ln[400];
    while (fgets(ln, sizeof ln, f) && g_nmap < 64) {
        char *s = ln, *eq = strchr(ln, '=');
        if (!strncmp(s, "\xEF\xBB\xBF", 3)) s += 3;
        while (*s == ' ' || *s == '\t') s++;
        if (*s == '#' || !eq || eq < s) continue;
        *eq++ = 0;
        while (*eq == ' ' || *eq == '\t') eq++;
        size_t n = strlen(eq);
        while (n && isspace((unsigned char)eq[n - 1])) eq[--n] = 0;
        MapEnt *m = &g_map[g_nmap];
        simplify(s, m->from, sizeof m->from);
        snprintf(m->to, sizeof m->to, "%s", eq);
        if (m->from[0] && m->to[0]) g_nmap++;
    }
    fclose(f);
}

void text_fonts_free(void)
{
    for (int i = 0; i < g_nfonts; i++) if (g_fonts[i].face) FT_Done_Face(g_fonts[i].face);
    free(g_fonts); g_fonts = NULL; g_nfonts = g_nmap = 0;
    if (g_ft) { FT_Done_FreeType(g_ft); g_ft = NULL; }
}

void text_fonts_scan(const char *dir, const char *map, const char *extra)
{
    text_fonts_free();
    if (FT_Init_FreeType(&g_ft)) { g_ft = NULL; LOG("fonts: FreeType failed to start"); return; }
    g_fonts = calloc(MAX_FONTS, sizeof *g_fonts);
    if (!g_fonts) return;
    if (extra) scan_dir(extra);
    if (dir) scan_dir(dir);
    if (map) read_map(map);
    LOG("fonts: %d in the fonts folder, %d replacements in fonts.txt", g_nfonts, g_nmap);
}

void text_fonts_setup(void)
{
    mkdir_p(FONT_DIR);
    if (file_exists(FONT_MAP)) return;
    FILE *f = fopen(FONT_MAP, "w");
    if (!f) return;
    fputs("# Fonts for the text in .veg projects.\n"
          "#\n"
          "# Copy the fonts (.ttf, .otf, .ttc) your projects use into this folder: they are found by the name written inside\n"
          "# them, whatever the file is called. A \"fonts\" folder next to a .veg works too.\n"
          "#\n"
          "# To use another font instead, write one line per font: the name in the project = a font's name, or its file here\n"
          "#\n"
          "# Square721 BT = Arial\n"
          "# Ink Free = MyHandwriting.ttf\n", f);
    fclose(f);
}

static Font *best_style(const char *key, int by_file, int bold, int italic)
{
    Font *r = NULL; int rs = -1;
    for (int i = 0; i < g_nfonts; i++) {
        Font *f = &g_fonts[i];
        int hit = 0;
        if (by_file) hit = str_ieq(f->file, key);
        else for (int k = 0; k < f->nname; k++) if (!strcmp(f->name[k], key)) hit = 1;
        if (!hit) continue;
        int s = (f->bold == !!bold) * 2 + (f->italic == !!italic);
        if (s > rs) { rs = s; r = f; }
    }
    return r;
}

/* the name as asked (how = 1), else a replacement (2), else NULL: the console's font (0) */
static Font *find_font(const char *name, int bold, int italic, int *how)
{
    /* free fonts made to the same widths as (or close to) the usual Windows ones */
    static const char *ALT[][5] = {
        { "arial", "liberationsans", "arimo", "helvetica" },
        { "verdana", "dejavusans", "bitstreamverasans", "tahoma" },
        { "tahoma", "verdana", "dejavusans" },
        { "timesnewroman", "liberationserif", "tinos" },
        { "couriernew", "liberationmono", "cousine" },
        { "comicsansms", "comicrelief", "comicneue" },
        { "georgia", "gelasio" }, { "calibri", "carlito" }, { "cambria", "caladea" },
        { "impact", "anton", "leaguegothic" }, { "trebuchetms", "firasans" },
    };
    char k[80];
    Font *f;
    simplify(name, k, sizeof k);
    *how = 2;
    for (int i = 0; i < g_nmap; i++) if (!strcmp(g_map[i].from, k)) {
        if ((f = best_style(g_map[i].to, 1, bold, italic))) return f;
        char k2[80];
        simplify(g_map[i].to, k2, sizeof k2);
        if ((f = best_style(k2, 0, bold, italic))) return f;
        LOG("fonts.txt: \"%s\" isn't in the fonts folder", g_map[i].to);
    }
    *how = 1;
    if ((f = best_style(k, 0, bold, italic))) return f;
    *how = 2;
    for (size_t i = 0; i < sizeof ALT / sizeof *ALT; i++) if (!strcmp(ALT[i][0], k))
        for (int q = 1; q < 5 && ALT[i][q]; q++) if ((f = best_style(ALT[i][q], 0, bold, italic))) return f;
    /* Windows draws a font it doesn't have with Arial */
    for (int q = 0; q < 4 && ALT[0][q]; q++) if ((f = best_style(ALT[0][q], 0, bold, italic))) return f;
    *how = 0;
    return NULL;
}

int text_font_lookup(const char *name, int bold, int italic, char *out, size_t outsz)
{
    int how = 0;
    Font *f = find_font(name, bold, italic, &how);
    if (!f) snprintf(out, outsz, "%s: missing, drawn with the Vita's font", name);
    else if (how == 2) snprintf(out, outsz, "%s: drawn with %s", name, f->family);
    else snprintf(out, outsz, "%s", name);
    return how;
}

int text_describe(const VegText *t, char *out, size_t outsz)
{
    char used[VEG_TEXT_STYLES] = { 0 }, seen[4][96];
    int ns = 0, ok = 1;
    size_t o = 0;
    out[0] = 0;
    for (int i = 0; i < t->n; i++) if (t->cp[i] > ' ') used[t->style[i]] = 1;
    for (int i = 0; i < t->nst; i++) {
        int dup = !used[i];
        for (int k = 0; k < ns; k++) if (!strcmp(seen[k], t->st[i].font)) dup = 1;
        if (dup || ns >= 4) continue;
        snprintf(seen[ns++], sizeof seen[0], "%s", t->st[i].font);
        char d[200];
        if (text_font_lookup(t->st[i].font, t->st[i].bold, t->st[i].italic, d, sizeof d) != 1) ok = 0;
        int w = snprintf(out + o, outsz - o, "%s%s", o ? "; " : "font ", d);
        if (w > 0) o = MIN(o + (size_t)w, outsz - 1);
    }
    return ok;
}

/* ------------------------------------------------------------------ the console's own fonts */

#ifdef __vita__
static struct { ScePvfLibId lib; ScePvfFontId f[2]; int nf, tried; float unit; } g_pvf;   /* unit: char size per pixel of em */

static ScePvfPointer pv_alloc(ScePvfPointer u, ScePvfU32 n) { (void)u; return malloc(n); }
static ScePvfPointer pv_realloc(ScePvfPointer u, ScePvfPointer p, ScePvfU32 n) { (void)u; return realloc(p, n); }
static void pv_free(ScePvfPointer u, ScePvfPointer p) { (void)u; free(p); }

static int pvf_open(void)
{
    if (g_pvf.tried) return g_pvf.nf > 0;
    g_pvf.tried = 1;
    ScePvfInitRec init = { NULL, 2, NULL, NULL, pv_alloc, pv_realloc, pv_free };
    ScePvfError err = 0;
    g_pvf.lib = scePvfNewLib(&init, &err);
    if (err != 0) { LOG("fonts: no system font library (0x%08X)", (unsigned)err); return 0; }
    scePvfSetEM(g_pvf.lib, 72.0f / (10.125f * 128.0f));
    scePvfSetResolution(g_pvf.lib, 128.0f, 128.0f);
    static const int LANG[2] = { SCE_PVF_DEFAULT_LANGUAGE_CODE, SCE_PVF_LANGUAGE_J };
    for (int i = 0; i < 2; i++) {
        ScePvfFontStyleInfo st;
        memset(&st, 0, sizeof st);
        st.languageCode = (ScePvfU16)LANG[i];
        st.familyCode = SCE_PVF_DEFAULT_FAMILY_CODE;
        st.style = SCE_PVF_DEFAULT_STYLE_CODE;
        ScePvfFontIndex idx = scePvfFindOptimumFont(g_pvf.lib, &st, &err);
        if (err != 0) continue;
        ScePvfFontId h = scePvfOpen(g_pvf.lib, idx, 0, &err);
        if (err == 0) g_pvf.f[g_pvf.nf++] = h;
    }
    if (!g_pvf.nf) return 0;
    /* what a character size means in pixels: measured on a capital H (0.72 of the em in a font of this kind) */
    ScePvfCharInfo ci;
    scePvfSetCharSize(g_pvf.f[0], 10.0f, 10.0f);
    g_pvf.unit = 1.0f;
    if (scePvfGetCharInfo(g_pvf.f[0], 'H', &ci) >= 0 && ci.glyphMetrics.horizontalBearingY64 > 0)
        g_pvf.unit = 10.0f / (ci.glyphMetrics.horizontalBearingY64 / 64.0f / 0.72f);
    LOG("fonts: system font, size %.3f per pixel", (double)g_pvf.unit);
    return 1;
}
#endif

/* ------------------------------------------------------------------ letters */

typedef struct { uint8_t *m; int w, h; int x0, y0, x1, y1; } Mask;   /* x0..y1: what has been drawn on */

static void mask_blit(Mask *M, const uint8_t *b, int bw, int bh, int pitch, int x, int y)
{
    for (int j = MAX(0, -y); j < bh && y + j < M->h; j++) {
        uint8_t *d = M->m + (size_t)(y + j) * (size_t)M->w + x;
        const uint8_t *s = b + (ptrdiff_t)j * pitch;
        for (int i = MAX(0, -x); i < bw && x + i < M->w; i++) if (s[i] > d[i]) d[i] = s[i];
    }
    if (bw > 0 && bh > 0) {
        M->x0 = MIN(M->x0, MAX(x, 0)); M->y0 = MIN(M->y0, MAX(y, 0));
        M->x1 = MAX(M->x1, MIN(x + bw, M->w)); M->y1 = MAX(M->y1, MIN(y + bh, M->h));
    }
}

typedef struct { FT_Face face; double em, asc, desc; int fake_bold, fake_ital, sys; } Run;   /* em, asc, desc: pixels */

static void run_open(Run *r, const VegTextStyle *st, double em)
{
    int how = 0;
    Font *f = find_font(st->font, st->bold, st->italic, &how);
    memset(r, 0, sizeof *r);
    r->em = em;
    r->asc = 0.905 * em; r->desc = 0.212 * em;   /* Arial's */
    r->fake_bold = st->bold; r->fake_ital = st->italic;
    if (f && !f->face && FT_New_Face(g_ft, f->path, f->index, &f->face)) f->face = NULL;
    if (!f || !f->face) { r->sys = 1; return; }
    r->face = f->face;
    if (f->bold) r->fake_bold = 0;
    if (f->italic) r->fake_ital = 0;
    /* Windows' line height: OS/2's winAscent / winDescent */
    double u = f->face->units_per_EM ? f->face->units_per_EM : 1000;
    TT_OS2 *os = FT_Get_Sfnt_Table(f->face, FT_SFNT_OS2);
    if (os && os->version != 0xFFFF && os->usWinAscent) { r->asc = os->usWinAscent / u * em; r->desc = os->usWinDescent / u * em; }
    else { r->asc = f->face->ascender / u * em; r->desc = -f->face->descender / u * em; }
}

/* how much further apart Windows sets the letters of a made-up bold, spaces less (measured on a VEGAS render, Ink Free) */
static double fake_adv(uint32_t c, double em) { return c == ' ' || c == 0xA0 ? em / 100 : em / 40; }

/* a letter's advance in pixels; with a mask, also draw it with its pen at (x, y) */
static double letter(const Run *r, uint32_t c, Mask *M, double x, double y)
{
    if (r->face) {
        FT_UInt gi = FT_Get_Char_Index(r->face, c);
        if (gi || c <= ' ' || c == 0xA0) {
            if (r->em < 1 || r->em > 4000) return 0;
            FT_Set_Char_Size(r->face, 0, (FT_F26Dot6)(r->em * 64 + 0.5), 72, 72);
            if (FT_Load_Glyph(r->face, gi, FT_LOAD_NO_HINTING | FT_LOAD_NO_BITMAP)) return 0;
            FT_GlyphSlot g = r->face->glyph;
            double adv = g->linearHoriAdvance / 65536.0 + (r->fake_bold ? fake_adv(c, r->em) : 0);
            if (M && g->format == FT_GLYPH_FORMAT_OUTLINE && g->outline.n_points > 0) {
                FT_Outline *o = &g->outline;
                if (r->fake_bold) {   /* checked on VEGAS output with Ink Free: strokes, height and spacing all grow by 1/40 em */
                    FT_Pos k = (FT_Pos)(r->em * 64 / 40);
                    FT_Outline_EmboldenXY(o, k, k);
                    FT_Outline_Translate(o, 0, -k / 7);
                }
                if (r->fake_ital) { FT_Matrix sk = { 0x10000, 0x5700, 0, 0x10000 }; FT_Outline_Transform(o, &sk); }
                double fx = floor(x), fy = floor(y);
                FT_Outline_Translate(o, (FT_Pos)((x - fx) * 64), -(FT_Pos)((y - fy) * 64));
                if (fabs(fx) < 30000 && fabs(fy) < 30000 && !FT_Render_Glyph(g, FT_RENDER_MODE_NORMAL) && g->bitmap.buffer)
                    mask_blit(M, g->bitmap.buffer, (int)g->bitmap.width, (int)g->bitmap.rows, g->bitmap.pitch, (int)fx + g->bitmap_left, (int)fy - g->bitmap_top);
            }
            return adv;
        }
    }
#ifdef __vita__
    if (pvf_open()) {
        /* Latin first, the Japanese font for what that one can't have */
        ScePvfFontId f = g_pvf.f[c >= 0x2E80 && g_pvf.nf > 1 ? 1 : 0];
        ScePvfCharInfo ci; ScePvfIrect rc;
        float sz = (float)r->em * g_pvf.unit;
        scePvfSetCharSize(f, sz, sz);
        if (scePvfGetCharInfo(f, (ScePvfCharCode)c, &ci) < 0) return 0;
        double adv = ci.glyphMetrics.horizontalAdvance64 / 64.0 + (r->fake_bold ? fake_adv(c, r->em) : 0);
        if (M && scePvfGetCharImageRect(f, (ScePvfCharCode)c, &rc) >= 0 && rc.width && rc.height && fabs(x) < 30000 && fabs(y) < 30000) {
            int ix = (int)floor(ci.glyphMetrics.horizontalBearingX64 / 64.0), iy = (int)ceil(ci.glyphMetrics.horizontalBearingY64 / 64.0);
            int bw = rc.width + 4, bh = rc.height + 4;
            uint8_t *b = calloc((size_t)bw, (size_t)bh);
            if (b) {
                ScePvfUserImageBufferRec im;
                memset(&im, 0, sizeof im);
                im.pixelFormat = SCE_PVF_USERIMAGE_DIRECT8;
                im.xPos64 = (int)((1 - ix + (x - floor(x))) * 64); im.yPos64 = (int)((1 + iy + (y - floor(y))) * 64);
                im.rect.width = (ScePvfU16)bw; im.rect.height = (ScePvfU16)bh; im.bytesPerLine = (ScePvfU16)bw;
                im.buffer = b;
                if (scePvfGetCharGlyphImage(f, (ScePvfCharCode)c, &im) >= 0)
                    for (int k = 0, nk = r->fake_bold ? MAX(1, (int)(r->em / 40 + 0.5)) : 0; k <= nk; k++)
                        mask_blit(M, b, bw, bh, bw, (int)floor(x) - 1 + ix + k, (int)floor(y) - 1 - iy);
                free(b);
            }
        }
        return adv;
    }
#endif
    return c <= ' ' ? r->em * 0.28 : 0;
}

/* the font's own closer spacing of pairs like "TA" (its kern table), pixels. Seen in the legacy generator's render */
static double kern(const VegText *t, const Run *run, int i, int end)
{
    if (!t->legacy || i + 1 >= end || t->style[i] != t->style[i + 1]) return 0;
    const Run *r = &run[t->style[i]];
    FT_Vector k = { 0, 0 };
    if (!r->face || !FT_HAS_KERNING(r->face) || !r->face->units_per_EM) return 0;
    if (FT_Get_Kerning(r->face, FT_Get_Char_Index(r->face, t->cp[i]), FT_Get_Char_Index(r->face, t->cp[i + 1]), FT_KERNING_UNSCALED, &k)) return 0;
    return (double)k.x / r->face->units_per_EM * r->em;
}

/* ------------------------------------------------------------------ outline and shadow */

/* squared distance transform of one line (Felzenszwalb) */
static void dt1(const float *f, float *d, int n, int *v, float *z)
{
    int k = 0;
    v[0] = 0; z[0] = -1e20f; z[1] = 1e20f;
    for (int q = 1; q < n; q++) {
        float s;
        for (;;) {
            int p = v[k];
            s = ((f[q] + (float)q * q) - (f[p] + (float)p * p)) / (float)(2 * (q - p));
            if (s <= z[k] && k > 0) k--; else break;
        }
        if (s <= z[k]) { v[0] = q; z[0] = -1e20f; z[1] = 1e20f; k = 0; continue; }
        k++; v[k] = q; z[k] = s; z[k + 1] = 1e20f;
    }
    k = 0;
    for (int q = 0; q < n; q++) { while (z[k + 1] < q) k++; float dx = (float)(q - v[k]); d[q] = dx * dx + f[v[k]]; }
}

/* dst = src grown by r pixels, smooth edges: worked out at twice the size, over the used part only */
static int grow(const Mask *src, Mask *dst, double r)
{
    int pad = (int)ceil(r) + 2;
    int x0 = MAX(0, src->x0 - pad), y0 = MAX(0, src->y0 - pad), x1 = MIN(src->w, src->x1 + pad), y1 = MIN(src->h, src->y1 + pad);
    if (x1 <= x0 || y1 <= y0) return 0;
    int W = (x1 - x0) * 2, H = (y1 - y0) * 2, L = MAX(W, H);
    float *g = malloc(sizeof(float) * (size_t)W * (size_t)H), *a = malloc(sizeof(float) * (size_t)L), *b = malloc(sizeof(float) * (size_t)L),
          *z = malloc(sizeof(float) * (size_t)(L + 1));
    int *v = malloc(sizeof(int) * (size_t)L), ok = g && a && b && z && v;
    if (ok) {
        for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) {
            /* the mask between its pixels: a quarter of a pixel off their centres */
            int X = x0 + x / 2, Y = y0 + y / 2, X2 = X + (x & 1 ? 1 : -1), Y2 = Y + (y & 1 ? 1 : -1);
            X2 = CLAMP(X2, 0, src->w - 1); Y2 = CLAMP(Y2, 0, src->h - 1);
            int c = 9 * src->m[Y * src->w + X] + 3 * src->m[Y * src->w + X2] + 3 * src->m[Y2 * src->w + X] + src->m[Y2 * src->w + X2];
            g[(size_t)y * W + x] = c >= 16 * 128 ? 0 : 1e9f;
        }
        for (int x = 0; x < W; x++) {
            for (int y = 0; y < H; y++) a[y] = g[(size_t)y * W + x];
            dt1(a, b, H, v, z);
            for (int y = 0; y < H; y++) g[(size_t)y * W + x] = b[y];
        }
        float rr = (float)r * 2 + 0.5f;
        for (int y = 0; y < H; y++) {
            memcpy(a, g + (size_t)y * W, sizeof(float) * (size_t)W);
            dt1(a, b, W, v, z);
            for (int x = 0; x < W; x++) { float c = rr + 0.5f - sqrtf(b[x]); g[(size_t)y * W + x] = c < 0 ? 0 : c > 1 ? 1 : c; }
        }
        for (int y = y0; y < y1; y++) for (int x = x0; x < x1; x++) {
            const float *p = g + (size_t)(y - y0) * 2 * W + (x - x0) * 2;
            int c = (int)((p[0] + p[1] + p[W] + p[W + 1]) * 63.75f + 0.5f);
            dst->m[y * dst->w + x] = (uint8_t)MAX(c, src->m[y * src->w + x]);
        }
        dst->x0 = x0; dst->y0 = y0; dst->x1 = x1; dst->y1 = y1;
    }
    free(g); free(a); free(b); free(z); free(v);
    return ok ? 0 : -1;
}

/* three box blurs, close to a Gaussian */
static void blur(Mask *M, double sigma)
{
    int r = (int)(sigma + 0.5), L = MAX(M->w, M->h);
    if (r < 1) return;
    r = MIN(r, 200);
    uint8_t *t = malloc((size_t)L);
    if (!t) return;
    for (int pass = 0; pass < 6; pass++) {
        int horiz = pass < 3, n = horiz ? M->w : M->h, lines = horiz ? M->h : M->w, st = horiz ? 1 : M->w;
        for (int l = 0; l < lines; l++) {
            uint8_t *p = M->m + (horiz ? (size_t)l * (size_t)M->w : (size_t)l);
            for (int i = 0; i < n; i++) t[i] = p[(size_t)i * (size_t)st];
            int sum = 0;
            for (int i = 0; i < MIN(r, n); i++) sum += t[i];
            for (int i = 0; i < n; i++) {
                if (i + r < n) sum += t[i + r];
                if (i - r - 1 >= 0) sum -= t[i - r - 1];
                p[(size_t)i * (size_t)st] = (uint8_t)((sum + r) / (2 * r + 1));
            }
        }
    }
    M->x0 = MAX(0, M->x0 - 3 * r); M->y0 = MAX(0, M->y0 - 3 * r); M->x1 = MIN(M->w, M->x1 + 3 * r); M->y1 = MIN(M->h, M->y1 + 3 * r);
    free(t);
}

/* colour over what is there, straight alpha */
static void paint(uint8_t *px, int stride, const Mask *M, const float *c, int dx, int dy)
{
    float r = c[0] * 255, g = c[1] * 255, b = c[2] * 255;
    for (int y = MAX(0, M->y0 + dy); y < MIN(M->h, M->y1 + dy); y++) for (int x = MAX(0, M->x0 + dx); x < MIN(M->w, M->x1 + dx); x++) {
        int m = M->m[(y - dy) * M->w + x - dx];
        if (!m) continue;
        uint8_t *p = px + (size_t)y * (size_t)stride + x * 4;
        float a = m / 255.0f * c[3], q = p[3] / 255.0f, o = a + q * (1 - a);
        if (o <= 0) continue;
        float k = a / o;
        p[0] = (uint8_t)(p[0] + (r - p[0]) * k + 0.5f); p[1] = (uint8_t)(p[1] + (g - p[1]) * k + 0.5f); p[2] = (uint8_t)(p[2] + (b - p[2]) * k + 0.5f);
        p[3] = (uint8_t)(o * 255 + 0.5f);
    }
}

/* ------------------------------------------------------------------ the whole text */

int text_render(const VegText *t, uint8_t *px, int w, int h, int stride)
{
    if (w < 1 || h < 1 || !t->n) return -1;
    Run run[VEG_TEXT_STYLES];
    typedef struct { int a, b; double w, asc, desc; } Line;
    int nl = 1;
    for (int i = 0; i < t->n; i++) nl += t->cp[i] == '\n';
    Line *ln = calloc((size_t)nl, sizeof *ln);
    size_t sz = (size_t)w * (size_t)h;
    Mask M = { calloc(sz, 1), w, h, w, h, 0, 0 }, O = { NULL, w, h, w, h, 0, 0 };
    int rc = -1;
    if (!ln || !M.m) goto done;
    for (int i = 0; i < t->nst; i++) run_open(&run[i], &t->st[i], t->st[i].pt * t->em * h);

    /* lines: a line is as high as its largest letters; an empty one as its paragraph mark */
    double bw = 0, bh = 0;
    for (int i = 0, l = 0; l < nl; l++) {
        Line *L = &ln[l];
        L->a = i;
        int end = i;
        while (end < t->n && t->cp[end] != '\n') end++;
        while (i < end) {
            const Run *r = &run[t->style[i]];
            L->w += (letter(r, t->cp[i], NULL, 0, 0) + kern(t, run, i, end)) * t->tracking;
            L->asc = MAX(L->asc, r->asc); L->desc = MAX(L->desc, r->desc);
            i++;
        }
        L->b = i;
        if (L->a == L->b) { const Run *r = &run[t->style[MIN(i, t->n - 1)]]; L->asc = r->asc; L->desc = r->desc; }
        i++;
        bw = MAX(bw, L->w);
        bh += (L->asc + L->desc) * (l + 1 < nl ? t->leading : 1);
    }
    double x0 = t->x * w - bw * (t->anchor % 3) * 0.5, y = t->y * h - bh * (t->anchor / 3) * 0.5;
    for (int l = 0; l < nl; l++) {
        const Line *L = &ln[l];
        int al = L->a < t->n ? t->align[L->a] : 0;
        double x = x0 + (bw - L->w) * al * 0.5, base = y + L->asc;
        for (int i = L->a; i < L->b; i++) {
            const Run *r = &run[t->style[i]];
            double adv = (letter(r, t->cp[i], &M, x, base) + kern(t, run, i, L->b)) * t->tracking;
            if (t->st[t->style[i]].underline) {
                int th = MAX(1, (int)(r->em * 0.07 + 0.5)), wd = (int)(ceil(x + adv) - floor(x)), top = (int)(base + r->em * 0.1);
                uint8_t *u = wd > 0 && wd < 20000 ? malloc((size_t)wd) : NULL;
                if (u) { memset(u, 255, (size_t)wd); for (int k = 0; k < th; k++) mask_blit(&M, u, wd, 1, wd, (int)floor(x), top + k); free(u); }
            }
            x += adv;
        }
        y += (L->asc + L->desc) * t->leading;
    }

    /* the picture, back to front. Where nothing is drawn, the colour still matters for smooth edges when it is scaled */
    double ow = 0;
    if (t->outline) {   /* sized by the first letter */
        int i = 0;
        while (i + 1 < t->n && t->cp[i] <= ' ') i++;
        ow = t->outline_w * h + t->outline_em * run[t->style[i]].em;
    }
    const float *under = t->bg[3] > 0 ? t->bg : t->shadow ? t->shadow_rgba : ow > 0 ? t->outline_rgba : t->rgba;
    uint8_t bgp[4] = { (uint8_t)(under[0] * 255 + 0.5f), (uint8_t)(under[1] * 255 + 0.5f), (uint8_t)(under[2] * 255 + 0.5f), (uint8_t)(t->bg[3] * 255 + 0.5f) };
    for (int j = 0; j < h; j++) for (int i = 0; i < w; i++) memcpy(px + (size_t)j * (size_t)stride + i * 4, bgp, 4);
    if (ow > 0.05 || t->shadow) O.m = calloc(sz, 1);
    if (O.m && ow > 0.05 && grow(&M, &O, MIN(ow, h * 0.5)) < 0) { free(O.m); O.m = NULL; }
    if (t->shadow && O.m) {
        Mask S = ow > 0.05 ? O : M;
        S.m = malloc(sz);
        if (S.m) {
            memcpy(S.m, ow > 0.05 ? O.m : M.m, sz);
            blur(&S, t->shadow_blur * h);
            paint(px, stride, &S, t->shadow_rgba, (int)lround(t->shadow_dx * h), (int)lround(t->shadow_dy * h));
            free(S.m);
        }
    }
    if (O.m && ow > 0.05) paint(px, stride, &O, t->outline_rgba, 0, 0);
    paint(px, stride, &M, t->rgba, 0, 0);
    rc = 0;
done:
    free(ln); free(M.m); free(O.m);
    return rc;
}
