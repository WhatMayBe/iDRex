/*
 * rex_block_proto: the wire side of a Rex 1.1 block plugin.
 *
 * Control channel: newline-delimited JSON over two inherited pipes whose fd
 * numbers arrive in REX_PLUGIN_PIPES="R,W". Every message carrying an "id"
 * expects a "reply" with the same id; "block.event" expects an "ack".
 *
 * Data channel: one Unix socket per open terminal, dialed at the server's
 * data_endpoint. The plugin authenticates with 0x01 + the 16-byte token,
 * then writes raw terminal output. The server sends back length-prefixed
 * frames: 1-byte type, 4-byte big-endian length, payload. Types seen:
 *   0x01  input bytes (keystrokes, pastes, replies from the client's emulator)
 *   0x02  resize: four big-endian uint32s, columns, rows, cell width px,
 *         cell height px
 *   0x03  control; one 0x00 byte right after auth
 */
#ifndef REX_BLOCK_PROTO_H
#define REX_BLOCK_PROTO_H

#include <stddef.h>
#include <stdint.h>

#include "cJSON.h"

/* Newest plugin API revision this plugin speaks. */
#define RBP_MAX_API_REVISION 65

typedef struct {
    int rfd;
    int wfd;
    char *buf;
    size_t len;
    size_t cap;
} rbp_ctl_t;

/* Open the control pipes named by REX_PLUGIN_PIPES. Returns 0 on success. */
int rbp_ctl_open_from_env(rbp_ctl_t *c);

/* Read whatever is available on the control pipe. Returns -1 on EOF/error. */
int rbp_ctl_fill(rbp_ctl_t *c);

/* Pop the next complete line (malloc'd, NUL-terminated), or NULL. */
char *rbp_ctl_next_line(rbp_ctl_t *c);

/* Send one JSON message followed by '\n'. Always frees `msg`. */
int rbp_send(rbp_ctl_t *c, cJSON *msg);

/* reply {id, result?}. `result` may be NULL; it is consumed. */
void rbp_reply(rbp_ctl_t *c, double id, cJSON *result);

/* ack {block_id, seq}. */
void rbp_ack(rbp_ctl_t *c, const char *block_id, double seq);

/* block.action checkpoint: ask the server to call block.snapshot soon. */
void rbp_request_checkpoint(rbp_ctl_t *c, const char *block_id);

/* JSON accessors that tolerate missing or mistyped fields. */
const char *rbp_str(const cJSON *obj, const char *key);
double rbp_num(const cJSON *obj, const char *key, double fallback);

/*
 * Dial a data endpoint ("unix:///path", percent-encoded, or a bare path) and
 * present the base64url token. Returns the connected fd, or -1.
 */
int rbp_data_dial(const char *endpoint, const char *token_b64url);

/* Streaming decoder for server->plugin data frames. */
typedef struct {
    unsigned char hdr[5];
    size_t hdr_have;
    uint32_t remaining;
    unsigned char type;
} rbp_deframer_t;

/* `done` is non-zero on the piece that completes the frame. */
typedef void (*rbp_frame_cb)(void *ctx, unsigned char type,
                             const unsigned char *data, size_t len, int done);

#define RBP_FRAME_INPUT  0x01
#define RBP_FRAME_RESIZE 0x02

/*
 * Feed raw socket bytes. Payload is delivered in pieces as it arrives, so a
 * large frame never needs to be buffered whole.
 */
void rbp_deframe(rbp_deframer_t *d, const unsigned char *buf, size_t n,
                 rbp_frame_cb cb, void *ctx);

/* Write all bytes to a blocking-or-nonblocking fd. Returns 0 or -1. */
int rbp_write_all(int fd, const void *buf, size_t len);

#endif
