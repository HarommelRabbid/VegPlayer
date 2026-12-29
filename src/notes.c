/* notes.c - see notes.h */
#include "common.h"
#include "media.h"
#include "mixer.h"
#include "notes.h"
#include "stretch.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define PIECE 4096           /* frames made at a time */
#define MAX_OPEN 14          /* notes in the making at once (about 1 MB each) */
#define WORKERS 3

typedef struct { int64_t start; int32_t len, track; double reach; } Use;   /* an event that plays the note (timeline frames) */

/* a very slow sound before its pitch: shared by the notes that play it at different pitches, made as far as they read */
typedef struct {
    const AudioCache *ac;
    double src0, S;
    int64_t frames;          /* room for */
    int16_t *pcm;
    volatile int32_t ready;
    int chans, segc, failed;
    int steady;              /* 0: not looked at yet, -1: it moves, and the notes do without this */
    Stretch *st;
    Mutex mtx;               /* held by the worker that makes the next piece */
} Slow;

struct Note {
    int slow;                /* its Slow, or -1 */
    const AudioCache *ac;
    double src0, S, P;       /* source frame it starts at, speed, pitch factor */
    int64_t frames;          /* its length: that of the longest event */
    int16_t *pcm;
    volatile int32_t ready;  /* frames made */
    volatile int failed;     /* no memory: its events fall back to the Classic method */
    int busy, chans, segc;
    Stretch *st;
    int use0, nuse;
};

static Note *g_notes;
static int g_nnotes, g_nopen;
static Slow *g_slow;
static int g_nslow;
static Use *g_uses;
static int *g_ev_note;       /* per event: its note or -1 */
static int g_nev;
static volatile int g_unfinished;
static int g_built_fs, g_built_pm;
static const void *g_built_for;
static volatile int32_t g_pos;
static double g_cpu, g_made; /* seconds of work / of sound, for the log */

#ifdef __vita__
#include <psp2/kernel/threadmgr.h>
static Mutex g_mtx = { -1 };
static int g_th[WORKERS] = { -1, -1, -1 };
static volatile int g_run;
#define LOCK() mutex_lock(&g_mtx)
#define UNLOCK() mutex_unlock(&g_mtx)
#define WINIT(w) mutex_init(&(w)->mtx, "vp_slow")
#define WDESTROY(w) mutex_destroy(&(w)->mtx)
#define WLOCK(w) mutex_lock(&(w)->mtx)
#define WUNLOCK(w) mutex_unlock(&(w)->mtx)
#else
#define LOCK() ((void)0)
#define UNLOCK() ((void)0)
#define WINIT(w) ((void)0)
#define WDESTROY(w) ((void)0)
#define WLOCK(w) ((void)0)
#define WUNLOCK(w) ((void)0)
static uint64_t now_us(void) { return 0; }
#define time_us now_us
#endif

Note *note_of(int ev)
{
    if (!g_ev_note || ev < 0 || ev >= g_nev || g_ev_note[ev] < 0) return NULL;
    Note *n = &g_notes[g_ev_note[ev]];
    return n->failed ? NULL : n;
}

int note_frames(const Note *n, const int16_t **pcm)
{
    int r = __atomic_load_n(&n->ready, __ATOMIC_ACQUIRE);
    *pcm = n->pcm;
    return r;
}

void notes_position(int64_t pos) { g_pos = (int32_t)pos; }

void notes_status(int *made, int *total) { *total = g_nnotes; *made = g_nnotes - g_unfinished; }

/* ------------------------------------------------------------------ reading the source */

static inline void frame_of(const AudioCache *ac, int *segc, int64_t i, float *l, float *r)
{
    if (ac->total > 0 && (i >= ac->total || i < 0)) { i %= ac->total; if (i < 0) i += ac->total; }
    const PcmSeg *s = &ac->seg[*segc];
    if (i < s->start || i >= s->start + s->count) {
        int lo = 0, hi = ac->nseg - 1, f = -1;
        while (lo <= hi) {
            int mid = (lo + hi) / 2;
            if (ac->seg[mid].start <= i) { f = mid; lo = mid + 1; } else hi = mid - 1;
        }
        if (f < 0 || i >= ac->seg[f].start + ac->seg[f].count) { *l = *r = 0; return; }
        *segc = f;
        s = &ac->seg[f];
    }
    const int16_t *p = s->pcm + (i - s->start) * 2;
    *l = p[0]; *r = p[1];
}

