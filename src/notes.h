/* notes.h - pitched and stretched sound (method elastique), made just ahead of playback.
 *
 * Remixes play the same few pitched clips over and over: each different one (source, offset, speed, pitch) is a note, kept
 * in memory once it is made. Worker threads make the notes with Signalsmith Stretch, a tenth of a second at a time, always
 * the piece that is needed soonest; voices read them like plain sound. If a piece isn't there in time, playback waits. */
#ifndef NOTES_H
#define NOTES_H

#include <stdint.h>
#include "veg.h"

typedef struct Note Note;

/* how an audio event is played (mixer.c): speed, pitch factor, 0 resample / 1 Classic / 2 a note, the Classic mode */
typedef struct { double S, P; int mode, attr; } EventPitch;
void event_pitch(int event, EventPitch *ep);
double event_vibrato_reach(const VegEvent *e, const VegTrack *t);

void notes_build(void);          /* find the project's notes (again, if the options changed them) and start the workers:
                                  * as soon as its sound is decoded, so they get ahead while the video still loads */
void notes_free(void);           /* stop the workers, free everything (before the project's sound is freed) */
Note *note_of(int event);        /* the event's note, or NULL (it has none, or there was no memory for it) */
int note_frames(const Note *n, const int16_t **pcm);   /* frames ready so far (stereo) */
int notes_ready(int64_t from, int64_t to);   /* everything that plays in [from, to) (timeline frames) is there */
void notes_position(int64_t pos);            /* where playback is */
void notes_wait(int64_t from, int64_t to);   /* make what plays in [from, to) now, and wait for it (export) */
void notes_status(int *made, int *total);    /* notes finished / all */

#endif
