#include "kitty_gfx.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <zlib.h>

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000ULL);
}

/* Kitty Graphics Protocol limits each APC chunk payload to 4096 base64 chars. */
#define KITTY_CHUNK_SIZE 4096

/* Fixed image slot ID overwritten in place every frame (prevents cache leaks). */
#define KITTY_IMAGE_ID 1

static const char k_b64_table[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

size_t kitty_base64_encode(const uint8_t *src, size_t src_len, char *dst) {
    size_t i = 0;
    size_t o = 0;
    while (i + 2 < src_len) {
        uint32_t triple = ((uint32_t)src[i] << 16) |
                          ((uint32_t)src[i + 1] << 8) |
                          ((uint32_t)src[i + 2]);
        dst[o++] = k_b64_table[(triple >> 18) & 0x3F];
        dst[o++] = k_b64_table[(triple >> 12) & 0x3F];
        dst[o++] = k_b64_table[(triple >> 6) & 0x3F];
        dst[o++] = k_b64_table[triple & 0x3F];
        i += 3;
    }
    if (i < src_len) {
        uint32_t triple = ((uint32_t)src[i] << 16);
        int has_second = (i + 1 < src_len);
        if (has_second) triple |= ((uint32_t)src[i + 1] << 8);
        dst[o++] = k_b64_table[(triple >> 18) & 0x3F];
        dst[o++] = k_b64_table[(triple >> 12) & 0x3F];
        dst[o++] = has_second ? k_b64_table[(triple >> 6) & 0x3F] : '=';
        dst[o++] = '=';
    }
    dst[o] = '\0';
    return o;
}

/* Compare exactly, ignoring the unused high byte. Moving scenes usually
 * differ near the start, and duplicates need no packing or compression. */
static int same_pixels(const uint32_t *a, const uint32_t *b, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        if ((a[i] ^ b[i]) & 0x00ffffffU) return 0;
    }
    return 1;
}

struct kitty_gfx_renderer {
    kitty_gfx_config_t cfg;
    kitty_gfx_stats_t stats;
    kitty_gfx_interval_t interval;

    uint8_t *rgb24_buf;
    size_t rgb24_len;

    uint8_t *z_buf;
    size_t z_cap;

    char *b64_buf;
    size_t b64_cap;

    char *out_buf;
    size_t out_cap;

    uint32_t *previous_pixels;
    int zlib_level;
    int need_initial_clear;
    uint64_t pending_start_us, pending_submit_us;
};

static void compute_placement(
    const rex_tty_size_t *sz,
    int *origin_col,
    int *origin_row,
    int *draw_cols,
    int *draw_rows
) {
    int cols = sz->cols > 0 ? sz->cols : 80;
    int rows = sz->rows > 0 ? sz->rows : 24;

    /*
     * Classic Doom renders 320x200 pixels designed for a 4:3 CRT monitor
     * (non-square 5:6 pixels). Using actual cell pixel dimensions reported by
     * Rex lets us fit the largest exact 4:3 rectangle inside the pane.
     */
    const double target_aspect = 4.0 / 3.0;
    double cell_aspect = 0.5; /* fallback: cell width ~= 0.5 * cell height */
    if (sz->xpixel > 0 && sz->ypixel > 0 && cols > 0 && rows > 0) {
        double cell_w = (double)sz->xpixel / (double)cols;
        double cell_h = (double)sz->ypixel / (double)rows;
        if (cell_h > 0.0) {
            cell_aspect = cell_w / cell_h;
        }
    }

    int fit_cols = cols;
    int fit_rows = (int)((double)fit_cols * cell_aspect / target_aspect + 0.5);
    if (fit_rows > rows) {
        fit_rows = rows;
        fit_cols = (int)((double)fit_rows * target_aspect / cell_aspect + 0.5);
    }
    if (fit_cols < 1) fit_cols = 1;
    if (fit_rows < 1) fit_rows = 1;
    if (fit_cols > cols) fit_cols = cols;
    if (fit_rows > rows) fit_rows = rows;

    *draw_cols = fit_cols;
    *draw_rows = fit_rows;
    *origin_col = ((cols - fit_cols) / 2) + 1; /* 1-based terminal coordinates */
    *origin_row = ((rows - fit_rows) / 2) + 1;
}

static size_t ensure_out_cap(kitty_gfx_renderer_t *r, size_t needed) {
    if (needed <= r->out_cap) return r->out_cap;
    size_t new_cap = needed + 65536;
    char *grown = (char *)realloc(r->out_buf, new_cap);
    if (!grown) return 0;
    r->out_buf = grown;
    r->out_cap = new_cap;
    return r->out_cap;
}

