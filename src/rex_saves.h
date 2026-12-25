#ifndef REX_SAVES_H
#define REX_SAVES_H

/* Return true only after publishing a menu save or quicksave. */
int idrex_write_save(int slot, char *description);

/* The menu supplies a SAVESTRINGSIZE buffer. A successful load leaves
 * save_stream positioned just past the header for the engine to restore. */
int idrex_read_save_name(int slot, char *description);
int idrex_begin_load(const char *path, int startup);

#endif
