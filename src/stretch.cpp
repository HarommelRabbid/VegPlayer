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

/* window and step, in seconds. Long windows keep the tones of music steady, short ones keep a voice's syllables and hits
 * sharp; fine steps help both when slowing down. Chosen by comparing with VEGAS 17's elastique (Pro and Efficient) at 0.25x
 * and 0.5x, a real chord at 0.25x, and how much of a real voice's movement is left after slowing it down:
 *  - steady sounds, below 0.4x: one step is a wild guess (their tones wobble by 4 dB, which sounds metallic), so three
 *    passes that each slow down a little (stretch_new). It smears what moves;
 *  - sounds that move (voices, hits), below 0.4x: one pass, short. Nothing in them holds still long enough to wobble;
 *  - down to 0.4x a short window, shorter still for what moves;
 *  - notes of a fast melody, 0.1 s long, are shorter than the library's default window: a shorter one when pitched up. */
static void pick_window(double rate, double pitch, double seconds, int steady, double *block, double *hop)
{
    if (rate < 0.4) { *block = 0.08; *hop = 0.01; }
    else if (rate < 0.8) { *block = steady ? 0.07 : 0.05; *hop = steady ? 0.01 : 0.008; }
    else if (pitch > 1.3 && seconds < 0.3) { *block = 0.08; *hop = 0.02; }
    else { *block = 0.12; *hop = 0.03; }   /* the library's default */
}

/* how much of the spectrum's energy is still in place 43 ms later: 1 for a held tone, about 0.9 for a synthetic chord, 0.5
 * for a real one, 0.25 to 0.4 for a voice, below 0.15 for drums */
#define ST_SIZE 4096
#define ST_HOP 1024
#define ST_LOW 8             /* 94 Hz .. 8.2 kHz */
#define ST_HIGH 700
#define ST_STEADY 0.42

extern "C" int stretch_is_steady(int channels, double seconds, StretchRead rd, void *user)
{
    int n = (int)(SR * (seconds < 3 ? seconds : 3));
    if (n < ST_SIZE + 3 * ST_HOP) n = ST_SIZE + 3 * ST_HOP;
    int frames = (n - ST_SIZE) / ST_HOP + 1, nb = ST_HIGH - ST_LOW;
    float *mem = (float *)malloc(sizeof(float) * (size_t)(2 * ST_SIZE + ST_SIZE + 2 * (ST_SIZE / 2 + 1) + 3 * nb));
    if (!mem) return 1;
    float *ch[2] = { mem, channels > 1 ? mem + ST_SIZE : mem };
    float *x = mem + 2 * ST_SIZE, *re = x + ST_SIZE, *im = re + ST_SIZE / 2 + 1, *lev = im + ST_SIZE / 2 + 1;
    signalsmith::linear::Pow2RealFFT<float> fft(ST_SIZE);
    double stay = 0, all = 0;
    for (int f = 0; f < frames; f++) {
        rd(user, (double)f * ST_HOP, ST_SIZE, ch);
        for (int k = 0; k < ST_SIZE; k++) x[k] = (ch[0][k] + ch[channels > 1][k]) * (0.5f - 0.5f * cosf((float)(2 * M_PI / ST_SIZE) * k));
        fft.fft(x, re, im);
        float *now = lev + (f % 3) * nb, *old = lev + ((f + 1) % 3) * nb;     /* two hops back */
        for (int b = 0; b < nb; b++) {
            float p = re[b + ST_LOW] * re[b + ST_LOW] + im[b + ST_LOW] * im[b + ST_LOW];
            if (f >= 2) { stay += p < old[b] ? p : old[b]; all += p > old[b] ? p : old[b]; }
            now[b] = p;
        }
    }
    free(mem);
    return all <= 0 || stay / all >= ST_STEADY;
}

/* a pass reads the one before it: always the next frames */
static void read_pass(void *user, double, int n, float *const *ch)
{
    for (int k = 0; k < n; k += STRETCH_MAX) {
        float *o[2] = { ch[0] + k, ch[1] + k };
        stretch_render((Stretch *)user, o, n - k < STRETCH_MAX ? n - k : STRETCH_MAX);
    }
}

static Stretch *new_pass(int channels, double rate, double pitch, double block, double hop, StretchRead rd, void *user)
{
    /* the library's vectors can't report a failed allocation here (no exceptions): see that there is room first */
    void *probe = malloc(channels > 1 ? 2400 * 1024 : 1400 * 1024);
    if (!probe) return NULL;
    free(probe);
    Stretch *t = new (std::nothrow) Stretch;
    if (!t) return NULL;
    t->ch = channels; t->rate = rate; t->rd = rd; t->user = user;
    t->s.configure(channels, (int)(SR * block), (int)(SR * hop));
    t->s.setTransposeFactor((float)pitch, (float)TONAL_HZ / SR);
    return t;
}

/* the three passes of a very slow, steady sound: the head (two, no pitch yet) and the tail, which can be coarser */
extern "C" int stretch_is_slow(double rate) { return rate < 0.4; }
extern "C" double stretch_head_rate(double rate) { double r = cbrt(rate); return r * r; }

extern "C" Stretch *stretch_new_head(int channels, double rate, StretchRead rd, void *user)
{
    double r = cbrt(rate);
    Stretch *a = new_pass(channels, r, 1.0, 0.16, 0.02, rd, user);
    Stretch *b = a ? new_pass(channels, r, 1.0, 0.16, 0.02, read_pass, a) : NULL;
    if (!b) { stretch_free(a); return NULL; }
    b->prev = a;
    return b;
}

extern "C" Stretch *stretch_new_tail(int channels, double rate, double pitch, StretchRead rd, void *user)
{
    return new_pass(channels, cbrt(rate), pitch, 0.08, 0.02, rd, user);
}

extern "C" Stretch *stretch_new(int channels, double rate, double pitch, double seconds, int steady, StretchRead rd, void *user)
{
    if (steady && stretch_is_slow(rate)) {
        Stretch *h = stretch_new_head(channels, rate, rd, user);
        Stretch *t = h ? stretch_new_tail(channels, rate, pitch, read_pass, h) : NULL;
        if (!t) { stretch_free(h); return NULL; }
        t->prev = h;
        return t;
    }
    double block, hop;
    pick_window(rate, pitch, seconds, steady, &block, &hop);
    return new_pass(channels, rate, pitch, block, hop, rd, user);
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