kitty_gfx_renderer_t *kitty_gfx_create(const kitty_gfx_config_t *cfg) {
    if (!cfg || cfg->width <= 0 || cfg->height <= 0) return NULL;

    kitty_gfx_renderer_t *r = (kitty_gfx_renderer_t *)calloc(1, sizeof(*r));
    if (!r) return NULL;

    r->cfg = *cfg;
    r->zlib_level = Z_BEST_SPEED;
    r->previous_pixels = malloc((size_t)cfg->width * cfg->height * sizeof(uint32_t));
    r->rgb24_len = (size_t)cfg->width * (size_t)cfg->height * 3U;
    r->stats.last_raw_bytes = r->rgb24_len;
    r->need_initial_clear = 1;

    r->rgb24_buf = (uint8_t *)malloc(r->rgb24_len);
    r->z_cap = (size_t)compressBound((uLong)r->rgb24_len);
    r->z_buf = (uint8_t *)malloc(r->z_cap);

    size_t max_payload = r->z_cap > r->rgb24_len ? r->z_cap : r->rgb24_len;
    r->b64_cap = ((max_payload + 2U) / 3U) * 4U + 4U;
    r->b64_buf = (char *)malloc(r->b64_cap);

    /* Overhead for DEC 2026, cursor positioning, and ~12 bytes per APC chunk. */
    size_t num_chunks = (r->b64_cap + KITTY_CHUNK_SIZE - 1U) / KITTY_CHUNK_SIZE;
    r->out_cap = r->b64_cap + num_chunks * 32U + 4096U;
    r->out_buf = (char *)malloc(r->out_cap);

    if (!r->previous_pixels || !r->rgb24_buf || !r->z_buf || !r->b64_buf || !r->out_buf) {
        kitty_gfx_destroy(r);
        return NULL;
    }

    return r;
}

void kitty_gfx_set_zlib_level(kitty_gfx_renderer_t *r, int level) {
    if (r && level >= Z_BEST_SPEED && level <= Z_BEST_COMPRESSION) r->zlib_level = level;
}

void kitty_gfx_destroy(kitty_gfx_renderer_t *r) {
    if (!r) return;
    free(r->previous_pixels);
    free(r->rgb24_buf);
    free(r->z_buf);
    free(r->b64_buf);
    free(r->out_buf);
    free(r);
}

/* Account only complete frames. Include delayed writes in measured latency,
 * even if the game loop ran several more ticks while the PTY drained. */
static void collect_delivery(kitty_gfx_renderer_t *r) {
    if (!r->pending_submit_us) return;
    uint64_t end = rex_tty_frame_done_us();
    if (!end) return;
    uint64_t enc_us = r->pending_submit_us - r->pending_start_us;
    uint64_t wr_us = end - r->pending_submit_us;
    uint64_t tot_us = end - r->pending_start_us;
    r->pending_submit_us = 0;
    r->stats.frames_sent++;
    r->stats.total_payload_bytes += r->stats.last_payload_bytes;
    r->stats.total_wire_bytes += r->stats.last_wire_bytes;
    r->stats.total_encode_us += enc_us;
    r->stats.total_write_us += wr_us;
    if (tot_us > r->stats.max_frame_us) r->stats.max_frame_us = tot_us;

    r->interval.sent++;
    r->interval.payload_bytes += r->stats.last_payload_bytes;
    r->interval.wire_bytes += r->stats.last_wire_bytes;
    r->interval.encode_us += enc_us;
    r->interval.write_us += wr_us;
    if (tot_us > r->interval.max_frame_us) r->interval.max_frame_us = tot_us;
}

static int submit_frame(kitty_gfx_renderer_t *r, size_t payload, size_t wire, uint64_t start) {
    uint64_t submit = now_us();
    if (rex_tty_submit_frame(r->out_buf, wire) != 0) return -1;
    r->pending_start_us = start;
    r->pending_submit_us = submit;
    r->stats.last_payload_bytes = payload;
    r->stats.last_wire_bytes = wire;
    collect_delivery(r);
    return 1;
}

