/* opusdec.c - see opusdec.h */
#include "opusdec.h"

#include <math.h>
#include <opus/opus_multistream.h>
#include <stdlib.h>
#include <string.h>

#define MAX_FRAMES 5760   /* 120 ms, the longest packet */
#define PREROLL 3840      /* 80 ms: how far ahead of what is wanted a decoder has to start (RFC 7845) */

int opus_track_decode(Mp4File *m, int64_t first, OpusSink sink, void *user, int *bad)
{
    const Mp4Track *t = &m->audio;
    int e = 0, ok = 0;
    uint32_t big = 1;
    *bad = 0;
    for (uint32_t i = 0; i < t->n; i++) if (t->s[i].size > big) big = t->s[i].size;
    if (big > 1u << 20) return -1;
    OpusMSDecoder *d = opus_multistream_decoder_create(OPUS_RATE, 2, t->opus_streams, t->opus_coupled, t->opus_map, &e);
    uint8_t *raw = malloc(big);
    int16_t *pcm = malloc(sizeof(int16_t) * 2 * MAX_FRAMES);
    if (!d || !raw || !pcm) { if (d) opus_multistream_decoder_destroy(d); free(raw); free(pcm); return -1; }
    opus_multistream_decoder_ctl(d, OPUS_SET_GAIN(t->opus_gain));
    double scale = (double)OPUS_RATE / (t->timescale ? t->timescale : OPUS_RATE);
    int64_t pos = 0;
    int skipped = 1;
    for (uint32_t i = 0; i < t->n && first >= 0; i++) {
        int64_t at = (int64_t)floor((double)t->s[i].dts * scale + 0.5);
        /* the packets follow each other; the file's time counts where it leaves a gap */
        if (skipped || at > pos + 240 || at < pos - 240) pos = at;
        if (i + 1 < t->n && (double)t->s[i + 1].dts * scale + PREROLL < (double)first) { skipped = 1; continue; }
        if (skipped) opus_multistream_decoder_ctl(d, OPUS_RESET_STATE);
        skipped = 0;
        int n = mp4_read_sample(m, t, i, raw) < 0 ? -1 : opus_multistream_decode(d, raw, (opus_int32)t->s[i].size, pcm, MAX_FRAMES, 0);
        if (n <= 0) {
            ++*bad;
            n = i + 1 < t->n ? (int)((double)(t->s[i + 1].dts - t->s[i].dts) * scale + 0.5) : 960;
            if (n < 1 || n > MAX_FRAMES) n = 960;
            memset(pcm, 0, sizeof(int16_t) * 2 * (size_t)n);
        } else ok++;
        first = sink(user, pos, pcm, n);
        pos += n;
    }
    opus_multistream_decoder_destroy(d);
    free(raw); free(pcm);
    return ok ? 0 : -1;
}
