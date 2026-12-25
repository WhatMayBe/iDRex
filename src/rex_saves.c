#include "doomtype.h"
#include "i_system.h"
#include "m_argv.h"
#include "m_misc.h"
#include "sha1.h"
#include "w_wad.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

/* The engine calls this after loading the IWAD and any PWADs, before it
 * looks up slots (including -loadgame). Hash the actual files in load order,
 * not their paths or just the lump directory. Moving an install is harmless. */
static void game_id(char *out) {
    sha1_context_t digest;
    sha1_digest_t bytes;
    byte buffer[64 * 1024];
    SHA1_Init(&digest);
    for (unsigned int i = 0; i < numlumps; ) {
        wad_file_t *file = lumpinfo[i].wad_file;
        SHA1_UpdateInt32(&digest, file->length);
        for (unsigned int offset = 0; offset < file->length; ) {
            size_t n = file->length - offset;
            if (n > sizeof(buffer)) n = sizeof(buffer);
            if (W_Read(file, offset, buffer, n) != n) {
                I_Error("Could not read the game data to select a save directory");
            }
            SHA1_Update(&digest, buffer, n);
            offset += (unsigned int)n;
        }
        while (i < numlumps && lumpinfo[i].wad_file == file) i++;
    }
    SHA1_Final(bytes, &digest);
    for (size_t i = 0; i < sizeof(bytes); i++) {
        snprintf(out + 2 * i, 3, "%02x", bytes[i]);
    }
}

static void make_dirs(char *path) {
    for (char *end = path + 1; *end; end++) {
        if (*end != '/') continue;
        *end = '\0';
        struct stat info;
        if (mkdir(path, 0700) != 0 &&
            (errno != EEXIST || stat(path, &info) != 0 || !S_ISDIR(info.st_mode))) {
            I_Error("Cannot create save directory '%s'", path);
        }
        *end = '/';
    }
}

/* Only d_main.o redirects M_GetSaveGameDir here. Leave the upstream checkout
 * untouched. --save-dir allows explicit access to old shared slots. */
char *idrex_save_dir(char *iwad) {
    (void)iwad;
    const char *xdg = getenv("XDG_DATA_HOME");
    const char *home = getenv("HOME");
    char *dir;
    int arg = M_CheckParmWithArgs("--save-dir", 1);
    if (arg) {
        dir = M_StringJoin(myargv[arg + 1], "/", NULL);
    } else {
        char id[2 * sizeof(sha1_digest_t) + 1];
        game_id(id);
        if (xdg && *xdg == '/') {
            dir = M_StringJoin(xdg, "/idrex/saves/", id, "/", NULL);
        } else if (home && *home) {
            dir = M_StringJoin(home, "/.local/share/idrex/saves/", id, "/", NULL);
        } else {
            dir = M_StringJoin("./.savegame/", id, "/", NULL);
        }
    }
    make_dirs(dir);
    printf("Using %s for savegames\n", dir);
    return dir;
}