/* the source at 48 kHz from pos (48 kHz frames after the note's start) on */
static void source_read(const AudioCache *ac, double src0, int *segc, int st, double pos, int cnt, float *const *ch)
{
    const float G = 1.0f / 32768.0f;
    if (ac->rate == OUT_RATE) {
        int64_t i = (int64_t)llround(src0 + pos);
        for (int k = 0; k < cnt; k++, i++) {
            float l, r;
            frame_of(ac, segc, i, &l, &r);
            ch[0][k] = l * G;
            if (st) ch[1][k] = r * G;
        }
        return;
    }
    double step = (double)ac->rate / OUT_RATE, x = src0 + pos * step;
    int64_t have = INT64_MIN;
    float a[4] = { 0 }, b[4] = { 0 };
    for (int k = 0; k < cnt; k++) {   /* cubic, as for plain sound */
        double y = x + k * step, fl = floor(y);
        int64_t i = (int64_t)fl;
        float t = (float)(y - fl), t2 = t * t, t3 = t2 * t;
        if (i != have) { for (int j = 0; j < 4; j++) frame_of(ac, segc, i - 1 + j, &a[j], &b[j]); have = i; }
        float c0 = -0.5f * t3 + t2 - 0.5f * t, c1 = 1.5f * t3 - 2.5f * t2 + 1.0f, c2 = -1.5f * t3 + 2.0f * t2 + 0.5f * t, c3 = 0.5f * t3 - 0.5f * t2;
        ch[0][k] = (a[0] * c0 + a[1] * c1 + a[2] * c2 + a[3] * c3) * G;
        if (st) ch[1][k] = (b[0] * c0 + b[1] * c1 + b[2] * c2 + b[3] * c3) * G;
    }
}

static void note_read(void *user, double pos, int cnt, float *const *ch)
{
    Note *n = user;
    source_read(n->ac, n->src0, &n->segc, n->chans == 2, pos, cnt, ch);
}

/* both channels the same all along: half the work. frames: output frames at speed S */
static int is_mono(const AudioCache *ac, double src0, double S, int64_t frames)
{
    int segc = 0;
    int64_t a = (int64_t)src0 - 2, cnt = (int64_t)(frames * S * ac->rate / OUT_RATE) + ac->rate / 4;
    for (int64_t k = 0; k < cnt; k++) {
        float l, r;
        frame_of(ac, &segc, a + k, &l, &r);
        if (fabsf(l - r) > 1.5f) return 0;
    }
    return 1;
}

/* ------------------------------------------------------------------ making the notes */

static void to_pcm(int16_t *d, float *const *o, int cnt)
{
    for (int k = 0; k < cnt; k++) {
        for (int c = 0; c < 2; c++) {
            float x = o[c][k] * 32768.0f;
            d[2 * k + c] = (int16_t)(x > 32767.0f ? 32767 : x < -32768.0f ? -32768 : lrintf(x));
        }
    }
}

static void slow_src(void *user, double pos, int cnt, float *const *ch)
{
    Slow *w = user;
    source_read(w->ac, w->src0, &w->segc, w->chans == 2, pos, cnt, ch);
}

/* a note reads its slow sound; what isn't made yet is made now */
static void slow_read(void *user, double pos, int cnt, float *const *ch)
{
    Note *n = user;
    Slow *w = &g_slow[n->slow];
    int64_t a = (int64_t)pos, e = a + cnt;
    if (e > w->frames) e = w->frames;
    if (__atomic_load_n(&w->ready, __ATOMIC_ACQUIRE) < e) {
        WLOCK(w);
        float *buf = malloc(sizeof(float) * PIECE * 2);
        while (buf && w->ready < e) {
            float *o[2] = { buf, w->chans == 2 ? buf + PIECE : buf };
            int k = (int)(w->frames - w->ready < PIECE ? w->frames - w->ready : PIECE);
            stretch_render(w->st, o, k);
            to_pcm(w->pcm + (size_t)w->ready * 2, o, k);
            __atomic_store_n(&w->ready, w->ready + k, __ATOMIC_RELEASE);
        }
        if (w->st && w->ready >= w->frames) { stretch_free(w->st); w->st = NULL; }
        free(buf);
        WUNLOCK(w);
    }
    int have = w->ready;
    for (int k = 0; k < cnt; k++) {
        int in = a + k < have;
        ch[0][k] = in ? w->pcm[(a + k) * 2] * (1.0f / 32768.0f) : 0;
        if (n->chans == 2) ch[1][k] = in ? w->pcm[(a + k) * 2 + 1] * (1.0f / 32768.0f) : 0;
    }
}

