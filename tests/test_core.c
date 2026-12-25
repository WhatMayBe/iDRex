/* A pipe and a manual clock let us split terminal input at every byte. */
#include "audio_jitter.h"
#include "doomkeys.h"
#include "frame_pacer.h"
#include "kitty_gfx.h"
#include "kitty_input.h"
#include "rex_tty.h"
#include "video_rate.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int fds[2], failures, writable = 1;
static uint64_t now = 2000;
static char wire[256 * 1024];

#define CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; \
} } while (0)

int rex_tty_log_enabled(void) { return 0; }
int rex_tty_fd(void) { return fds[0]; }
uint64_t rex_tty_now_ms(void) { return now; }
int rex_tty_can_write(void) { return writable; }
uint64_t rex_tty_frame_done_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}
int rex_tty_submit_frame(const void *buf, size_t len) {
    if (len >= sizeof(wire)) abort();
    memcpy(wire, buf, len);
    wire[len] = 0;
    return 0;
}

static void feed_n(const char *bytes, size_t n) {
    if (n && write(fds[1], bytes, n) != (ssize_t)n) abort();
    kitty_input_poll();
}

static void feed(const char *s) { feed_n(s, strlen(s)); }

static int event(int expected, unsigned char key) {
    int pressed;
    unsigned char got;
    return kitty_input_pop(&pressed, &got) && pressed == expected && got == key;
}

static int empty(void) {
    int pressed;
    unsigned char key;
    return !kitty_input_pop(&pressed, &key);
}

static void test_keyboard(void) {
    const char *key = "\033[119;1:1u";
    for (size_t i = 0; i < strlen(key); i++) {
        kitty_input_init();
        feed_n(key, i);
        CHECK(empty());
        now++;
        feed(key + i);
        feed("\033[119;1:2u\033[119;1:3u");
        CHECK(event(1, KEY_UPARROW));
        CHECK(event(0, KEY_UPARROW));
        CHECK(empty());
    }

    kitty_input_init();
    feed("\033[119u\033[A\033[119;1:3u");
    CHECK(event(1, KEY_UPARROW));
    now += 500;
    feed("");
    CHECK(empty());
    feed("\033[1;1:3A");
    CHECK(event(0, KEY_UPARROW));
    CHECK(empty());

    kitty_input_init();
    feed("\033");
    CHECK(empty());
    now += 80;
    feed("");
    CHECK(event(1, KEY_ESCAPE));
    now += 150;
    feed("");
    CHECK(event(0, KEY_ESCAPE));

    kitty_input_init();
    feed("\033[A\033OD");
    CHECK(event(1, KEY_UPARROW));
    CHECK(event(1, KEY_LEFTARROW));
    now += 150;
    feed("");
    CHECK(event(0, KEY_UPARROW));
    CHECK(event(0, KEY_LEFTARROW));
    CHECK(empty());
    /* A press explicitly tagged :1 is enough to recognize Kitty, even if it
     * arrives before a response to our keyboard mode query. */
    kitty_input_init();
    feed("\033[1;1:1D");
    CHECK(event(1, KEY_LEFTARROW));
    now += 500;
    feed("");
    CHECK(empty());
    feed("\033[1;1:3D");
    CHECK(event(0, KEY_LEFTARROW));
    /* A mode report can arrive between an unmodified CSI press and its
     * release. The pending legacy timer must no longer expire the hold. */
    kitty_input_init();
    feed("\033[A\033[?11u");
    CHECK(event(1, KEY_UPARROW));
    now += 500;
    feed("");
    CHECK(empty());
    feed("\033[1;1:3A");
    CHECK(event(0, KEY_UPARROW));
    CHECK(empty());
    feed("\033[113;5u");
    CHECK(kitty_input_quit_requested());
}

