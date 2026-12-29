/* stretch.cpp - see stretch.h */
#include "stretch.h"

#include <math.h>
#include <new>
#include <stdlib.h>
#include <vector>
#include "signalsmith-stretch.h"

#define SR 48000
#define TONAL_HZ 8000    /* above this the spectrum is moved in one piece, not peak by peak: crisper highs */

struct Stretch {
    signalsmith::stretch::SignalsmithStretch<float> s;
    int ch, started;
    double rate;
    double done;             /* output frames so far */
    double rd_pos;           /* source frames handed over so far */
    StretchRead rd;
    void *user;
    Stretch *prev;           /* very slow: the pass before this one, which this one reads */
    std::vector<float> in[2];
    Stretch() : s(1), started(0), done(0), rd_pos(0), prev(NULL) {}   /* a fixed seed: the same sound every time */

    void feed(int n)
    {
        for (int c = 0; c < ch; c++) if ((int)in[c].size() < n) in[c].resize(n);
        float *p[2] = { in[0].data(), ch > 1 ? in[1].data() : in[0].data() };
        if (n > 0) rd(user, rd_pos, n, p);
        rd_pos += n;
    }
};

/* window and step, in seconds. Long windows keep the tones of music steady, short ones keep a voice's pulses sharp; fine
 * steps help both when slowing down. Chosen by comparing with VEGAS 17's elastique (Pro and Efficient) at 0.25x and 0.5x:
 * a tone, clicks, a chord, a voice and drums (tests' pitch_test.wav), and a real chord at 0.25x:
 *  - below 0.4x one step is a wild guess: three passes that each slow down a little (stretch_new). VEGAS smears hits there
 *    too (a click comes out about 80 ms wide), so attacks need no special care;
 *  - down to 0.4x a short window is the closest on every sound;
 *  - notes of a fast melody, 0.1 s long, are shorter than the library's default window: a shorter one when pitched up. */
static void pick_window(double rate, double pitch, double seconds, int passes, int last, double *block, double *hop)
{
    if (passes > 1) { *block = 0.16; *hop = last ? 0.16 / 6 : 0.02; }   /* the last pass is half the work: coarser there */
    else if (rate < 0.8) { *block = 0.07; *hop = 0.01; }
    else if (pitch > 1.3 && seconds < 0.3) { *block = 0.08; *hop = 0.02; }
    else { *block = 0.12; *hop = 0.03; }   /* the library's default */
}

/* a pass reads the one before it: always the next frames */
static void read_pass(void *user, double, int n, float *const *ch)
{
    for (int k = 0; k < n; k += STRETCH_MAX) {
        float *o[2] = { ch[0] + k, ch[1] + k };
        stretch_render((Stretch *)user, o, n - k < STRETCH_MAX ? n - k : STRETCH_MAX);
    }
}

static Stretch *new_pass(int channels, double rate, double pitch, double seconds, int passes, int last, StretchRead rd, void *user)
{
    /* the library's vectors can't report a failed allocation here (no exceptions): see that there is room first */
    void *probe = malloc(channels > 1 ? 2400 * 1024 : 1400 * 1024);
    if (!probe) return NULL;
    free(probe);
    Stretch *t = new (std::nothrow) Stretch;
    if (!t) return NULL;
    t->ch = channels; t->rate = rate; t->rd = rd; t->user = user;
    double block, hop;
    pick_window(rate, pitch, seconds, passes, last, &block, &hop);
    t->s.configure(channels, (int)(SR * block), (int)(SR * hop));
    t->s.setTransposeFactor((float)pitch, (float)TONAL_HZ / SR);
    return t;
}

extern "C" Stretch *stretch_new(int channels, double rate, double pitch, double seconds, StretchRead rd, void *user)
{
    int n = rate < 0.4 ? 3 : 1;
    double r = n > 1 ? cbrt(rate) : rate;
    Stretch *t = NULL;
    for (int k = 0; k < n; k++) {
        Stretch *p = new_pass(channels, r, k == n - 1 ? pitch : 1.0, seconds, n, k == n - 1, t ? read_pass : rd, t ? (void *)t : user);
        if (!p) { stretch_free(t); return NULL; }
        p->prev = t;
        t = p;
    }
    return t;
}

extern "C" void stretch_render(Stretch *t, float *const *out, int n)
{
    if (!t->started) {
        int k = t->s.outputSeekLength((float)t->rate);
        t->feed(k);
        float *p[2] = { t->in[0].data(), t->ch > 1 ? t->in[1].data() : t->in[0].data() };
        t->s.outputSeek(p, k);
        t->done = 0;
        t->started = 1;
        t->rd_pos = k;
    }
    t->done += n;
    /* output frame d has seen source up to d * rate + the look-ahead read at the start */
    double want = t->done * t->rate + t->s.outputSeekLength((float)t->rate);
    int k = (int)floor(want - t->rd_pos + 0.5);
    if (k < 0) k = 0;
    t->feed(k);
    float *p[2] = { t->in[0].data(), t->ch > 1 ? t->in[1].data() : t->in[0].data() };
    t->s.process(p, k, out, n);
}

extern "C" void stretch_free(Stretch *t)
{
    while (t) { Stretch *p = t->prev; delete t; t = p; }
}
