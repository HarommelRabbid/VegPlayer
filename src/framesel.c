/* framesel.c - see framesel.h. Two kinds of events would fill the memory with frames nobody sees properly:
 *  - sped-up ones: VEGAS shows one source frame per project frame, so at 4x and 25 fps only one in about four or five
 *    counts. The ones kept sit on a fixed grid of the source, so events that reuse a passage share them;
 *  - long ones on a track at level 0, which don't show at all: one small frame a second, so that raising the slider
 *    still gives a picture;
 *  - strongly blurred ones: the blur starts by shrinking the picture anyway. */
#include <math.h>
#include <string.h>
#include "framesel.h"

#define BLUR_TEXELS 12.0   /* the blur's reach in texels that is enough (as scene.c shrinks to) */

/* how large (0..1 of w x h) an event's frames must be: 1 unless it is blurred evenly and strongly enough */
static double event_size(const VegProject *p, const VegEvent *e, int w, int h)
{
    const VegTrack *t = &p->tracks[e->track];
    double a = 0, b = 0;
    for (int k = 0; k < e->nvfx + t->nvfx; k++) {
        const VegVfx *v = k < e->nvfx ? &e->vfx[k] : &t->vfx[k - e->nvfx];
        if (v->type == VFX_NOOP) continue;
        if (v->type != VFX_GAUSSBLUR || v->keys) return 1;   /* another effect may need the detail (a sharp mask, say) */
        a = fmax(a, v->a); b = fmax(b, v->b);
    }
    if (a <= 0 || b <= 0 || t->has_motion || t->npmk || t->parent >= 0) return 1;
    double z = 1;   /* the layer's size in frames: zoomed in, the picture's texels are larger */
    double pw = e->pan_w > 0 ? e->pan_w : p->width, ph = e->pan_h > 0 ? e->pan_h : p->height;
    for (int k = 0; k < e->npan; k++) {
        double kw = fabs(e->pan[k].w), kh = fabs(e->pan[k].h);
        if (kw < 1 || kh < 1) return 1;
        z = fmax(z, fmax(pw / kw, ph / kh));
    }
    double s = fmax(BLUR_TEXELS * z / (a * w), BLUR_TEXELS * z / (b * h));
    return s < 0.7 ? s : 1;   /* not worth a second size otherwise */
}

/* a long event nobody sees */
int event_hidden(const VegProject *p, const VegEvent *e)
{
    return p->tracks[e->track].level < 0.002f && e->length * e->rate > 2;
}

/* v = NEED_FULL also overrides NEED_LOW */
static void mark(const float *pts, int n, double from, double to, double cell, uint8_t v, uint8_t *need)
{
    int lo = 0, hi = n - 1, k = 0;
    while (lo <= hi) { int mid = (lo + hi) / 2; if (pts[mid] <= from) { k = mid; lo = mid + 1; } else hi = mid - 1; }
    for (int first = 1; k < n && (first || pts[k] < to); k++, first = 0) {
        /* sped up: the first frame of each grid cell (and the event's own first one, if its cell began before it) */
        if (cell > 0 && k > 0 && floor(pts[k] / cell) == floor(pts[k - 1] / cell)) {
            if (!first) { if (v == NEED_FULL && need[k]) need[k] = v; continue; }   /* (never a blurred event's copy in a sharp one) */
            int j = k;
            while (j > 0 && floor(pts[j] / cell) == floor(pts[j - 1] / cell)) j--;
            if (need[j] != NEED_FULL) need[j] = v;
            continue;
        }
        if (need[k] != NEED_FULL) need[k] = v;
    }
}

void frames_select(const VegProject *p, int media, const float *pts, int n, double dur, int w, int h, int blur_ok, uint8_t *need, FrameSel *out)
{
    memset(need, 0, (size_t)n);
    memset(out, 0, sizeof *out);
    double low = 0, step = n > 1 && dur > 0 ? dur / n : 1.0 / 30;
    for (int pass = 0; pass < 2; pass++)   /* the low ones first */
    for (int i = 0; i < p->nevents; i++) {
        const VegEvent *e = &p->events[i];
        if (e->kind != VEG_KIND_VIDEO || e->media != media || e->mute) continue;
        int hidden = event_hidden(p, e);
        double size = hidden ? 0.25 : blur_ok ? event_size(p, e, w, h) : 1;
        if ((size < 1) != (pass == 0)) continue;
        double a = e->offset * e->rate, len = e->length * e->rate + 1e-4;
        double cell = p->fps > 1 ? e->rate / p->fps : 0;   /* source time per project frame */
        if (cell < 1.9 * step) cell = 0;
        if (cell > 8 * step) cell = 8 * step;
        if (hidden) cell = fmin(1, 32 * step);   /* (the player looks up to 64 frames around) */
        uint8_t v = size < 1 ? NEED_LOW : NEED_FULL;
        if (size < 1) low = fmax(low, size);
        if (len <= 0) continue;
        if (dur > 0) {   /* sources loop */
            if (len >= dur) { a = 0; len = dur; }
            a = fmod(a, dur);
            if (a < 0) a += dur;
            if (a + len > dur) { mark(pts, n, 0, a + len - dur, cell, v, need); len = dur - a; }
        } else if (a < 0) { len += a; a = 0; }
        if (len > 0) mark(pts, n, a, a + len, cell, v, need);
    }
    for (int k = 0; k < n; k++) { out->nfull += need[k] == NEED_FULL; out->nlow += need[k] == NEED_LOW; }
    out->low = out->nlow ? low : 1;
}

static double share_cost(const CacheShare *c, double s)
{
    return c->full * s * s + (s >= c->low ? c->low_bytes : c->low_bytes * (s / c->low) * (s / c->low));
}

void cache_share(CacheShare *c, int n, double avail)
{
    double left = avail, w = 0;
    int open = 0;
    /* shares go by the square root of what each needs: a source ten times as long gets about three times as much */
    for (int j = 0; j < n; j++) {
        c[j].scale = 0; c[j].step = 1;
        if (c[j].low <= 0 || c[j].low > 1) c[j].low = 1;
        w += sqrt(share_cost(&c[j], 1)); open++;
    }
    for (int again = 1; again && open;) {
        again = 0;
        for (int j = 0; j < n; j++) {
            double need = share_cost(&c[j], 1);
            if (c[j].scale > 0 || need > (w > 0 ? left * sqrt(need) / w : 0) + 1) continue;
            c[j].scale = 1; left -= need; w -= sqrt(need); open--; again = 1;
        }
    }
    if (left < 1) left = 1;
    for (int j = 0; j < n; j++) {
        if (c[j].scale > 0) continue;
        double need = share_cost(&c[j], 1), share = left * sqrt(need) / w, s;
        if (share_cost(&c[j], c[j].low) <= share && c[j].full > 0) s = sqrt((share - c[j].low_bytes) / c[j].full);
        else s = sqrt(share / (c[j].full + c[j].low_bytes / (c[j].low * c[j].low)));
        if (s > 1) s = 1;
        if (s < 0.25) { s = 0.25; c[j].step = (int)ceil(share_cost(&c[j], s) / share); }
        c[j].scale = s;
    }
}
