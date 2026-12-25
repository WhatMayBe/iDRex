#include "doomkeys.h"
#include "frame_pacer.h"
#include "kitty_gfx.h"
#include "kitty_input.h"
#include "rex_status.h"
#include "rex_tty.h"
#include "rex_args.h"
#include "video_rate.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define BENCH_W 320
#define BENCH_H 200

static int g_move_up = 0;
static int g_move_down = 0;
static int g_move_left = 0;
static int g_move_right = 0;

static void format_wall_time(char *buf, size_t cap, int with_ms) {
    struct timespec ts;
    struct tm tm_now;
    clock_gettime(CLOCK_REALTIME, &ts);
    localtime_r(&ts.tv_sec, &tm_now);
    if (with_ms) {
        snprintf(
            buf,
            cap,
            "%02d:%02d:%02d.%03ld",
            tm_now.tm_hour,
            tm_now.tm_min,
            tm_now.tm_sec,
            ts.tv_nsec / 1000000L
        );
    } else {
        snprintf(buf, cap, "%02d:%02d:%02d", tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec);
    }
}

static void on_key_debug(int pressed, unsigned char doom_key, uint32_t raw_cp, const char *src) {
    if (rex_tty_log_enabled()) {
        char ts[16];
        format_wall_time(ts, sizeof(ts), 1);
        fprintf(
            stderr,
            "%s [key] %s doom=0x%02x raw=%u src=%s\n",
            ts,
            pressed ? "DOWN" : "UP  ",
            doom_key,
            raw_cp,
            src
        );
    }
}

static void render_test_frame(uint32_t *fb, uint32_t frame_num, int box_x, int box_y) {
    /*
     * Animated synthetic scene with both smooth gradients and sharp moving
     * edges — loosely similar to Doom's paletted walls/lighting for honest
     * zlib compression and throughput measurement.
     */
    for (int y = 0; y < BENCH_H; y++) {
        uint8_t base_g = (uint8_t)((y * 255) / BENCH_H);
        for (int x = 0; x < BENCH_W; x++) {
            uint8_t r = (uint8_t)(((x + (int)frame_num * 3) & 0xFF) & 0xF0);
            uint8_t g = (uint8_t)((base_g ^ (((x >> 3) + (int)(frame_num >> 1)) << 3)) & 0xF0);
            uint8_t b = (uint8_t)((((y + (int)frame_num * 2) >> 2) * 16) & 0xF0);
            fb[y * BENCH_W + x] = ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
        }
    }

    /* Draw a bright 24x24 player-controlled square with white border. */
    const int size = 24;
    for (int dy = 0; dy < size; dy++) {
        int py = box_y + dy;
        if (py < 0 || py >= BENCH_H) continue;
        for (int dx = 0; dx < size; dx++) {
            int px = box_x + dx;
            if (px < 0 || px >= BENCH_W) continue;
            int border = (dx < 2 || dx >= size - 2 || dy < 2 || dy >= size - 2);
            fb[py * BENCH_W + px] = border ? 0x00FFFFFFU : 0x00FF3B30U;
        }
    }
}

static void print_usage(const char *prog) {
    fprintf(
        stderr,
        "rex_gfx_bench %s\n"
        "Usage: %s [--version] [--fps N] [--adaptive] [--no-zlib] [--halfblock] [--burst [SECS]] [--duration SECS]\n",
        IDREX_VERSION, prog
    );
}

