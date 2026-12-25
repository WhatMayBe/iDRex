#ifndef AUDIO_JITTER_H
#define AUDIO_JITTER_H

#include <stdlib.h>

/* Network-thread policy, shared in behavior with the browser player. The
 * producer still sends 20 ms chunks so older receivers remain compatible. */
#define JITTER_WINDOW 50
#define JITTER_START_MS 60
#define JITTER_MIN_MS 40
#define JITTER_MAX_MS 160

typedef struct {
    double samples[JITTER_WINDOW];
    unsigned count;
    unsigned calm;
    int target_ms;
} audio_jitter_t;

static inline int jitter_compare(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static inline void jitter_observe(audio_jitter_t *j, double jitter_ms, int underrun) {
    if (underrun) {
        if (j->target_ms < JITTER_MAX_MS) j->target_ms += 20;
        j->calm = 0;
    }
    j->samples[j->count++] = jitter_ms;
    if (j->count < JITTER_WINDOW) return;
    qsort(j->samples, j->count, sizeof(double), jitter_compare);
    double p95 = j->samples[(j->count - 1) * 95 / 100];
    int wanted = p95 >= 60 ? JITTER_MAX_MS : JITTER_MIN_MS + 20 * (int)(p95 / 10);
    j->count = 0;
    if (wanted >= j->target_ms) {
        j->target_ms = wanted;
        j->calm = 0;
    } else if (++j->calm == 4) {
        j->target_ms -= 20;
        j->calm = 0;
    }
}

/* Slowly converge on the target without dropping whole packets. Limit
 * correction to 0.5% so transient network bursts do not jerk playback. */
static inline double playback_step(double buffered_ms, double target_ms) {
    double diff = (buffered_ms - target_ms) / 4000.0;
    return 1.0 + (diff > 0.005 ? 0.005 : diff < -0.005 ? -0.005 : diff);
}

#endif
