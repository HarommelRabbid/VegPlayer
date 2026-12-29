/* stretch.cpp - see stretch.h */
#include "stretch.h"

#include <math.h>
#include <new>
#include <stdlib.h>
#include <vector>
#include "signalsmith-stretch.h"

#define SR 48000
#define TONAL_HZ 8000    /* above this the spectrum is moved in one piece, not peak by peak: crisper highs */

struct Hits;
static void hits_render(Hits *h, float *const *out, int n);
static void hits_free(Hits *h);

struct Stretch {
    signalsmith::stretch::SignalsmithStretch<float> s;
    int ch, started;
    double rate;
    double done;             /* output frames so far */
    double rd_pos;           /* source frames handed over so far */
    StretchRead rd;
    void *user;
    Stretch *prev;           /* very slow: the pass before this one, which this one reads */
    Hits *hits;              /* restarted at every hit (stretch_new_hits): this does the work instead */
    std::vector<float> in[2];
    Stretch() : s(1), started(0), done(0), rd_pos(0), prev(NULL), hits(NULL) {}   /* a fixed seed: the same sound every time */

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
    if (t->hits) { hits_render(t->hits, out, n); return; }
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
    while (t) { Stretch *p = t->prev; if (t->hits) hits_free(t->hits); delete t; t = p; }
}

/* ------------------------------------------------------------------ hits
 * A window that holds a hit spreads it over its whole length, also to before the hit. So the sound is cut right before each
 * hit and every part stretched on its own: a part begins as sharply as a sound that starts there. The part before goes on
 * for 5 ms under it, fading; what its last windows see past the cut is its own end, mirrored, not the hit. */
#define HIT_SIZE 256         /* spectrum every 1 ms, 5 ms long */
#define HIT_STEP 48
#define HIT_BANDS 7          /* octaves, 375 Hz to 24 kHz and what is below */
#define HIT_LOOK 15          /* ms: the level's highest from here on against the highest before */
#define HIT_RISE 9           /* dB, in at least 3 bands */
#define HIT_GAP 50           /* ms from one to the next, and from the start */
#define HIT_FADE 240
#define HIT_MAX 24
#define HIT_SECONDS 4        /* of source looked at */

struct Part {
    Hits *h;
    long at, len;            /* source frames; len 0: to the end */
    Stretch *st;
};

struct Hits {
    int ch, n, cur;          /* n cuts; the part being played */
    long cut[HIT_MAX + 1];   /* source frames; cut[0] = 0 */
    double rate, pitch, seconds;
    double pos;              /* output frames so far */
    StretchRead rd;
    void *user;
    Part *now, *old;         /* old: fading out */
    int fade;                /* its frames so far */
    float *tmp;
};

static void part_read(void *user, double pos, int n, float *const *ch)
{
    Part *p = (Part *)user;
    Hits *h = p->h;
    if (!p->len) { h->rd(h->user, p->at + pos, n, ch); return; }
    long a = (long)pos;
    for (int k = 0; k < n; ) {
        long q = (a + k) % (2 * p->len), left = (q < p->len ? p->len : 2 * p->len) - q;
        int m = n - k < left ? n - k : (int)left;
        float *o[2] = { ch[0] + k, ch[1] + k };
        if (q < p->len) h->rd(h->user, (double)(p->at + q), m, o);
        else {
            h->rd(h->user, (double)(p->at + 2 * p->len - q - m), m, o);
            for (int c = 0; c < h->ch; c++)
                for (int i = 0, j = m - 1; i < j; i++, j--) { float t = o[c][i]; o[c][i] = o[c][j]; o[c][j] = t; }
        }
        k += m;
    }
}

static void part_free(Part *p) { if (p) { stretch_free(p->st); free(p); } }

static Part *part_new(Hits *h, int k)
{
    Part *p = (Part *)calloc(1, sizeof *p);
    if (!p) return NULL;
    p->h = h; p->at = h->cut[k]; p->len = k < h->n ? h->cut[k + 1] - h->cut[k] : 0;
    p->st = stretch_new(h->ch, h->rate, h->pitch, h->seconds, part_read, p);
    if (!p->st) { free(p); return NULL; }
    return p;
}

static void hits_free(Hits *h) { part_free(h->now); part_free(h->old); free(h->tmp); free(h); }

static void hits_render(Hits *h, float *const *out, int n)
{
    for (int k = 0; k < n; ) {
        int m = n - k;
        if (h->cur < h->n) {
            long left = (long)(floor(h->cut[h->cur + 1] / h->rate + 0.5) - h->pos);
            if (left <= 0) {
                Part *p = part_new(h, h->cur + 1);
                if (p) { part_free(h->old); h->old = h->now; h->now = p; h->fade = 0; h->cur++; }
                else { h->n = h->cur; h->now->len = 0; }       /* no memory: this part simply goes on */
                continue;
            }
            if (left < m) m = (int)left;
        }
        if (h->old && m > HIT_FADE - h->fade) m = HIT_FADE - h->fade;
        float *o[2] = { out[0] + k, out[1] + k };
        stretch_render(h->now->st, o, m);
        if (h->old) {
            float *t[2] = { h->tmp, h->ch > 1 ? h->tmp + HIT_FADE : h->tmp };
            stretch_render(h->old->st, t, m);
            for (int i = 0; i < m; i++) {
                float g = cosf((h->fade + i) * (float)(M_PI / 2 / HIT_FADE));
                for (int c = 0; c < h->ch; c++) o[c][i] += t[c][i] * g;
            }
            h->fade += m;
            if (h->fade >= HIT_FADE) { part_free(h->old); h->old = NULL; }
        }
        h->pos += m;
        k += m;
    }
}

