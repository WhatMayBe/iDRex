#include "kitty_input.h"

#include "doomkeys.h"
#include "rex_tty.h"

#include <ctype.h>
#include <errno.h>
#include <string.h>
#include <unistd.h>

#define KEY_QUEUE_SIZE 128
#define READ_BUF_SIZE 2048
#define MAX_HELD_KEYS 32
#define MAX_LEGACY_ACTIVE MAX_HELD_KEYS
#define LEGACY_AUTO_RELEASE_MS 120
#define ESCAPE_WAIT_MS 35
#define KEY_KITTY (1U << 24)
#define KEY_CSI   (2U << 24)
#define KEY_PLAIN (3U << 24)
#define KEY_SS3   (4U << 24)

enum key_action { KEY_RELEASE, KEY_PRESS, LEGACY_REPEAT, FOCUS_LOST };

typedef struct {
    enum key_action action;
    unsigned char key;
    uint32_t phys_id;
    uint32_t raw;
    const char *source;
} key_event_t;

typedef struct {
    uint32_t phys_id;
    unsigned char doom_key;
    int active;
} held_key_t;

typedef struct {
    unsigned char doom_key;
    uint32_t phys_id;
    uint64_t last_seen_ms;
    int active;
} legacy_key_t;

static key_event_t g_queue[KEY_QUEUE_SIZE];
static unsigned int g_read_idx = 0;
static unsigned int g_write_idx = 0;

static char g_read_buf[READ_BUF_SIZE];
static size_t g_read_len = 0;

static held_key_t g_held_keys[MAX_HELD_KEYS];
static uint8_t g_doom_refcount[256];
static legacy_key_t g_legacy_active[MAX_LEGACY_ACTIVE];
static int g_quit_requested = 0;
static kitty_input_context_t g_context;
static unsigned char g_character;
static int g_kitty_events;
static uint64_t g_escape_deadline;
static kitty_input_debug_cb g_debug_cb = NULL;

/*
 * Kitty Keyboard Protocol functional key codepoints for standalone modifiers:
 * https://sw.kovidgoyal.net/kitty/keyboard-protocol/#functional-key-definitions
 */
#define KITTY_KEY_LEFT_SHIFT  57441
#define KITTY_KEY_LEFT_CTRL   57442
#define KITTY_KEY_LEFT_ALT    57443
#define KITTY_KEY_RIGHT_SHIFT 57447
#define KITTY_KEY_RIGHT_CTRL  57448
#define KITTY_KEY_RIGHT_ALT   57449

static unsigned queue_space(void) {
    return (g_read_idx + KEY_QUEUE_SIZE - g_write_idx - 1U) % KEY_QUEUE_SIZE;
}

/* Keep physical edges until the engine asks for the next key. A single PTY
 * read can contain both the Enter that starts a save name and the name. */
static void queue_key(enum key_action action, uint32_t id, unsigned char key, uint32_t raw,
                      const char *source) {
    if ((!key && action != FOCUS_LOST) || !queue_space()) return;
    g_queue[g_write_idx] = (key_event_t){action, key, id, raw, source};
    g_write_idx = (g_write_idx + 1U) % KEY_QUEUE_SIZE;
}

static unsigned char map_codepoint_to_doom(uint32_t cp) {
    switch (cp) {
    case 13:
    case 10:
        return KEY_ENTER;
    case 27:
        return KEY_ESCAPE;
    case 9:
        return KEY_TAB;
    case 127:
    case 8:
        return KEY_BACKSPACE;
    case ' ':
    case 'e':
    case 'E':
        return KEY_USE;
    case 'w':
    case 'W':
        return KEY_UPARROW;
    case 's':
    case 'S':
        return KEY_DOWNARROW;
    case 'a':
    case 'A':
        return KEY_STRAFE_L;
    case 'd':
    case 'D':
        return KEY_STRAFE_R;
    case 'f':
    case 'F':
    case KITTY_KEY_LEFT_CTRL:
    case KITTY_KEY_RIGHT_CTRL:
        return KEY_FIRE;
    case KITTY_KEY_LEFT_SHIFT:
    case KITTY_KEY_RIGHT_SHIFT:
        return KEY_RSHIFT;
    case KITTY_KEY_LEFT_ALT:
    case KITTY_KEY_RIGHT_ALT:
        return KEY_LALT;
    case '-':
        return KEY_MINUS;
    case '=':
    case '+':
        return KEY_EQUALS;
    default:
        if (cp >= 32 && cp < 127) {
            return (unsigned char)tolower((int)cp);
        }
        return 0;
    }
}