int main(int argc, char **argv) {
    int target_fps = 35;
    int adaptive = 0;
    int use_zlib = 1;
    int use_halfblock = 0;
    int burst_mode = 0;
    double duration_s = 0.0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--fps") == 0) {
            if (!rex_int_arg("--fps", argv[++i], 1, INT_MAX, &target_fps)) return 1;
        } else if (strcmp(argv[i], "--adaptive") == 0) {
            adaptive = 1;
        } else if (strcmp(argv[i], "--no-zlib") == 0) {
            use_zlib = 0;
        } else if (strcmp(argv[i], "--halfblock") == 0) {
            use_halfblock = 1;
        } else if (strcmp(argv[i], "--burst") == 0) {
            burst_mode = 1;
            duration_s = 3.0;
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                if (!rex_seconds_arg("--burst", argv[++i], &duration_s)) return 1;
            }
        } else if (strcmp(argv[i], "--duration") == 0) {
            if (!rex_seconds_arg("--duration", argv[++i], &duration_s)) return 1;
        } else if (strcmp(argv[i], "--version") == 0) {
            printf("rex_gfx_bench %s\n", IDREX_VERSION);
            return 0;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            print_usage(argv[0]);
            return 1;
        }
    }

    if (adaptive && burst_mode) {
        fprintf(stderr, "--adaptive requires a paced benchmark. Remove --burst.\n");
        return 1;
    }
    if (rex_tty_init(1) != 0) {
        return 1;
    }

    kitty_gfx_config_t cfg = {
        .width = BENCH_W,
        .height = BENCH_H,
        .use_zlib = use_zlib,
        .use_halfblock = use_halfblock,
    };
    kitty_gfx_renderer_t *gfx = kitty_gfx_create(&cfg);
    if (!gfx) {
        fprintf(stderr, "rex_gfx_bench: failed to allocate renderer\n");
        rex_tty_shutdown();
        return 1;
    }

    uint32_t *fb = (uint32_t *)malloc((size_t)BENCH_W * (size_t)BENCH_H * sizeof(uint32_t));
    if (!fb) {
        kitty_gfx_destroy(gfx);
        rex_tty_shutdown();
        return 1;
    }

    kitty_input_init();
    kitty_input_set_debug_cb(on_key_debug);
    rex_status_reset();

    rex_tty_size_t sz = rex_tty_get_size();
    const char *mode_name = use_halfblock ? "halfblock" : (use_zlib ? "kitty+zlib" : "kitty+raw");
    const char *expected_wire = use_halfblock ? "~50-200KB" : (use_zlib ? "~10-65KB" : "~250KB");
    double budget_ms = 1000.0 / (double)target_fps;
    if (rex_tty_log_enabled()) {
        char ts[16];
        format_wall_time(ts, sizeof(ts), 0);
        fprintf(
            stderr,
            "%s [bench] start mode=%s burst=%d duration=%.2fs target_fps=%d term=%dx%d px=%dx%d\n",
            ts,
            mode_name,
            burst_mode,
            duration_s,
            target_fps,
            sz.cols,
            sz.rows,
            sz.xpixel,
            sz.ypixel
        );
        if (burst_mode) {
            fprintf(
                stderr,
                "%s [bench] target: unthrottled burst | expected (%s): >200 fps local, wire %s, drop=0\n",
                ts,
                mode_name,
                expected_wire
            );
        } else {
            fprintf(
                stderr,
                "%s [bench] target: %d fps (budget %.1fms/frame) | expected (%s): wire %s, enc <5ms, wr <3ms, drop=0\n",
                ts,
                target_fps,
                budget_ms,
                mode_name,
                expected_wire
            );
        }
        fprintf(
            stderr,
            "%s [bench] controls: WASD/Arrows move box | Esc or Ctrl+Q quits (closes both panes)\n",
            ts
        );
    }

    int box_x = (BENCH_W - 24) / 2;
    int box_y = (BENCH_H - 24) / 2;
    uint32_t frame_num = 0;
    uint64_t start_ms = rex_tty_now_ms();
    uint64_t last_report_ms = start_ms;
    video_rate_t rate = video_rate_init(target_fps, use_zlib && !use_halfblock, start_ms);
    int last_draw_cols = 0, last_draw_rows = 0, last_origin_col = 0, last_origin_row = 0;
    frame_pacer_t pacer = {0};

    while (!kitty_input_quit_requested()) {
        uint64_t now = rex_tty_now_ms();
        if (duration_s > 0.0 && (double)(now - start_ms) >= duration_s * 1000.0) {
            break;
        }

        kitty_input_poll();
        int pressed = 0;
        unsigned char dk = 0;
        while (kitty_input_pop(&pressed, &dk)) {
            if (dk == KEY_UPARROW)    g_move_up = pressed;
            if (dk == KEY_DOWNARROW)  g_move_down = pressed;
            if (dk == KEY_LEFTARROW || dk == KEY_STRAFE_L)  g_move_left = pressed;
            if (dk == KEY_RIGHTARROW || dk == KEY_STRAFE_R) g_move_right = pressed;
            if (pressed && dk == KEY_ESCAPE) goto done;
        }

        if (adaptive) video_rate_poll(&rate, now, &pacer, gfx);
        if (!burst_mode && !frame_due(&pacer, now, (unsigned)rate.fps, 0)) {
            rex_tty_sleep(1);
            continue;
        }

        if (g_move_up)    box_y -= 3;
        if (g_move_down)  box_y += 3;
        if (g_move_left)  box_x -= 3;
        if (g_move_right) box_x += 3;
        if (box_x < 0) box_x = 0;
        if (box_y < 0) box_y = 0;
        if (box_x > BENCH_W - 24) box_x = BENCH_W - 24;
        if (box_y > BENCH_H - 24) box_y = BENCH_H - 24;

        if (burst_mode && !rex_tty_drain(1)) continue;
        int force_redraw = rex_tty_consume_resize(&sz);
        render_test_frame(fb, frame_num++, box_x, box_y);
        int sent = kitty_gfx_draw_frame(gfx, fb, &sz, force_redraw);
        if (sent > 0) {
            kitty_gfx_stats_t st = kitty_gfx_get_stats(gfx);
            if (rex_tty_log_enabled() &&
                (st.draw_cols != last_draw_cols || st.draw_rows != last_draw_rows ||
                 st.origin_col != last_origin_col || st.origin_row != last_origin_row)) {
                last_draw_cols = st.draw_cols;
                last_draw_rows = st.draw_rows;
                last_origin_col = st.origin_col;
                last_origin_row = st.origin_row;
                char ts[16];
                format_wall_time(ts, sizeof(ts), 0);
                fprintf(
                    stderr,
                    "%s [bench] rect=%dx%d@%d,%d\n",
                    ts,
                    st.draw_cols,
                    st.draw_rows,
                    st.origin_col,
                    st.origin_row
                );
            }
        }

        if (now - last_report_ms >= 1000) {
            kitty_gfx_interval_t iv = kitty_gfx_take_interval(gfx);
            double dt_s = (double)(now - last_report_ms) / 1000.0;
            if (dt_s <= 0.0) dt_s = 1.0;
            double fps = (double)iv.sent / dt_s;
            double avg_wire_kb = iv.sent ? ((double)iv.wire_bytes / (double)iv.sent / 1024.0) : 0.0;
            double rate_kbs = ((double)iv.wire_bytes / dt_s) / 1024.0;
            double avg_enc_ms = iv.sent ? ((double)iv.encode_us / (double)iv.sent / 1000.0) : 0.0;
            double avg_wr_ms = iv.sent ? ((double)iv.write_us / (double)iv.sent / 1000.0) : 0.0;
            double max_ms = (double)iv.max_frame_us / 1000.0;
            last_report_ms = now;

            char status_msg[128];
            snprintf(
                status_msg,
                sizeof(status_msg),
                "%s | %.1f fps | %.1f KB wire",
                mode_name,
                fps,
                avg_wire_kb
            );
            rex_status_update(rex_tty_fd(), "working", -1, status_msg);

            if (rex_tty_log_enabled()) {
                char ts[16];
                format_wall_time(ts, sizeof(ts), 0);
                if (adaptive) video_rate_log(&rate);
                budget_ms = 1000.0 / rate.fps;
                const char *badge = "OK";
                if (burst_mode) {
                    if (iv.dropped > 0 || fps < 100.0) badge = "SLOW";
                } else {
                    if (iv.dropped > 0 || fps < (double)rate.fps * 0.90) {
                        badge = "SLOW";
                    } else if (max_ms > budget_ms) {
                        badge = "SPIKE";
                    }
                }
                if (burst_mode) {
                    fprintf(
                        stderr,
                        "%s [bench] [%-5s] fps=%.1f sent=%llu skip=%llu drop=%llu wire=%.1fKB (%.0fKB/s) enc=%.2fms wr=%.2fms max=%.2fms\n",
                        ts,
                        badge,
                        fps,
                        (unsigned long long)iv.sent,
                        (unsigned long long)iv.skipped,
                        (unsigned long long)iv.dropped,
                        avg_wire_kb,
                        rate_kbs,
                        avg_enc_ms,
                        avg_wr_ms,
                        max_ms
                    );
                } else {
                    fprintf(
                        stderr,
                        "%s [bench] [%-5s] fps=%.1f/%d sent=%llu skip=%llu drop=%llu wire=%.1fKB (%.0fKB/s) enc=%.2fms wr=%.2fms max=%.2fms/%.1fms\n",
                        ts,
                        badge,
                        fps,
                        rate.fps,
                        (unsigned long long)iv.sent,
                        (unsigned long long)iv.skipped,
                        (unsigned long long)iv.dropped,
                        avg_wire_kb,
                        rate_kbs,
                        avg_enc_ms,
                        avg_wr_ms,
                        max_ms,
                        budget_ms
                    );
                }
            }
        }
    }

