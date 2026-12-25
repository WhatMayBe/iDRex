#ifndef AUDIO_PLAYBACK_H
#define AUDIO_PLAYBACK_H

#include "audio_jitter.h"
#include "rex_sound.h"

/* One second of storage. The caller serializes receive, render, and reset.
 * Times are milliseconds on the same monotonic clock. */
typedef struct {
    int16_t ring[REX_AUDIO_RATE * REX_AUDIO_CHANNELS];
    size_t read_idx, write_idx, buffered_frames;
    double fraction;
    int priming, playing;
    int fixed_ms;
    double last_packet_ms;
    audio_jitter_t jitter;
    int underrun_pending;
    uint64_t underruns, overruns;
} audio_playback_t;

/* Start with zeroed storage. A reconnect keeps the lifetime counters. */
void playback_reset(audio_playback_t *p, int fixed_ms);
/* Receive one complete chunk, or NULL for transport-only diagnostics. */
void playback_receive(audio_playback_t *p, const int16_t *pcm, double now_ms);
/* Fill one output chunk with interpolated stereo PCM or silence. */
void playback_render(audio_playback_t *p, int16_t *dst, double now_ms);

#endif
