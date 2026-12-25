#include "video_rate.h"

#include <stdio.h>
#include <zlib.h>

video_rate_t video_rate_init(int cap, int use_zlib, uint64_t now_ms) {
    return (video_rate_t){
        .cap = cap, .fps = cap, .zlib_level = use_zlib ? Z_BEST_SPEED : 0,
        .last_sample_ms = now_ms,
    };
}

void video_rate_observe(video_rate_t *r, const kitty_gfx_interval_t *s, double seconds) {
    if (seconds <= 0) return;
    int floor = r->cap < 4 ? r->cap : 4;
    if (!s->sent) {
        /* A static screen gives no evidence about available bandwidth.
         * A stalled writer with rejected frames does. */
        if (s->dropped) r->fps = r->fps / 2 < floor ? floor : r->fps / 2;
        r->healthy_s = 0;
        return;
    }

    double encode = (double)s->encode_us / s->sent;
    double write = (double)s->write_us / s->sent;
    double cost = encode + write;
    double budget = 1000000.0 / r->fps;
    double delivered = s->sent / seconds;
    /* Dropped counts describe draw attempts. Doom can retry one tick many
     * times, so never estimate delivery rate from their raw count. */
    int missed = s->dropped >= 2 && delivered < 0.90 * r->fps;
    int overloaded = cost > 0.92 * budget || (missed && cost > 0.50 * budget);

    if (r->cpu_cooldown_s > 0) r->cpu_cooldown_s -= seconds;
    /* Keep encoding below a quarter of the frame budget, even on a
     * fast link. Low-rate sessions can afford a little more CPU per frame. */
    if (r->zlib_level > Z_BEST_SPEED && (encode > 12000 || encode > 0.25 * budget)) {
        r->zlib_level = Z_BEST_SPEED;
        r->cpu_cooldown_s = 5;
    } else if (r->zlib_level == Z_BEST_SPEED && r->cpu_cooldown_s <= 0 &&
               write > 0.45 * budget && write > 3 * encode && encode < 6000) {
        r->zlib_level = 3;
        /* When near the target, measure the smaller payloads before also
         * slowing down. A severely overloaded link needs both immediately. */
        if (cost <= 1.5 * budget) {
            r->healthy_s = 0;
            return;
        }
    }

    if (overloaded) {
        /* Leave room for larger scenes and normal PTY scheduling jitter. */
        double estimate = 850000.0 / cost + 0.5;
        int sustainable = estimate >= r->fps ? r->fps : (int)estimate;
        if (missed && sustainable >= r->fps) sustainable = r->fps - 1;
        if (sustainable < r->fps) r->fps = sustainable < floor ? floor : sustainable;
        r->healthy_s = 0;
    } else if (s->sent >= 3 && delivered >= 0.90 * r->fps &&
               cost * r->cap < 400000.0 && write * r->cap < 180000.0) {
        /* Even at the original ceiling, full delivery takes less than 40%
         * of the budget. Avoid several seconds of low fps after a stall. */
        r->fps = r->cap;
        if (r->zlib_level) r->zlib_level = Z_BEST_SPEED;
        r->healthy_s = 0;
    } else if (cost < 0.72 * budget && delivered >= 0.75 * r->fps) {
        /* Probe after sustained headroom. When far below the ceiling,
         * shorten the wait to avoid lingering at the rate of a scene change. */
        r->healthy_s += seconds;
        double hold_s = r->fps < 0.80 * r->cap && cost < 0.65 * budget ? 0.75 : 2.0;
        if (r->healthy_s >= hold_s) {
            r->healthy_s = 0;
            if (r->fps < r->cap) {
                int step = r->fps / 2 + 1;
                int next = r->fps + (step < r->cap - r->fps ? step : r->cap - r->fps);
                if (cost * next > 900000.0) next = (int)(900000.0 / cost);
                if (next > r->fps) r->fps = next;
            } else if (r->zlib_level && write < 0.20 * budget) {
                r->zlib_level = Z_BEST_SPEED;
            }
        }
    } else {
        r->healthy_s = 0;
    }
}

void video_rate_poll(video_rate_t *r, uint64_t now, frame_pacer_t *pacer,
                     kitty_gfx_renderer_t *gfx) {
    /* Sample independently of the one-second telemetry window. Wait for
     * three completed frames on slow links or time out on a stalled PTY. */
    uint64_t elapsed = now - r->last_sample_ms;
    if (elapsed < 250) return;
    kitty_gfx_stats_t st = kitty_gfx_get_stats(gfx);
    if (elapsed < 1000 && st.frames_sent - r->previous.frames_sent < 3) return;
    kitty_gfx_interval_t sample = {
        .sent = st.frames_sent - r->previous.frames_sent,
        .dropped = st.frames_dropped - r->previous.frames_dropped,
        .encode_us = st.total_encode_us - r->previous.total_encode_us,
        .write_us = st.total_write_us - r->previous.total_write_us,
    };
    r->previous = st;
    r->last_sample_ms = now;

    int old_fps = r->fps;
    int old_level = r->zlib_level;
    video_rate_observe(r, &sample, elapsed / 1000.0);
    if (r->fps != old_fps) {
        /* Pacer units are milliseconds times fps. Carry the remaining
         * fraction of the current frame into the new clock. */
        uint64_t old_now = now * old_fps;
        pacer->next = pacer->next > old_now ? now * r->fps + (pacer->next - old_now) : 0;
    }
    if (r->zlib_level != old_level) kitty_gfx_set_zlib_level(gfx, r->zlib_level);
}

void video_rate_log(const video_rate_t *r) {
    fprintf(stderr, "[video] adaptive target=%d cap=%d zlib=%d\n",
            r->fps, r->cap, r->zlib_level);
}
