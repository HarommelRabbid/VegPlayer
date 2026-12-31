/* prepare.c - session (project + chosen sources) and the loader that fills the frame caches and PCM buffers.
 * Loading runs on worker threads: one for the hardware H.264 decoder, two for audio, while the UI keeps drawing. */
#include "common.h"
#include "pfs.h"
#include "media.h"
#include "framesel.h"
#include "notes.h"
#include "text.h"
#include "mp4.h"
#include "veg.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <psp2/io/dirent.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>

Session g_s;
PrepareState g_prep;

/* ------------------------------------------------------------------ file kinds */

static const char *IMG_EXT[] = { ".png", ".jpg", ".jpeg", ".bmp", ".gif", ".tga", ".psd", ".pnm", ".ppm", ".pgm", ".hdr", ".pic", NULL };
static const char *VID_EXT[] = { ".mp4", ".m4v", ".mov", ".avi", ".divx", NULL };
static const char *AUD_EXT[] = { ".wav", ".mp3", ".ogg", ".at9", ".at3", ".m4a", ".oma", ".aa3", NULL };

int media_kind_of_file(const char *path)
{
    for (int i = 0; IMG_EXT[i]; i++) if (str_iends(path, IMG_EXT[i])) return 1;
    for (int i = 0; VID_EXT[i]; i++) if (str_iends(path, VID_EXT[i])) return 3;
    for (int i = 0; AUD_EXT[i]; i++) if (str_iends(path, AUD_EXT[i])) return 2;
    return 0;
}

/* a picture source: a picture file, or an MP3 (its cover art) */
static int is_image(const char *path) { return media_kind_of_file(path) == 1 || str_iends(path, ".mp3"); }

/* ------------------------------------------------------------------ session */

static void sidecar_path(char *out, size_t n) { snprintf(out, n, "%s.vegplayer", g_s.veg_path); }

static void load_sidecar(void)
{
    char p[600];
    sidecar_path(p, sizeof p);
    FILE *f = fopen(p, "r");
    if (!f) return;
    char line[700];
    while (fgets(line, sizeof line, f)) {
        char *nl = strpbrk(line, "\r\n");
        if (nl) *nl = 0;
        char kind = line[0];
        char *eq = strchr(line, '=');
        if (!eq || (kind != 'v' && kind != 'a' && kind != 't')) continue;
        *eq++ = 0;
        unsigned id = (unsigned)strtoul(line + 1, NULL, 10);
        if (kind == 't') {   /* track toggles */
            if (id < (unsigned)g_s.proj.ntracks) g_s.track_on[id] = atoi(eq) != 0;
            continue;
        }
        for (int i = 0; i < g_s.proj.nmedia; i++) {
            if (g_s.proj.media[i].id != id) continue;
            MediaRt *m = &g_s.m[i];
            if (!strcmp(eq, "*skip*")) { if (kind == 'v') m->vstate = MS_SKIP; else m->astate = MS_SKIP; }
            else if (file_exists(eq)) {
                if (kind == 'v') { snprintf(m->vfile, sizeof m->vfile, "%s", eq); m->vstate = MS_USER; }
                else { snprintf(m->afile, sizeof m->afile, "%s", eq); m->astate = MS_USER; }
            }
        }
    }
    fclose(f);
}

void session_save_sources(void)
{
    char p[600];
    sidecar_path(p, sizeof p);
    FILE *f = fopen(p, "w");
    if (!f) return;
    for (int i = 0; i < g_s.proj.nmedia; i++) {
        MediaRt *m = &g_s.m[i];
        unsigned id = g_s.proj.media[i].id;
        if (m->vstate == MS_SKIP) fprintf(f, "v%u=*skip*\n", id); else if (m->vstate == MS_USER) fprintf(f, "v%u=%s\n", id, m->vfile);
        if (m->astate == MS_SKIP) fprintf(f, "a%u=*skip*\n", id); else if (m->astate == MS_USER) fprintf(f, "a%u=%s\n", id, m->afile);
    }
    for (int t = 0; t < g_s.proj.ntracks; t++) if (!g_s.track_on[t] != !!g_s.proj.tracks[t].mute) fprintf(f, "t%d=%d\n", t, g_s.track_on[t] != 0);
    fclose(f);
}

