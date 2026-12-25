#include "doomgeneric.h"
#include "doomkeys.h"
#include "doomstat.h"
#include "frame_pacer.h"
#include "i_system.h"
#include "i_sound.h"
#include "kitty_gfx.h"
#include "kitty_input.h"
#include "m_controls.h"
#include "rex_args.h"
#include "rex_audio_srv.h"
#include "rex_sound.h"
#include "rex_status.h"
#include "rex_tty.h"
#include "rex_wad.h"
#include "video_rate.h"

#include <ctype.h>
#include <fcntl.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/wait.h>
#include <unistd.h>

#define IDREX_FEATURES "pwad,telemetry,audio,pcm-auto,list-wads,save-dir,adaptive"

/* Rex-specific runtime options stripped before forwarding argv to Doom. */
static int g_target_fps = 35;
static int g_adaptive;
static video_rate_t g_rate;
static int g_use_zlib = 1;
static int g_use_halfblock = 0;
static int g_enable_status = 1;
static int g_enable_audio = 0;
static int g_audio_open = 0;
static int g_audio_pcm_port = REX_AUDIO_DEFAULT_PCM_PORT;
static int g_audio_ws_port = REX_AUDIO_DEFAULT_WS_PORT;

static kitty_gfx_renderer_t *g_gfx = NULL;
static uint64_t g_start_ms = 0;
static uint64_t g_last_log_ms = 0;
static frame_pacer_t g_pacer;
static double g_last_fps = 0.0;
static char g_game_title[128] = "";
static char g_last_osc_title[192] = "";
static uint64_t g_last_title_ms = 0;

static void format_map_name(char *buf, size_t size) {
    if (gamemode == commercial) {
        snprintf(buf, size, "MAP%02d", gamemap);
    } else {
        snprintf(buf, size, "E%dM%d", gameepisode, gamemap);
    }
}

static void format_game_state(
    char *buf,
    size_t size,
    int *out_progress,
    const char **out_state
) {
    int progress = -1;
    const char *state = "idle";

    if (gamestate == GS_LEVEL && demoplayback) {
        char map[16];
        format_map_name(map, sizeof(map));
        snprintf(buf, size, "Demo (%s)", map);
    } else if (gamestate == GS_LEVEL && consoleplayer >= 0 && consoleplayer < MAXPLAYERS) {
        char map[16];
        format_map_name(map, sizeof(map));

        int hp = players[consoleplayer].health;
        int armor = players[consoleplayer].armorpoints;
        int kills = players[consoleplayer].killcount;
        int clamped_hp = hp < 0 ? 0 : (hp > 100 ? 100 : hp);
        progress = clamped_hp;

        if (hp <= 0) {
            progress = 0;
            state = "blocked";
            snprintf(buf, size, "%s · Dead", map);
        } else if (paused) {
            state = "idle";
            snprintf(buf, size, "%s · Paused", map);
        } else if (menuactive) {
            state = "idle";
            snprintf(buf, size, "%s · Menu", map);
        } else {
            state = "working";
            int n = snprintf(buf, size, "%s · %d HP", map, hp);
            if (armor > 0 && n > 0 && (size_t)n < size) {
                n += snprintf(buf + n, size - (size_t)n, " · %d AP", armor);
            }
            if (totalkills > 0 && n > 0 && (size_t)n < size) {
                snprintf(buf + n, size - (size_t)n, " · %d/%d", kills, totalkills);
            }
        }
    } else if (gamestate == GS_INTERMISSION) {
        state = "working";
        snprintf(buf, size, "Intermission");
    } else if (gamestate == GS_FINALE) {
        state = "working";
        snprintf(buf, size, "Finale");
    } else {
        state = "idle";
        snprintf(buf, size, "%s", g_game_title[0] ? g_game_title : "Title");
    }

    if (out_progress) *out_progress = progress;
    if (out_state) *out_state = state;
}

