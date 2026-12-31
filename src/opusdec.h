/* opusdec.h - an Opus track of an MP4/MOV file through libopus. Portable (tests/opustest.c) */
#ifndef OPUSDEC_H
#define OPUSDEC_H
#include <stdint.h>
#include "mp4.h"

#define OPUS_RATE 48000   /* what it decodes to, whatever was encoded */

/* packets in order: `pcm` holds `frames` stereo frames that start at source frame `pos` (below 0: the encoder's lead-in).
 * Returns the first frame still wanted (what ends well before it is skipped, not decoded), or a negative number to stop */
typedef int64_t (*OpusSink)(void *user, int64_t pos, const int16_t *pcm, int frames);
/* 0 when something was decoded. *bad: packets that failed (silence in their place) */
int opus_track_decode(Mp4File *m, int64_t first, OpusSink sink, void *user, int *bad);
#endif
