#include "rex_wad.h"

#include <ctype.h>
#include <dirent.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

static int file_exists(const char *path) {
    struct stat st;
    return (stat(path, &st) == 0 && S_ISREG(st.st_mode)) ? 1 : 0;
}

static int has_wad_ext(const char *name) {
    size_t len = strlen(name);
    return (len > 4 && strcasecmp(name + len - 4, ".wad") == 0);
}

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
        && (name[3] != '0' || name[4] != '0')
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

static wad_kind_t inspect_wad_file(const char *path, int *maps, int *shareware) {
    if (maps) *maps = 0;
    if (shareware) *shareware = 0;

    FILE *f = fopen(path, "rb");
    if (!f) {
        return WAD_KIND_UNKNOWN;
    }

    unsigned char hdr[12];
    if (fread(hdr, 1, sizeof(hdr), f) != sizeof(hdr)) {
        fclose(f);
        return WAD_KIND_UNKNOWN;
    }

    uint32_t numlumps = read_u32_le(hdr + 4);
    uint32_t infotableofs = read_u32_le(hdr + 8);
    struct stat st;
    if (fstat(fileno(f), &st) != 0 ||
        infotableofs + 16ULL * numlumps > (uint64_t)st.st_size) {
        fclose(f);
        return WAD_KIND_UNKNOWN;
    }
    wad_kind_t kind = WAD_KIND_UNKNOWN;
    if (!memcmp(hdr, "IWAD", 4)) kind = WAD_KIND_IWAD;
    if (!memcmp(hdr, "PWAD", 4)) kind = WAD_KIND_PWAD;

    if (maps && kind != WAD_KIND_UNKNOWN) {
        int full_episode_game = 0;
        if (fseek(f, (long)infotableofs, SEEK_SET) != 0) kind = WAD_KIND_UNKNOWN;
        for (uint32_t i = 0; i < numlumps && kind != WAD_KIND_UNKNOWN; i++) {
            unsigned char entry[16];
            if (fread(entry, 1, sizeof(entry), f) != sizeof(entry)) {
                kind = WAD_KIND_UNKNOWN;
                break;
            }
            const unsigned char *name = entry + 8;
            if (kind == WAD_KIND_PWAD) {
                if (is_doom1_map_lump(name)) *maps |= WAD_EPISODE;
                if (is_doom2_map_lump(name)) *maps |= WAD_NUMBERED;
            } else {
                /* Match D_IdentifyVersion for renamed games. An episode
                 * IWAD without E3M1 or E4M1 cannot accept -file. */
                if (is_doom1_map_lump(name) && name[3] == '1') {
                    if (!*maps && name[1] == '1') *maps = WAD_EPISODE;
                    if (name[1] == '3' || name[1] == '4') full_episode_game = 1;
                }
                if (!*maps && is_doom2_map_lump(name) && name[3] == '0' && name[4] == '1') {
                    *maps = WAD_NUMBERED;
                }
            }
        }
        if (shareware) *shareware = *maps == WAD_EPISODE && !full_episode_game;
    }
    fclose(f);
    return kind;
}

/* Use the same directory precedence for CLI arguments, automatic selection,
 * and the session-host picker. Canonicalize directories, not WAD symlinks:
 * the engine uses the selected filename to identify some IWADs. */
#define MAX_SEARCH_DIRS 14
typedef struct {
    char path[MAX_SEARCH_DIRS][PATH_MAX];
    size_t count;
} search_dirs_t;

static void add_dir(search_dirs_t *dirs, const char *root, const char *suffix) {
    if (!root || !*root || dirs->count == MAX_SEARCH_DIRS) return;
    char path[PATH_MAX];
    int n = snprintf(path, sizeof(path), "%s%s", root, suffix);
    char *dest = dirs->path[dirs->count];
    if (n < 0 || (size_t)n >= sizeof(path) || !realpath(path, dest)) return;
    for (size_t i = 0; i < dirs->count; ++i) {
        if (!strcmp(dest, dirs->path[i])) return;
    }
    dirs->count++;
}

static void search_dirs(search_dirs_t *dirs) {
    dirs->count = 0;
    add_dir(dirs, ".", "/wads");
    add_dir(dirs, ".", "/pwads");
    add_dir(dirs, getenv("IDREX_WAD_DIR"), "");
    add_dir(dirs, getenv("DOOMWADDIR"), "");
    const char *xdg = getenv("XDG_DATA_HOME");
    if (xdg && *xdg == '/') {
        add_dir(dirs, xdg, "/idrex/wads");
        add_dir(dirs, xdg, "/idrex/pwads");
    }
    const char *home = getenv("HOME");
    add_dir(dirs, home, "/.local/share/idrex/wads");
    add_dir(dirs, home, "/.local/share/idrex/pwads");
    add_dir(dirs, home, "/Library/Application Support/idrex/wads");
    add_dir(dirs, home, "/Library/Application Support/idrex/pwads");
    add_dir(dirs, "/opt/homebrew/share/idrex", "/wads");
    add_dir(dirs, "/opt/homebrew/share/idrex", "/pwads");
    add_dir(dirs, "/usr/local/share/idrex", "/wads");
    add_dir(dirs, "/usr/local/share/idrex", "/pwads");
}