/* where the hits are, in source frames; returns how many */
static int find_hits(int channels, double seconds, StretchRead rd, void *user, long *cut, int max)
{
    int ms = (int)(1000 * (seconds < HIT_SECONDS ? seconds : HIT_SECONDS)), n = ms * HIT_STEP, found = 0;
    if (ms < 2 * HIT_GAP) return 0;
    float *x = (float *)malloc(sizeof(float) * (size_t)(n + HIT_SIZE + 2 * 1024 + 2 * (HIT_SIZE / 2 + 1) + HIT_SIZE + ms * HIT_BANDS));
    if (!x) return 0;
    float *b = x + n + HIT_SIZE, *re = b + 2 * 1024, *im = re + HIT_SIZE / 2 + 1, *w = im + HIT_SIZE / 2 + 1, *lev = w + HIT_SIZE;
    for (int k = 0; k < HIT_SIZE / 2; k++) x[k] = x[n + HIT_SIZE / 2 + k] = 0;
    for (int k = 0; k < n; k += 1024) {
        float *c[2] = { b, channels > 1 ? b + 1024 : b };
        int m = n - k < 1024 ? n - k : 1024;
        rd(user, k, m, c);
        for (int i = 0; i < m; i++) x[HIT_SIZE / 2 + k + i] = 0.5f * (c[0][i] + c[channels > 1][i]);
    }
    const float *s = x + HIT_SIZE / 2;
    static const int EDGE[HIT_BANDS + 1] = { 1, 2, 4, 8, 16, 32, 64, 125 };
    signalsmith::linear::Pow2RealFFT<float> fft(HIT_SIZE);
    float top = -200;
    for (int t = 0; t < ms; t++) {
        for (int k = 0; k < HIT_SIZE; k++) w[k] = x[t * HIT_STEP + k] * (0.5f - 0.5f * cosf((float)(2 * M_PI / HIT_SIZE) * k));
        fft.fft(w, re, im);
        for (int q = 0; q < HIT_BANDS; q++) {
            float e = 1e-7f;
            for (int k = EDGE[q]; k < EDGE[q + 1]; k++) e += re[k] * re[k] + im[k] * im[k];
            float l = lev[t * HIT_BANDS + q] = 10 * log10f(e);
            if (l > top) top = l;
        }
    }
    for (int i = 0; i < ms * HIT_BANDS; i++) if (lev[i] < top - 50) lev[i] = top - 50;
    int from = HIT_GAP > HIT_LOOK ? HIT_GAP : HIT_LOOK;
    float best = 0;
    int at = -1;
    for (int t = from; t < ms - HIT_LOOK && found < max; t++) {
        float r[3] = { -99, -99, -99 };              /* the three largest rises */
        for (int q = 0; q < HIT_BANDS; q++) {
            float a = -200, o = -200;
            for (int k = 0; k < 8; k++) { float l = lev[(t + k) * HIT_BANDS + q]; if (l > a) a = l; }
            for (int k = 2; k <= HIT_LOOK; k++) { float l = lev[(t - k) * HIT_BANDS + q]; if (l > o) o = l; }
            float d = a - o;
            for (int j = 0; j < 3; j++) if (d > r[j]) { float v = r[j]; r[j] = d; d = v; }
        }
        if (at < 0 && r[2] > HIT_RISE) { at = t; best = r[2]; }
        else if (at >= 0 && r[2] > best && t < at + 20) { best = r[2]; at = t; }
        if (at >= 0 && (t >= at + 20 || t == ms - HIT_LOOK - 1)) {
            /* its first sample: a quarter of the coming peak, 1 ms before that */
            int a = at * HIT_STEP - 480, e = at * HIT_STEP + 720;
            if (a < 0) a = 0;
            if (e > n) e = n;
            float pk = 0;
            for (int k = a; k < e; k++) if (fabsf(s[k]) > pk) pk = fabsf(s[k]);
            while (a < e && fabsf(s[a]) <= pk * 0.25f) a++;
            a -= 48;
            if (a >= HIT_GAP * HIT_STEP && a < n - 480) cut[found++] = a;
            t = at + HIT_GAP;
            at = -1; best = 0;
        }
    }
    free(x);
    return found;
}

extern "C" Stretch *stretch_new_hits(int channels, double rate, double pitch, double seconds, StretchRead rd, void *user)
{
    long cut[HIT_MAX];
    int n = find_hits(channels, seconds * rate, rd, user, cut, HIT_MAX);
    if (!n) return NULL;
    Hits *h = (Hits *)calloc(1, sizeof *h);
    Stretch *t = h ? new (std::nothrow) Stretch : NULL;
    if (!t) { free(h); return NULL; }
    h->ch = channels; h->rate = rate; h->pitch = pitch; h->seconds = seconds; h->rd = rd; h->user = user; h->n = n;
    for (int k = 0; k < n; k++) h->cut[k + 1] = cut[k];
    h->tmp = (float *)malloc(sizeof(float) * 2 * HIT_FADE);
    h->now = h->tmp ? part_new(h, 0) : NULL;
    if (!h->now) { hits_free(h); delete t; return NULL; }
    t->hits = h;
    return t;
}
