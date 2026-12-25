#ifndef REX_SAVES_H
#define REX_SAVES_H

/* Called by the engine after a menu save or quicksave. A zero limit
 * disables the original engine's optional vanilla save size cap. */
int idrex_write_save(const char *slot, char *description, long limit);
void idrex_save_failed(int slot);

#endif