/* case-insensitive search for `name` in dir (and one level of sub-folders) */
static int find_in_dir(const char *dir, const char *name, char *out, size_t outsz, int depth)
{
    SceUID d = sceIoDopen(dir);
    if (d < 0) return 0;
    SceIoDirent e;
    int found = 0;
    char sub[16][256];
    int nsub = 0;
    while (!found && sceIoDread(d, &e) > 0) {
        if (SCE_S_ISDIR(e.d_stat.st_mode)) {
            if (depth > 0 && nsub < 16 && e.d_name[0] != '.') snprintf(sub[nsub++], 256, "%s", e.d_name);
            continue;
        }
        if (str_ieq(e.d_name, name)) { snprintf(out, outsz, "%s/%s", dir, e.d_name); found = 1; }
    }
    sceIoDclose(d);
    for (int i = 0; i < nsub && !found; i++) {
        char p[512];
        snprintf(p, sizeof p, "%s/%s", dir, sub[i]);
        found = find_in_dir(p, name, out, outsz, depth - 1);
    }
    return found;
}

static int find_source(const char *name, char *out, size_t outsz)
{
    if (find_in_dir(g_s.veg_dir, name, out, outsz, 1)) return 1;
    if (find_in_dir(APP_DIR "/media", name, out, outsz, 1)) return 1;
    return 0;
}

void session_auto_find_sources(void)
{
    static const char *ALT_AUDIO[] = { ".at9", ".wav", ".mp3", ".ogg", ".m4a", NULL };
    for (int i = 0; i < g_s.proj.nmedia; i++) {
        VegMedia *vm = &g_s.proj.media[i];
        MediaRt *m = &g_s.m[i];
        if (vm->type != VEG_MEDIA_FILE) continue;
        char found[512];
        int have = 0;
        if ((vm->used_video || vm->used_audio) && (m->vstate == MS_NONE || m->astate == MS_NONE)) have = find_source(vm->name, found, sizeof found);
        int kind = have ? media_kind_of_file(found) : 0;
        if (vm->used_video && m->vstate == MS_NONE && have && (kind & 1)) { snprintf(m->vfile, sizeof m->vfile, "%s", found); m->vstate = MS_AUTO; }
        if (vm->used_audio && m->astate == MS_NONE) {
            if (have && (kind & 2)) { snprintf(m->afile, sizeof m->afile, "%s", found); m->astate = MS_AUTO; }
            else {   /* the same name with an audio extension (e.g. sound converted to AT9) */
                char stem[256];
                snprintf(stem, sizeof stem, "%s", vm->name);
                char *dot = strrchr(stem, '.');
                if (dot) *dot = 0;
                for (int k = 0; ALT_AUDIO[k]; k++) {
                    char nm[300];
                    snprintf(nm, sizeof nm, "%s%s", stem, ALT_AUDIO[k]);
                    if (find_source(nm, found, sizeof found)) { snprintf(m->afile, sizeof m->afile, "%s", found); m->astate = MS_AUTO; break; }
                }
            }
        }
    }
}

int session_open(const char *veg_path, char *err, size_t errlen)
{
    session_close();
    if (veg_load_file(veg_path, &g_s.proj, err, errlen) < 0) return -1;
    snprintf(g_s.veg_path, sizeof g_s.veg_path, "%s", veg_path);
    path_dir(veg_path, g_s.veg_dir, sizeof g_s.veg_dir);
    g_s.m = calloc((size_t)(g_s.proj.nmedia ? g_s.proj.nmedia : 1), sizeof(MediaRt));
    g_s.track_on = calloc((size_t)(g_s.proj.ntracks ? g_s.proj.ntracks : 1), sizeof(int));
    if (!g_s.m || !g_s.track_on) { snprintf(err, errlen, "out of memory"); session_close(); return -1; }
    for (int t = 0; t < g_s.proj.ntracks; t++) { g_s.track_on[t] = !g_s.proj.tracks[t].mute; g_s.proj.tracks[t].level_veg = g_s.proj.tracks[t].level; }
    g_s.master = 1.0f;
    load_sidecar();
    session_auto_find_sources();
    for (int i = 0; i < g_s.proj.nmedia; i++) if (g_s.proj.media[i].text) {   /* the text generators' fonts */
        char extra[560];
        snprintf(extra, sizeof extra, "%s/fonts", g_s.veg_dir);
        text_fonts_scan(FONT_DIR, FONT_MAP, str_ieq(extra, FONT_DIR) ? NULL : extra);
        break;
    }
    LOG("project %s: %dx%d %.3f fps, %d tracks, %d events, %d media", veg_path, g_s.proj.width, g_s.proj.height, g_s.proj.fps,
        g_s.proj.ntracks, g_s.proj.nevents, g_s.proj.nmedia);
    return 0;
}

