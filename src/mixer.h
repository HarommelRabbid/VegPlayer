/* mixer.h - real-time audio engine. One voice per playing audio event:
 *   source read (looping, cubic interpolation) -> time-stretch / pitch -> vibrato -> level, fades, crossfades.
 * Pitch handling follows the project:
 *   method None      : pitch follows the playback rate (plain resampling)
 *   method Classic   : pieces of a fixed length spliced as VEGAS does, then resampled; length from the Classic mode (A01..A19)
 *   method élastique : Signalsmith Stretch, made just ahead of playback (notes.c) - not zplane's élastique, but close
 *   Pitch Shift FX   : "resample" multiplies speed and pitch; "preserve duration" shifts pitch only (Classic). */
#ifndef MIXER_H
#define MIXER_H

#include <stdint.h>

void mixer_init(void);
void mixer_to_pcm(const float *mix, int16_t *pcm, int n);   /* master volume + soft clip to 16-bit (n samples) */
void mixer_project_changed(void);                         /* a new project is loaded: rebuild per-track state (reverbs) */
void mixer_reset(void);                                   /* drop all voices (after a seek or track change) */
/* mix `frames` stereo frames starting at timeline sample `start` (OUT_RATE units) into out (interleaved float) */
void mixer_mix(float *out, int frames, int64_t start);
void mixer_mix_wait(float *out, int frames, int64_t start);   /* the same, waiting for pitched sound still to be made (export) */
int mixer_active_voices(void);
int audio_load_pct(void);       /* time the last second's worst audio block took to mix, % of its duration */


/* Vita output thread: the audio clock drives the picture */
int audio_start(void);
void audio_stop(void);
void audio_play(int on);
int audio_playing(void);
int audio_waiting(void);          /* playback holds until pitched sound is made */
void audio_seek(double seconds);
double audio_time(void);          /* timeline position of what is being heard now */
void audio_lock(void);            /* exclusive use of the mixer (export) */
void audio_unlock(void);

#endif
