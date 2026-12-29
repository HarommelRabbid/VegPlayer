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
 * and 0.5x on test sounds and a real chord, and on real voices by what is left of their movement (smearing) and how much
 * the level of their tones flutters faster than the slowed source could (sounds metallic):
 *  - below 0.4x one step is a wild guess and flutters, whatever the window: three passes that each slow down a little
 *    (stretch_new), 80/20 ms. Longer windows there smear voices. Four when only slowed: less flutter still, chosen by ear;
 *  - down to 0.4x one pass, 70/10 ms (50 ms is sharper but flutters);
 *  - notes of a fast melody, 0.1 s long, are shorter than the library's default window: a shorter one when pitched up. */
#define SLOW_BLOCK 0.08
#define SLOW_HOP 0.02
static void pick_window(double rate, double pitch, double seconds, double *block, double *hop)
{
    if (rate < 0.8) { *block = 0.07; *hop = 0.01; }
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

/* the three passes of a very slow sound: the head (two, no pitch yet) and the tail */
extern "C" int stretch_is_slow(double rate) { return rate < 0.4; }
extern "C" double stretch_head_rate(double rate) { double r = cbrt(rate); return r * r; }

extern "C" Stretch *stretch_new_head(int channels, double rate, StretchRead rd, void *user)
{
    double r = cbrt(rate);
    Stretch *a = new_pass(channels, r, 1.0, SLOW_BLOCK, SLOW_HOP, rd, user);
    Stretch *b = a ? new_pass(channels, r, 1.0, SLOW_BLOCK, SLOW_HOP, read_pass, a) : NULL;
    if (!b) { stretch_free(a); return NULL; }
    b->prev = a;
    return b;
}

extern "C" Stretch *stretch_new_tail(int channels, double rate, double pitch, StretchRead rd, void *user)
{
    return new_pass(channels, cbrt(rate), pitch, SLOW_BLOCK, SLOW_HOP, rd, user);
}

extern "C" Stretch *stretch_new(int channels, double rate, double pitch, double seconds, StretchRead rd, void *user)
{
    if (stretch_is_slow(rate) && fabs(pitch - 1) < 1e-6) {     /* no pitch to share the work with: four passes */
        Stretch *t = NULL;
        for (int k = 0; k < 4; k++) {
            Stretch *p = new_pass(channels, sqrt(sqrt(rate)), 1.0, SLOW_BLOCK, SLOW_HOP, t ? read_pass : rd, t ? (void *)t : user);
            if (!p) { stretch_free(t); return NULL; }
            p->prev = t;
            t = p;
        }
        return t;
    }
    if (stretch_is_slow(rate)) {
        Stretch *h = stretch_new_head(channels, rate, rd, user);
        Stretch *t = h ? stretch_new_tail(channels, rate, pitch, read_pass, h) : NULL;
        if (!t) { stretch_free(h); return NULL; }
        t->prev = h;
        return t;
    }
    double block, hop;
    pick_window(rate, pitch, seconds, &block, &hop);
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