/* the note's stretcher; NULL: no memory */
static Stretch *note_open(Note *n)
{
    int steady = 1;
    if (n->slow >= 0) {
        Slow *w = &g_slow[n->slow];
        WLOCK(w);
        if (!w->steady) {
            double secs = (w->frames - OUT_RATE / 2) * stretch_head_rate(w->S) / OUT_RATE;
            w->chans = is_mono(w->ac, w->src0, stretch_head_rate(w->S), w->frames) ? 1 : 2;
            w->steady = stretch_is_steady(w->chans, secs, slow_src, w) ? 1 : -1;
            LOG("notes: %.3fx from %.2f s: %s", w->S, w->src0 / w->ac->rate, w->steady > 0 ? "steady, three passes" : "it moves, one short pass");
        }
        steady = w->steady > 0;
        WUNLOCK(w);
        if (!steady) n->slow = -1;       /* one pass, straight from the source */
    } else if (n->S < STRETCH_ASK) {
        n->chans = 2;
        steady = stretch_is_steady(2, n->frames * n->S / OUT_RATE, note_read, n);
    }
    if (n->slow < 0) {
        n->chans = is_mono(n->ac, n->src0, n->S, n->frames) ? 1 : 2;
        return stretch_new(n->chans, n->S, n->P, (double)n->frames / OUT_RATE, steady, note_read, n);
    }
    Slow *w = &g_slow[n->slow];
    WLOCK(w);
    if (!w->pcm && !w->failed) {
        w->pcm = malloc((size_t)w->frames * 4);
        if (w->pcm) w->st = stretch_new_head(w->chans, w->S, slow_src, w);
        if (!w->st) w->failed = 1;
    }
    n->chans = w->chans;
    int bad = w->failed;
    WUNLOCK(w);
    return bad ? NULL : stretch_new_tail(n->chans, n->S, n->P, slow_read, n);
}

/* when the note's next frame is needed (timeline frames; after everything else: 1e12 and up) */
static double note_due(const Note *n, int64_t pos)
{
    double best = 1e18;
    for (int k = 0; k < n->nuse; k++) {
        const Use *u = &g_uses[n->use0 + k];
        if (n->ready >= u->len * u->reach + 3) continue;
        double t = u->start + n->ready / u->reach;
        if (!g_s.track_on[u->track]) t += 2e12;              /* a track that is switched off: last */
        else if (u->start + u->len <= pos) t += 1e12;        /* gone by: for the next time around */
        else if (t < pos) t = pos;
        if (t < best) best = t;
    }
    return best;
}

/* the most urgent piece: 1 if one was made. limit: only what is due before this frame */
static int notes_step(double limit)
{
    LOCK();
    Note *n = NULL;
    double best = limit;
    int64_t pos = g_pos;
    for (int i = 0; i < g_nnotes; i++) {
        Note *q = &g_notes[i];
        if (q->busy || q->failed || q->ready >= q->frames || (!q->st && g_nopen >= MAX_OPEN)) continue;
        double d = note_due(q, pos);
        if (d < best) { best = d; n = q; }
    }
    if (n) { n->busy = 1; if (!n->st) g_nopen++; }
    UNLOCK();
    if (!n) return 0;

    uint64_t t0 = time_us();
    int cnt = 0, bad = 0;
    float *buf = malloc(sizeof(float) * PIECE * 2);
    if (!n->pcm) n->pcm = malloc((size_t)n->frames * 4);
    if (!n->st && n->pcm) n->st = note_open(n);
    if (!buf || !n->pcm || !n->st) bad = 1;
    else {
        float *o[2] = { buf, n->chans == 2 ? buf + PIECE : buf };
        cnt = (int)(n->frames - n->ready < PIECE ? n->frames - n->ready : PIECE);
        stretch_render(n->st, o, cnt);
        to_pcm(n->pcm + (size_t)n->ready * 2, o, cnt);
    }
    free(buf);
    int32_t ready = n->ready + cnt;
    int end = bad || ready >= n->frames;
    if (end && n->st) { stretch_free(n->st); n->st = NULL; }
    LOCK();
    if (bad) { n->failed = 1; LOG("notes: no memory for a note of %.1f s: Classic instead", (double)n->frames / OUT_RATE); }
    __atomic_store_n(&n->ready, ready, __ATOMIC_RELEASE);
    n->busy = 0;
    if (end) { g_nopen--; g_unfinished--; }
    g_cpu += (time_us() - t0) * 1e-6;
    g_made += (double)cnt / OUT_RATE;
    if (end && !g_unfinished)
        LOG("notes: all %d made: %.1f s of sound in %.1f s of work (%.2f s for each second)", g_nnotes, g_made, g_cpu, g_cpu / (g_made > 0 ? g_made : 1));
    UNLOCK();
    return 1;
}

