#ifndef AUDIO_JITTER_H
#define AUDIO_JITTER_H

/* Packet arrival policy, shared in behavior with the browser player. The
 * producer still sends 20 ms chunks so older receivers remain compatible. */
#define JITTER_WINDOW 50
#define JITTER_START_MS 120
#define JITTER_MIN_MS 40
#define JITTER_MAX_MS 160

typedef struct {
    int busy;
    unsigned count;
    unsigned calm;
    int target_ms;
} audio_jitter_t;

/* A single long stall can drain the queue even when the 95th percentile
 * looks fine. Only late arrivals contribute to the target. */
static inline void jitter_observe(audio_jitter_t *j, double late_ms, int underrun) {
    int wanted = JITTER_MIN_MS;
    if (late_ms >= 60) wanted = JITTER_MAX_MS;
    else if (late_ms > 0) wanted += 20 * (int)(late_ms / 10);
    if (underrun || wanted >= j->target_ms) {
        if (underrun && j->target_ms < JITTER_MAX_MS) j->target_ms += 20;
        if (wanted > j->target_ms) j->target_ms = wanted;
        j->busy = 1;
        j->calm = 0;
    }
    if (++j->count == JITTER_WINDOW) {
        if (!j->busy && ++j->calm == 4) {
            j->target_ms -= 20;
            j->calm = 0;
        }
        j->busy = 0;
        j->count = 0;
    }
}

/* Slowly converge on the target without dropping whole packets. Limit
 * correction to 0.5% so transient network bursts do not jerk playback. */
static inline double playback_step(double buffered_ms, double target_ms) {
    double diff = (buffered_ms - target_ms) / 4000.0;
    return 1.0 + (diff > 0.005 ? 0.005 : diff < -0.005 ? -0.005 : diff);
}

#endif