static void test_focus_loss(void) {
    kitty_input_init();
    /* Two physical aliases of both forward and fire, and a legacy key. */
    feed("\033[?11u\033[119u\033[A\033[102u\033[57442ue");
    CHECK(event(1, KEY_UPARROW));
    CHECK(event(1, KEY_FIRE));
    CHECK(event(1, KEY_USE));
    CHECK(empty());
    feed("\033[");
    CHECK(empty());
    feed("O\033[I");
    int up = 0, fire = 0, use = 0, pressed;
    unsigned char key;
    while (kitty_input_pop(&pressed, &key)) {
        CHECK(!pressed);
        up += key == KEY_UPARROW;
        fire += key == KEY_FIRE;
        use += key == KEY_USE;
    }
    CHECK(up == 1 && fire == 1 && use == 1);
    /* Repeated notifications and late key-ups must be harmless. */
    feed("\033[O\033[119;1:3u\033[1;1:3A\033[102;1:3u\033[57442;1:3u\033[I");
    CHECK(empty());
    feed("e\033[119u");
    CHECK(event(1, KEY_USE));
    CHECK(event(1, KEY_UPARROW));
    now += 500;
    feed("");
    CHECK(event(0, KEY_USE));
    CHECK(empty());
    feed("\033[O\033[I\033[119u\033[119;1:3u");
    CHECK(event(0, KEY_UPARROW));
    CHECK(event(1, KEY_UPARROW));
    CHECK(event(0, KEY_UPARROW));
    CHECK(empty());
}

static void test_automap(void) {
    kitty_input_init();
    feed("\033[102u\033[102;1:3u\033[102u\033[57442u\033[102;1:3u\033[57442;1:3u");
    CHECK(event(1, KEY_FIRE));
    CHECK(kitty_input_character() == 'f');
    kitty_input_set_context(KITTY_AUTOMAP);
    CHECK(event(0, KEY_FIRE));
    CHECK(event(1, 'f'));
    CHECK(event(1, KEY_FIRE));
    kitty_input_set_context(KITTY_GAME);
    CHECK(event(0, 'f'));
    CHECK(event(0, KEY_FIRE));
    CHECK(empty());

    feed("\033[100u\033[100;1:3u\033[D\033[1;1:3D");
    CHECK(event(1, KEY_STRAFE_R));
    CHECK(kitty_input_character() == 'd');
    CHECK(event(0, KEY_STRAFE_R));
    CHECK(event(1, KEY_LEFTARROW));
    CHECK(kitty_input_character() == KEY_LEFTARROW);
    CHECK(event(0, KEY_LEFTARROW));
}

static void test_text(void) {
    kitty_input_init();
    feed("\033[119u\033[119;1:3u\033[97u\033[97;1:3u");
    CHECK(event(1, KEY_UPARROW));
    kitty_input_set_context(KITTY_TEXT);
    CHECK(event(0, KEY_UPARROW));
    CHECK(event(1, 'a'));
    kitty_input_set_context(KITTY_GAME);
    CHECK(event(0, 'a'));
    CHECK(empty());

    /* A burst can already be queued when the editor becomes active. */
    feed("ee ");
    kitty_input_set_context(KITTY_TEXT);
    CHECK(event(1, 'e'));
    CHECK(event(0, 'e'));
    CHECK(event(1, 'e'));
    CHECK(event(1, ' '));
    now += 150;
    feed("");
    CHECK(event(0, 'e'));
    CHECK(event(0, ' '));
    CHECK(empty());

    kitty_input_set_context(KITTY_GAME);
    feed("www");
    CHECK(event(1, KEY_UPARROW));
    CHECK(empty());
    now += 150;
    feed("");
    CHECK(event(0, KEY_UPARROW));
    CHECK(empty());
}

static void test_jitter(void) {
    audio_jitter_t j = {.target_ms = JITTER_START_MS};
    for (int i = 0; i < 4 * JITTER_WINDOW; i++) jitter_observe(&j, 2, 0);
    CHECK(j.target_ms == 40);
    for (int i = 0; i < JITTER_WINDOW; i++) jitter_observe(&j, i < 5 ? 32 : 1, 0);
    CHECK(j.target_ms == 100);
    for (int i = 0; i < 10; i++) jitter_observe(&j, 15, 1);
    CHECK(j.target_ms == 160);
    for (int i = 0; i < 3 * JITTER_WINDOW; i++) jitter_observe(&j, 2, 0);
    CHECK(j.target_ms == 160);
    for (int i = 0; i < JITTER_WINDOW; i++) jitter_observe(&j, 2, 0);
    CHECK(j.target_ms == 140);
    CHECK(playback_step(40, 40) == 1);
    CHECK(playback_step(100, 40) == 1.005);
    CHECK(playback_step(20, 140) == 0.995);
}

