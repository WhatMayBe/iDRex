#include "doomgeneric.h"
#include "doomkeys.h"
#include "doomstat.h"
#include "frame_pacer.h"
#include "i_system.h"
#include "i_sound.h"
#include "kitty_gfx.h"
#include "kitty_input.h"
#include "m_controls.h"
#include "rex_audio_srv.h"
#include "rex_sound.h"
#include "rex_status.h"
#include "rex_tty.h"

#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define IDREX_VERSION "0.2.0"
#define IDREX_FEATURES "pwad,telemetry,audio"

/* Rex-specific runtime options stripped before forwarding argv to Doom. */
static int g_target_fps = 35;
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

    rex_tty_size_t sz = rex_tty_get_size();
    if (rex_tty_log_enabled()) {
        rex_audio_srv_stats_t ast = rex_audio_srv_get_stats();
        fprintf(
            stderr,
            "[idrex] init %dx%d mode=%s target_fps=%d status=%d audio=%d (pcm=%d ws=%d) term=%dx%d px=%dx%d\n",
            DOOMGENERIC_RESX,
            DOOMGENERIC_RESY,
            g_use_halfblock ? "halfblock" : (g_use_zlib ? "kitty+zlib" : "kitty+raw"),
            g_target_fps,
            g_enable_status,
            g_enable_audio,
            ast.pcm_port,
            ast.ws_port,
            sz.cols,
            sz.rows,
            sz.xpixel,
            sz.ypixel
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
    if (!game_frame_due(&candidate, now, (unsigned)g_target_fps, force_redraw)) return;

    if (g_gfx && DG_ScreenBuffer &&
        kitty_gfx_draw_frame(g_gfx, (const uint32_t *)DG_ScreenBuffer, &sz, force_redraw) > 0) {
        g_pacer = candidate;
    }

    if (now - g_last_log_ms >= 1000) {
        kitty_gfx_interval_t iv = kitty_gfx_take_interval(g_gfx);
        double dt_s = (double)(now - g_last_log_ms) / 1000.0;
        if (dt_s <= 0.0) dt_s = 1.0;
        g_last_fps = (double)iv.sent / dt_s;
        g_last_log_ms = now;

        if (rex_tty_log_enabled()) {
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
    update_window_title(now);
    emit_doom_status(g_last_fps);
}

void DG_SleepMs(uint32_t ms) {
    rex_tty_sleep(ms);
}

uint32_t DG_GetTicksMs(void) {
    return (uint32_t)(rex_tty_now_ms() - g_start_ms);
}

int DG_GetKey(int *pressed, unsigned char *key) {
    extern int saveStringEnter;
    extern boolean chat_on;
    static int end_batch;

    /* I_GetEvent queues presses until a release. Give Doom a chance to
     * change text mode before translating a key overlapping Enter or chat. */
    if (end_batch) {
        end_batch = 0;
        return 0;
    }
    kitty_input_set_text_mode(saveStringEnter || chat_on);
    kitty_input_poll();
    if (!kitty_input_pop(pressed, key)) return 0;
    if (*pressed) {
        end_batch = *key == KEY_ENTER || *key == KEY_ESCAPE || *key == key_menu_forward;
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

static int file_exists(const char *path) {
    struct stat st;
    return (stat(path, &st) == 0 && S_ISREG(st.st_mode)) ? 1 : 0;
}

static int has_wad_ext(const char *name) {
    size_t len = strlen(name);
    return (len > 4 && strcasecmp(name + len - 4, ".wad") == 0);
}

typedef enum {
    WAD_KIND_UNKNOWN = 0,
    WAD_KIND_IWAD,
    WAD_KIND_PWAD
} wad_kind_t;

static uint32_t read_u32_le(const unsigned char *p) {
    return ((uint32_t)p[0])
         | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}

static int is_doom2_map_lump(const unsigned char *name) {
    /* MAP01..MAP99, padded with NUL or space. */
    return toupper(name[0]) == 'M'
        && toupper(name[1]) == 'A'
        && toupper(name[2]) == 'P'
        && isdigit(name[3])
        && isdigit(name[4])
        && (name[5] == '\0' || name[5] == ' ');
}

static int is_doom1_map_lump(const unsigned char *name) {
    /* E1M1..E9M9, padded with NUL or space. */
    return toupper(name[0]) == 'E'
        && name[1] >= '1' && name[1] <= '9'
        && toupper(name[2]) == 'M'
        && name[3] >= '1' && name[3] <= '9'
        && (name[4] == '\0' || name[4] == ' ');
}

static wad_kind_t inspect_wad_file(const char *path, int *out_is_doom2_map) {
    if (out_is_doom2_map) {
        *out_is_doom2_map = -1;
    }

    FILE *f = fopen(path, "rb");
    if (!f) {
        return WAD_KIND_UNKNOWN;
    }

    unsigned char hdr[12];
    if (fread(hdr, 1, sizeof(hdr), f) != sizeof(hdr)) {
        fclose(f);
        return WAD_KIND_UNKNOWN;
    }

    if (memcmp(hdr, "IWAD", 4) == 0) {
        fclose(f);
        return WAD_KIND_IWAD;
    }
    if (memcmp(hdr, "PWAD", 4) != 0) {
        fclose(f);
        return WAD_KIND_UNKNOWN;
    }

    if (out_is_doom2_map != NULL) {
        uint32_t numlumps = read_u32_le(hdr + 4);
        uint32_t infotableofs = read_u32_le(hdr + 8);
        if (numlumps > 4096) {
            numlumps = 4096;
        }
        if (fseek(f, (long)infotableofs, SEEK_SET) == 0) {
            unsigned char entry[16];
            for (uint32_t i = 0; i < numlumps; i++) {
                if (fread(entry, 1, sizeof(entry), f) != sizeof(entry)) {
                    break;
                }
                if (is_doom2_map_lump(entry + 8)) {
                    *out_is_doom2_map = 1;
                    break;
                }
                if (is_doom1_map_lump(entry + 8)) {
                    *out_is_doom2_map = 0;
                    break;
                }
            }
        }
    }

    fclose(f);
    return WAD_KIND_PWAD;
}

typedef struct {
    char storage[4][1024];
    const char *dirs[12];
    size_t count;
} wad_search_dirs_t;

static void add_search_dir(wad_search_dirs_t *sd, const char *dir) {
    if (!dir || !dir[0] || sd->count >= (sizeof(sd->dirs) / sizeof(sd->dirs[0]))) {
        return;
    }
    sd->dirs[sd->count++] = dir;
}

static void build_wad_search_dirs(wad_search_dirs_t *sd) {
    memset(sd, 0, sizeof(*sd));

    const char *env_idrex = getenv("IDREX_WAD_DIR");
    const char *env_doom = getenv("DOOMWADDIR");
    const char *env_xdg = getenv("XDG_DATA_HOME");
    const char *env_home = getenv("HOME");

    if (env_xdg && env_xdg[0]) {
        snprintf(sd->storage[0], sizeof(sd->storage[0]), "%s/idrex/wads", env_xdg);
        snprintf(sd->storage[1], sizeof(sd->storage[1]), "%s/idrex/pwads", env_xdg);
    } else if (env_home && env_home[0]) {
        snprintf(sd->storage[0], sizeof(sd->storage[0]), "%s/.local/share/idrex/wads", env_home);
        snprintf(sd->storage[1], sizeof(sd->storage[1]), "%s/.local/share/idrex/pwads", env_home);
    }
    if (env_home && env_home[0]) {
        snprintf(sd->storage[2], sizeof(sd->storage[2]), "%s/Library/Application Support/idrex/wads", env_home);
        snprintf(sd->storage[3], sizeof(sd->storage[3]), "%s/Library/Application Support/idrex/pwads", env_home);
    }

    add_search_dir(sd, "./wads");
    add_search_dir(sd, "./pwads");
    add_search_dir(sd, env_idrex);
    add_search_dir(sd, env_doom);
    add_search_dir(sd, sd->storage[0][0] ? sd->storage[0] : NULL);
    add_search_dir(sd, sd->storage[1][0] ? sd->storage[1] : NULL);
    add_search_dir(sd, sd->storage[2][0] ? sd->storage[2] : NULL);
    add_search_dir(sd, sd->storage[3][0] ? sd->storage[3] : NULL);
    add_search_dir(sd, "/opt/homebrew/share/idrex/wads");
    add_search_dir(sd, "/usr/local/share/idrex/wads");
}

static int resolve_wad_path(const char *arg, char *out_path, size_t out_size) {
    if (!arg || !arg[0]) {
        return 0;
    }

    if (strchr(arg, '/') != NULL || file_exists(arg)) {
        int n = snprintf(out_path, out_size, "%s", arg);
        return (n > 0 && (size_t)n < out_size) ? 1 : 0;
    }

    wad_search_dirs_t sd;
    build_wad_search_dirs(&sd);

    for (size_t i = 0; i < sd.count; i++) {
        char candidate[1024];
        int cn = snprintf(candidate, sizeof(candidate), "%s/%s", sd.dirs[i], arg);
        if (cn > 0 && (size_t)cn < sizeof(candidate) && file_exists(candidate)) {
            int n = snprintf(out_path, out_size, "%s", candidate);
            return (n > 0 && (size_t)n < out_size) ? 1 : 0;
        }

        DIR *dp = opendir(sd.dirs[i]);
        if (!dp) continue;
        struct dirent *ent;
        while ((ent = readdir(dp)) != NULL) {
            if (strcasecmp(ent->d_name, arg) == 0) {
                cn = snprintf(candidate, sizeof(candidate), "%s/%s", sd.dirs[i], ent->d_name);
                if (cn > 0 && (size_t)cn < sizeof(candidate) && file_exists(candidate)) {
                    closedir(dp);
                    int n = snprintf(out_path, out_size, "%s", candidate);
                    return (n > 0 && (size_t)n < out_size) ? 1 : 0;
                }
            }
        }
        closedir(dp);
    }

    return 0;
}

static int find_wad_in_dir(
    const char *dir,
    int exclude_shareware,
    int prefer_doom2,
    char *out_path,
    size_t out_size
) {
    static const char *const k_pref_default[] = {
        "doom.wad", "doomu.wad", "doom2.wad", "freedoom1.wad", "freedoom2.wad",
        "doom1.wad", "tnt.wad", "plutonia.wad", "freedm.wad", "chex.wad", "hacx.wad",
    };
    static const char *const k_pref_doom2[] = {
        "doom2.wad", "freedoom2.wad", "tnt.wad", "plutonia.wad", "freedm.wad",
        "doom.wad", "doomu.wad", "freedoom1.wad", "hacx.wad", "chex.wad",
    };
    static const char *const k_pref_doom1[] = {
        "doom.wad", "doomu.wad", "freedoom1.wad", "doom2.wad", "freedoom2.wad",
        "tnt.wad", "plutonia.wad", "freedm.wad", "hacx.wad", "chex.wad",
    };

    const char *const *k_preferred = k_pref_default;
    size_t n_pref = sizeof(k_pref_default) / sizeof(k_pref_default[0]);
    if (prefer_doom2 == 1) {
        k_preferred = k_pref_doom2;
        n_pref = sizeof(k_pref_doom2) / sizeof(k_pref_doom2[0]);
    } else if (prefer_doom2 == 0) {
        k_preferred = k_pref_doom1;
        n_pref = sizeof(k_pref_doom1) / sizeof(k_pref_doom1[0]);
    }

    DIR *dp = opendir(dir);
    if (!dp) return 0;

    int best_rank = (int)n_pref + 1;
    char best_name[256] = "";
    struct dirent *ent;
    while ((ent = readdir(dp)) != NULL) {
        if (!has_wad_ext(ent->d_name)) continue;
        if (exclude_shareware && strcasecmp(ent->d_name, "doom1.wad") == 0) {
            continue;
        }

        char candidate[1024];
        int cn = snprintf(candidate, sizeof(candidate), "%s/%s", dir, ent->d_name);
        if (cn <= 0 || (size_t)cn >= sizeof(candidate) || !file_exists(candidate)) {
            continue;
        }
        /* Never mistake a dropped PWAD for a base IWAD. */
        if (inspect_wad_file(candidate, NULL) != WAD_KIND_IWAD) {
            continue;
        }

        int rank = (int)n_pref;
        for (size_t i = 0; i < n_pref; i++) {
            if (strcasecmp(ent->d_name, k_preferred[i]) == 0) {
                rank = (int)i;
                break;
            }
        }
        if (rank < best_rank) {
            best_rank = rank;
            strncpy(best_name, ent->d_name, sizeof(best_name) - 1);
            best_name[sizeof(best_name) - 1] = '\0';
        }
    }
    closedir(dp);

    if (!best_name[0]) return 0;
    int n = snprintf(out_path, out_size, "%s/%s", dir, best_name);
    return (n > 0 && (size_t)n < out_size) ? 1 : 0;
}

static int find_default_iwad(
    int exclude_shareware,
    int prefer_doom2,
    char *out_path,
    size_t out_size
) {
    wad_search_dirs_t sd;
    build_wad_search_dirs(&sd);

    for (size_t i = 0; i < sd.count; i++) {
        if (find_wad_in_dir(sd.dirs[i], exclude_shareware, prefer_doom2, out_path, out_size)) {
            return 1;
        }
    }
    return 0;
}

static char *dup_str(const char *s) {
    size_t len = strlen(s) + 1;
    char *copy = (char *)malloc(len);
    if (copy) {
        memcpy(copy, s, len);
    }
    return copy;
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
        "Usage: %s [--fps N] [--no-zlib] [--halfblock] [--no-status]\n"
        "       [--audio] [--audio-pcm-port PORT] [--audio-ws-port PORT] [--audio-open]\n"
        "       [--save-dir PATH] [--version] [--rex-help] [doom args...]\n"
        "Saves are separate per game and mod set. Use --save-dir .savegame for old slots.\n"
        "Run with no flags after `make install` to auto-discover your installed IWAD.\n"
        "Pass `-iwad game.wad` or `-file my_mod.wad` explicitly; PWADs placed in\n"
        "`~/.local/share/idrex/wads/` or `pwads/` are supported automatically.\n",
        IDREX_VERSION,
        IDREX_FEATURES,
        prog
    );
}

int main(int argc, char **argv) {
    char **doom_argv = (char **)malloc((size_t)(argc + 8) * sizeof(char *));
    char **owned_strs = (char **)malloc((size_t)(argc + 8) * sizeof(char *));
    if (!doom_argv || !owned_strs) {
        free(doom_argv);
        free(owned_strs);
        return 1;
    }

    int doom_argc = 0;
    int owned_count = 0;
    int has_iwad = 0;
    int has_file = 0;
    int pwad_is_doom2 = -1;
    doom_argv[doom_argc++] = argv[0];
    doom_argv[doom_argc++] = "-nogui";

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--fps") == 0 && i + 1 < argc) {
            g_target_fps = atoi(argv[++i]);
            if (g_target_fps < 1) g_target_fps = 1;
        } else if (strcmp(argv[i], "--save-dir") == 0) {
            if (i + 1 == argc || !argv[i + 1][0] || argv[i + 1][0] == '-') {
                fprintf(stderr, "idrex: --save-dir needs a directory\n");
                for (int j = 0; j < owned_count; j++) free(owned_strs[j]);
                free(owned_strs);
                free(doom_argv);
                return 1;
            }
            doom_argv[doom_argc++] = argv[i];
            doom_argv[doom_argc++] = argv[++i];
        } else if (strcmp(argv[i], "--no-zlib") == 0) {
            g_use_zlib = 0;
        } else if (strcmp(argv[i], "--halfblock") == 0) {
            g_use_halfblock = 1;
        } else if (strcmp(argv[i], "--no-status") == 0) {
            g_enable_status = 0;
        } else if (strcmp(argv[i], "--audio") == 0) {
            g_enable_audio = 1;
        } else if (strcmp(argv[i], "--audio-open") == 0) {
            g_enable_audio = 1;
            g_audio_open = 1;
        } else if (strcmp(argv[i], "--audio-pcm-port") == 0 && i + 1 < argc) {
            g_enable_audio = 1;
            g_audio_pcm_port = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--audio-ws-port") == 0 && i + 1 < argc) {
            g_enable_audio = 1;
            g_audio_ws_port = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--version") == 0) {
            printf("idrex %s (%s)\n", IDREX_VERSION, IDREX_FEATURES);
            for (int j = 0; j < owned_count; j++) free(owned_strs[j]);
            free(owned_strs);
            free(doom_argv);
            return 0;
        } else if (strcmp(argv[i], "--rex-help") == 0) {
            print_usage(argv[0]);
            for (int j = 0; j < owned_count; j++) free(owned_strs[j]);
            free(owned_strs);
            free(doom_argv);
            return 0;
        } else if (strcmp(argv[i], "-iwad") == 0 && i + 1 < argc) {
            const char *raw = argv[++i];
            char resolved[1024];
            const char *use_path = resolve_wad_path(raw, resolved, sizeof(resolved)) ? resolved : raw;
            int map_hint = -1;
            wad_kind_t kind = inspect_wad_file(use_path, &map_hint);
            char *owned = dup_str(use_path);
            if (!owned) {
                for (int j = 0; j < owned_count; j++) free(owned_strs[j]);
                free(owned_strs);
                free(doom_argv);
                return 1;
            }
            owned_strs[owned_count++] = owned;

            if (kind == WAD_KIND_PWAD) {
                /* Promote PWAD passed via -iwad to -file so a matching base IWAD is auto-loaded. */
                doom_argv[doom_argc++] = "-file";
                doom_argv[doom_argc++] = owned;
                has_file = 1;
                if (pwad_is_doom2 < 0 && map_hint >= 0) {
                    pwad_is_doom2 = map_hint;
                }
            } else {
                doom_argv[doom_argc++] = "-iwad";
                doom_argv[doom_argc++] = owned;
                has_iwad = 1;
            }
        } else if (strcmp(argv[i], "-file") == 0) {
            has_file = 1;
            doom_argv[doom_argc++] = argv[i];
            while (i + 1 < argc && argv[i + 1][0] != '-') {
                const char *raw = argv[++i];
                char resolved[1024];
                const char *use_path = resolve_wad_path(raw, resolved, sizeof(resolved)) ? resolved : raw;
                int map_hint = -1;
                (void)inspect_wad_file(use_path, &map_hint);
                if (pwad_is_doom2 < 0 && map_hint >= 0) {
                    pwad_is_doom2 = map_hint;
                }
                char *owned = dup_str(use_path);
                if (!owned) {
                    for (int j = 0; j < owned_count; j++) free(owned_strs[j]);
                    free(owned_strs);
                    free(doom_argv);
                    return 1;
                }
                owned_strs[owned_count++] = owned;
                doom_argv[doom_argc++] = owned;
            }
        } else {
            doom_argv[doom_argc++] = argv[i];
        }
    }

    char discovered_wad[1024];
    if (!has_iwad && find_default_iwad(has_file, pwad_is_doom2, discovered_wad, sizeof(discovered_wad))) {
        doom_argv[doom_argc++] = "-iwad";
        doom_argv[doom_argc++] = discovered_wad;
    }
    doom_argv[doom_argc] = NULL;

    if (g_enable_audio) {
        rex_audio_srv_config_t acfg = {
            .pcm_port = g_audio_pcm_port,
            .ws_port = g_audio_ws_port,
        };
        if (rex_audio_srv_start(&acfg) == 0) {
            atexit(shutdown_audio);
            rex_sound_set_sink(rex_audio_srv_push_pcm, NULL);
            rex_sound_set_enabled(1);
        } else {
            g_enable_audio = 0;
            fprintf(stderr, "idrex: warning: failed to bind audio server (pcm=%d ws=%d)\n",
                    g_audio_pcm_port, g_audio_ws_port);
        }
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
    for (int j = 0; j < owned_count; j++) free(owned_strs[j]);
    free(owned_strs);
    free(doom_argv);
    return 0;
}