/*
 * Track each physical key independently and refcount its mapped Doom key.
 * Multiple physical keys share a Doom binding (e.g. W and Up -> KEY_UPARROW,
 * F and Ctrl -> KEY_FIRE, E and Space -> KEY_USE), so releasing one alias must
 * not send key-up to Doom while the other alias is still held.
 */
static int translate_edge(const key_event_t *e, unsigned char *key) {
    unsigned char dk = e->key;
    uint32_t source = e->phys_id & 0xff000000U;
    g_character = dk;
    if ((source == KEY_KITTY || source == KEY_PLAIN) && e->raw >= 32 && e->raw < 127) {
        g_character = (unsigned char)tolower((int)e->raw);
        /* F toggles follow on the map. Ctrl still fires there. */
        if (g_context == KITTY_TEXT || (g_context == KITTY_AUTOMAP && g_character == 'f')) {
            dk = g_character;
        }
    }

    held_key_t *slot = NULL;
    for (int i = 0; i < MAX_HELD_KEYS; i++) {
        held_key_t *k = &g_held_keys[i];
        if (!k->active) {
            if (!slot) slot = k;
        } else if (k->phys_id == e->phys_id) {
            if (e->action) return 0;
            k->active = 0;
            /* Always release the binding from the press, even across menus. */
            *key = k->doom_key;
            return --g_doom_refcount[*key] == 0;
        }
    }

    if (!e->action || !slot) return 0;
    *slot = (held_key_t){e->phys_id, dk, 1};
    *key = dk;
    return g_doom_refcount[dk]++ == 0;
}

static void record_legacy_key(uint32_t id, unsigned char dk, uint32_t raw) {
    uint64_t now = rex_tty_now_ms();
    legacy_key_t *slot = NULL;
    for (int i = 0; i < MAX_LEGACY_ACTIVE; i++) {
        legacy_key_t *k = &g_legacy_active[i];
        if (k->active && k->phys_id == id) {
            k->last_seen_ms = now;
            if ((id & 0xff000000U) == KEY_PLAIN) {
                queue_key(LEGACY_REPEAT, id, dk, raw, "legacy");
            }
            return;
        }
        if (!k->active && !slot) slot = k;
    }
    if (!slot) return;
    *slot = (legacy_key_t){dk, id, now, 1};
    queue_key(1, id, dk, raw, "legacy");
}

static void expire_legacy_keys(void) {
    uint64_t now = rex_tty_now_ms();
    for (int i = 0; i < MAX_LEGACY_ACTIVE; i++) {
        legacy_key_t *k = &g_legacy_active[i];
        if (!k->active) continue;
        if (g_kitty_events && (k->phys_id & 0xff000000U) == KEY_CSI) {
            /* The keyboard mode report arrived after an unmodified arrow. */
            k->active = 0;
        } else if (now - k->last_seen_ms >= LEGACY_AUTO_RELEASE_MS && queue_space()) {
            k->active = 0;
            queue_key(0, k->phys_id, k->doom_key, 0, "legacy_timeout");
        }
    }
}

/* Parse a positive integer starting at *p, stopping on any non-digit. */
static uint32_t parse_uint(const char **p, int *has_val) {
    uint32_t val = 0;
    int any = 0;
    while (**p >= '0' && **p <= '9') {
        val = val * 10U + (uint32_t)(**p - '0');
        (*p)++;
        any = 1;
    }
    if (has_val) *has_val = any;
    return val;
}