static void test_pacing(void) {
    /* Each tick delivers an old frame, then a new one. The first may be
     * early or late. A duplicate must never spend the next deadline. */
    frame_pacer_t game = {0};
    for (unsigned tick = 0; tick < 350; tick++) {
        unsigned ms = 100 + (tick * 1000 + 34) / 35;
        frame_pacer_t duplicate = game;
        game_frame_due(&duplicate, ms, 35, 0);
        CHECK(game_frame_due(&game, ms + tick % 6, 35, 0));
        CHECK(!game_frame_due(&game, ms + 7, 35, 0));
    }

    /* A 35 Hz engine provides a draw opportunity every 28 or 29 ms. */
    for (unsigned int fps = 1; fps <= 35; fps++) {
        frame_pacer_t p = {0}, engine = {0};
        unsigned count = 0, drawn = 0;
        for (unsigned tick = 0; tick < 350; tick++) {
            unsigned ms = (tick * 1000 + 34) / 35;
            count += frame_due(&p, ms, fps, 0);
            drawn += game_frame_due(&engine, ms, fps, 0);
        }
        CHECK(count == fps * 10);
        CHECK(drawn == fps * 10);
        CHECK(frame_due(&p, 60000, fps, 0));
        CHECK(!frame_due(&p, 60001, fps, 0));
        CHECK(frame_due(&p, 60001, fps, 1));
        CHECK(!frame_due(&p, 60002, fps, 0));
    }
}

static void test_video_rate(void) {
    video_rate_t r = video_rate_init(35, 1, 0);
    kitty_gfx_interval_t slow = {.sent = 16, .dropped = 100, .encode_us = 16000, .write_us = 928000};
    kitty_gfx_interval_t normal = {.sent = 35, .dropped = 6, .encode_us = 42000, .write_us = 210000};
    kitty_gfx_interval_t idle = {.skipped = 500};
    kitty_gfx_interval_t blocked = {.dropped = 25};
    video_rate_observe(&r, &normal, 1);
    CHECK(r.fps == 35 && r.zlib_level == 1);
    kitty_gfx_interval_t busy = {.sent = 7, .dropped = 3, .encode_us = 7000, .write_us = 210000};
    video_rate_observe(&r, &busy, 0.25);
    CHECK(r.fps == 35 && r.zlib_level == 3);
    video_rate_observe(&r, &busy, 0.25);
    CHECK(r.fps < 35);
    r = video_rate_init(35, 1, 0);
    video_rate_observe(&r, &slow, 1);
    CHECK(r.fps < 17 && r.fps >= 12 && r.zlib_level == 3);
    int lower = r.fps;
    for (int i = 0; i < 5; ++i) video_rate_observe(&r, &idle, 1);
    CHECK(r.fps == lower);
    video_rate_observe(&r, &normal, 0.25);
    CHECK(r.fps == lower);
    video_rate_observe(&r, &normal, 0.5);
    CHECK(r.fps > lower);
    for (int i = 0; i < 12; ++i) video_rate_observe(&r, &normal, 1);
    CHECK(r.fps == 35);
    normal.write_us = 7000;
    video_rate_observe(&r, &normal, 1);
    CHECK(r.zlib_level == 1);

    /* A busy encoder shouldn't be asked to compress harder. */
    video_rate_observe(&r, &slow, 1);
    kitty_gfx_interval_t cpu = {.sent = 12, .encode_us = 240000, .write_us = 12000};
    video_rate_observe(&r, &cpu, 1);
    CHECK(r.zlib_level == 1);
    video_rate_observe(&r, &slow, 1);
    CHECK(r.zlib_level == 1);
    for (int i = 0; i < 8; ++i) video_rate_observe(&r, &blocked, 1);
    CHECK(r.fps == 4);
    kitty_gfx_interval_t recovered = {.sent = 4, .encode_us = 8000, .write_us = 4000};
    video_rate_observe(&r, &recovered, 1);
    CHECK(r.fps == 35 && r.zlib_level == 1);

    r = video_rate_init(2, 0, 0);
    video_rate_observe(&r, &blocked, 1);
    CHECK(r.fps == 2);
    for (int i = 0; i < 6; ++i) video_rate_observe(&r, &normal, 1);
    CHECK(r.fps == 2 && r.zlib_level == 0);
    r = video_rate_init(25, 0, 0);
    video_rate_observe(&r, &slow, 1);
    CHECK(r.fps < 25 && !r.zlib_level);

    /* A stall expires after one second. Polling does not consume the
     * telemetry counters, and retiming retains the half-frame deadline. */
    kitty_gfx_config_t cfg = {1, 1, 1, 0};
    kitty_gfx_renderer_t *gfx = kitty_gfx_create(&cfg);
    uint32_t pixel = 0;
    rex_tty_size_t sz = {80, 24, 0, 0};
    r = video_rate_init(35, 1, 0);
    frame_pacer_t p = {.next = 35500};
    writable = 0;
    CHECK(kitty_gfx_draw_frame(gfx, &pixel, &sz, 0) == 0);
    writable = 1;
    video_rate_poll(&r, 999, &p, gfx);
    CHECK(r.fps == 35);
    video_rate_poll(&r, 1000, &p, gfx);
    CHECK(r.fps == 17 && p.next == 17500);
    CHECK(kitty_gfx_take_interval(gfx).dropped == 1);
    video_rate_poll(&r, 2000, &p, gfx);
    CHECK(r.fps == 17);
    kitty_gfx_destroy(gfx);
}

