/* Host-side check of framesel.c: framesel file.veg...  Frames needed per video source as it was (every frame, all the same
 * size) and now, with the size the frame cache can give them in 160 MB. Checks that every shown moment has a frame near */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "framesel.h"
int main(int c, char **a)
{
    int bad = 0;
    for (int i = 1; i < c; i++) {
        VegProject p; char e[256];
        if (veg_load_file(a[i], &p, e, sizeof e) < 0) continue;
        CacheShare cs[256]; int nc = 0; double was_all = 0;
        for (int m = 0; m < p.nmedia && nc < 256; m++) {
            const char *nm = p.media[m].name; size_t l = strlen(nm);
            if (p.media[m].type != VEG_MEDIA_FILE || !p.media[m].used_video || (l > 4 && (!strcmp(nm + l - 4, ".png") || !strcmp(nm + l - 4, ".jpg")))) continue;
            double end = 1, fps = 30; int long_ev = 0;
            for (int k = 0; k < p.nevents; k++) if (p.events[k].kind == VEG_KIND_VIDEO && p.events[k].media == m) end = fmax(end, (p.events[k].offset + p.events[k].length) * p.events[k].rate);
            int n = (int)(end * fps) + 30, old = 0, far = 0;
            float *pts = malloc(sizeof(float) * n); uint8_t *need = malloc(n), *was = calloc(n, 1);
            for (int k = 0; k < n; k++) pts[k] = (float)(k / fps);
            FrameSel s; frames_select(&p, m, pts, n, n / fps, 960, 540, 1, need, &s);
            for (int k = 0; k < p.nevents; k++) {
                VegEvent *v = &p.events[k];
                if (v->kind != VEG_KIND_VIDEO || v->media != m || event_hidden(&p, v)) continue;
                double lag = fmax(1 / fps, v->rate / p.fps) + 1e-3;
                for (double t = 0; t < v->length; t += 0.2 / fps) {
                    double src = fmod((v->offset + t) * v->rate, n / fps); if (src < 0) src += n / fps;
                    int f = (int)(src * fps + 1e-3), ok = 0;
                    if (f < 0 || f >= n) continue;
                    was[f] = 1;
                    for (int d = 0; d <= (int)ceil(lag * fps) && !ok; d++) ok = (f - d >= 0 && need[f - d]) || (f + d < n && need[f + d]);
                    if (!ok) far++;
                }
                if (v->length > 3) long_ev++;
            }
            for (int k = 0; k < n; k++) old += was[k];
            double MB = 960.0 * 540 * 2;
            was_all += old * MB;
            cs[nc].full = s.nfull * MB; cs[nc].low_bytes = s.nlow * MB * s.low * s.low; cs[nc++].low = s.low;
            printf("%-34.34s %5d -> %4d full + %4d at %.2f %s\n", strrchr(a[i], '/') ? strrchr(a[i], '/') + 10 : a[i], old, s.nfull, s.nlow, s.low, far ? "MOMENTS WITHOUT A FRAME" : "");
            bad += far != 0;
            free(pts); free(need); free(was);
        }
        double av = 160.0 * 1048576, sum = 0;
        cache_share(cs, nc, av);
        printf("    size in 160 MB: was %.0f %% for all, now", 100 * fmin(1, fmax(0.25, sqrt(av / fmax(1, was_all)))));
        for (int j = 0; j < nc; j++) {
            double z = cs[j].scale, l = cs[j].low;
            sum += (cs[j].full * z * z + (z >= l ? cs[j].low_bytes : cs[j].low_bytes * z * z / l / l)) / cs[j].step;
            printf(" %.0f %%", 100 * z); if (cs[j].step > 1) printf(" (1 frame in %d)", cs[j].step);
        }
        printf(", %.0f MB used%s\n", sum / 1048576, sum > av * 1.001 ? " TOO MUCH" : "");
        bad += sum > av * 1.001;
        veg_free(&p);
    }
    printf(bad ? "FAILED\n" : "all moments covered, all caches fit\n");
    return bad != 0;
}
