#ifndef REX_TTY_H
#define REX_TTY_H

#include <stddef.h>
#include <stdint.h>

/*
 * Current terminal pane geometry in both character cells and pixels.
 * Rex populates xpixel/ypixel at startup so graphics renderers can compute
 * exact aspect ratios without guessing cell proportions.
 */
typedef struct {
    int cols;
    int rows;
    int xpixel;
    int ypixel;
} rex_tty_size_t;

/*
 * Open /dev/tty, isolate stdout/stderr so stray prints cannot corrupt escape
 * sequences, switch the terminal into raw non-blocking mode, and enter the
 * alternate screen with Kitty Keyboard Protocol enabled.
 *
 * Returns 0 on success, -1 on failure.
 */
int rex_tty_init(void);

/*
 * Idempotently restore the terminal: delete Kitty image slot 1, mark OSC 7501
 * done, pop Kitty Keyboard mode, show cursor, leave alternate screen, restore
 * original termios, and close the dedicated TTY fd.
 *
 * Safe to call multiple times (atexit + signal handlers).
 */
void rex_tty_shutdown(void);

/* Return the dedicated /dev/tty file descriptor, or -1 if not initialized. */
int rex_tty_fd(void);

/*
 * Return non-zero if telemetry logging to stderr is safe (stderr is redirected
 * to a file/pipe rather than sharing the live terminal pane).
 */
int rex_tty_log_enabled(void);

/* Refresh and return the current terminal geometry via TIOCGWINSZ. */
rex_tty_size_t rex_tty_get_size(void);

/*
 * Return 1 if SIGWINCH fired since the previous call (and clear the flag).
 * Also refreshes the cached terminal size when returning 1.
 */
int rex_tty_consume_resize(rex_tty_size_t *out_size);

/*
 * Non-blocking readiness check before emitting a frame. Returns 1 if tty_fd
 * can accept writes immediately, 0 if the PTY buffer is currently full
 * (caller should drop the frame rather than stall or build latency).
 */
int rex_tty_can_write(void);

/*
 * Write all `len` bytes to tty_fd, retrying on EINTR/EAGAIN with select(50ms).
 * Once a Kitty APC frame begins, it must be written completely — partial writes
 * leave the terminal parser stuck waiting for ST (ESC \).
 *
 * Returns 0 on success, -1 on unrecoverable write error.
 */
int rex_tty_write_all(const void *buf, size_t len);

/* Monotonic clock in milliseconds (safe for frame pacing and timeouts). */
uint64_t rex_tty_now_ms(void);

#endif /* REX_TTY_H */