static void test_resize(int halfblock) {
    kitty_gfx_config_t cfg = {2, 2, 1, halfblock};
    kitty_gfx_renderer_t *r = kitty_gfx_create(&cfg);
    const uint32_t pixels[] = {0, 23, 42, 100};
    rex_tty_size_t old = {80, 24, 0, 0}, resized = {120, 40, 0, 0};
    CHECK(kitty_gfx_draw_frame(r, pixels, &old, 0) == 1);
    CHECK(kitty_gfx_draw_frame(r, pixels, &old, 0) == 0);
    writable = 0;
    CHECK(kitty_gfx_draw_frame(r, pixels, &resized, 1) == 0);
    writable = 1;
    CHECK(kitty_gfx_draw_frame(r, pixels, &resized, 0) == 1);
    CHECK(strstr(wire, "\033[2J") != NULL);
    CHECK(strstr(wire, "\033[?2026l") != NULL);
    CHECK(kitty_gfx_get_stats(r).draw_rows == 40);
    CHECK(kitty_gfx_draw_frame(r, pixels, &resized, 0) == 0);
    kitty_gfx_interval_t iv = kitty_gfx_take_interval(r);
    CHECK(iv.sent == 2 && iv.skipped == 2 && iv.dropped == 1);
    uint32_t changed[] = {0xFF000000U, 23, 42, 100};
    CHECK(kitty_gfx_draw_frame(r, changed, &resized, 0) == 0);
    changed[3]++;
    writable = 0;
    CHECK(kitty_gfx_draw_frame(r, changed, &resized, 0) == 0);
    writable = 1;
    CHECK(kitty_gfx_draw_frame(r, pixels, &resized, 0) == 0);
    CHECK(kitty_gfx_draw_frame(r, changed, &resized, 0) == 1);
    CHECK(kitty_gfx_draw_frame(r, changed, &resized, 0) == 0);
    kitty_gfx_destroy(r);
}

int main(void) {
    if (pipe(fds) || fcntl(fds[0], F_SETFL, O_NONBLOCK)) return 1;
    test_keyboard();
    test_text();
    test_focus_loss();
    test_automap();
    test_pacing();
    test_video_rate();
    test_jitter();
    test_resize(0);
    test_resize(1);
    close(fds[0]);
    close(fds[1]);
    if (failures) return 1;
    puts("Core regression tests passed");
    return 0;
}
