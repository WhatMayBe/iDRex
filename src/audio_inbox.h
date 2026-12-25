#ifndef AUDIO_INBOX_H
#define AUDIO_INBOX_H

#include "audio_playback.h"

#include <stdatomic.h>
#include <string.h>

/* One network writer, one real-time reader. Slots are available immediately
 * on the next render, with no additional fill target. Leave space for a
 * complete burst even at the largest manual setting (500 ms + 60 ms). */
#define AUDIO_INBOX_SLOTS 32u

typedef struct {
    double arrival_ms;
    unsigned stream;
    int16_t samples[REX_AUDIO_CHUNK_FRAMES * REX_AUDIO_CHANNELS];
} audio_packet_t;

typedef struct {
    audio_packet_t packets[AUDIO_INBOX_SLOTS];
    atomic_uint written, read, stream;
    unsigned playing_stream; /* reader only */
    uint64_t dropped_frames; /* writer only */
} audio_inbox_t;

/* Zero initialize before starting the device. A reconnect invalidates both
 * the receiver's ring and packets that haven't reached the renderer yet. */
static inline void inbox_reset(audio_inbox_t *q) {
    atomic_fetch_add(&q->stream, 1);
}

static inline void inbox_send(audio_inbox_t *q, const int16_t *pcm, double arrival_ms) {
    unsigned w = atomic_load_explicit(&q->written, memory_order_relaxed);
    if (w - atomic_load_explicit(&q->read, memory_order_acquire) == AUDIO_INBOX_SLOTS) {
        q->dropped_frames += REX_AUDIO_CHUNK_FRAMES;
        return;
    }
    audio_packet_t *pkt = &q->packets[w % AUDIO_INBOX_SLOTS];
    pkt->arrival_ms = arrival_ms;
    pkt->stream = atomic_load_explicit(&q->stream, memory_order_relaxed);
    memcpy(pkt->samples, pcm, sizeof(pkt->samples));
    atomic_store_explicit(&q->written, w + 1, memory_order_release);
}

static inline void inbox_drain(audio_inbox_t *q, audio_playback_t *p) {
    unsigned r = atomic_load_explicit(&q->read, memory_order_relaxed);
    /* Snapshot once so even an arbitrarily fast sender cannot extend this
     * callback. Use arrival times, never callback times, for jitter. */
    unsigned end = atomic_load_explicit(&q->written, memory_order_acquire);
    unsigned stream = atomic_load(&q->stream);
    if (stream != q->playing_stream) {
        playback_reset(p, p->fixed_ms);
        q->playing_stream = stream;
    }
    while (r != end) {
        const audio_packet_t *pkt = &q->packets[r++ % AUDIO_INBOX_SLOTS];
        if (pkt->stream == stream) playback_receive(p, pkt->samples, pkt->arrival_ms);
    }
    atomic_store_explicit(&q->read, end, memory_order_release);
}

#endif
