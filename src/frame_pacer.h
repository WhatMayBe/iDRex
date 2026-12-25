#ifndef FRAME_PACER_H
#define FRAME_PACER_H

#include <stdint.h>

/* Time is in milliseconds multiplied by fps. Each frame advances exactly
 * 1000 units, even at 35 Hz. Skip missed deadlines without catch-up bursts. */
typedef struct {
    uint64_t next;
} frame_pacer_t;

static inline int frame_due(frame_pacer_t *p, uint64_t ms, unsigned fps, int force) {
    if (!fps) return 1;
    uint64_t now = ms * fps;
    if (!force && now < p->next) return 0;
    if (!p->next || force || now - p->next > 150ULL * fps) {
        p->next = now;
    }
    p->next = now + 1000 - (now - p->next) % 1000;
    return 1;
}

/* Doom can redraw the old tick just before drawing the new one. A small
 * phase offset accommodates tick jitter. Only commit this candidate when
 * the renderer actually accepts a new frame. */
static inline int game_frame_due(frame_pacer_t *p, uint64_t ms, unsigned fps, int force) {
    int reset = !p->next || force || (ms * fps > p->next + 150ULL * fps);
    if (!frame_due(p, ms, fps, force)) return 0;
    if (reset && fps <= 35) p->next -= 10 * fps;
    return 1;
}

#endif
