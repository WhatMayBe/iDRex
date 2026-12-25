#include "audio_playback.h"

#include <string.h>

#define CAPACITY REX_AUDIO_RATE
_Static_assert(CAPACITY % REX_AUDIO_CHUNK_FRAMES == 0, "PCM writes must not straddle the ring end");

void playback_reset(audio_playback_t *p, int fixed_ms) {
    p->read_idx = p->write_idx = p->buffered_frames = 0;
    p->device_frames = REX_AUDIO_CHUNK_FRAMES;
    p->fraction = 0;
    p->playing = 0;
    p->priming = !fixed_ms;
    p->underrun_pending = 0;
    p->last_packet_ms = -1;
    p->fixed_ms = fixed_ms;
    p->jitter = (audio_jitter_t){.target_ms = fixed_ms ? fixed_ms : JITTER_START_MS};
}

static size_t target_frames(const audio_playback_t *p) {
    size_t target = REX_AUDIO_RATE * p->jitter.target_ms / 1000;
    /* An unaligned device can ask for a whole block just before the
     * next packet. A one-packet fixed target alone cannot cover it. */
    size_t minimum = p->device_frames + REX_AUDIO_CHUNK_FRAMES;
    if (p->fixed_ms && p->device_frames != REX_AUDIO_CHUNK_FRAMES && target < minimum)
        return minimum;
    return target;
}

/* A device pull spanning several packets can only be replenished by a
 * whole number of packets. Keep startup and the overflow limit in sync. */
static size_t refill_frames(size_t frames) {
    const size_t packet = REX_AUDIO_CHUNK_FRAMES;
    return ((frames + packet - 1) / packet) * packet;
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
    size_t limit = p->fixed_ms ? target_frames(p) : REX_AUDIO_RATE * JITTER_MAX_MS / 1000;
    if (p->device_frames > REX_AUDIO_CHUNK_FRAMES) {
        size_t block = refill_frames(p->device_frames);
        /* Cover a partial startup pull and the next full device request
         * even if the device block itself exceeds the network reserve. */
        limit += block - REX_AUDIO_CHUNK_FRAMES;
        if (limit < 2 * block) limit = 2 * block;
    }
    limit += 3 * REX_AUDIO_CHUNK_FRAMES;
    /* A partial packet can remain in the ring as a full burst arrives.
     * Keep room for it without raising the steady-state target. */
    if (!p->fixed_ms && p->device_frames != REX_AUDIO_CHUNK_FRAMES)
        limit += REX_AUDIO_CHUNK_FRAMES;
    /* Leave room for the next write. */
    if (limit > CAPACITY - REX_AUDIO_CHUNK_FRAMES) limit = CAPACITY - REX_AUDIO_CHUNK_FRAMES;
    if (p->buffered_frames > limit) {
        size_t drop = p->buffered_frames - (p->fixed_ms ? target_frames(p) : limit);
        p->read_idx = (p->read_idx + drop) % CAPACITY;
        p->buffered_frames -= drop;
        p->overruns += drop;
    }
}

/* A packet represents 20 ms of audio but arrives at one instant. Estimate
 * how much time the buffered packets span, including the part of the next
 * interval that has already elapsed. Leave one device pull in hand. For
 * larger pulls the sender needs whole packets to replace that slice. */
static size_t startup_padding(const audio_playback_t *p, size_t target, double now_ms) {
    size_t frames = p->device_frames;
    size_t packet = REX_AUDIO_CHUNK_FRAMES;
    size_t lead = frames > packet ? refill_frames(frames) : frames;
    double elapsed = (now_ms - p->last_packet_ms) * REX_AUDIO_RATE / 1000;
    double span = p->buffered_frames - packet + elapsed;
    /* Small pulls would otherwise start before we have seen a full
     * interval of jitter. A raised target already includes this margin. */
    if (frames < packet && p->jitter.target_ms == JITTER_START_MS) lead += packet;
    double wait = target + lead - span;
    if (wait <= 0) return 0;
    return wait >= frames ? frames : (size_t)wait;
}

void playback_render_frames(audio_playback_t *p, int16_t *dst, size_t frames, double now_ms) {
    if (frames == 0) return;
    if (frames > CAPACITY / 2) {
        memset(dst, 0, frames * REX_AUDIO_CHANNELS * sizeof(*dst));
        return;
    }
    p->device_frames = frames;
    size_t target = target_frames(p);
    if (!p->playing) {
        /* Keep packet-aligned output on the original whole-packet schedule. */
        size_t needed = target;
        if (p->priming && frames == REX_AUDIO_CHUNK_FRAMES && now_ms - p->last_packet_ms < 20)
            needed += REX_AUDIO_CHUNK_FRAMES;
        if (p->buffered_frames < needed) {
            memset(dst, 0, frames * REX_AUDIO_CHANNELS * sizeof(*dst));
            return;
        }
        if (p->priming && frames != REX_AUDIO_CHUNK_FRAMES) {
            /* Begin partway through a slice instead of rounding the wait
             * up to another callback and delaying the whole stream. */
            size_t pad = startup_padding(p, target, now_ms);
            memset(dst, 0, pad * REX_AUDIO_CHANNELS * sizeof(*dst));
            if (pad == frames) return;
            dst += pad * REX_AUDIO_CHANNELS;
            frames -= pad;
        }
        if (p->buffered_frames < frames) {
            memset(dst, 0, frames * REX_AUDIO_CHANNELS * sizeof(*dst));
            return;
        }
        p->priming = 0;
        p->playing = 1;
    }
    if (p->buffered_frames < frames) {
        p->playing = 0;
        p->underrun_pending = 1;
        p->underruns++;
        memset(dst, 0, frames * REX_AUDIO_CHANNELS * sizeof(*dst));
        return;
    }

    /* Automatic mode targets the reserve after this callback. Counting
     * the slice we are about to submit leaves the next callback short. */
    size_t queued = p->buffered_frames;
    if (!p->fixed_ms) queued -= frames;
    double buffered_ms = queued * 1000.0 / REX_AUDIO_RATE;
    double target_ms = target * 1000.0 / REX_AUDIO_RATE;
    /* Recover a small deficit faster when a device drains partial packets.
     * Keep the same 0.5% speed limit and normal rate above the target. */
    if (!p->fixed_ms && p->device_frames != REX_AUDIO_CHUNK_FRAMES && queued < target)
        buffered_ms -= (target_ms - buffered_ms) * 0.5;
    double step = playback_step(buffered_ms, target_ms);
    for (size_t i = 0; i < frames; i++) {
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
