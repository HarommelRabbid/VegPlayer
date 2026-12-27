/* avitest file.avi [out.rgba]: what the AVI demuxer found; the frames swvideo.c decodes (full size) go to out.rgba.
 * avitest -a file.avi: the video samples only, one line each: index, display slot, size, keyframe */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include "common.h"
#include "media.h"
#include "mp4.h"
void log_printf(const char *f, ...) { va_list v; va_start(v, f); vfprintf(stderr, f, v); va_end(v); fputc('\n', stderr); }
int main(int argc, char **argv)
{
    int list = argc > 2 && !strcmp(argv[1], "-a");
    const char *path = argv[list ? 2 : 1];
    Mp4File m;
    int r = mp4_open(&m, path);
    if (r < 0) { printf("error: %s\n", m.err); return 1; }
    Mp4Track *t = &m.video, *a = &m.audio;
    if (list) { for (uint32_t i = 0; i < t->n; i++) printf("%u %lld %u %d\n", i, (long long)(t->s[i].cts / t->sample_step), t->s[i].size, t->s[i].sync); return 0; }
    fprintf(stderr, "%s: video %d %08x %dx%d n %u ts %u step %u dsi %d | audio %d %08x %d Hz %d ch n %u dur %lld | %s\n", path, t->present, t->codec, t->width, t->height,
            t->n, t->timescale, t->sample_step, t->dsi_len, a->present, a->codec, a->sample_rate, a->channels, a->n, (long long)a->duration, m.err);
    if (argc > 2 && swvideo_handles(t)) {
        int div = getenv("DIV") ? atoi(getenv("DIV")) : 1, n = (int)t->n;
        VideoCache vc = { 0 };
        vc.nframes = vc.nimg = n;  vc.nfull = vc.nimg; vc.cache_w = t->width / div; vc.cache_h = t->height / div; vc.bpp = 4;
        vc.img = calloc((size_t)n, sizeof *vc.img); vc.slot = malloc(sizeof(int) * (size_t)n);
        uint8_t *need = malloc((size_t)n); memset(need, 1, (size_t)n);
        for (int i = 0; i < n; i++) { GpuImage *g = &vc.img[i]; vc.slot[i] = -1; g->w = g->stride = vc.cache_w; g->h = vc.cache_h; g->bpp = 4; g->data = calloc((size_t)g->w * (size_t)g->h, 4); }
        char err[128] = ""; volatile int cancel = 0;
        if (swvideo_fill_cache(&m, &vc, need, NULL, &cancel, err, sizeof err) < 0) { printf("error: %s\n", err); return 1; }
        FILE *f = fopen(argv[2], "wb");
        for (int i = 0; i < n; i++) if (vc.slot[i] >= 0) fwrite(vc.img[vc.slot[i]].data, 4, (size_t)vc.cache_w * (size_t)vc.cache_h, f);
        fclose(f);
    }
    mp4_close(&m);
    return 0;
}