static int draw_halfblock(
    kitty_gfx_renderer_t *r,
    const rex_tty_size_t *tty_size,
    int force_redraw,
    uint64_t t_start
) {
    int origin_col, origin_row, draw_cols, draw_rows;
    compute_placement(tty_size, &origin_col, &origin_row, &draw_cols, &draw_rows);
    r->stats.origin_col = origin_col;
    r->stats.origin_row = origin_row;
    r->stats.draw_cols = draw_cols;
    r->stats.draw_rows = draw_rows;

    /* Upper half-block ('▀', U+2580) packs 2 vertical pixels per terminal cell. */
    size_t est_bytes = (size_t)draw_rows * ((size_t)draw_cols * 44U + 32U) + 256U;
    if (!ensure_out_cap(r, est_bytes)) return -1;

    char *p = r->out_buf;
    p += sprintf(p, "\x1b[?2026h"); /* Begin synchronized update */
    if (force_redraw || r->need_initial_clear) {
        p += sprintf(p, "\x1b[0m\x1b[2J");
    }

    int src_w = r->cfg.width;
    int src_h = r->cfg.height;
    int virt_h = draw_rows * 2;

    for (int row = 0; row < draw_rows; row++) {
        p += sprintf(p, "\x1b[%d;%dH", origin_row + row, origin_col);
        int sy_top = ((row * 2) * src_h) / virt_h;
        int sy_bot = ((row * 2 + 1) * src_h) / virt_h;
        if (sy_top >= src_h) sy_top = src_h - 1;
        if (sy_bot >= src_h) sy_bot = src_h - 1;

        int prev_fr = -1, prev_fg = -1, prev_fb = -1;
        int prev_br = -1, prev_bg = -1, prev_bb = -1;

        for (int col = 0; col < draw_cols; col++) {
            int sx = (col * src_w) / draw_cols;
            if (sx >= src_w) sx = src_w - 1;

            const uint8_t *top = r->rgb24_buf + ((size_t)sy_top * (size_t)src_w + (size_t)sx) * 3U;
            const uint8_t *bot = r->rgb24_buf + ((size_t)sy_bot * (size_t)src_w + (size_t)sx) * 3U;

            /* Only emit color escapes when FG/BG actually changes (cuts wire size). */
            if (top[0] != prev_fr || top[1] != prev_fg || top[2] != prev_fb) {
                p += sprintf(p, "\x1b[38;2;%u;%u;%um", top[0], top[1], top[2]);
                prev_fr = top[0];
                prev_fg = top[1];
                prev_fb = top[2];
            }
            if (bot[0] != prev_br || bot[1] != prev_bg || bot[2] != prev_bb) {
                p += sprintf(p, "\x1b[48;2;%u;%u;%um", bot[0], bot[1], bot[2]);
                prev_br = bot[0];
                prev_bg = bot[1];
                prev_bb = bot[2];
            }
            /* UTF-8 encoding of U+2580 UPPER HALF BLOCK ('▀') */
            p[0] = '\xe2';
            p[1] = '\x96';
            p[2] = '\x80';
            p += 3;
        }
    }

    p += sprintf(p, "\x1b[0m\x1b[?2026l"); /* Reset colors & end sync update */

    return submit_frame(r, r->rgb24_len, (size_t)(p - r->out_buf), t_start);
}

