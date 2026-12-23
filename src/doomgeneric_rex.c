#include "doomgeneric.h"
#include "doomstat.h"
#include "kitty_gfx.h"
#include "kitty_input.h"
#include "rex_status.h"
#include "rex_tty.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Rex-specific runtime options stripped before forwarding argv to Doom. */
static int g_target_fps = 35;
static int g_use_zlib = 1;
static int g_use_halfblock = 0;
static int g_enable_status = 1;

static kitty_gfx_renderer_t *g_gfx = NULL;
static uint64_t g_start_ms = 0;
static uint64_t g_last_log_ms = 0;
static uint64_t g_next_frame_ms = 0;
static uint64_t g_prev_sent = 0;
static double g_last_fps = 0.0;

static void emit_doom_status(double fps) {
    if (!g_enable_status) return;

    char msg[160];
    int progress = -1;
    const char *state = "working";

    if (gamestate == GS_LEVEL && consoleplayer >= 0 && consoleplayer < MAXPLAYERS) {
        int hp = players[consoleplayer].health;
        if (hp < 0) hp = 0;
        if (hp > 100) {
            progress = 100;
        } else {
            progress = hp;
        }
        if (hp == 0) state = "blocked";
        snprintf(
            msg,
            sizeof(msg),
            "E%dM%d | %d HP | %.0f fps",
            gameepisode,
            gamemap,
            players[consoleplayer].health,
            fps
        );
    } else if (gamestate == GS_INTERMISSION) {
        snprintf(msg, sizeof(msg), "Intermission | %.0f fps", fps);
    } else if (gamestate == GS_FINALE) {
        snprintf(msg, sizeof(msg), "Finale | %.0f fps", fps);
    } else {
        snprintf(msg, sizeof(msg), "Title / Menu | %.0f fps", fps);
    }

    rex_status_update(rex_tty_fd(), state, progress, msg);
}

/* --------------------------------------------------------------------------
 * The 6 doomgeneric platform hooks
 * -------------------------------------------------------------------------- */

void DG_Init(void) {
    if (rex_tty_init() != 0) {
        fprintf(stderr, "idrex: failed to initialize /dev/tty\n");
        exit(1);
    }

    kitty_gfx_config_t cfg = {
        .width = DOOMGENERIC_RESX,
        .height = DOOMGENERIC_RESY,
        .use_zlib = g_use_zlib,
        .use_halfblock = g_use_halfblock,
    };
    g_gfx = kitty_gfx_create(&cfg);
    if (!g_gfx) {
        fprintf(stderr, "idrex: failed to initialize graphics renderer\n");
        rex_tty_shutdown();
        exit(1);
    }

    kitty_input_init();
    rex_status_reset();

    g_start_ms = rex_tty_now_ms();
    g_last_log_ms = g_start_ms;
    g_next_frame_ms = g_start_ms;

    rex_tty_size_t sz = rex_tty_get_size();
    if (rex_tty_log_enabled()) {
        fprintf(
            stderr,
            "[idrex] init %dx%d mode=%s target_fps=%d status=%d term=%dx%d px=%dx%d\n",
            DOOMGENERIC_RESX,
            DOOMGENERIC_RESY,
            g_use_halfblock ? "halfblock" : (g_use_zlib ? "kitty+zlib" : "kitty+raw"),
            g_target_fps,
            g_enable_status,
            sz.cols,
            sz.rows,
            sz.xpixel,
            sz.ypixel
        );
    }

    emit_doom_status(0.0);
}

