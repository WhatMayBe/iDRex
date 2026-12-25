#include "rex_saves.h"

#include "doomdef.h"
#include "i_system.h"
#include "m_argv.h"
#include "m_misc.h"
#include "p_saveg.h"
#include "sha1.h"
#include "w_wad.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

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

/* These menu hooks are exported by doomgeneric but absent from m_menu.h. */
extern void M_ReadSaveStrings(void);
extern void M_StartMessage(char *message, void *callback, boolean needs_input);
extern int quickSaveSlot;

/* Check the opened file, including when the slot changes while the menu
 * is visible. A stray pipe in the save directory must not stall the game. */
static FILE *open_slot(const char *path) {
    int fd = open(path, O_RDONLY | O_NONBLOCK);
    if (fd < 0) return NULL;
    struct stat info;
    if (fstat(fd, &info) == 0) {
        if (S_ISREG(info.st_mode)) {
            FILE *file = fdopen(fd, "rb");
            if (file) return file;
        } else {
            errno = S_ISDIR(info.st_mode) ? EISDIR : EINVAL;
        }
    }
    int error = errno;
    close(fd);
    errno = error;
    return NULL;
}

int idrex_read_save_name(int slot, char *description) {
    FILE *file = open_slot(P_SaveGameFile(slot));
    if (!file) return 0;
    size_t length = fread(description, 1, SAVESTRINGSIZE, file);
    fclose(file);
    description[SAVESTRINGSIZE - 1] = '\0';
    return length == SAVESTRINGSIZE;
}

int idrex_begin_load(const char *path, int startup) {
    save_stream = open_slot(path);
    int error = save_stream ? 0 : errno;
    if (save_stream) {
        /* Check the complete header and end marker before the engine changes
         * any level state. The header contains the name, 16-byte version,
         * skill/episode/map, player flags, and three bytes of level time. */
        const long header = SAVESTRINGSIZE + 16 + 3 + MAXPLAYERS + 3;
        savegame_error = false;
        if (fseek(save_stream, -1, SEEK_END) == 0 && ftell(save_stream) > header &&
            P_ReadSaveGameEOF() && fseek(save_stream, 0, SEEK_SET) == 0 &&
            P_ReadSaveGameHeader() && !savegame_error) {
            return 1;
        }
        fclose(save_stream);
        save_stream = NULL;
    }

    const char *reason = error ? strerror(error) : "Incomplete or incompatible save";
    if (startup) {
        /* There is no running level to return to. Use the normal terminal
         * cleanup path, including the diagnostic on the restored screen. */
        const char *hint = error == ENOENT && !M_CheckParm("--save-dir")
            ? "\nFor old shared slots, use --save-dir .savegame in the original directory." : "";
        I_Error("Cannot load '%s': %s%s", path, reason, hint);
    } else {
        fprintf(stderr, "idrex: Cannot load '%s': %s\n", path, reason);
        M_ReadSaveStrings();
        M_StartMessage("LOAD FAILED\nCHECK THE SLOT AND GAME VERSION\n\nPRESS A KEY", NULL, false);
    }
    return 0;
}

static void save_failed(int slot, int error) {
    /* Don't offer to quickload a slot we never created or display the
     * rejected description. Show a dialog even with HUD messages off. */
    if (quickSaveSlot == slot) quickSaveSlot = -1;
    M_ReadSaveStrings();
    char *message = "SAVE FAILED\nSEE THE LOG FOR DETAILS\n\nPRESS A KEY";
    if (error == EFBIG)
        message = "SAVE FAILED\nFILE SIZE LIMIT REACHED\n\nPRESS A KEY";
    else if (error == ENOSPC || error == EDQUOT)
        message = "SAVE FAILED\nNOT ENOUGH DISK SPACE\n\nPRESS A KEY";
    else if (error == EACCES || error == EPERM || error == EROFS)
        message = "SAVE FAILED\nCANNOT WRITE TO SAVE DIRECTORY\n\nPRESS A KEY";
    M_StartMessage(message, NULL, false);
}

static int write_snapshot(char *description) {
    savegame_error = false;
    errno = 0;
    P_WriteSaveGameHeader(description);
    P_ArchivePlayers();
    P_ArchiveWorld();
    P_ArchiveThinkers();
    P_ArchiveSpecials();
    P_WriteSaveGameEOF();

    if (savegame_error || ferror(save_stream)) return errno ? errno : EIO;
    /* The serializer streams to disk. Large Freedoom levels need more than
     * the 176 KiB fixed buffer used by the original game. */
    if (fflush(save_stream) || fsync(fileno(save_stream))) return errno ? errno : EIO;
    return 0;
}

int idrex_write_save(int number, char *description) {
    /* Same directory for atomic rename, unique file for simultaneous games.
     * The old slot stays in place until even the final buffer is on disk. */
    const char *slot = P_SaveGameFile(number);
    char *tmp = M_StringJoin(slot, ".tmp.XXXXXX", NULL);
    int fd = mkstemp(tmp);
    int error = 0;
    if (fd < 0) {
        error = errno;
    } else {
        save_stream = fdopen(fd, "wb");
        if (!save_stream) {
            error = errno;
            close(fd);
        } else {
            error = write_snapshot(description);
            if (fclose(save_stream) && !error) error = errno ? errno : EIO;
            save_stream = NULL;
        }
        if (!error && rename(tmp, slot)) error = errno;
        if (error) unlink(tmp);
    }
    free(tmp);
    if (error) {
        fprintf(stderr, "idrex: Save failed for '%s': %s\n", slot, strerror(error));
        save_failed(number, error);
    }
    return !error;
}