/*
 * Parse the parameter segment `<key>[:<shifted>[:<base>]][;<mods>[:<event>]]`
 * inside a CSI sequence (starting right after "\x1b[" and ending before `final`).
 */
static void parse_csi_params(
    const char *params,
    size_t len,
    uint32_t *out_code,
    uint32_t *out_mods,
    uint32_t *out_event
) {
    char tmp[128];
    if (len >= sizeof(tmp)) len = sizeof(tmp) - 1;
    memcpy(tmp, params, len);
    tmp[len] = '\0';

    const char *p = tmp;
    int has = 0;
    uint32_t code = parse_uint(&p, &has);
    uint32_t mods = 1;
    uint32_t ev = 1; /* 1 = press (default), 2 = repeat, 3 = release */

    /* Skip optional :shifted:base sub-parameters on field 1. */
    while (*p && *p != ';') p++;

    if (*p == ';') {
        p++;
        int has_mods = 0;
        uint32_t m = parse_uint(&p, &has_mods);
        if (has_mods && m > 0) mods = m;

        if (*p == ':') {
            p++;
            int has_ev = 0;
            uint32_t e = parse_uint(&p, &has_ev);
            if (has_ev && e > 0) ev = e;
        }
    }

    *out_code = has ? code : 0;
    *out_mods = mods;
    *out_event = ev;
}

static void handle_csi_sequence(const char *params, size_t param_len, char final_ch) {
    if (final_ch == 'O' && !param_len) {
        /* Invalidate legacy timers now, but release held bindings in order.
         * A single read can span both focus changes and new key presses. */
        memset(g_legacy_active, 0, sizeof(g_legacy_active));
        queue_key(FOCUS_LOST, 0, 0, 0, "focus_loss");
        return;
    }
    uint32_t code = 0, mods = 1, ev = 1;
    parse_csi_params(params, param_len, &code, &mods, &ev);

    if (final_ch == 'u' && param_len && params[0] == '?') {
        const char *p = params + 1;
        g_kitty_events = (parse_uint(&p, NULL) & 2U) != 0;
        return;
    }
    if ((final_ch == 'u' && code) || memchr(params, ':', param_len)) {
        g_kitty_events = 1;
    }

    /* Ignore Kitty key-repeat events (event_type == 2); Doom tracks holds itself. */
    if (ev == 2) return;
    int pressed = (ev != 3) ? 1 : 0;
    int ctrl_held = (((mods > 0 ? mods - 1U : 0U) & 4U) != 0U);

    if (final_ch == 'u') {
        /* Ctrl+Q or Ctrl+C cleanly quits (since ISIG is disabled in raw mode). */
        if (pressed && ctrl_held && (code == 'q' || code == 'Q' || code == 'c' || code == 'C')) {
            g_quit_requested = 1;
            return;
        }
        unsigned char dk = map_codepoint_to_doom(code);
        if (dk) {
            uint32_t norm_cp = (code >= 'A' && code <= 'Z') ? (code + 32U) : code;
            uint32_t phys_id = KEY_KITTY | norm_cp;
            queue_key(pressed, phys_id, dk, code, "kitty_u");
        }
        return;
    }

    /* Arrow and navigation keys (with optional Kitty event type). */
    unsigned char dk = 0;
    switch (final_ch) {
    case 'A': dk = KEY_UPARROW;    break;
    case 'B': dk = KEY_DOWNARROW;  break;
    case 'C': dk = KEY_RIGHTARROW; break;
    case 'D': dk = KEY_LEFTARROW;  break;
    case 'H': dk = KEY_HOME;       break;
    case 'F': dk = KEY_END;        break;
    case 'P': dk = KEY_F1;         break;
    case 'Q': dk = KEY_F2;         break;
    case 'R': dk = KEY_F3;         break;
    case 'S': dk = KEY_F4;         break;
    case '~':
        switch (code) {
        case 2:  dk = KEY_INS;   break;
        case 3:  dk = KEY_DEL;   break;
        case 5:  dk = KEY_PGUP;  break;
        case 6:  dk = KEY_PGDN;  break;
        case 11: dk = KEY_F1;    break;
        case 12: dk = KEY_F2;    break;
        case 13: dk = KEY_F3;    break;
        case 14: dk = KEY_F4;    break;
        case 15: dk = KEY_F5;    break;
        case 17: dk = KEY_F6;    break;
        case 18: dk = KEY_F7;    break;
        case 19: dk = KEY_F8;    break;
        case 20: dk = KEY_F9;    break;
        case 21: dk = KEY_F10;   break;
        case 23: dk = KEY_F11;   break;
        case 24: dk = KEY_F12;   break;
        default: break;
        }
        break;
    default:
        break;
    }

    if (dk) {
        uint32_t phys_id = KEY_CSI | ((uint32_t)(unsigned char)final_ch << 16) |
                           (final_ch == '~' ? code : 0U);
        if (g_kitty_events) {
            queue_key(pressed, phys_id, dk, code, "kitty_csi");
        } else {
            record_legacy_key(phys_id, dk, code);
        }
    }
}