void DG_DrawFrame(void) {
    kitty_input_poll();

    uint64_t now = rex_tty_now_ms();
    int force_redraw = 0;
    rex_tty_size_t sz;
    if (rex_tty_consume_resize(&sz)) {
        force_redraw = 1;
    }

    /* Optional FPS cap (useful for reducing bandwidth over slow/mobile links). */
    if (!force_redraw && g_target_fps > 0 && now < g_next_frame_ms) {
        return;
    }
    if (g_target_fps > 0) {
        uint64_t interval_ms = (uint64_t)(1000 / g_target_fps);
        if (interval_ms == 0) interval_ms = 1;
        g_next_frame_ms = now + interval_ms;
    }

    if (g_gfx && DG_ScreenBuffer) {
        kitty_gfx_draw_frame(g_gfx, (const uint32_t *)DG_ScreenBuffer, &sz, force_redraw);
    }

    if (now - g_last_log_ms >= 1000) {
        kitty_gfx_stats_t st = kitty_gfx_get_stats(g_gfx);
        uint64_t df = st.frames_sent - g_prev_sent;
        g_prev_sent = st.frames_sent;
        g_last_fps = (double)df * 1000.0 / (double)(now - g_last_log_ms);
        g_last_log_ms = now;

        if (rex_tty_log_enabled()) {
            fprintf(
                stderr,
                "[idrex] fps=%.1f sent=%llu skip=%llu drop=%llu payload=%.1fKB wire=%.1fKB rect=%dx%d@%d,%d\n",
                g_last_fps,
                (unsigned long long)st.frames_sent,
                (unsigned long long)st.frames_skipped,
                (unsigned long long)st.frames_dropped,
                (double)st.last_payload_bytes / 1024.0,
                (double)st.last_wire_bytes / 1024.0,
                st.draw_cols,
                st.draw_rows,
                st.origin_col,
                st.origin_row
            );
        }
    }

    /* Rate-limited internally to ~2 Hz unless state changes. */
    emit_doom_status(g_last_fps);
}

void DG_SleepMs(uint32_t ms) {
    if (ms > 0) {
        usleep((useconds_t)ms * 1000U);
    }
}

uint32_t DG_GetTicksMs(void) {
    return (uint32_t)(rex_tty_now_ms() - g_start_ms);
}

int DG_GetKey(int *pressed, unsigned char *key) {
    kitty_input_poll();
    return kitty_input_pop(pressed, key);
}

void DG_SetWindowTitle(const char *title) {
    char buf[256];
    int n;
    if (title && title[0]) {
        n = snprintf(buf, sizeof(buf), "\x1b]2;iDRex — %s\x07", title);
    } else {
        n = snprintf(buf, sizeof(buf), "\x1b]2;iDRex\x07");
    }
    if (n > 0 && (size_t)n < sizeof(buf)) {
        rex_tty_write_all(buf, (size_t)n);
    }
}

/* --------------------------------------------------------------------------
 * Entry point
 * -------------------------------------------------------------------------- */

static void print_usage(const char *prog) {
    fprintf(
        stderr,
        "Usage: %s [--fps N] [--no-zlib] [--halfblock] [--no-status] [doom args...]\n"
        "Example: %s -iwad wads/freedoom1.wad 2> doom.log\n",
        prog,
        prog
    );
}

int main(int argc, char **argv) {
    char **doom_argv = (char **)malloc((size_t)(argc + 1) * sizeof(char *));
    if (!doom_argv) return 1;

    int doom_argc = 0;
    doom_argv[doom_argc++] = argv[0];

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--fps") == 0 && i + 1 < argc) {
            g_target_fps = atoi(argv[++i]);
            if (g_target_fps < 1) g_target_fps = 1;
        } else if (strcmp(argv[i], "--no-zlib") == 0) {
            g_use_zlib = 0;
        } else if (strcmp(argv[i], "--halfblock") == 0) {
            g_use_halfblock = 1;
        } else if (strcmp(argv[i], "--no-status") == 0) {
            g_enable_status = 0;
        } else if (strcmp(argv[i], "--rex-help") == 0) {
            print_usage(argv[0]);
            free(doom_argv);
            return 0;
        } else {
            doom_argv[doom_argc++] = argv[i];
        }
    }
    doom_argv[doom_argc] = NULL;

    doomgeneric_Create(doom_argc, doom_argv);

    while (!kitty_input_quit_requested()) {
        doomgeneric_Tick();
    }

    kitty_gfx_destroy(g_gfx);
    g_gfx = NULL;
    rex_tty_shutdown();
    free(doom_argv);
    return 0;
}