static void update_window_title(uint64_t now_ms) {
    if (rex_tty_fd() < 0) return;
    if (now_ms - g_last_title_ms < 250) return;

    char summary[160];
    format_game_state(summary, sizeof(summary), NULL, NULL);

    char title[192];
    snprintf(title, sizeof(title), "iDRex · %s", summary);
    if (strcmp(title, g_last_osc_title) == 0) {
        g_last_title_ms = now_ms;
        return;
    }

    g_last_title_ms = now_ms;

    char esc[256];
    int n = snprintf(esc, sizeof(esc), "\x1b]2;%s\x07", title);
    if (n > 0 && (size_t)n < sizeof(esc) && rex_tty_control(esc, (size_t)n) == 0) {
        snprintf(g_last_osc_title, sizeof(g_last_osc_title), "%s", title);
    }
}

static void emit_doom_status(double fps) {
    if (!g_enable_status) return;

    char summary[128];
    char msg[160];
    int progress = -1;
    const char *state = "working";
    format_game_state(summary, sizeof(summary), &progress, &state);
    snprintf(msg, sizeof(msg), "%s · %.0f fps", summary, fps);

    rex_status_update(rex_tty_fd(), state, progress, msg);
}

/* --------------------------------------------------------------------------
 * The 6 doomgeneric platform hooks
 * -------------------------------------------------------------------------- */