done:
    {
        rex_tty_drain(100);
        uint64_t elapsed_ms = rex_tty_now_ms() - start_ms;
        if (elapsed_ms == 0) elapsed_ms = 1;
        kitty_gfx_stats_t st = kitty_gfx_get_stats(gfx);
        double avg_fps = (double)st.frames_sent * 1000.0 / (double)elapsed_ms;
        uint64_t measured_frames = st.frames_sent;
        uint64_t sum_wire_bytes = st.total_wire_bytes;
        uint64_t sum_payload_bytes = st.total_payload_bytes;
        double avg_payload_kb = measured_frames ? (double)sum_payload_bytes / (double)measured_frames / 1024.0 : 0.0;
        double avg_wire_kb = measured_frames ? (double)sum_wire_bytes / (double)measured_frames / 1024.0 : 0.0;
        double mbps = (double)sum_wire_bytes / ((double)elapsed_ms / 1000.0) / (1024.0 * 1024.0);
        double avg_enc_ms = st.frames_sent ? ((double)st.total_encode_us / (double)st.frames_sent / 1000.0) : 0.0;
        double avg_wr_ms = st.frames_sent ? ((double)st.total_write_us / (double)st.frames_sent / 1000.0) : 0.0;
        double max_ms = (double)st.max_frame_us / 1000.0;
        if (rex_tty_log_enabled()) {
            char ts[16];
            format_wall_time(ts, sizeof(ts), 0);
            int ok = (st.frames_dropped == 0) &&
                     (burst_mode ? (avg_fps >= 100.0) : (avg_fps >= (double)target_fps * 0.90));
            fprintf(
                stderr,
                "%s [bench] [%s] SUMMARY mode=%s elapsed=%.2fs sent=%llu skip=%llu drop=%llu avg_fps=%.1f avg_payload=%.1fKB avg_wire=%.1fKB throughput=%.2fMB/s avg_enc=%.2fms avg_wr=%.2fms max=%.2fms\n",
                ts,
                ok ? "OK" : "WARN",
                mode_name,
                (double)elapsed_ms / 1000.0,
                (unsigned long long)st.frames_sent,
                (unsigned long long)st.frames_skipped,
                (unsigned long long)st.frames_dropped,
                avg_fps,
                avg_payload_kb,
                avg_wire_kb,
                mbps,
                avg_enc_ms,
                avg_wr_ms,
                max_ms
            );
        }
    }

    free(fb);
    kitty_gfx_destroy(gfx);
    rex_tty_shutdown();
    return 0;
}