void session_free_caches(void)
{
    notes_free();   /* its workers read the sound freed here */
    for (int i = 0; i < g_s.proj.nmedia && g_s.m; i++) {
        MediaRt *m = &g_s.m[i];
        free(m->vc.pts); free(m->vc.slot); free(m->vc.img); free(m->vc.imgq);
        memset(&m->vc, 0, sizeof m->vc);
        for (int k = 0; k < m->ac.nseg; k++) free(m->ac.seg[k].pcm);
        free(m->ac.seg);
        memset(&m->ac, 0, sizeof m->ac);
        m->vmsg[0] = m->amsg[0] = 0;
    }
    gpu_arena_release();
    memset(&g_s.white, 0, sizeof g_s.white);
    g_s.prepared = 0;
}

void session_close(void)
{
    if (g_prep.running) { g_prep.cancel = 1; while (!g_prep.done) sleep_us(10000); prepare_finish(); }
    session_free_caches();
    free(g_s.m);
    free((void *)g_s.track_on);
    veg_free(&g_s.proj);
    memset(&g_s, 0, sizeof g_s);
}

/* ------------------------------------------------------------------ what each source has to provide */

double event_audio_speed(const VegEvent *e);   /* mixer.c */
double event_vibrato_reach(const VegEvent *e, const VegTrack *t);   /* mixer.c */

typedef struct { double a, b; } Rng;

static int cmp_rng(const void *x, const void *y)
{
    const Rng *p = x, *q = y;
    return p->a < q->a ? -1 : p->a > q->a;
}

/* add [a,b) (seconds) to the list, wrapping around `dur` like Vegas loops a short source */
static void add_range(Rng **r, int *n, int *cap, double a, double b, double dur)
{
    if (b <= a) return;
    if (dur > 0 && b - a >= dur) { a = 0; b = dur; }
    else if (dur > 0 && (a >= dur || b > dur)) {
        double a2 = fmod(a, dur), b2 = a2 + (b - a);
        if (a2 < 0) { a2 += dur; b2 += dur; }
        if (b2 > dur) { add_range(r, n, cap, a2, dur, 0); add_range(r, n, cap, 0, b2 - dur, 0); return; }
        a = a2; b = b2;
    }
    if (a < 0) a = 0;
    if (*n == *cap) {
        *cap = *cap ? *cap * 2 : 64;
        Rng *nr = realloc(*r, sizeof(Rng) * (size_t)*cap);
        if (!nr) return;
        *r = nr;
    }
    (*r)[(*n)++] = (Rng){ a, b };
}

static int merge_ranges(Rng *r, int n, double gap)
{
    if (!n) return 0;
    qsort(r, (size_t)n, sizeof(Rng), cmp_rng);
    int w = 0;
    for (int i = 1; i < n; i++) {
        if (r[i].a <= r[w].b + gap) { if (r[i].b > r[w].b) r[w].b = r[i].b; }
        else r[++w] = r[i];
    }
    return w + 1;
}

/* ------------------------------------------------------------------ jobs */

typedef struct {
    int media;
    Mp4File mp4; VdecSource hw; int mp4_ok;
    uint8_t *need;            /* per display frame */
    int nneed;
    int cw, ch, lw, lh;       /* cached size: of the frames, of those only seen blurred */
    FrameSel sel;
    double full4, low4;       /* bytes at that size, RGBA */
} VJob;

static VJob *g_vjobs; static int g_nvjobs;
static int g_ajob_next; static Mutex g_ajob_mtx = { -1 };
static int g_threads[3] = { -1, -1, -1 };
static volatile int g_workers_left;

static void set_line(const char *fmt, const char *name)
{
    snprintf(g_prep.line, sizeof g_prep.line, fmt, name);
}

