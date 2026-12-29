/* util.c - logging, files, threads, config (Vita) */
#include "common.h"

#include <ctype.h>
#include <malloc.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

Config g_cfg = { -1, -1, 1, 1, 0, 1, 1, 0, 1, 1, "", 1, 1, 0 };

static SceUID g_log_mutex = -1;

void log_init(void)
{
    mkdir_p(APP_DIR);
    g_log_mutex = sceKernelCreateMutex("vp_log", 0, 0, NULL);
    SceUID fd = sceIoOpen(APP_LOG, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (fd >= 0) sceIoClose(fd);
}

void log_printf(const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf - 2, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof buf - 2) n = (int)sizeof buf - 2;
    if (n == 0 || buf[n - 1] != '\n') buf[n++] = '\n';
    buf[n] = 0;
    if (g_log_mutex >= 0) sceKernelLockMutex(g_log_mutex, 1, NULL);
    SceUID fd = sceIoOpen(APP_LOG, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0777);
    if (fd >= 0) { sceIoWrite(fd, buf, (SceSize)n); sceIoClose(fd); }
    if (g_log_mutex >= 0) sceKernelUnlockMutex(g_log_mutex, 1);
}

uint64_t time_us(void) { return (uint64_t)sceKernelGetProcessTimeWide(); }
void sleep_us(unsigned us) { sceKernelDelayThread(us); }

int file_exists(const char *path)
{
    SceIoStat st;
    return sceIoGetstat(path, &st) >= 0 && !SCE_S_ISDIR(st.st_mode);
}

int dir_exists(const char *path)
{
    SceIoStat st;
    return sceIoGetstat(path, &st) >= 0 && SCE_S_ISDIR(st.st_mode);
}

void mkdir_p(const char *path)
{
    char tmp[512];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = strchr(tmp, '/'); p; p = strchr(p + 1, '/')) {
        *p = 0;
        if (strchr(tmp, ':') && tmp[strlen(tmp) - 1] != ':') sceIoMkdir(tmp, 0777);
        *p = '/';
    }
    sceIoMkdir(tmp, 0777);
}

int64_t file_size(const char *path)
{
    SceIoStat st;
    if (sceIoGetstat(path, &st) < 0) return -1;
    return (int64_t)st.st_size;
}

uint8_t *file_read_all(const char *path, size_t *len, size_t align)
{
    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd < 0) return NULL;
    SceOff sz = sceIoLseek(fd, 0, SCE_SEEK_END);
    sceIoLseek(fd, 0, SCE_SEEK_SET);
    if (sz <= 0 || sz > 512ll * 1024 * 1024) { sceIoClose(fd); return NULL; }
    size_t n = (size_t)sz;
    uint8_t *b = align ? memalign(align, (n + align - 1) & ~(align - 1)) : malloc(n + 1);
    if (!b) { sceIoClose(fd); return NULL; }
    size_t got = 0;
    while (got < n) {
        int r = sceIoRead(fd, b + got, (SceSize)MIN(n - got, (size_t)(4 << 20)));
        if (r <= 0) break;
        got += (size_t)r;
    }
    sceIoClose(fd);
    if (got != n) { free(b); return NULL; }
    if (align) memset(b + n, 0, ((n + align - 1) & ~(align - 1)) - n);   /* aligned buffers: zero the padding */
    *len = n;
    return b;
}

int str_ieq(const char *a, const char *b)
{
    while (*a && *b && tolower((unsigned char)*a) == tolower((unsigned char)*b)) { a++; b++; }
    return *a == 0 && *b == 0;
}

int str_iends(const char *s, const char *suf)
{
    size_t a = strlen(s), b = strlen(suf);
    return a >= b && str_ieq(s + a - b, suf);
}

void path_dir(const char *path, char *out, size_t outsz)
{
    snprintf(out, outsz, "%s", path);
    char *s = strrchr(out, '/');
    if (s) *s = 0;
    else { char *c = strchr(out, ':'); if (c) c[1] = 0; }
}

void mutex_init(Mutex *m, const char *name) { m->id = sceKernelCreateMutex(name, 0, 0, NULL); }
void mutex_lock(Mutex *m) { sceKernelLockMutex(m->id, 1, NULL); }
void mutex_unlock(Mutex *m) { sceKernelUnlockMutex(m->id, 1); }
void mutex_destroy(Mutex *m) { if (m->id >= 0) sceKernelDeleteMutex(m->id); m->id = -1; }

typedef struct { int (*fn)(unsigned, void *); void *arg; } ThreadBox;

static int thread_tramp(SceSize args, void *argp)
{
    ThreadBox *tb = *(ThreadBox **)argp;
    (void)args;
    int r = tb->fn(0, tb->arg);
    free(tb);
    sceKernelExitDeleteThread(r);
    return r;
}