void DG_Init(void) {
    if (rex_tty_init(g_enable_status) != 0) {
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
    int cap = g_adaptive && g_target_fps > 35 ? 35 : g_target_fps;
    g_rate = video_rate_init(cap, g_use_zlib && !g_use_halfblock, g_start_ms);

    rex_tty_size_t sz = rex_tty_get_size();
    rex_audio_srv_stats_t ast = rex_audio_srv_get_stats();
    if (g_enable_status && g_audio_pcm_port == REX_AUDIO_AUTO_PCM_PORT) {
        rex_status_pcm_listener(ast.pcm_port);
    }
    if (rex_tty_log_enabled()) {
        fprintf(
            stderr,
            "[idrex] init %dx%d mode=%s target_fps=%d status=%d audio=%d (pcm=%d ws=%d) term=%dx%d px=%dx%d version=%s\n",
            DOOMGENERIC_RESX,
            DOOMGENERIC_RESY,
            g_use_halfblock ? "halfblock" : (g_use_zlib ? "kitty+zlib" : "kitty+raw"),
            g_rate.fps,
            g_enable_status,
            g_enable_audio,
            ast.pcm_port,
            ast.ws_port,
            sz.cols,
            sz.rows,
            sz.xpixel,
            sz.ypixel,
            IDREX_VERSION
        );
    }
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
    frame_pacer_t candidate = g_pacer;
    if (g_gfx && DG_ScreenBuffer &&
        game_frame_due(&candidate, now, (unsigned)g_rate.fps, force_redraw) &&
        kitty_gfx_draw_frame(g_gfx, (const uint32_t *)DG_ScreenBuffer, &sz, force_redraw) > 0) {
        g_pacer = candidate;
    }

    if (g_adaptive) video_rate_poll(&g_rate, now, &g_pacer, g_gfx);
    if (now - g_last_log_ms >= 1000) {
        kitty_gfx_interval_t iv = kitty_gfx_take_interval(g_gfx);
        double dt_s = (double)(now - g_last_log_ms) / 1000.0;
        if (dt_s <= 0.0) dt_s = 1.0;
        g_last_fps = (double)iv.sent / dt_s;
        g_last_log_ms = now;

        if (rex_tty_log_enabled()) {
            if (g_adaptive) video_rate_log(&g_rate);
            double avg_wire_kb = iv.sent ? ((double)iv.wire_bytes / (double)iv.sent / 1024.0) : 0.0;
            double rate_kbs = ((double)iv.wire_bytes / dt_s) / 1024.0;
            double avg_enc_ms = iv.sent ? ((double)iv.encode_us / (double)iv.sent / 1000.0) : 0.0;
            double avg_wr_ms = iv.sent ? ((double)iv.write_us / (double)iv.sent / 1000.0) : 0.0;
            double max_ms = (double)iv.max_frame_us / 1000.0;
            if (g_enable_audio) {
                rex_sound_stats_t sst = rex_sound_get_stats();
                rex_audio_srv_stats_t ast = rex_audio_srv_get_stats();
                fprintf(
                    stderr,
                    "[idrex] fps=%.1f sent=%llu skip=%llu drop=%llu wire=%.1fKB (%.0fKB/s) enc=%.2fms wr=%.2fms max=%.2fms audio(pcm=%d ws=%d voices=%d ns=%llu drops=%llu)\n",
                    g_last_fps,
                    (unsigned long long)iv.sent,
                    (unsigned long long)iv.skipped,
                    (unsigned long long)iv.dropped,
                    avg_wire_kb,
                    rate_kbs,
                    avg_enc_ms,
                    avg_wr_ms,
                    max_ms,
                    ast.pcm_clients,
                    ast.ws_clients,
                    sst.active_voices,
                    (unsigned long long)sst.non_silent_chunks,
                    (unsigned long long)ast.client_drops
                );
            } else {
                fprintf(
                    stderr,
                    "[idrex] fps=%.1f sent=%llu skip=%llu drop=%llu wire=%.1fKB (%.0fKB/s) enc=%.2fms wr=%.2fms max=%.2fms\n",
                    g_last_fps,
                    (unsigned long long)iv.sent,
                    (unsigned long long)iv.skipped,
                    (unsigned long long)iv.dropped,
                    avg_wire_kb,
                    rate_kbs,
                    avg_enc_ms,
                    avg_wr_ms,
                    max_ms
                );
            }
        }
    }

    /* Rate-limited internally (~4 Hz titlebar, ~2 Hz OSC 7501 status). */
    if (g_enable_status) update_window_title(now);
    emit_doom_status(g_last_fps);
}

void DG_SleepMs(uint32_t ms) {
    rex_tty_sleep(ms);
}

uint32_t DG_GetTicksMs(void) {
    return (uint32_t)(rex_tty_now_ms() - g_start_ms);
}

int DG_GetKey(int *pressed, unsigned char *key) {
    extern int saveStringEnter, messageToPrint;
    extern boolean chat_on;
    static int end_batch;

    /* End the event batch at a context switch. Doom must process Tab,
     * Enter, or a prompt before we translate an overlapping second key. */
    if (end_batch) {
        end_batch = 0;
        return 0;
    }
    kitty_input_context_t context = KITTY_GAME;
    if (saveStringEnter || chat_on || messageToPrint) context = KITTY_TEXT;
    else if (automapactive && !menuactive) context = KITTY_AUTOMAP;
    kitty_input_set_context(context);
    kitty_input_poll();
    if (!kitty_input_pop(pressed, key)) return 0;
    if (*pressed) {
        end_batch = *key == KEY_ENTER || *key == KEY_ESCAPE || *key == key_menu_forward ||
                    *key == key_map_toggle || *key == key_menu_quit || *key == key_menu_qsave ||
                    *key == key_menu_qload || *key == key_menu_endgame || messageToPrint;
        /* Doom samples these buttons once per tick. If a fast tap arrives
         * in one read, let the engine see the press before its release. */
        if (gamestate == GS_LEVEL && !menuactive && context != KITTY_TEXT &&
            (*key == key_fire || *key == key_use ||
             *key == key_weapon1 || *key == key_weapon2 || *key == key_weapon3 ||
             *key == key_weapon4 || *key == key_weapon5 || *key == key_weapon6 ||
             *key == key_weapon7 || *key == key_weapon8)) {
            end_batch = 1;
        }
        if (netgame && !chat_on) {
            if (*key == key_multi_msg) end_batch = 1;
            for (int i = 0; i < MAXPLAYERS; ++i) {
                if (*key == key_multi_msgplayer[i]) end_batch = 1;
            }
        }
    }
    return 1;
}

void DG_SetWindowTitle(const char *title) {
    /* DoomGeneric groups Hacx with Doom II when choosing a title. */
    if (gamemission == pack_hacx) title = "Hacx";
    if (title) {
        while (*title && isspace((unsigned char)*title)) {
            title++;
        }
        strncpy(g_game_title, title, sizeof(g_game_title) - 1);
        g_game_title[sizeof(g_game_title) - 1] = '\0';
        size_t len = strlen(g_game_title);
        while (len > 0 && isspace((unsigned char)g_game_title[len - 1])) {
            g_game_title[--len] = '\0';
        }
    } else {
        g_game_title[0] = '\0';
    }
    /* Publish on the first draw, once the engine has initialized the player. */
}

/* --------------------------------------------------------------------------
 * Entry point
 * -------------------------------------------------------------------------- */

/* Keep upstream cleanup, but also report fatal errors after the alternate
 * screen has closed. Normally stderr is redirected into transient telemetry. */
extern void idrex_engine_error(char *format, ...);
void I_Error(char *format, ...) {
    char message[1024];
    va_list args;
    va_start(args, format);
    vsnprintf(message, sizeof(message), format, args);
    va_end(args);
    rex_tty_set_error(message);
    idrex_engine_error("%s", message);
}

static void shutdown_audio(void) {
    I_ShutdownSound();
    rex_sound_set_sink(NULL, NULL);
    rex_audio_srv_stop();
}

/* The server and mixer can already be running. Avoid doing setup in the
 * child of a multithreaded fork, and reap the helper without blocking ticks. */
static pid_t spawn_rex_open_player(int ws_port) {
    extern char **environ;
    char url[64];
    snprintf(url, sizeof(url), "http://127.0.0.1:%d", ws_port);
    char *args[] = {"rex", "open", url, NULL};
    posix_spawn_file_actions_t actions;
    pid_t pid = -1;
    int err = posix_spawn_file_actions_init(&actions);
    if (!err) {
        err = posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDWR, 0);
        if (!err) err = posix_spawn_file_actions_adddup2(&actions, STDIN_FILENO, STDOUT_FILENO);
        if (!err) err = posix_spawn_file_actions_adddup2(&actions, STDIN_FILENO, STDERR_FILENO);
        if (!err) err = posix_spawnp(&pid, "rex", &actions, NULL, args, environ);
        posix_spawn_file_actions_destroy(&actions);
    }
    if (err) fprintf(stderr, "idrex: cannot open %s with Rex: %s\n", url, strerror(err));
    return err ? -1 : pid;
}

