#ifndef KITTY_INPUT_H
#define KITTY_INPUT_H

#include <stdint.h>

typedef void (*kitty_input_debug_cb)(int pressed, unsigned char doom_key, uint32_t raw_codepoint, const char *source);

/* Reset parser state and ring buffer. */
void kitty_input_init(void);

typedef enum {
    KITTY_GAME,
    KITTY_AUTOMAP,
    KITTY_TEXT
} kitty_input_context_t;

/* Set at delivery time. A single read can open the map or a text editor. */
void kitty_input_set_context(kitty_input_context_t context);

/* Character of the most recent press before gameplay aliases and shift. */
unsigned char kitty_input_character(void);

/*
 * Optional callback invoked on every parsed press/release event (used by
 * rex_gfx_bench to log Kitty Keyboard events to stderr).
 */
void kitty_input_set_debug_cb(kitty_input_debug_cb cb);

/*
 * Non-blockingly read pending bytes from /dev/tty, parse Kitty Keyboard CSI
 * sequences (and legacy plain-byte fallback), and push press/release edges
 * into the ring buffer. Also fires auto-releases for stale legacy keys.
 */
void kitty_input_poll(void);

/*
 * Pop the next Doom key event from the ring buffer.
 * Matches doomgeneric's DG_GetKey contract: returns 1 if an event was popped,
 * 0 if empty.
 */
int kitty_input_pop(int *pressed, unsigned char *doom_key);

/* Returns 1 once the user pressed Ctrl+Q or Ctrl+C. */
int kitty_input_quit_requested(void);

#endif /* KITTY_INPUT_H */
