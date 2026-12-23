#ifndef REX_SOUND_H
#define REX_SOUND_H

#include <stddef.h>
#include <stdint.h>

/*
 * Shared server-side PCM format produced by iDRex's mixer:
 *   22,050 Hz, 2 channels (stereo), signed 16-bit little-endian interleaved.
 *   20 ms chunks = 441 stereo frames = 1,764 bytes/chunk = 88,200 bytes/sec.
 */
#define REX_AUDIO_RATE         22050
#define REX_AUDIO_CHANNELS     2
#define REX_AUDIO_CHUNK_FRAMES 441
#define REX_AUDIO_CHUNK_BYTES  (REX_AUDIO_CHUNK_FRAMES * REX_AUDIO_CHANNELS * 2)

typedef void (*rex_audio_pcm_cb)(const int16_t *pcm_frames, size_t num_frames, void *userdata);

typedef struct {
    int active_voices;
    uint64_t chunks_mixed;
    uint64_t non_silent_chunks;
} rex_sound_stats_t;

/*
 * Enable or disable the software mixer thread. Call before doomgeneric_Create()
 * so default `idrex` (without --audio) starts zero background threads.
 */
void rex_sound_set_enabled(int enabled);

/* Register a sink callback invoked every 20 ms outside the mixer mutex. */
void rex_sound_set_sink(rex_audio_pcm_cb cb, void *userdata);

/* Read current voice and activity counters. */
rex_sound_stats_t rex_sound_get_stats(void);

#endif /* REX_SOUND_H */