static void print_usage(const char *prog) {
    fprintf(
        stderr,
        "idrex %s (%s)\n"
        "Usage: %s [--fps N] [--adaptive] [--no-zlib] [--halfblock] [--no-status]\n"
        "       [--audio] [--audio-pcm-port PORT|auto] [--audio-ws-port PORT] [--audio-open]\n"
        "       [--save-dir PATH] [-loadgame SLOT] [--list-wads] [--version] [--rex-help] [doom args...]\n"
        "--adaptive adjusts frame rate and compression up to 35 fps. --fps can lower its ceiling.\n"
        "--audio-pcm-port auto allocates a free loopback port. A port of 0 disables a listener.\n"
        "Saves are separate per game and mod set. Use --save-dir .savegame for old slots.\n"
        "Run with no flags after `make install` to auto-discover your installed IWAD.\n"
        "Pass `-iwad game.wad` or `-file my_mod.wad` explicitly. PWADs placed in\n"
        "`~/.local/share/idrex/wads/` or `pwads/` are supported automatically.\n",
        IDREX_VERSION,
        IDREX_FEATURES,
        prog
    );
}

int main(int argc, char **argv) {
    /* Extra space for -nogui, an auto-selected IWAD, -file, and the sentinel. */
    char **doom_argv = calloc((size_t)argc + 6, sizeof(*doom_argv));
    char **mods = calloc((size_t)argc, sizeof(*mods));
    char *base = NULL;
    int mod_count = 0, hint = 0, result = 1;
    int pcm_explicit = 0, ws_explicit = 0;
    if (!doom_argv || !mods) goto done;

    int doom_argc = 0;
    doom_argv[doom_argc++] = argv[0];
    doom_argv[doom_argc++] = "-nogui";
    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (!strcmp(arg, "--fps")) {
            if (!rex_int_arg(arg, argv[++i], 1, INT_MAX, &g_target_fps)) goto done;
        } else if (!strcasecmp(arg, "-loadgame")) {
            int slot;
            if (!rex_int_arg(arg, argv[i + 1], 0, INT_MAX, &slot)) goto done;
            doom_argv[doom_argc++] = argv[i];
            doom_argv[doom_argc++] = argv[++i];
        } else if (!strcmp(arg, "--save-dir")) {
            if (!argv[i + 1] || !argv[i + 1][0] || argv[i + 1][0] == '-') {
                fprintf(stderr, "idrex: --save-dir needs a directory\n");
                goto done;
            }
            doom_argv[doom_argc++] = argv[i];
            doom_argv[doom_argc++] = argv[++i];
        } else if (!strcmp(arg, "--adaptive")) {
            g_adaptive = 1;
        } else if (!strcmp(arg, "--no-zlib")) {
            g_use_zlib = 0;
        } else if (!strcmp(arg, "--halfblock")) {
            g_use_halfblock = 1;
        } else if (!strcmp(arg, "--no-status")) {
            g_enable_status = 0;
        } else if (!strcmp(arg, "--audio") || !strcmp(arg, "--audio-open")) {
            g_enable_audio = 1;
            if (!strcmp(arg, "--audio-open")) g_audio_open = 1;
        } else if (!strcmp(arg, "--audio-pcm-port") || !strcmp(arg, "--audio-ws-port")) {
            int is_pcm = !strcmp(arg, "--audio-pcm-port");
            if (is_pcm) pcm_explicit = 1;
            else ws_explicit = 1;
            int *port = is_pcm ? &g_audio_pcm_port : &g_audio_ws_port;
            const char *value = argv[++i];
            if (is_pcm && value && !strcmp(value, "auto")) {
                *port = REX_AUDIO_AUTO_PCM_PORT;
            } else if (!rex_int_arg(arg, value, 0, 65535, port)) {
                goto done;
            }
            g_enable_audio = 1;
        } else if (!strcmp(arg, "--version")) {
            printf("idrex %s (%s)\n", IDREX_VERSION, IDREX_FEATURES);
            result = 0;
            goto done;
        } else if (!strcmp(arg, "--rex-help")) {
            print_usage(argv[0]);
            result = 0;
            goto done;
        } else if (!strcmp(arg, "--list-wads")) {
            rex_wad_list();
            result = 0;
            goto done;
        } else if (!strcasecmp(arg, "-iwad") || !strcasecmp(arg, "-file")) {
            int is_iwad = !strcasecmp(arg, "-iwad");
            if (!argv[i + 1] || !argv[i + 1][0] || argv[i + 1][0] == '-') {
                fprintf(stderr, "idrex: %s needs a file\n", arg);
                goto done;
            }
            do {
                int map_hint;
                wad_kind_t kind;
                char *path = rex_wad_resolve(argv[++i], &kind, &map_hint);
                if (!path) goto done;
                if (is_iwad && kind != WAD_KIND_PWAD) {
                    if (base) {
                        fprintf(stderr, "idrex: specify just one base IWAD\n");
                        free(path);
                        goto done;
                    }
                    base = path;
                } else {
                    /* A PWAD chosen as the game also needs an automatic base. */
                    mods[mod_count++] = path;
                    if (access(path, R_OK) != 0) {
                        fprintf(stderr, "idrex: cannot read mod '%s'\n", path);
                        goto done;
                    }
                    hint |= map_hint;
                }
            } while (!is_iwad && argv[i + 1] && argv[i + 1][0] != '-');
        } else {
            doom_argv[doom_argc++] = argv[i];
        }
    }

    if (!base) {
        if (hint == (WAD_EPISODE | WAD_NUMBERED)) {
            fprintf(stderr, "idrex: mods mix ExMy and MAPxx maps. Choose a base with -iwad.\n");
            goto done;
        }
        base = rex_wad_find_base(mod_count != 0, hint);
        if (!base && hint) {
            fprintf(stderr, "idrex: no compatible %s game for this mod. Install one or specify -iwad.\n",
                    hint == WAD_EPISODE ? "ExMy" : "MAPxx");
            goto done;
        }
    }
    if (base) {
        doom_argv[doom_argc++] = "-iwad";
        doom_argv[doom_argc++] = base;
    }
    /* Upstream only consumes the first -file group. Preserve every mod in
     * the user's order even when the groups were separated by other flags. */
    if (mod_count) {
        doom_argv[doom_argc++] = "-file";
        for (int i = 0; i < mod_count; ++i) doom_argv[doom_argc++] = mods[i];
    }
    doom_argv[doom_argc] = NULL;

    if (g_audio_open && !pcm_explicit) g_audio_pcm_port = 0;
    if (g_enable_audio && ((!g_audio_ws_port && (!g_audio_pcm_port || g_audio_open)) ||
                           g_audio_pcm_port == g_audio_ws_port)) {
        fprintf(stderr, "idrex: enable distinct audio ports and a WebSocket port for --audio-open\n");
        goto done;
    }

    if (g_enable_audio) {
        rex_audio_srv_config_t acfg = {
            .pcm_port = g_audio_pcm_port,
            .ws_port = g_audio_ws_port,
            .allow_ws_fallback = g_audio_open && !ws_explicit,
        };
        if (rex_audio_srv_start(&acfg) != 0) {
            fprintf(stderr, "idrex: cannot start requested audio (pcm=%d ws=%d). "
                    "Try another --audio-pcm-port or --audio-ws-port.\n",
                    g_audio_pcm_port, g_audio_ws_port);
            goto done;
        }
        rex_audio_srv_stats_t bound = rex_audio_srv_get_stats();
        if (g_audio_pcm_port && !bound.pcm_port) {
            fprintf(stderr, "idrex: warning: PCM port %d unavailable\n", g_audio_pcm_port);
        }
        if (g_audio_ws_port && !bound.ws_port) {
            fprintf(stderr, "idrex: browser port %d unavailable. Try --audio-ws-port.\n", g_audio_ws_port);
            if (g_audio_open) {
                rex_audio_srv_stop();
                goto done;
            }
        }
        /* Only open the browser on a listener owned by this game. */
        g_audio_ws_port = bound.ws_port;
        atexit(shutdown_audio);
        rex_sound_set_sink(rex_audio_srv_push_pcm, NULL);
        rex_sound_set_enabled(1);
    }

    doomgeneric_Create(doom_argc, doom_argv);

    pid_t opener = g_enable_audio && g_audio_open && g_audio_ws_port > 0
        ? spawn_rex_open_player(g_audio_ws_port) : -1;
    while (!kitty_input_quit_requested()) {
        if (opener > 0) {
            int status;
            if (waitpid(opener, &status, WNOHANG) == opener) {
                if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
                    fprintf(stderr, "idrex: rex open failed for audio port %d\n", g_audio_ws_port);
                }
                opener = -1;
            }
        }
        doomgeneric_Tick();
    }

    kitty_gfx_destroy(g_gfx);
    g_gfx = NULL;
    rex_tty_shutdown();
    result = 0;

done:
    for (int i = 0; i < mod_count; ++i) free(mods[i]);
    free(base);
    free(mods);
    free(doom_argv);
    return result;
}
