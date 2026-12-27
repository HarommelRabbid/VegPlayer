/* Host-side check of the text generators: texttest file.veg fontdir width height outprefix  ->  outprefix_<media id>.ppm
 * (over grey) for every text the project uses */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "text.h"
void log_printf(const char *f, ...) { va_list a; va_start(a, f); vfprintf(stderr, f, a); va_end(a); fputc('\n', stderr); }
int str_ieq(const char *a, const char *b) { return !strcasecmp(a, b); }
int str_iends(const char *s, const char *x) { size_t n = strlen(s), m = strlen(x); return n >= m && !strcasecmp(s + n - m, x); }
void mkdir_p(const char *p) { (void)p; }
int file_exists(const char *p) { (void)p; return 1; }
int main(int c, char **a)
{
    if (c < 6) return 1;
    VegProject p; char e[256], map[512];
    if (veg_load_file(a[1], &p, e, sizeof e) < 0) { puts(e); return 1; }
    snprintf(map, sizeof map, "%s/fonts.txt", a[2]);
    text_fonts_scan(a[2], map, NULL);
    int w = atoi(a[3]), h = atoi(a[4]);
    uint8_t *px = malloc((size_t)w * h * 4);
    for (int i = 0; i < p.nmedia; i++) {
        VegMedia *m = &p.media[i];
        if (m->type != VEG_MEDIA_TEXT) continue;
        if (!m->text) { printf("%u: unreadable\n", m->id); continue; }
        VegText *t = m->text;
        char d[300]; text_describe(t, d, sizeof d);
        printf("%u used %d %s | %s | pt %.1f em %.1f px at %.3f,%.3f anchor %d track %.3f lead %.2f rgba %.2f %.2f %.2f %.2f outline %d %.4f shadow %d\n", m->id, m->used_video, m->name, d,
               t->st[0].pt, t->st[0].pt * t->em * h, t->x, t->y, t->anchor, t->tracking, t->leading, t->rgba[0], t->rgba[1], t->rgba[2], t->rgba[3], t->outline, t->outline_w, t->shadow);
        if (!m->used_video) continue;
        printf("  render %d\n", text_render(t, px, w, h, w * 4));
        char fn[600]; snprintf(fn, sizeof fn, "%s_%u.ppm", a[5], m->id);
        FILE *f = fopen(fn, "wb"); fprintf(f, "P6 %d %d 255\n", w, h);
        for (int k = 0; k < w * h; k++) for (int q = 0; q < 3; q++) fputc((px[k * 4 + q] * px[k * 4 + 3] + (atoi(c > 6 ? a[6] : "0")) * (255 - px[k * 4 + 3])) / 255, f);
        fclose(f);
    }
    text_fonts_free(); veg_free(&p); free(px);
    return 0;
}
