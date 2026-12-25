#ifndef KITTY_GFX_H
#define KITTY_GFX_H

#include <stddef.h>
#include <stdint.h>

#include "rex_tty.h"

typedef struct {
    int width;          /* Source framebuffer width in pixels (e.g. 320). */
    int height;         /* Source framebuffer height in pixels (e.g. 200). */
    int use_zlib;       /* Compress RGB24 payload with zlib (Kitty o=z). */
    int use_halfblock;  /* Fallback: 24-bit ANSI upper half-block ('▀') mode. */
} kitty_gfx_config_t;

typedef struct {
    uint64_t sent;
    uint64_t skipped;
    uint64_t dropped;
    uint64_t payload_bytes;
    uint64_t wire_bytes;
    uint64_t encode_us;     /* compare + pack + zlib + base64/ANSI format */
    uint64_t write_us;      /* Elapsed time to deliver the complete frame */
    uint64_t max_frame_us;  /* worst single-frame (encode + write) time */
} kitty_gfx_interval_t;

typedef struct {
    uint64_t frames_sent;
    uint64_t total_payload_bytes;
    uint64_t total_wire_bytes;
    uint64_t frames_skipped;    /* Unchanged RGB pixels. */
    uint64_t frames_dropped;    /* PTY was not writable (backpressure drop). */
    uint64_t total_encode_us;
    uint64_t total_write_us;
    uint64_t max_frame_us;
    size_t last_raw_bytes;      /* RGB24 size (width * height * 3). */
    size_t last_payload_bytes;  /* Post-zlib bytes (or raw if uncompressed). */
    size_t last_wire_bytes;     /* Final escaped bytes written to /dev/tty. */
    int origin_col;
    int origin_row;
    int draw_cols;
    int draw_rows;
} kitty_gfx_stats_t;

typedef struct kitty_gfx_renderer kitty_gfx_renderer_t;

/*
 * Allocate a renderer and all reusable scratch buffers (RGB24, zlib, base64,
 * and wire output) up front so steady-state frames perform zero mallocs.
 */
kitty_gfx_renderer_t *kitty_gfx_create(const kitty_gfx_config_t *cfg);

/* Adjust compression between frames. Raw and half-block output remain raw. */
void kitty_gfx_set_zlib_level(kitty_gfx_renderer_t *r, int level);

/* Free all buffers associated with the renderer. */
void kitty_gfx_destroy(kitty_gfx_renderer_t *r);

/*
 * Render one 0x00RRGGBB framebuffer centered inside `tty_size` at Doom's
 * classic 4:3 display aspect ratio.
 *
 * When `force_redraw` is non-zero (e.g. first frame or after SIGWINCH), skips
 * pixel comparison, clears borders, and re-places the frame at the new size.
 *
 * Returns:
 *   1 if the frame was submitted for delivery
 *   0 if skipped (identical content) or dropped (PTY backpressure)
 *  -1 on write/encoding error
 */
int kitty_gfx_draw_frame(
    kitty_gfx_renderer_t *r,
    const uint32_t *xrgb_pixels,
    const rex_tty_size_t *tty_size,
    int force_redraw
);

/* Return cumulative counters and last-frame byte counts. */
kitty_gfx_stats_t kitty_gfx_get_stats(kitty_gfx_renderer_t *r);

/* Return per-interval counters/timings since the last call and reset them. */
kitty_gfx_interval_t kitty_gfx_take_interval(kitty_gfx_renderer_t *r);

/* Base64-encode helper reused by rex_status.c (no line wrapping, '=' padded). */
size_t kitty_base64_encode(const uint8_t *src, size_t src_len, char *dst);

#endif /* KITTY_GFX_H */