static int candidate_path(char path[PATH_MAX], const char *dir, const char *name) {
    int n = snprintf(path, PATH_MAX, "%s/%s", dir, name);
    return n > 0 && n < PATH_MAX && file_exists(path);
}

static char *resolve(const char *name) {
    if (strchr(name, '/') || file_exists(name)) return strdup(name);

    search_dirs_t dirs;
    search_dirs(&dirs);
    for (size_t i = 0; i < dirs.count; i++) {
        char path[PATH_MAX];
        if (candidate_path(path, dirs.path[i], name)) return strdup(path);
        DIR *dp = opendir(dirs.path[i]);
        if (!dp) continue;
        struct dirent *entry;
        while ((entry = readdir(dp))) {
            if (!strcasecmp(entry->d_name, name) && candidate_path(path, dirs.path[i], entry->d_name)) {
                closedir(dp);
                return strdup(path);
            }
        }
        closedir(dp);
    }
    return strdup(name); /* Preserve the engine's missing-IWAD diagnostic. */
}

char *rex_wad_resolve(const char *name, wad_kind_t *kind, int *map_hint) {
    char *path = resolve(name);
    if (path) *kind = inspect_wad_file(path, map_hint, NULL);
    return path;
}

/* The engine assigns known missions by name before checking map markers.
 * A mislabeled file must agree with both when selecting a base for a mod. */
static int rank_iwad(const char *name, int hint) {
    static const struct {
        const char *name;
        int family;
    } games[] = {
        {"doom.wad", WAD_EPISODE}, {"doomu.wad", WAD_EPISODE}, {"doom2.wad", WAD_NUMBERED},
        {"freedoom1.wad", WAD_EPISODE}, {"freedoom2.wad", WAD_NUMBERED},
        {"doom1.wad", WAD_EPISODE}, {"tnt.wad", WAD_NUMBERED}, {"plutonia.wad", WAD_NUMBERED},
        {"freedm.wad", WAD_NUMBERED}, {"chex.wad", WAD_EPISODE}, {"hacx.wad", WAD_NUMBERED},
    };
    int n = sizeof(games) / sizeof(games[0]);
    for (int i = 0; i < n; i++) {
        if (!strcasecmp(name, games[i].name)) return hint && games[i].family != hint ? -1 : i;
    }
    return n;
}

static char *scan_wads(int list, int has_mods, int hint) {
    search_dirs_t dirs;
    search_dirs(&dirs);
    int best_rank = INT_MAX;
    char best[PATH_MAX] = "";
    for (size_t i = 0; i < dirs.count; ++i) {
        DIR *dp = opendir(dirs.path[i]);
        if (!dp) continue;
        struct dirent *entry;
        while ((entry = readdir(dp))) {
            const char *name = entry->d_name;
            char path[PATH_MAX];
            if (!has_wad_ext(name) || !candidate_path(path, dirs.path[i], name)) continue;
            int maps = 0, shareware = 0;
            wad_kind_t kind = inspect_wad_file(path, has_mods ? &maps : NULL, &shareware);
            if (kind == WAD_KIND_UNKNOWN) continue;
            if (list) {
                if (!strpbrk(path, "\t\r\n")) {
                    printf("%s\t%s\n", kind == WAD_KIND_IWAD ? "IWAD" : "PWAD", path);
                }
                continue;
            }
            if (kind != WAD_KIND_IWAD || (hint && maps != hint)) continue;
            if (has_mods && (shareware || !strcasecmp(name, "doom1.wad"))) continue;
            int rank = rank_iwad(name, hint);
            if (rank < 0) continue;
            if (rank < best_rank || (rank == best_rank && strcmp(path, best) < 0)) {
                best_rank = rank;
                strcpy(best, path);
            }
        }
        closedir(dp);
        if (best[0]) break;
    }
    return best[0] ? strdup(best) : NULL;
}

void rex_wad_list(void) {
    scan_wads(1, 0, 0);
}

char *rex_wad_find_base(int has_mods, int map_hint) {
    return scan_wads(0, has_mods, map_hint);
}
