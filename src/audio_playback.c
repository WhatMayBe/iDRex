#include "audio_playback.h"

#include <string.h>

#define CAPACITY REX_AUDIO_RATE
_Static_assert(CAPACITY % REX_AUDIO_CHUNK_FRAMES == 0, "PCM writes must not straddle the ring end");

void playback_reset(audio_playback_t *p, int fixed_ms) {
    p->read_idx = p->write_idx = p->buffered_frames = 0;
    p->fraction = 0;
    p->playing = 0;
    p->priming = !fixed_ms;
    p->underrun_pending = 0;
    p->last_packet_ms = -1;
    p->fixed_ms = fixed_ms;
    p->jitter = (audio_jitter_t){.target_ms = fixed_ms ? fixed_ms : JITTER_START_MS};
}

static size_t target_frames(const audio_playback_t *p) {
    return REX_AUDIO_RATE * p->jitter.target_ms / 1000;
}

void playback_receive(audio_playback_t *p, const int16_t *pcm, double now_ms) {
    if (!p->fixed_ms && p->last_packet_ms >= 0) {
        jitter_observe(&p->jitter, now_ms - p->last_packet_ms - 20, p->underrun_pending);
        p->underrun_pending = 0;
    }
    p->last_packet_ms = now_ms;
    if (!pcm) return;

    memcpy(p->ring + p->write_idx * REX_AUDIO_CHANNELS, pcm, REX_AUDIO_CHUNK_BYTES);
    p->write_idx = (p->write_idx + REX_AUDIO_CHUNK_FRAMES) % CAPACITY;
    p->buffered_frames += REX_AUDIO_CHUNK_FRAMES;

    /* Lowering an adaptive target must not move the overflow limit through
     * already queued audio. Let playback_step drain the excess gradually. */
    int limit_ms = (p->fixed_ms ? p->fixed_ms : JITTER_MAX_MS) + 60;
    size_t limit = REX_AUDIO_RATE * limit_ms / 1000;
    if (p->buffered_frames > limit) {
        size_t drop = p->buffered_frames - (p->fixed_ms ? target_frames(p) : limit);
        p->read_idx = (p->read_idx + drop) % CAPACITY;
        p->buffered_frames -= drop;
        p->overruns += drop;
    }
}

void playback_render(audio_playback_t *p, int16_t *dst, double now_ms) {
    size_t target = target_frames(p);
    if (!p->playing) {
        /* Six packets span just five arrival intervals. At startup give the
         * next packet one interval to arrive, unless it is already queued. */
        size_t needed = target;
        if (p->priming && now_ms - p->last_packet_ms < 20) needed += REX_AUDIO_CHUNK_FRAMES;
        if (p->buffered_frames < needed) {
            memset(dst, 0, REX_AUDIO_CHUNK_BYTES);
            return;
        }
        p->priming = 0;
        p->playing = 1;
    }
    if (p->buffered_frames < REX_AUDIO_CHUNK_FRAMES) {
        p->playing = 0;
        p->underrun_pending = 1;
        p->underruns++;
        memset(dst, 0, REX_AUDIO_CHUNK_BYTES);
        return;
    }

    /* Automatic mode targets the reserve after this callback. Counting
     * the chunk we are about to submit leaves the next callback 20 ms short. */
    size_t queued = p->buffered_frames;
    if (!p->fixed_ms) queued -= REX_AUDIO_CHUNK_FRAMES;
    double step = playback_step(queued * 1000.0 / REX_AUDIO_RATE, target * 1000.0 / REX_AUDIO_RATE);
    for (size_t i = 0; i < REX_AUDIO_CHUNK_FRAMES; i++) {
        size_t next = p->buffered_frames > 1 ? (p->read_idx + 1) % CAPACITY : p->read_idx;
        for (size_t ch = 0; ch < REX_AUDIO_CHANNELS; ch++) {
            int a = p->ring[p->read_idx * REX_AUDIO_CHANNELS + ch];
            int b = p->ring[next * REX_AUDIO_CHANNELS + ch];
            dst[i * REX_AUDIO_CHANNELS + ch] = (int16_t)(a + (b - a) * p->fraction);
        }
        p->fraction += step;
        size_t consumed = (size_t)p->fraction;
        p->fraction -= consumed;
        p->read_idx = (p->read_idx + consumed) % CAPACITY;
        p->buffered_frames -= consumed;
    }
}