void kitty_input_init(void) {
    g_read_idx = 0;
    g_write_idx = 0;
    g_read_len = 0;
    g_quit_requested = 0;
    g_context = KITTY_GAME;
    g_character = 0;
    g_kitty_events = 0;
    g_escape_deadline = 0;
    memset(g_held_keys, 0, sizeof(g_held_keys));
    memset(g_doom_refcount, 0, sizeof(g_doom_refcount));
    memset(g_legacy_active, 0, sizeof(g_legacy_active));
}

void kitty_input_set_context(kitty_input_context_t context) {
    g_context = context;
}

unsigned char kitty_input_character(void) {
    return g_character;
}

void kitty_input_set_debug_cb(kitty_input_debug_cb cb) {
    g_debug_cb = cb;
}

void kitty_input_poll(void) {
    int fd = rex_tty_fd();
    if (fd >= 0 && g_read_len < sizeof(g_read_buf)) {
        ssize_t n = read(fd, g_read_buf + g_read_len, sizeof(g_read_buf) - g_read_len);
        if (n > 0) {
            g_read_len += (size_t)n;
        } else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            return;
        }
    }

    size_t i = 0;
    /* Reserve space for all pending auto-releases. */
    while (i < g_read_len && queue_space() >= MAX_LEGACY_ACTIVE + 1) {
        unsigned char ch = (unsigned char)g_read_buf[i];

        if (ch == 0x1b) {
            /* A read boundary is not a key boundary. Kitty's explicit Escape
             * (CSI 27 u) needs no delay; only a bare ESC is ambiguous. */
            if (i + 1 >= g_read_len) {
                uint64_t now = rex_tty_now_ms();
                if (!g_escape_deadline) g_escape_deadline = now + ESCAPE_WAIT_MS;
                if (now < g_escape_deadline) break;
                g_escape_deadline = 0;
                record_legacy_key(KEY_PLAIN | 27, KEY_ESCAPE, 27);
                i++;
                break;
            }

            g_escape_deadline = 0;
            char next = g_read_buf[i + 1];
            if (next == '[') {
                /* Scan CSI until final byte in 0x40..0x7E. */
                size_t j = i + 2;
                while (j < g_read_len) {
                    unsigned char b = (unsigned char)g_read_buf[j];
                    if (b >= 0x40 && b <= 0x7E) break;
                    j++;
                }
                if (j >= g_read_len) {
                    /* Incomplete CSI sequence — wait for next read(). */
                    break;
                }
                handle_csi_sequence(g_read_buf + i + 2, j - (i + 2), g_read_buf[j]);
                i = j + 1;
                continue;
            }

            /* Discard unexpected APC/OSC replies (e.g. if a client ignored q=2). */
            if (next == '_' || next == ']') {
                size_t j = i + 2;
                int found_term = 0;
                while (j < g_read_len) {
                    if (g_read_buf[j] == 0x07) {
                        j++;
                        found_term = 1;
                        break;
                    }
                    if (g_read_buf[j] == 0x1b && j + 1 < g_read_len && g_read_buf[j + 1] == '\\') {
                        j += 2;
                        found_term = 1;
                        break;
                    }
                    j++;
                }
                if (!found_term) break; /* Wait for terminator */
                i = j;
                continue;
            }

            /* SS3 sequences (legacy arrow/F1-F4): ESC O <final> */
            if (next == 'O') {
                if (i + 2 >= g_read_len) break;
                char f = g_read_buf[i + 2];
                unsigned char dk = 0;
                switch (f) {
                case 'A': dk = KEY_UPARROW;    break;
                case 'B': dk = KEY_DOWNARROW;  break;
                case 'C': dk = KEY_RIGHTARROW; break;
                case 'D': dk = KEY_LEFTARROW;  break;
                case 'P': dk = KEY_F1;         break;
                case 'Q': dk = KEY_F2;         break;
                case 'R': dk = KEY_F3;         break;
                case 'S': dk = KEY_F4;         break;
                default: break;
                }
                if (dk) record_legacy_key(KEY_SS3 | (uint32_t)f, dk, (uint32_t)f);
                i += 3;
                continue;
            }

            /* Fallback: treat as standalone Escape key press. */
            record_legacy_key(KEY_PLAIN | 27, KEY_ESCAPE, 27);
            i++;
            continue;
        }

        /* Legacy Ctrl+C (0x03) or Ctrl+Q (0x11) */
        if (ch == 0x03 || ch == 0x11) {
            g_quit_requested = 1;
            i++;
            continue;
        }

        unsigned char dk = map_codepoint_to_doom((uint32_t)ch);
        if (dk) {
            record_legacy_key(KEY_PLAIN | ch, dk, ch);
        }
        i++;
    }

    if (i > 0) {
        size_t rem = g_read_len - i;
        if (rem > 0) {
            memmove(g_read_buf, g_read_buf + i, rem);
        }
        g_read_len = rem;
    }

    /* An unterminated terminal reply must not permanently fill the buffer. */
    if (g_read_len == sizeof(g_read_buf) && queue_space() >= MAX_LEGACY_ACTIVE + 1) {
        g_read_len = 0;
    }
    expire_legacy_keys();
}