int notes_ready(int64_t from, int64_t to)
{
    if (!g_unfinished) return 1;
    for (int i = 0; i < g_nnotes; i++) {
        const Note *n = &g_notes[i];
        int32_t have = __atomic_load_n(&n->ready, __ATOMIC_ACQUIRE);
        if (n->failed || have >= n->frames) continue;
        for (int k = 0; k < n->nuse; k++) {
            const Use *u = &g_uses[n->use0 + k];
            if (u->start >= to || u->start + u->len <= from || !g_s.track_on[u->track]) continue;
            int64_t e = to - u->start;
            if (e > u->len) e = u->len;
            if (have < e * u->reach + 3) return 0;   /* (+ 3: Vibrato reads between frames) */
        }
    }
    return 1;
}

void notes_wait(int64_t from, int64_t to)
{
    g_pos = (int32_t)from;
    while (!notes_ready(from, to)) {
        if (!notes_step((double)to)) {
#ifdef __vita__
            sceKernelDelayThread(2000);   /* a worker is on it */
#else
            break;
#endif
        }
    }
}

/* ------------------------------------------------------------------ setting up */

#ifdef __vita__
static int worker(unsigned argc, void *argp)
{
    (void)argc; (void)argp;
    while (g_run && g_unfinished > 0)
        if (!notes_step(1e18)) sceKernelDelayThread(5000);
    return 0;
}
#endif

static void workers_stop(void)
{
#ifdef __vita__
    g_run = 0;
    for (int i = 0; i < WORKERS; i++) if (g_th[i] >= 0) { thread_join(g_th[i]); g_th[i] = -1; }
#endif
}

void notes_free(void)
{
    workers_stop();
    if (g_unfinished && g_made > 0) LOG("notes: stopped with %d of %d left: %.1f s of sound in %.1f s of work", g_unfinished, g_nnotes, g_made, g_cpu);
    for (int i = 0; i < g_nnotes; i++) { if (g_notes[i].st) stretch_free(g_notes[i].st); free(g_notes[i].pcm); }
    for (int i = 0; i < g_nslow; i++) {
        if (g_slow[i].st) stretch_free(g_slow[i].st);
        free(g_slow[i].pcm);
        WDESTROY(&g_slow[i]);
    }
    free(g_slow); g_slow = NULL; g_nslow = 0;
    free(g_notes); free(g_uses); free(g_ev_note);
    g_notes = NULL; g_uses = NULL; g_ev_note = NULL;
    g_nnotes = g_nopen = g_nev = g_unfinished = 0;
    g_built_for = NULL;
    g_cpu = g_made = 0;
}

static int cmp_order(const void *a, const void *b)
{
    int x = *(const int *)a, y = *(const int *)b;
    return g_ev_note[x] != g_ev_note[y] ? (g_ev_note[x] < g_ev_note[y] ? -1 : 1) : x < y ? -1 : x > y;
}