static int video_worker(unsigned argc, void *argp)
{
    (void)argc; (void)argp;
    for (int j = 0; j < g_nvjobs && !g_prep.cancel; j++) {
        VJob *vj = &g_vjobs[j];
        MediaRt *m = &g_s.m[vj->media];
        VegMedia *vm = &g_s.proj.media[vj->media];
        set_line("Decoding pictures of %s", vm->name);
        char err[128] = "";
        if (vj->mp4_ok) {
            int m4v = vj->mp4.video.codec == 0x6D703476u;   /* 'mp4v': MPEG-4 Part 2 */
            int sw = swvideo_handles(&vj->mp4.video);
            const char *codec = sw ? swvideo_name(&vj->mp4.video) : m4v ? "MPEG-4" : "H.264";
            if (!sw && vdec_use(&vj->hw) < 0) {
                snprintf(m->vmsg, sizeof m->vmsg, "video: the hardware decoder couldn't be set up (see log)");
            } else if ((sw ? swvideo_fill_cache : vdec_fill_cache)(&vj->mp4, &m->vc, vj->need, &m->vprog, &g_prep.cancel, err, sizeof err) == 0) {
                /* frames that failed: point them at the nearest decoded neighbour */
                VideoCache *vc = &m->vc;
                int last = -1;
                for (int k = 0; k < vc->nframes; k++) { if (vc->slot[k] >= 0) last = vc->slot[k]; else if (vj->need[k] && last >= 0) vc->slot[k] = last; }
                last = -1;
                for (int k = vc->nframes - 1; k >= 0; k--) { if (vc->slot[k] >= 0) last = vc->slot[k]; else if (vj->need[k] && last >= 0) vc->slot[k] = last; }
                vc->ok = 1;
                snprintf(m->vmsg, sizeof m->vmsg, "%s %dx%d -> %d frames cached at %dx%d", codec, vc->src_w, vc->src_h, vc->nimg, vc->cache_w, vc->cache_h);
                if (vc->nimg > vc->nfull) { size_t l = strlen(m->vmsg); snprintf(m->vmsg + l, sizeof m->vmsg - l, " (%d of them smaller)", vc->nimg - vc->nfull); }
            } else {
                snprintf(m->vmsg, sizeof m->vmsg, "video: %s", err);
                LOG("%s: %s", vm->name, err);
            }
            mp4_close(&vj->mp4);
            vj->mp4_ok = 0;
        }
        free(vj->need);
        vj->need = NULL;
        m->vprog = 1.0f;
    }
    vdec_global_term();
    __atomic_sub_fetch(&g_workers_left, 1, __ATOMIC_SEQ_CST);
    return 0;
}

static int audio_job(int i)
{
    MediaRt *m = &g_s.m[i];
    VegMedia *vm = &g_s.proj.media[i];
    char err[128] = "";
    AudioSrc *src = NULL;
    set_line("Decoding sound of %s", vm->name);
    if (adec_open(m->afile, &src, err, sizeof err) < 0) {
        snprintf(m->amsg, sizeof m->amsg, "audio: %s", err);
        LOG("%s: %s", m->afile, err);
        return -1;
    }
    int rate;
    int64_t total;
    adec_info(src, &rate, &total);
    double dur = total > 0 ? (double)total / rate : 0;
    /* source time ranges the events read */
    Rng *r = NULL;
    int n = 0, cap = 0;
    VegProject *p = &g_s.proj;
    for (int e = 0; e < p->nevents; e++) {
        VegEvent *ev = &p->events[e];
        if (ev->kind != VEG_KIND_AUDIO || ev->media != i) continue;
        double s0 = ev->offset * ev->rate, len = ev->length * event_audio_speed(ev) * event_vibrato_reach(ev, &p->tracks[ev->track]);
        double grain = fmax(0.3, 0.15 * (1.0 + fabs(ev->pitch_semis) / 12.0));   /* pitch shifting reads a little ahead (Classic's longest pieces: 0.26 s) */
        add_range(&r, &n, &cap, s0 - 0.05, s0 + len + grain + 0.05, dur);
    }
    n = merge_ranges(r, n, 0.5);
    double covered = 0;
    for (int k = 0; k < n; k++) covered += r[k].b - r[k].a;
    int64_t (*fr)[2] = malloc(sizeof(int64_t[2]) * (size_t)(n ? n : 1));
    int nf = 0;
    if (fr && dur > 0 && covered > 0.7 * dur) { fr[0][0] = 0; fr[0][1] = total; nf = 1; }
    else if (fr) {
        for (int k = 0; k < n; k++) {
            int64_t a = (int64_t)floor(r[k].a * rate), b = (int64_t)ceil(r[k].b * rate);
            if (total > 0 && b > total) b = total;
            if (b > a) { fr[nf][0] = a; fr[nf][1] = b; nf++; }
        }
    }
    free(r);
    int res = fr ? adec_decode(src, &m->ac, (const int64_t (*)[2])fr, nf, &m->aprog, &g_prep.cancel, err, sizeof err) : -1;
    if (res == 0) {
        double kept = 0;
        for (int k = 0; k < nf; k++) kept += (double)(fr[k][1] - fr[k][0]) / rate;
        snprintf(m->amsg, sizeof m->amsg, "%s %d Hz, %.1f s kept of %.1f s", adec_codec_name(src), m->ac.rate, kept, dur);
    } else {
        snprintf(m->amsg, sizeof m->amsg, "audio: %s", err[0] ? err : "decode failed");
        for (int k = 0; k < m->ac.nseg; k++) free(m->ac.seg[k].pcm);
        free(m->ac.seg);
        memset(&m->ac, 0, sizeof m->ac);
    }
    free(fr);
    adec_close(src);
    m->aprog = 1.0f;
    return res;
}

