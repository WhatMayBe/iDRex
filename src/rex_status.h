#ifndef REX_STATUS_H
#define REX_STATUS_H

/*
 * Emit a Rex Program Status Protocol (OSC 7501) report on tty_fd:
 *   ESC ] 7501 ; state=<state>:app=idrex[:progress=<0..100>]:msg=<base64> ESC \
 *
 * Updates are rate-limited to ~2 Hz (every 500 ms) unless `state` changes,
 * so Doom does not flood Rex's session picker or Lua event subscribers.
 *
 * Pass progress_0_to_100 < 0 to omit the progress field.
 */
void rex_status_update(int tty_fd, const char *state, int progress_0_to_100, const char *msg_utf8);

/* Identify a dynamically bound native listener in this terminal block. */
void rex_status_pcm_listener(int port);

/* Force-reset rate limiter state (useful on restart or new screen). */
void rex_status_reset(void);

#endif /* REX_STATUS_H */
