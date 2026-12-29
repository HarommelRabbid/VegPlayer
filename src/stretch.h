/* stretch.h - pitch and speed of a sound changed separately: Signalsmith Stretch (MIT, third_party/signalsmith) behind a
 * small C interface. Works through the sound piece by piece; portable. */
#ifndef STRETCH_H
#define STRETCH_H

#ifdef __cplusplus
extern "C" {
#endif

typedef struct Stretch Stretch;

/* writes n frames from source frame pos on (48 kHz timeline, pos counts from the sound's start) into ch[0], ch[1] */
typedef void (*StretchRead)(void *user, double pos, int n, float *const *ch);

/* channels 1 or 2; rate: source frames read per output frame (speed); pitch: frequency factor;
 * seconds: how long the sound will be; steady: stretch_is_steady of its source, which only matters below STRETCH_ASK.
 * NULL: out of memory */
#define STRETCH_ASK 0.8
Stretch *stretch_new(int channels, double rate, double pitch, double seconds, int steady, StretchRead rd, void *user);
/* does the sound hold its tones (music) or move (voices, hits)? seconds: of source. rd is called with any pos */
int stretch_is_steady(int channels, double seconds, StretchRead rd, void *user);
/* Much slowed down (stretch_is_slow), for a steady sound, the work is mostly in a head that doesn't depend on the pitch: made once, it serves
 * every pitch of the same slow sound. The head reads the source and slows it to stretch_head_rate(rate); the tail reads the
 * head's output and does the rest. rate: the whole one, both times. stretch_new does both in one */
int stretch_is_slow(double rate);
double stretch_head_rate(double rate);
Stretch *stretch_new_head(int channels, double rate, StretchRead rd, void *user);
Stretch *stretch_new_tail(int channels, double rate, double pitch, StretchRead rd, void *user);
/* the next n (<= STRETCH_MAX) output frames; the first call's first frame is the sound's first */
void stretch_render(Stretch *s, float *const *out, int n);
void stretch_free(Stretch *s);

#define STRETCH_MAX 4096

#ifdef __cplusplus
}
#endif
#endif
