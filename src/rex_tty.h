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
int rex_tty_init(int enable_status);

/*
 * Idempotently restore the terminal: delete Kitty image slot 1, mark OSC 7501
 * done if enabled, pop Kitty Keyboard mode, show cursor, leave alternate screen, restore
 * original termios, and close the dedicated TTY fd.
 *
 * Safe to call multiple times. Signal handlers use a separate minimal path.
 */
void rex_tty_shutdown(void);

/* Display this fatal diagnostic when the normal terminal has been restored. */
void rex_tty_set_error(const char *message);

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

/* Submit a whole frame only after rex_tty_can_write. Control messages
 * are serialized behind any pending bytes. Both return zero on acceptance. */
int rex_tty_submit_frame(const void *buf, size_t len);
int rex_tty_control(const void *buf, size_t len);

/* Zero while the most recent frame is still being delivered. */
uint64_t rex_tty_frame_done_us(void);

/* Give pending output up to ms milliseconds. Return 1 if fully drained. */
int rex_tty_drain(unsigned ms);
void rex_tty_sleep(unsigned ms);

/* Monotonic clock in milliseconds (safe for frame pacing and timeouts). */
uint64_t rex_tty_now_ms(void);

#endif /* REX_TTY_H */
