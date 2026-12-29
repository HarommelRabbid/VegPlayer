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
 * seconds: how long the sound will be. NULL: out of memory */
Stretch *stretch_new(int channels, double rate, double pitch, double seconds, StretchRead rd, void *user);
/* the next n (<= STRETCH_MAX) output frames; the first call's first frame is the sound's first */
void stretch_render(Stretch *s, float *const *out, int n);
void stretch_free(Stretch *s);

#define STRETCH_MAX 4096

#ifdef __cplusplus
}
#endif
#endif