static int draw_kitty(
    kitty_gfx_renderer_t *r,
    const rex_tty_size_t *tty_size,
    int force_redraw,
    uint64_t t_start
) {
    int origin_col, origin_row, draw_cols, draw_rows;
    compute_placement(tty_size, &origin_col, &origin_row, &draw_cols, &draw_rows);
    r->stats.origin_col = origin_col;
    r->stats.origin_row = origin_row;
    r->stats.draw_cols = draw_cols;
    r->stats.draw_rows = draw_rows;

    const uint8_t *payload = r->rgb24_buf;
    size_t payload_len = r->rgb24_len;
    int compressed = 0;

    if (r->cfg.use_zlib) {
        uLongf zlen = (uLongf)r->z_cap;
        int zrc = compress2(r->z_buf, &zlen, r->rgb24_buf, (uLong)r->rgb24_len, r->zlib_level);
        if (zrc == Z_OK && (size_t)zlen < r->rgb24_len) {
            payload = r->z_buf;
            payload_len = (size_t)zlen;
            compressed = 1;
        }
    }

    size_t b64_len = kitty_base64_encode(payload, payload_len, r->b64_buf);
    size_t num_chunks = (b64_len + KITTY_CHUNK_SIZE - 1U) / KITTY_CHUNK_SIZE;
    if (!ensure_out_cap(r, b64_len + num_chunks * 32U + 512U)) return -1;

    char *p = r->out_buf;

    /* Bracket the whole frame in DEC 2026 so libghostty swaps atomically. */
    p += sprintf(p, "\x1b[?2026h");

    if (force_redraw || r->need_initial_clear) {
        /* Clear old border cells and remove any prior placement on resize. */
        p += sprintf(p, "\x1b[2J\x1b_Ga=d,d=i,i=%d,q=2\x1b\\", KITTY_IMAGE_ID);
    }

    p += sprintf(p, "\x1b[%d;%dH", origin_row, origin_col);

    size_t offset = 0;
    int first = 1;
    while (offset < b64_len) {
        size_t chunk_len = b64_len - offset;
        if (chunk_len > KITTY_CHUNK_SIZE) chunk_len = KITTY_CHUNK_SIZE;
        int more = (offset + chunk_len < b64_len) ? 1 : 0;

        if (first) {
            /*
             * Key flags:
             *   a=T  transmit and display immediately
             *   f=24 RGB24 pixel format (3 bytes/pixel)
             *   s,v  source pixel width/height
             *   t=d  direct inline payload (works across remote Rex servers)
             *   o=z  payload is zlib-compressed (when compressed == 1)
             *   i=1  reuse fixed image slot 1 to avoid leaking terminal memory
             *   q=2  suppress OK/error replies so stdin stays clean for keys
             *   C=1  do not advance text cursor after placement
             *   c,r  stretch to fill exact centered 4:3 cell rectangle
             */
            p += sprintf(
                p,
                "\x1b_Ga=T,f=24,s=%d,v=%d,t=d%s,i=%d,q=2,C=1,c=%d,r=%d,m=%d;",
                r->cfg.width,
                r->cfg.height,
                compressed ? ",o=z" : "",
                KITTY_IMAGE_ID,
                draw_cols,
                draw_rows,
                more
            );
            first = 0;
        } else {
            p += sprintf(p, "\x1b_Gm=%d;", more);
        }

        memcpy(p, r->b64_buf + offset, chunk_len);
        p += chunk_len;
        p[0] = '\x1b';
        p[1] = '\\';
        p += 2;

        offset += chunk_len;
    }

    p += sprintf(p, "\x1b[?2026l");

    return submit_frame(r, payload_len, (size_t)(p - r->out_buf), t_start);
}

int kitty_gfx_draw_frame(
    kitty_gfx_renderer_t *r,
    const uint32_t *xrgb_pixels,
    const rex_tty_size_t *tty_size,
    int force_redraw
) {
    if (!r || !xrgb_pixels || !tty_size) return -1;
    collect_delivery(r);
    uint64_t t_start = now_us();

    /* Keep a resize pending through backpressure, even on static screens. */
    if (force_redraw) r->need_initial_clear = 1;
    force_redraw = r->need_initial_clear;

    size_t pixel_count = (size_t)r->cfg.width * (size_t)r->cfg.height;
    if (!force_redraw && same_pixels(xrgb_pixels, r->previous_pixels, pixel_count)) {
        r->stats.frames_skipped++;
        r->interval.skipped++;
        return 0;
    }

    /* Drop frame if the PTY cannot accept data right now (avoid buffering lag). */
    if (r->pending_submit_us || !rex_tty_can_write()) {
        r->stats.frames_dropped++;
        r->interval.dropped++;
        return 0;
    }

    /* Pack 0x00RRGGBB (4 bytes/px) down to RGB24 (3 bytes/px). */
    uint8_t *dst = r->rgb24_buf;
    for (size_t i = 0; i < pixel_count; i++) {
        uint32_t px = xrgb_pixels[i];
        dst[0] = (uint8_t)((px >> 16) & 0xFFU);
        dst[1] = (uint8_t)((px >> 8) & 0xFFU);
        dst[2] = (uint8_t)(px & 0xFFU);
        dst += 3;
    }

    int rc = r->cfg.use_halfblock
                 ? draw_halfblock(r, tty_size, force_redraw, t_start)
                 : draw_kitty(r, tty_size, force_redraw, t_start);
    if (rc > 0) {
        r->need_initial_clear = 0;
        memcpy(r->previous_pixels, xrgb_pixels, pixel_count * sizeof(*xrgb_pixels));
    }
    return rc;
}

kitty_gfx_stats_t kitty_gfx_get_stats(kitty_gfx_renderer_t *r) {
    if (!r) {
        kitty_gfx_stats_t zero;
        memset(&zero, 0, sizeof(zero));
        return zero;
    }
    collect_delivery(r);
    return r->stats;
}

kitty_gfx_interval_t kitty_gfx_take_interval(kitty_gfx_renderer_t *r) {
    kitty_gfx_interval_t zero;
    memset(&zero, 0, sizeof(zero));
    if (!r) return zero;
    collect_delivery(r);
    kitty_gfx_interval_t snap = r->interval;
    r->interval = zero;
    return snap;
}
