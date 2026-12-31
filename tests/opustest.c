/* host test: an MP4's Opus track to raw 16-bit stereo:  ./opustest in.mp4 out.raw [first frame wanted] */
#include <stdio.h>
#include <stdlib.h>
#include "opusdec.h"
typedef struct { FILE *f; int64_t from, end; } Out;
static int64_t put(void *u, int64_t pos, const int16_t *pcm, int n)
{
    Out *o = u;
    for (int k = 0; k < n; k++) if (pos + k >= o->from) { fwrite(pcm + 2 * k, 4, 1, o->f); o->end = pos + k + 1; }
    return o->end > o->from ? o->end : o->from;
}
int main(int argc, char **argv)
{
    Mp4File m;
    if (mp4_open(&m, argv[1])) { printf("open failed: %s\n", m.err); return 1; }
    Mp4Track *a = &m.audio;
    printf("opus=%d ch=%d streams=%d coupled=%d map=%d,%d gain=%d ts=%u n=%u first=%lld dur=%lld\n", a->opus, a->channels, a->opus_streams, a->opus_coupled,
           a->opus_map[0], a->opus_map[1], a->opus_gain, a->timescale, a->n, a->n ? (long long)a->s[0].dts : 0, (long long)a->duration);
    if (!a->present || !a->opus) { printf("%s\n", m.err); return 1; }
    Out o = { fopen(argv[2], "wb"), argc > 3 ? atoll(argv[3]) : 0, 0 };
    int bad, r = opus_track_decode(&m, o.from, put, &o, &bad);
    fclose(o.f);
    printf("result %d, bad %d, ends at %lld\n", r, bad, (long long)o.end);
    mp4_close(&m);
    return r != 0;
}
