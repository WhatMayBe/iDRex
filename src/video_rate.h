#ifndef VIDEO_RATE_H
#define VIDEO_RATE_H

#include "frame_pacer.h"
#include "kitty_gfx.h"

typedef struct {
    int cap;           /* User's ceiling, fixed throughout the session. */
    int fps;
    int zlib_level;    /* Zero means the transport does not use zlib. */
    double healthy_s;
    double cpu_cooldown_s;
    uint64_t last_sample_ms;
    kitty_gfx_stats_t previous;
} video_rate_t;

video_rate_t video_rate_init(int cap, int use_zlib, uint64_t now_ms);

/* Feed one completed sampling interval. No wall clock or terminal I/O here. */
void video_rate_observe(video_rate_t *rate, const kitty_gfx_interval_t *sample,
                        double seconds);

/* Shared game and benchmark integration. Call only in adaptive mode. */
void video_rate_poll(video_rate_t *rate, uint64_t now_ms, frame_pacer_t *pacer,
                     kitty_gfx_renderer_t *gfx);
void video_rate_log(const video_rate_t *rate);

#endif
