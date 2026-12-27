/* Host-side check of aacpos.h: packets with awkward timestamps, and a decoder that starts a packet late */
#include <stdio.h>
#include <stdlib.h>
#include "aacpos.h"
static int fails;
/* packet i carries i as its sound; where does packet i's sound end up? */
static void run(const char *name, const int64_t *dts, int n, double scale, int nominal, int out, int late, int lost, int on, int moves, int64_t last)
{
    AacPos p; aacpos_init(&p, on, scale);
    int64_t pos = (int64_t)(dts[0] * scale + (dts[0] < 0 ? -0.5 : 0.5)), at_last = 0; int q[8], nq = 0;
    for (int i = 0; i < n; i++) {
        if (i == lost) continue;   /* unreadable: never reaches the decoder */
        aacpos_feed(&p, (int64_t)(dts[i] * scale + (dts[i] < 0 ? -0.5 : 0.5)));
        q[nq++] = i;
        if (nq <= late) { pos = aacpos_place(&p, pos, 0, nominal); continue; }
        int id = q[0]; for (int k = 1; k < nq; k++) q[k - 1] = q[k];
        nq--;
        pos = aacpos_place(&p, pos, out, nominal);
        if (id == n - 1 - late) at_last = pos;
        pos += out;
    }
    int ok = p.moves == moves && at_last == last;
    printf("%-44s moves %d largest %lld last packet at %lld %s\n", name, p.moves, (long long)p.largest, (long long)at_last, ok ? "ok" : "WRONG");
    fails += !ok;
}
int main(void)
{
    enum { N = 400 };
    static int64_t a[N], ms[N], gap[N];
    for (int i = 0; i < N; i++) { a[i] = 1024LL * i - 2112; ms[i] = (int64_t)(i * 1024 * 1000.0 / 48000 + 0.5); gap[i] = 1024LL * i + (i >= 200 ? 4800 : 0); }
    int64_t L = 1024LL * (N - 1);
    run("normal file, 2112-sample edit list", a, N, 1, 1024, 1024, 0, -1, 1, 0, L - 2112);
    run("millisecond timestamps (rounded)", ms, N, 48, 1024, 1024, 0, -1, 1, 0, L);
    run("100 ms gap in the recording", gap, N, 1, 1024, 1024, 0, -1, 1, 1, L + 4800);
    run("the same with the option off", gap, N, 1, 1024, 1024, 0, -1, 0, 0, L);
    run("one unreadable packet", a, N, 1, 1024, 1024, 0, 50, 1, 1, L - 2112);
    run("one unreadable packet, option off", a, N, 1, 1024, 1024, 0, 50, 0, 0, L - 2112 - 1024);
    run("decoder one packet late", a, N, 1, 1024, 1024, 1, -1, 1, 0, L - 2112 - 1024);
    run("decoder one packet late, with a gap", gap, N, 1, 1024, 1024, 1, -1, 1, 1, L + 4800 - 1024);
    run("unsignalled HE-AAC (2048 out of 1024)", a, N, 1, 1024, 2048, 0, -1, 1, 0, 2048LL * (N - 1) - 2112);
    printf("%s\n", fails ? "FAILED" : "all ok");
    return fails;
}