void notes_build(void)
{
    VegProject *p = &g_s.proj;
    if (g_built_for == p->events && p->events && g_built_fs == g_cfg.force_stretch && g_built_pm == g_cfg.pitch_plugin_mode) return;
    notes_free();
    if (!p->nevents || !g_s.m) return;
    g_built_for = p->events; g_built_fs = g_cfg.force_stretch; g_built_pm = g_cfg.pitch_plugin_mode;
    g_ev_note = malloc(sizeof(int) * (size_t)p->nevents);
    int *order = malloc(sizeof(int) * (size_t)p->nevents), nu = 0, cap = 0;
    if (!g_ev_note || !order) { free(order); return; }
    g_nev = p->nevents;
    for (int i = 0; i < p->nevents; i++) {
        const VegEvent *e = &p->events[i];
        g_ev_note[i] = -1;
        if (e->kind != VEG_KIND_AUDIO || e->mute || e->media < 0 || e->length <= 0) continue;
        const AudioCache *ac = &g_s.m[e->media].ac;
        if (!ac->ok || !ac->nseg) continue;
        EventPitch ep;
        event_pitch(i, &ep);
        if (ep.mode != 2) continue;
        double src0 = e->offset * e->rate * ac->rate;
        int k = g_nnotes - 1;
        while (k >= 0 && !(g_notes[k].ac == ac && fabs(g_notes[k].src0 - src0) < 4 && fabs(g_notes[k].S - ep.S) < 1e-6 && fabs(g_notes[k].P - ep.P) < 1e-6)) k--;
        if (k < 0) {
            if (g_nnotes == cap) {
                Note *q = realloc(g_notes, sizeof *q * (size_t)(cap + 64));
                if (!q) break;
                g_notes = q; cap += 64;
            }
            k = g_nnotes++;
            memset(&g_notes[k], 0, sizeof g_notes[k]);
            g_notes[k].slow = -1;
            g_notes[k].ac = ac; g_notes[k].src0 = src0; g_notes[k].S = ep.S; g_notes[k].P = ep.P;
        }
        int64_t need = (int64_t)ceil(e->length * event_vibrato_reach(e, &p->tracks[e->track]) * OUT_RATE) + 4;
        if (need > g_notes[k].frames) g_notes[k].frames = need;
        g_ev_note[i] = k;
        order[nu++] = i;
    }
    qsort(order, (size_t)nu, sizeof(int), cmp_order);
    g_uses = malloc(sizeof(Use) * (size_t)(nu ? nu : 1));
    double sec = 0;
    if (g_uses) {
        for (int j = 0; j < nu; j++) {
            const VegEvent *e = &p->events[order[j]];
            Note *n = &g_notes[g_ev_note[order[j]]];
            if (!n->nuse++) n->use0 = j;
            g_uses[j] = (Use){ llround(e->start * OUT_RATE), (int32_t)llround(e->length * OUT_RATE), e->track, event_vibrato_reach(e, &p->tracks[e->track]) };
        }
        for (int k = 0; k < g_nnotes; k++) sec += (double)g_notes[k].frames / OUT_RATE;
        /* very slow notes of the same sound at the same speed share the part before the pitch */
        g_slow = malloc(sizeof(Slow) * (size_t)(g_nnotes ? g_nnotes : 1));
        for (int k = 0; k < g_nnotes && g_slow; k++) {
            Note *n = &g_notes[k];
            if (!stretch_is_slow(n->S)) continue;
            int w = 0;
            while (w < g_nslow && !(g_slow[w].ac == n->ac && fabs(g_slow[w].src0 - n->src0) < 4 && fabs(g_slow[w].S - n->S) < 1e-6)) w++;
            if (w == g_nslow) {
                memset(&g_slow[w], 0, sizeof g_slow[w]);
                g_slow[w].ac = n->ac; g_slow[w].src0 = n->src0; g_slow[w].S = n->S;
                WINIT(&g_slow[w]);
                g_nslow++;
            }
            int64_t f = (int64_t)(n->frames * n->S / stretch_head_rate(n->S)) + OUT_RATE / 2;   /* (+ what the tail reads ahead) */
            if (f > g_slow[w].frames) g_slow[w].frames = f;
            n->slow = w;
        }
        g_unfinished = g_nnotes;
    } else g_nnotes = 0;
    free(order);
    if (!g_nnotes) return;
    g_pos = 0;
    LOG("notes: %d events play %d different pitched or stretched sounds (%d very slow bases), %.1f s, %.1f MB", nu, g_nnotes, g_nslow, sec, sec * OUT_RATE * 4 / 1048576);
#ifdef __vita__
    if (g_mtx.id < 0) mutex_init(&g_mtx, "vp_notes");
    g_run = 1;
    /* behind everything else on the cores the picture and the sound leave time on */
    static const int CORE[WORKERS] = { 0x40000, 0x20000, 0x10000 };
    for (int i = 0; i < WORKERS; i++) g_th[i] = thread_start("vp_notes", worker, NULL, 180, 64 * 1024, CORE[i]);
#endif
}