int thread_start(const char *name, int (*fn)(unsigned, void *), void *arg, int priority, int stack, int cpu_mask)
{
    ThreadBox *tb = malloc(sizeof *tb);
    if (!tb) return -1;
    tb->fn = fn; tb->arg = arg;
    SceUID th = sceKernelCreateThread(name, thread_tramp, priority, stack, 0, cpu_mask, NULL);
    if (th < 0) { free(tb); LOG("thread %s: create failed 0x%08X", name, th); return -1; }
    if (sceKernelStartThread(th, sizeof(tb), &tb) < 0) { free(tb); sceKernelDeleteThread(th); return -1; }
    return th;
}

/* the fourth CPU core (CapUnlocker makes it usable by apps): a tiny thread pinned to it has to actually run within
 * 200 ms, else (no plugin: refused, or never scheduled) it's taken as unavailable. Checked once. */
static volatile int g_core3_ran;
static int core3_probe(SceSize args, void *argp) { (void)args; (void)argp; g_core3_ran = 1; return sceKernelExitDeleteThread(0); }

int core3_available(void)
{
    static int known = -1;
    if (known >= 0) return known;
    known = 0;
    SceUID th = sceKernelCreateThread("vp_core3", core3_probe, 0x10000100, 4096, 0, 0x80000, NULL);
    if (th < 0) { LOG("cpu: fourth core not available to apps (0x%08X): audio mixing stays on core 1", th); return 0; }
    if (sceKernelStartThread(th, 0, NULL) < 0) { sceKernelDeleteThread(th); return 0; }
    for (int i = 0; i < 40 && !g_core3_ran; i++) sceKernelDelayThread(5000);
    if (g_core3_ran) known = 1;   /* (one that never ran is left: it only sets a flag and exits, should it ever run) */
    LOG(known ? "cpu: fourth core available (CapUnlocker): audio mixing runs there"
              : "cpu: a thread on the fourth core never ran: audio mixing stays on core 1");
    return known;
}

void thread_join(int thid)
{
    if (thid < 0) return;
    int status = 0;
    SceUInt timeout = 0;
    (void)timeout;
    sceKernelWaitThreadEnd(thid, &status, NULL);
}

/* ------------------------------------------------------------------ config */

void config_load(void)
{
    FILE *f = fopen(APP_CFG, "r");
    if (!f) return;
    char line[600];
    while (fgets(line, sizeof line, f)) {
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq++ = 0;
        char *nl = strpbrk(eq, "\r\n");
        if (nl) *nl = 0;
        if (!strcmp(line, "force_stretch")) g_cfg.force_stretch = atoi(eq);
        else if (!strcmp(line, "pitch_plugin_mode")) g_cfg.pitch_plugin_mode = atoi(eq);
        else if (!strcmp(line, "apply_event_level")) g_cfg.apply_event_level = atoi(eq);
        else if (!strcmp(line, "show_fps")) g_cfg.show_fps = atoi(eq);
        else if (!strcmp(line, "cache_mb")) g_cfg.cache_mb = atoi(eq);
        else if (!strcmp(line, "compositing_guess")) g_cfg.compositing_guess = atoi(eq);
        else if (!strcmp(line, "tm_follow_source")) g_cfg.tm_follow_source = atoi(eq);
        else if (!strcmp(line, "small_copies")) g_cfg.small_copies = atoi(eq);
        else if (!strcmp(line, "tm_fx")) g_cfg.tm_fx = atoi(eq);
        else if (!strcmp(line, "reverb")) g_cfg.reverb = atoi(eq);
        else if (!strcmp(line, "aac_times")) g_cfg.aac_times = atoi(eq);
        else if (!strcmp(line, "blur_full")) g_cfg.blur_full = atoi(eq);
        else if (!strcmp(line, "sharp_hits")) g_cfg.sharp_hits = atoi(eq);
        else if (!strcmp(line, "last_dir")) snprintf(g_cfg.last_dir, sizeof g_cfg.last_dir, "%s", eq);
    }
    fclose(f);
}

void config_save(void)
{
    mkdir_p(APP_DIR);
    FILE *f = fopen(APP_CFG, "w");
    if (!f) return;
    fprintf(f, "force_stretch=%d\npitch_plugin_mode=%d\napply_event_level=%d\nshow_fps=%d\ncache_mb=%d\ncompositing_guess=%d\ntm_follow_source=%d\nsmall_copies=%d\ntm_fx=%d\nreverb=%d\naac_times=%d\nblur_full=%d\nsharp_hits=%d\nlast_dir=%s\n",
            g_cfg.force_stretch, g_cfg.pitch_plugin_mode, g_cfg.apply_event_level, g_cfg.show_fps, g_cfg.cache_mb,
            g_cfg.compositing_guess, g_cfg.tm_follow_source, g_cfg.small_copies, g_cfg.tm_fx, g_cfg.reverb, g_cfg.aac_times, g_cfg.blur_full, g_cfg.sharp_hits, g_cfg.last_dir);
    fclose(f);
}
