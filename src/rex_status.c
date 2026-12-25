#include "rex_status.h"

#include "kitty_gfx.h"
#include "rex_tty.h"

#include <stdio.h>
#include <string.h>

#define STATUS_MIN_INTERVAL_MS 500

static uint64_t g_last_emit_ms = 0;
static char g_last_state[32] = "";
static int g_has_emitted = 0;

void rex_status_reset(void) {
    g_last_emit_ms = 0;
    g_last_state[0] = '\0';
    g_has_emitted = 0;
}

/* A child record keeps the endpoint separate from the player-facing root
 * status. Rex drops working records when the process leaves the block. */
void rex_status_pcm_listener(int port) {
    if (port <= 0 || port > 65535) return;
    char seq[128];
    int n = snprintf(seq, sizeof(seq),
        "\x1b]7501;state=working:app=idrex:id=pcm.%d:title=TmF0aXZlIGF1ZGlv\x1b\\",
        port);  /* base64 title: Native audio */
    if (n > 0 && (size_t)n < sizeof(seq)) rex_tty_control(seq, (size_t)n);
}

void rex_status_update(int tty_fd, const char *state, int progress_0_to_100, const char *msg_utf8) {
    if (tty_fd < 0 || !state || !state[0]) return;

    uint64_t now = rex_tty_now_ms();
    int state_changed = (!g_has_emitted || strcmp(state, g_last_state) != 0);
    if (!state_changed && (now - g_last_emit_ms) < STATUS_MIN_INTERVAL_MS) {
        return;
    }

    /*
     * OSC 7501 requires base64-encoded UTF-8 messages with no control chars
     * (U+0000..U+001F, U+007F). Sanitize defensively before encoding.
     */
    char clean_msg[256];
    size_t clean_len = 0;
    if (msg_utf8) {
        for (size_t i = 0; msg_utf8[i] != '\0' && clean_len + 1 < sizeof(clean_msg); i++) {
            unsigned char c = (unsigned char)msg_utf8[i];
            if (c < 0x20 || c == 0x7F) {
                clean_msg[clean_len++] = ' ';
            } else {
                clean_msg[clean_len++] = (char)c;
            }
        }
    }
    clean_msg[clean_len] = '\0';

    char b64_msg[400];
    kitty_base64_encode((const uint8_t *)clean_msg, clean_len, b64_msg);

    /*
     * Each OSC 7501 report replaces the root record completely, so include
     * `app=idrex` on every emission.
     */
    char seq[512];
    int seq_len;
    if (progress_0_to_100 >= 0) {
        if (progress_0_to_100 > 100) progress_0_to_100 = 100;
        seq_len = snprintf(
            seq,
            sizeof(seq),
            "\x1b]7501;state=%s:app=idrex:progress=%d:msg=%s\x1b\\",
            state,
            progress_0_to_100,
            b64_msg
        );
    } else {
        seq_len = snprintf(
            seq,
            sizeof(seq),
            "\x1b]7501;state=%s:app=idrex:msg=%s\x1b\\",
            state,
            b64_msg
        );
    }

    if (seq_len > 0 && (size_t)seq_len < sizeof(seq) &&
        rex_tty_control(seq, (size_t)seq_len) == 0) {
        g_last_emit_ms = now;
        strncpy(g_last_state, state, sizeof(g_last_state) - 1);
        g_last_state[sizeof(g_last_state) - 1] = '\0';
        g_has_emitted = 1;
    }
}