int kitty_input_pop(int *pressed, unsigned char *doom_key) {
    while (g_read_idx != g_write_idx) {
        key_event_t e = g_queue[g_read_idx];
        if (e.action == FOCUS_LOST) {
            /* Keep the marker at the front until every physical key has
             * gone through the normal alias-aware release path. */
            int i = 0;
            while (i < MAX_HELD_KEYS && !g_held_keys[i].active) ++i;
            if (i == MAX_HELD_KEYS) {
                g_read_idx = (g_read_idx + 1U) % KEY_QUEUE_SIZE;
                continue;
            }
            e.action = KEY_RELEASE;
            e.phys_id = g_held_keys[i].phys_id;
            e.key = g_held_keys[i].doom_key;
        } else if (e.action == LEGACY_REPEAT && g_context == KITTY_TEXT) {
            /* A single read can cross into the save editor. Resolve repeated
             * ASCII bytes here, when we know whether they mean typing or a hold. */
            g_queue[g_read_idx].action = KEY_PRESS;
            e.action = KEY_RELEASE;
        } else {
            g_read_idx = (g_read_idx + 1U) % KEY_QUEUE_SIZE;
            if (e.action == LEGACY_REPEAT) continue;
        }
        if (!translate_edge(&e, doom_key)) continue;
        *pressed = e.action;
        if (g_debug_cb) g_debug_cb(e.action, *doom_key, e.raw, e.source);
        return 1;
    }
    return 0;
}

int kitty_input_quit_requested(void) {
    return g_quit_requested;
}