static int g_audio_left;   /* audio workers still running */
static int audio_worker(unsigned argc, void *argp)
{
    (void)argc; (void)argp;
    for (;;) {
        if (g_prep.cancel) break;
        mutex_lock(&g_ajob_mtx);
        int i = g_ajob_next;
        while (i < g_s.proj.nmedia) {
            MediaRt *m = &g_s.m[i];
            if (g_s.proj.media[i].used_audio && m->afile[0] && m->astate != MS_SKIP) break;
            i++;
        }
        g_ajob_next = i + 1;
        mutex_unlock(&g_ajob_mtx);
        if (i >= g_s.proj.nmedia) break;
        audio_job(i);
    }
    /* all sound is there: start on the pitched notes while the video still loads */
    if (__atomic_sub_fetch(&g_audio_left, 1, __ATOMIC_SEQ_CST) == 0 && !g_prep.cancel) notes_build();
    __atomic_sub_fetch(&g_workers_left, 1, __ATOMIC_SEQ_CST);
    return 0;
}

static int monitor_thread(unsigned argc, void *argp)
{
    (void)argc; (void)argp;
    while (g_workers_left > 0) {
        float sum = 0;
        int cnt = 0;
        for (int i = 0; i < g_s.proj.nmedia; i++) {
            VegMedia *vm = &g_s.proj.media[i];
            if (vm->used_video && g_s.m[i].vfile[0]) { sum += g_s.m[i].vprog; cnt++; }
            if (vm->used_audio && g_s.m[i].afile[0]) { sum += g_s.m[i].aprog; cnt++; }
        }
        g_prep.progress = cnt ? sum / cnt : 1.0f;
        sleep_us(50000);
    }
    adec_global_term();
    g_prep.progress = 1.0f;
    g_prep.done = 1;
    return 0;
}

/* ------------------------------------------------------------------ start: probe, budget, allocate, spawn */

/* sources inside an official (encrypted) game/app: mount that title first. One title at a time (the first found). */
static void prepare_mount_titles(void)
{
    for (int i = 0; i < g_s.proj.nmedia; i++) {
        MediaRt *m = &g_s.m[i];
        const char *f[2] = { m->vstate != MS_SKIP ? m->vfile : "", m->astate != MS_SKIP ? m->afile : "" };
        for (int k = 0; k < 2; k++) {
            if (!f[k][0]) continue;
            int r = pfs_ensure_for(f[k]);
            if (r > 0) { LOG("prepare: sources from %s (decrypted)", pfs_mounted_title()); return; }
            if (r < 0) LOG("prepare: can't decrypt %s (0x%08X)", f[k], (unsigned)r);
        }
    }
}

int prepare_start(void)
{
    VegProject *p = &g_s.proj;
    prepare_mount_titles();
    session_free_caches();
    for (int i = 0; i < p->nmedia; i++) g_s.m[i].vc.want_q = g_cfg.small_copies;
    memset(&g_prep, 0, sizeof g_prep);
    g_prep.running = 1;
    snprintf(g_prep.line, sizeof g_prep.line, "Reading sources...");
    if (g_ajob_mtx.id < 0) mutex_init(&g_ajob_mtx, "vp_ajob");

    free(g_vjobs);
    g_vjobs = calloc((size_t)(p->nmedia ? p->nmedia : 1), sizeof(VJob));
    g_nvjobs = 0;
    int nhw = 0;
    double need_bytes4 = 0;     /* bytes at full (screen-capped) size, RGBA */
    int max_cw[64] = { 0 };
    (void)max_cw;

    /* 1. probe the video files: frame times and which frames the events show */
    for (int i = 0; i < p->nmedia; i++) {
        VegMedia *vm = &p->media[i];
        MediaRt *m = &g_s.m[i];
        m->vprog = m->aprog = 0;
        m->vmsg[0] = m->amsg[0] = 0;
        if (!vm->used_video || !m->vfile[0] || m->vstate == MS_SKIP) continue;
        if (is_image(m->vfile)) continue;   /* pictures are loaded below, after the budget */
        VJob *vj = &g_vjobs[g_nvjobs];
        memset(vj, 0, sizeof *vj);
        vj->media = i;
        if (mp4_open(&vj->mp4, m->vfile) < 0 || !vj->mp4.video.present) {
            snprintf(m->vmsg, sizeof m->vmsg, "video: %s", vj->mp4.err[0] ? vj->mp4.err : "no video track");
            if (vj->mp4.f) mp4_close(&vj->mp4);
            continue;
        }
        vj->mp4_ok = 1;
        Mp4Track *t = &vj->mp4.video;
        VideoCache *vc = &m->vc;
        vc->nframes = (int)t->n;
        vc->pts = malloc(sizeof(float) * t->n);
        vc->slot = malloc(sizeof(int) * t->n);
        vj->need = calloc(t->n, 1);
        if (!vc->pts || !vc->slot || !vj->need) { snprintf(m->vmsg, sizeof m->vmsg, "out of memory"); mp4_close(&vj->mp4); vj->mp4_ok = 0; continue; }
        /* presentation times in display order */
        double *ct = malloc(sizeof(double) * t->n);
        for (uint32_t k = 0; k < t->n; k++) ct[k] = (double)t->s[k].cts / t->timescale;
        for (uint32_t k = 1; k < t->n; k++) { double x = ct[k]; int j = (int)k - 1; while (j >= 0 && ct[j] > x) { ct[j + 1] = ct[j]; j--; } ct[j + 1] = x; }
        for (uint32_t k = 0; k < t->n; k++) { vc->pts[k] = (float)ct[k]; vc->slot[k] = -1; }
        double last_d = t->n > 1 ? ct[t->n - 1] - ct[t->n - 2] : 1.0 / 30;
        vc->duration = ct[t->n - 1] + last_d;
        free(ct);
        vc->src_w = t->width; vc->src_h = t->height;
        /* cache size: never larger than the screen */
        double s = MIN(1.0, MIN((double)SCREEN_W / t->width, (double)SCREEN_H / t->height));
        vj->cw = MAX(16, (int)(t->width * s)); vj->ch = MAX(16, (int)(t->height * s));
        /* frames used */
        frames_select(p, i, vc->pts, vc->nframes, vc->duration, vj->cw, vj->ch, gpu_pass_ok(PASS_BLUR), vj->need, &vj->sel);
        vj->nneed = vj->sel.nfull + vj->sel.nlow;
        vj->lw = MAX(16, (int)(vj->cw * vj->sel.low)); vj->lh = MAX(16, (int)(vj->ch * vj->sel.low));
        vj->full4 = (double)vj->sel.nfull * (((vj->cw + 7) & ~7) * vj->ch + (vc->want_q ? ((QUARTER(vj->cw) + 7) & ~7) * QUARTER(vj->ch) : 0)) * 4;
        vj->low4 = (double)vj->sel.nlow * (((vj->lw + 7) & ~7) * vj->lh) * 4;
        need_bytes4 += vj->full4 + vj->low4;
        if (!swvideo_handles(t)) nhw++;
        LOG("%s: %dx%d, %u frames, %.2f s, %d needed + %d small (blurred or hidden) at %.2f, refs %d", vm->name, t->width, t->height, t->n, vc->duration,
            vj->sel.nfull, vj->sel.nlow, vj->sel.low, t->max_ref_frames);
        g_nvjobs++;
    }
    /* 2. the hardware decoder's memory first (physically contiguous), then the frame-cache arenas */
    VdecSource *vs = nhw ? calloc((size_t)nhw, sizeof *vs) : NULL;
    if (nhw) {
        for (int j = 0, k = 0; j < g_nvjobs && vs; j++) {
            const Mp4Track *t = &g_vjobs[j].mp4.video;
            if (swvideo_handles(t)) continue;
            vs[k].w = t->width; vs[k].h = t->height; vs[k].refs = t->max_ref_frames; vs[k].m4v = t->codec == 0x6D703476u;
            k++;
        }
        int none = !vs || vdec_global_init(vs, nhw) < 0;
        for (int j = 0, k = 0; j < g_nvjobs; j++) {
            const Mp4Track *t = &g_vjobs[j].mp4.video;
            if (swvideo_handles(t)) continue;
            if (vs) g_vjobs[j].hw = vs[k++];
            if (!none && g_vjobs[j].hw.ok) continue;
            snprintf(g_s.m[g_vjobs[j].media].vmsg, sizeof g_s.m[0].vmsg, ((t->width + 15) / 16) * ((t->height + 15) / 16) > 3600 ? "video: %dx%d is too large for the hardware decoder (at most 1280x720 or as many pixels)"
                     : "video: the hardware decoder doesn't take this %dx%d video (see log)", t->width, t->height);
            mp4_close(&g_vjobs[j].mp4); g_vjobs[j].mp4_ok = 0;
            g_vjobs[j].nneed = 0; g_vjobs[j].full4 = g_vjobs[j].low4 = 0;
            memset(g_vjobs[j].need, 0, (size_t)g_s.m[g_vjobs[j].media].vc.nframes);
        }
        free(vs);
    }
    size_t want = (size_t)(g_cfg.cache_mb > 0 ? g_cfg.cache_mb : 176) << 20;
    size_t images_reserve = 16u << 20;
    int tw = 0, th = 0, ntext = 0;   /* text generators: a picture of the frame each, as large as the screen */
    {
        /* (a small project's is drawn larger than the frame, so the letters stay sharp) */
        double k = MIN((double)SCREEN_W / p->width, (double)SCREEN_H / p->height);
        tw = MAX(8, (int)(p->width * k)); th = MAX(8, (int)(p->height * k));
        for (int i = 0; i < p->nmedia; i++) if (p->media[i].text && p->media[i].used_video) ntext++;
        images_reserve += (size_t)MIN(ntext, 16) * ((size_t)((tw + 7) & ~7) * (size_t)th * 4 + 256);
    }
    if (g_cfg.cache_mb <= 0) {
        /* automatic budget: when the project needs more than 176 MB at full size, take more if the system has it free
         * (a plugin like DMR adds 16 MB), still leaving room for what gets allocated later */
        SceKernelFreeMemorySizeInfo fm;
        memset(&fm, 0, sizeof fm);
        fm.size = sizeof fm;
        if (sceKernelGetFreeMemorySize(&fm) >= 0) {
            /* left for later: the 24 MB headroom, effect render targets (up to 48 MB), the export encoder (~32 MB) */
            long long spare = (long long)fm.size_user + fm.size_cdram - (104ll << 20);
            long long need = (long long)need_bytes4 + (long long)images_reserve + (2ll << 20);
            LOG("memory: free %d KB main, %d KB video, %d KB contiguous", fm.size_user >> 10, fm.size_cdram >> 10, fm.size_phycont >> 10);
            if (need > (long long)want && spare > (long long)want) want = (size_t)(need < spare ? need : spare);
        }
    }
    /* keep some RAM for everything else (thread stacks, file buffers, audio decoder work areas) */
    SceUID headroom = sceKernelAllocMemBlock("vp_headroom", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, 24u << 20, NULL);
    size_t got = gpu_arena_reserve(want);
    if (headroom >= 0) sceKernelFreeMemBlock(headroom);
    double avail = (double)got - (double)images_reserve - 65536;
    if (avail < (4 << 20)) avail = 4 << 20;
    int bpp = 4;
    if (need_bytes4 > avail) bpp = 2;
    LOG("cache: %.1f MB needed at full size, %.1f MB available -> %d bytes/pixel", need_bytes4 / 1048576.0, avail / 1048576.0, bpp);
    CacheShare *share = calloc((size_t)MAX(g_nvjobs, 1), sizeof *share);
    for (int j = 0; j < g_nvjobs && share; j++) {
        share[j].full = g_vjobs[j].full4 * bpp / 4; share[j].low_bytes = g_vjobs[j].low4 * bpp / 4; share[j].low = g_vjobs[j].sel.low;
    }
    if (share) cache_share(share, g_nvjobs, bpp == 2 ? avail * 0.97 : avail);
    for (int j = 0; j < g_nvjobs; j++) {
        VJob *vj = &g_vjobs[j];
        VideoCache *vc = &g_s.m[vj->media].vc;
        double scale = share ? share[j].scale : 0.25;
        int step = share ? share[j].step : 1;
        vj->cw = MAX(16, (int)(vj->cw * scale)); vj->ch = MAX(16, (int)(vj->ch * scale));
        vj->lw = MIN(vj->lw, vj->cw); vj->lh = MIN(vj->lh, vj->ch);
        vc->cache_w = vj->cw; vc->cache_h = vj->ch; vc->bpp = bpp;
        if (step > 1) {   /* still too much: thin out the needed frames evenly */
            int c = 0;
            for (int k = 0; k < vc->nframes; k++) if (vj->need[k]) { if (c++ % step) vj->need[k] = 0; }
        }
        int nfull = 0, keep = 0;
        for (int k = 0; k < vc->nframes; k++) { nfull += vj->need[k] == NEED_FULL; keep += vj->need[k] != 0; }
        LOG("cache: %s: %d frames at %dx%d + %d at %dx%d (scale %.2f, 1 in %d kept)", g_s.proj.media[vj->media].name, nfull, vj->cw, vj->ch,
            keep - nfull, vj->lw, vj->lh, scale, step);
        vc->nfull = nfull;
        vc->img = calloc((size_t)(keep ? keep : 1), sizeof(GpuImage));
        vc->imgq = vc->want_q ? calloc((size_t)(keep ? keep : 1), sizeof(GpuImage)) : NULL;
        vc->nimg = 0;
        for (int k = 0; k < keep && vc->img; k++) {
            int low = k >= nfull;   /* the low ones last */
            if (gpu_image_alloc(&vc->img[k], low ? vj->lw : vj->cw, low ? vj->lh : vj->ch, bpp) < 0) break;
            if (vc->imgq && !low && gpu_image_alloc(&vc->imgq[k], QUARTER(vj->cw), QUARTER(vj->ch), bpp) < 0) memset(&vc->imgq[k], 0, sizeof(GpuImage));
            vc->nimg++;
        }
        if (vc->nimg < keep) LOG("cache: only %d of %d frames fit", vc->nimg, keep);
    }
    free(share);
    /* white pixel for solid colours */
    if (gpu_image_alloc(&g_s.white, 1, 1, 4) == 0) memset(g_s.white.data, 0xFF, 32);

    /* 3. pictures (quick, on this thread) */
    for (int i = 0; i < p->nmedia; i++) {
        VegMedia *vm = &p->media[i];
        MediaRt *m = &g_s.m[i];
        if (!vm->used_video || !m->vfile[0] || m->vstate == MS_SKIP || !is_image(m->vfile)) continue;
        char err[128];
        if (image_load_to_cache(m->vfile, &m->vc, 1024, 1024, err, sizeof err) < 0) snprintf(m->vmsg, sizeof m->vmsg, "picture: %s", err);
        else snprintf(m->vmsg, sizeof m->vmsg, "picture %dx%d", m->vc.src_w, m->vc.src_h);
        m->vprog = 1.0f;
    }

    /* text */
    if (ntext) {
        int stride = ((tw + 7) & ~7) * 4;
        uint8_t *buf = malloc((size_t)stride * (size_t)th);
        for (int i = 0; i < p->nmedia; i++) {
            VegMedia *vm = &p->media[i];
            MediaRt *m = &g_s.m[i];
            if (!vm->text || !vm->used_video || m->vstate == MS_SKIP) continue;
            GpuImage im;
            uint64_t t0 = time_us();
            if (!buf || gpu_image_alloc(&im, tw, th, 4) < 0) { snprintf(m->vmsg, sizeof m->vmsg, "picture: no memory left for this text"); continue; }
            if (text_render(vm->text, buf, tw, th, stride) < 0) { snprintf(m->vmsg, sizeof m->vmsg, "picture: this text couldn't be drawn"); continue; }
            m->vc.img = calloc(1, sizeof(GpuImage));
            if (!m->vc.img) continue;
            memcpy(im.data, buf, (size_t)stride * (size_t)th);
            m->vc.img[0] = im; m->vc.nimg = 1;
            m->vc.cache_w = m->vc.src_w = tw; m->vc.cache_h = m->vc.src_h = th; m->vc.bpp = 4;
            text_describe(vm->text, m->vmsg, sizeof m->vmsg);
            m->vprog = 1.0f;
            LOG("text %s: %s, %dx%d in %u ms", vm->name, m->vmsg, tw, th, (unsigned)((time_us() - t0) / 1000));
        }
        free(buf);
    }

    /* 4. decoders and threads */
    adec_global_init();
    g_ajob_next = 0;
    g_workers_left = 3;
    g_audio_left = 2;
    g_threads[0] = thread_start("vp_vdec", video_worker, NULL, 0x10000100, 256 * 1024, 0x10000);   /* core 0 */
    g_threads[1] = thread_start("vp_adec0", audio_worker, NULL, 0x10000100, 256 * 1024, 0x20000);  /* core 1 */
    g_threads[2] = thread_start("vp_adec1", audio_worker, NULL, 0x10000100, 256 * 1024, 0x40000);  /* core 2 */
    for (int k = 0; k < 3; k++) if (g_threads[k] < 0) __atomic_sub_fetch(&g_workers_left, 1, __ATOMIC_SEQ_CST);
    if (thread_start("vp_prepmon", monitor_thread, NULL, 0x10000100, 16 * 1024, 0) < 0) {
        while (g_workers_left > 0) sleep_us(20000);
        adec_global_term();
        g_prep.done = 1;
    }
    return 0;
}

void prepare_finish(void)
{
    for (int k = 0; k < 3; k++) { thread_join(g_threads[k]); g_threads[k] = -1; }
    for (int j = 0; j < g_nvjobs; j++) { if (g_vjobs[j].mp4_ok) mp4_close(&g_vjobs[j].mp4); free(g_vjobs[j].need); }
    free(g_vjobs);
    g_vjobs = NULL; g_nvjobs = 0;
    g_prep.running = 0;
    g_s.prepared = !g_prep.cancel;
}
