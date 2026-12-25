/* A pipe and a manual clock let us split terminal input at every byte. */
#include "audio_playback.h"
#include "audio_inbox.h"
#include "doomkeys.h"
#include "frame_pacer.h"
#include "kitty_gfx.h"
#include "kitty_input.h"
#include "rex_tty.h"
#include "video_rate.h"

#include <fcntl.h>
#include <limits.h>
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
    CHECK(j.target_ms == 120);
    for (int i = 0; i < 16 * JITTER_WINDOW; i++) jitter_observe(&j, 2, 0);
    CHECK(j.target_ms == 40);
    jitter_observe(&j, -20, 0);
    CHECK(j.target_ms == 40);
    jitter_observe(&j, 32, 0);
    CHECK(j.target_ms == 100);
    jitter_observe(&j, 0, 1);
    CHECK(j.target_ms == 120);
    jitter_observe(&j, 110, 0);
    CHECK(j.target_ms == 160);
    jitter_observe(&j, 0, 1);
    CHECK(j.target_ms == 160);
    /* Finish the busy window. Only complete quiet windows count. */
    for (unsigned i = j.count; i < JITTER_WINDOW; i++) jitter_observe(&j, 2, 0);
    for (int i = 0; i < 4 * JITTER_WINDOW - 1; i++) jitter_observe(&j, 2, 0);
    CHECK(j.target_ms == 160);
    jitter_observe(&j, 2, 0);
    CHECK(j.target_ms == 140);
    CHECK(playback_step(40, 40) == 1);
    CHECK(playback_step(100, 40) == 1.005);
    CHECK(playback_step(20, 140) == 0.995);
}

static void test_playback(void) {
    audio_playback_t p = {0};
    int16_t audio[REX_AUDIO_CHUNK_FRAMES * REX_AUDIO_CHANNELS] = {1234, -4567};
    int16_t out[REX_AUDIO_CHUNK_FRAMES * REX_AUDIO_CHANNELS];

    /* Six packets can arrive in less than 120 ms. Do not spend them early. */
    playback_reset(&p, 0);
    for (int i = 0; i < 6; i++) playback_receive(&p, audio, 1000 + 20 * i);
    playback_render(&p, out, 1119);
    CHECK(!p.playing && out[0] == 0 && p.underruns == 0);
    playback_render(&p, out, 1120);
    CHECK(p.playing && out[0] == 1234 && out[1] == -4567);
    for (int i = 1; i <= 7; i++) playback_render(&p, out, 1120 + 20 * i);
    CHECK(!p.playing && p.underruns == 1 && out[0] == 0);
    playback_receive(&p, audio, 1280);
    CHECK(p.jitter.target_ms == 160);

    /* The next stream has its own estimates and must also fill the queue. */
    playback_reset(&p, 0);
    CHECK(p.buffered_frames == 0 && p.underruns == 1 && p.jitter.target_ms == 120);
    playback_receive(&p, audio, 3000);
    playback_render(&p, out, 3120);
    CHECK(!p.playing && out[0] == 0 && p.underruns == 1);

    /* Start promptly on a batch. A falling target must drain it without
     * dropping frames. Eleven packets fill the 220 ms safety limit. */
    for (int batch = 1; batch <= 11; batch++) {
        playback_reset(&p, 0);
        for (int i = 0; i < batch; i++) playback_receive(&p, audio, 0);
        for (int i = 0; i < 210; i++) {
            playback_render(&p, out, i * 20);
            if (batch + i == 7) CHECK(p.playing);
            playback_receive(&p, audio, (i + 1) * 20);
        }
        CHECK(p.overruns == 0 && p.underruns == 1 && p.jitter.target_ms == 100);
    }
    playback_reset(&p, 0);
    for (int i = 0; i < 12; i++) playback_receive(&p, audio, 0);
    CHECK(p.overruns == REX_AUDIO_CHUNK_FRAMES);
    CHECK(p.buffered_frames == 11 * REX_AUDIO_CHUNK_FRAMES);

    /* Fixed mode starts on fill alone and retains the overflow guard. */
    uint64_t dropped = p.overruns;
    playback_reset(&p, 20);
    playback_receive(&p, audio, 0);
    playback_render(&p, out, 0);
    CHECK(p.playing && out[0] == 1234 && out[1] == -4567);
    for (int i = 0; i < 5; i++) playback_receive(&p, audio, 200);
    CHECK(p.jitter.target_ms == 20 && p.buffered_frames == REX_AUDIO_CHUNK_FRAMES);
    CHECK(p.overruns - dropped == 4 * REX_AUDIO_CHUNK_FRAMES);
}

static void test_device_playback(void) {
    audio_inbox_t inbox = {0};
    audio_playback_t p = {0};
    int16_t pcm[REX_AUDIO_CHUNK_FRAMES * 2];
    int16_t out[2048 * 2 + 2];
    for (int i = 0; i < REX_AUDIO_CHUNK_FRAMES; i++) {
        pcm[2*i] = 8000;
        pcm[2*i+1] = -8000;
    }
    playback_reset(&p, 0);
    for (int i = 0; i < 9; i++) inbox_send(&inbox, pcm, i * 20);
    inbox_drain(&inbox, &p);
    CHECK(p.jitter.target_ms == 120 && p.last_packet_ms == 160);
    /* Try a sub-packet, a non-divisor, and a multi-packet device request.
     * Guard both ends, and check every channel in the requested region. */
    size_t sizes[] = {0, 1, 147, 235, 256, 512, 1024};
    for (size_t i = 0; i < sizeof(sizes)/sizeof(sizes[0]); i++) {
        size_t n = sizes[i];
        memset(out, 0, sizeof(out));
        out[0] = out[n*2+1] = 42;
        playback_render_frames(&p, out+1, n, 160);
        CHECK(out[0] == 42 && out[n*2+1] == 42);
        for (size_t j = 0; j < n; j++) CHECK(out[2*j+1] == 8000 && out[2*j+2] == -8000);
    }
    CHECK(p.playing && p.underruns == 0 && p.overruns == 0);

    /* A reconnect discards both buffered and in-flight samples, even if
     * the producer has already started queuing the new stream. */
    inbox_send(&inbox, pcm, 190);
    inbox_reset(&inbox);
    pcm[0] = 1234;
    inbox_send(&inbox, pcm, 1000);
    inbox_drain(&inbox, &p);
    CHECK(p.buffered_frames == REX_AUDIO_CHUNK_FRAMES && p.last_packet_ms == 1000);
    CHECK(p.ring[0] == 1234 && !p.playing && p.jitter.count == 0);
    memset(out, 1, sizeof(out));
    playback_render_frames(&p, out, 235, 1020);
    for (int j = 0; j < 235 * 2; j++) CHECK(out[j] == 0);
    CHECK(out[470] != 0 && p.underruns == 0);

    /* Leave one packet in hand for startup jitter. The pull at 150 ms
     * can begin partway through the 256-frame slice. */
    playback_reset(&p, 0);
    for (int i = 0; i < 7; i++) playback_receive(&p, pcm, i * 20);
    playback_render_frames(&p, out, 256, 130);
    CHECK(!p.playing && out[511] == 0);
    playback_receive(&p, pcm, 140);
    playback_render_frames(&p, out, 256, 150);
    CHECK(p.playing && out[34 * 2] == 0 && out[35 * 2] == 1234 && out[511] == -8000);

    /* Wrapping the counters must neither reorder packets nor overwrite
     * unread data when the producer fills the queue. */
    inbox.written = inbox.read = UINT_MAX - 2;
    playback_reset(&p, 500);
    for (unsigned i = 0; i <= AUDIO_INBOX_SLOTS; i++) {
        pcm[0] = (int16_t)i;
        inbox_send(&inbox, pcm, i * 20);
    }
    CHECK(inbox.dropped_frames == REX_AUDIO_CHUNK_FRAMES);
    inbox_drain(&inbox, &p);
    CHECK(p.last_packet_ms == (AUDIO_INBOX_SLOTS-1) * 20);
    CHECK(p.ring[0] == 0 && p.ring[REX_AUDIO_CHUNK_FRAMES*2] == 1);
    inbox_send(&inbox, pcm, 800);
    inbox_drain(&inbox, &p);
    CHECK(p.last_packet_ms == 800 && p.fixed_ms == 500);

    /* At 48 kHz two 235-frame pulls can precede the second packet. A
     * 2048-frame pull can accumulate five packets between reads. Neither
     * should lose samples on a steady link at the minimum manual target. */
    size_t pulls[] = {235, 2048};
    for (size_t k = 0; k < sizeof(pulls)/sizeof(pulls[0]); k++) {
        p = (audio_playback_t){0};
        playback_reset(&p, 20);
        double next_ms = 0;
        for (int i = 0; i < 1000; ++i) {
            playback_receive(&p, pcm, i * 20);
            while (next_ms < (i + 1) * 20) {
                playback_render_frames(&p, out, pulls[k], next_ms);
                next_ms += pulls[k] * 1000.0 / REX_AUDIO_RATE;
            }
        }
        CHECK(p.playing && p.underruns == 0 && p.overruns == 0);
    }
}

/* Real receiver and interpolation with a virtual device clock. Preserve
 * simultaneous arrivals, then append 40 s of evenly spaced packets. */
enum { CAPTURE_CHUNKS = 1500, CAPTURE_TRIALS = 5 };

static void replay_audio(const double *times, int phase, int stress, int device_frames) {
    audio_playback_t p = {0};
    audio_inbox_t inbox = {0};
    playback_reset(&p, 0);
    int16_t chunk[REX_AUDIO_CHUNK_FRAMES * REX_AUDIO_CHANNELS];
    int16_t out[1024 * REX_AUDIO_CHANNELS];
    for (size_t i = 0; i < sizeof(chunk) / sizeof(chunk[0]); i++) chunk[i] = 8192;
    int before = failures, played = 0;
    double callback = phase;
    int frames = device_frames ? device_frames : REX_AUDIO_CHUNK_FRAMES;
    uint64_t underruns = 0, drops = 0;
    double end = times[CAPTURE_CHUNKS - 1];
    for (int i = 0; i < CAPTURE_CHUNKS + 2000; i++) {
        double arrival = i < CAPTURE_CHUNKS ? times[i] : end + 20 * (i - CAPTURE_CHUNKS + 1);
        while (callback < arrival) {
            if (device_frames) inbox_drain(&inbox, &p);
            playback_render_frames(&p, out, frames, callback);
            if (out[0] == 8192 && out[frames * 2 - 1] == 8192) played += frames;
            callback += frames * 1000.0 / REX_AUDIO_RATE;
        }
        if (device_frames) inbox_send(&inbox, chunk, arrival);
        else playback_receive(&p, chunk, arrival);
        CHECK(p.jitter.target_ms >= 40 && p.jitter.target_ms <= 160);
        /* Packet-aligned playback has a 220 ms limit. A device reading
         * partial packets has one extra slot for a simultaneous burst. */
        size_t limit = 11 * REX_AUDIO_CHUNK_FRAMES;
        if (device_frames) {
            limit += REX_AUDIO_CHUNK_FRAMES;
            if (frames > REX_AUDIO_CHUNK_FRAMES)
                limit += (frames - 1) / REX_AUDIO_CHUNK_FRAMES * REX_AUDIO_CHUNK_FRAMES;
        }
        CHECK(p.buffered_frames <= limit);
        if (i == CAPTURE_CHUNKS - 1) {
            underruns = p.underruns;
            drops = p.overruns;
            if (stress) {
                /* Gaps up to 348 ms exceed the queue. Bound interruptions
                 * and limit discarded audio to 1.1 seconds across the run. */
                CHECK(played >= 28 * REX_AUDIO_RATE);
                CHECK(underruns <= 12);
                CHECK(drops <= 55 * REX_AUDIO_CHUNK_FRAMES);
            } else {
                CHECK(played * 1000.0 / REX_AUDIO_RATE >= end - 250);
                CHECK(underruns == 0 && drops == 0);
            }
        }
    }
    CHECK(p.underruns == underruns && p.overruns == drops && inbox.dropped_frames == 0);
    CHECK(p.jitter.target_ms == 40);
    CHECK(p.buffered_frames <= 4 * REX_AUDIO_CHUNK_FRAMES);
    if (failures != before) {
        fprintf(stderr, "Replay %.3f ms, phase %d ms, %d frames: %llu underruns, %llu dropped frames\n",
                end, phase, frames, (unsigned long long)underruns, (unsigned long long)drops);
    }
}

static void test_captured_audio(void) {
    FILE *file = fopen("tests/fixtures/pcm-arrivals.csv", "r");
    CHECK(file != NULL);
    if (!file) return;
    char line[128];
    CHECK(fgets(line, sizeof(line), file) && !strcmp(line, "trial_1_ms,trial_2_ms,trial_3_ms,stress_ms,reserve_ms\n"));
    double times[CAPTURE_TRIALS][CAPTURE_CHUNKS];
    for (int i = 0; i < CAPTURE_CHUNKS; i++) {
        if (!fgets(line, sizeof(line), file) ||
            sscanf(line, "%lf,%lf,%lf,%lf,%lf", &times[0][i], &times[1][i],
                   &times[2][i], &times[3][i], &times[4][i]) != CAPTURE_TRIALS) {
            CHECK(0 && "invalid audio timing fixture");
            fclose(file);
            return;
        }
    }
    CHECK(fgetc(file) == EOF);
    fclose(file);
    for (int t = 0; t < CAPTURE_TRIALS; t++) {
        for (int i = 0; i < CAPTURE_CHUNKS; i++) {
            double ms = times[t][i];
            if (!(ms <= 31000 && (i ? ms >= times[t][i - 1] : ms == 0))) {
                CHECK(0 && "invalid arrival time");
                return;
            }
        }
        for (int phase = 0; phase < 20; phase += 5) {
            replay_audio(times[t], phase, t == 3, 0);
            replay_audio(times[t], phase, t == 3, 256);
            replay_audio(times[t], phase, t == 3, 235);
        }
    }
    /* Some devices pull more than two packets at a time. Starting after
     * just six packets drains the ring before the seventh arrives. */
    replay_audio(times[0], 4, 0, 940);
    replay_audio(times[0], 37, 0, 1024);
    /* A late connection batches the first 100 ms of the first trace. */
    for (int i = 0; i < CAPTURE_CHUNKS; i++) {
        times[0][i] = times[0][i] < 100 ? 0 : times[0][i] - 100;
    }
    replay_audio(times[0], 0, 0, 0);
    replay_audio(times[0], 0, 0, 256);
}

/* A 500 ppm fast device can drain the last few frames before a late
 * packet catches up. Include the packet burst and connection phase. */
static void replay_fast_device(const double *times, int count, int phase) {
    audio_inbox_t inbox = {0};
    audio_playback_t p = {0};
    playback_reset(&p, 0);
    int16_t pcm[REX_AUDIO_CHUNK_FRAMES * 2], out[235 * 2];
    for (size_t i = 0; i < sizeof(pcm)/sizeof(pcm[0]); i++) pcm[i] = 8000;
    double period = 235000.0 / REX_AUDIO_RATE;
    double next = times[0] + phase * period / 20;
    for (int i = 0; i < count; i++) {
        while (next < times[i]) {
            inbox_drain(&inbox, &p);
            playback_render_frames(&p, out, 235, next);
            next += period * 0.9995;
        }
        inbox_send(&inbox, pcm, times[i]);
    }
    CHECK(p.playing && p.underruns == 0 && p.overruns == 0 && inbox.dropped_frames == 0);
}

/* A real 156 ms gap arrives before the rate controller has had time to
 * build a reserve. Sweep the device phase, including pulls that straddle
 * the end of the gap by less than one frame. */
static void test_device_startup(void) {
    FILE *file = fopen("tests/fixtures/pcm-startup.csv", "r");
    CHECK(file != NULL);
    if (!file) return;
    char line[64];
    CHECK(fgets(line, sizeof(line), file) && !strcmp(line, "arrival_ms\n"));
    double times[160];
    for (int i = 0; i < 160; i++) {
        if (fscanf(file, "%lf", &times[i]) != 1 ||
            !(times[i] <= 3300 && (i ? times[i] >= times[i-1] : times[i] == 0))) {
            CHECK(0 && "invalid startup timing fixture");
            fclose(file);
            return;
        }
    }
    fclose(file);
    /* Joining on packet 3 exhausted the reserve. Joining on packet 6
     * discarded frames when the queued packets arrived together. */
    replay_fast_device(times + 3, 157, 0);
    replay_fast_device(times + 6, 154, 0);
    /* A separate capture with two stalls in the same second. */
    const double gaps[] = {
        0.000, 11.244, 39.711, 57.786, 75.973, 93.112, 112.317,
        138.121, 154.168, 189.941, 191.317, 224.164, 236.692, 260.392,
        277.609, 375.631, 375.631, 387.842, 387.842, 387.842, 398.125,
        412.267, 439.399, 452.864, 471.392, 503.324, 516.599, 542.651,
        547.588, 569.996, 596.064, 610.453, 636.690, 657.384, 667.190,
        721.430, 756.298, 772.500, 909.165, 909.165, 909.165, 909.225,
    };
    replay_fast_device(gaps, sizeof(gaps)/sizeof(gaps[0]), 8);
    int16_t pcm[REX_AUDIO_CHUNK_FRAMES * 2], out[2048 * 2];
    for (size_t i = 0; i < sizeof(pcm)/sizeof(pcm[0]); i++) pcm[i] = 8000;
    int sizes[] = {235, 256, 512, 940, 1024, 2048};
    for (size_t k = 0; k < sizeof(sizes)/sizeof(sizes[0]); k++) {
        int frames = sizes[k];
        double period = frames * 1000.0 / REX_AUDIO_RATE;
        for (int phase = 0; phase < 20; phase++) {
            audio_inbox_t inbox = {0};
            audio_playback_t p = {0};
            playback_reset(&p, 0);
            double next = phase * period / 20;
            for (int i = 0; i < 160; i++) {
                while (next < times[i]) {
                    inbox_drain(&inbox, &p);
                    playback_render_frames(&p, out, frames, next);
                    if (next >= 250) CHECK(out[0] == 8000 && out[frames*2-1] == 8000);
                    next += period;
                }
                inbox_send(&inbox, pcm, times[i]);
            }
            CHECK(p.underruns == 0 && p.overruns == 0 && inbox.dropped_frames == 0);
        }
    }
}

static void test_device_bursts(void) {
    /* First 15 arrivals on a second Rex connection. Four packets catch
     * up together at 165.820 ms. A 512-frame read then needs
     * two whole packets of headroom before the next callback. */
    const double times[] = {0, 9.673, 34.523, 56.926, 153.555, 165.820, 165.820,
                            165.820, 165.820, 184.016, 200.696, 215.082, 234.628,
                            263.643, 271.599};
    audio_playback_t p = {0};
    playback_reset(&p, 0);
    int16_t pcm[REX_AUDIO_CHUNK_FRAMES * 2], out[4096 * 2];
    for (size_t i = 0; i < sizeof(pcm)/sizeof(pcm[0]); ++i) pcm[i] = 8000;
    size_t j = 0;
    for (int i = 0; i <= 12; i++) {
        double now = i * 512000.0 / REX_AUDIO_RATE;
        while (j < sizeof(times)/sizeof(times[0]) && times[j] <= now) {
            playback_receive(&p, pcm, times[j]);
            ++j;
        }
        playback_render_frames(&p, out, 512, now);
    }
    CHECK(out[0] == 8000 && p.underruns == 0 && p.overruns == 0);

    /* A startup slice can be larger than the reserve. Only the part
     * after the silence prefix has to be available for playback. */
    playback_reset(&p, 0);
    for (int i = 0; i < 9; ++i) playback_receive(&p, pcm, i * 20);
    playback_render_frames(&p, out, 4096, 180);
    CHECK(out[0] == 0 && out[8191] == 8000 && p.playing);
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
    test_playback();
    test_device_playback();
    test_captured_audio();
    test_device_startup();
    test_device_bursts();
    test_resize(0);
    test_resize(1);
    close(fds[0]);
    close(fds[1]);
    if (failures) return 1;
    puts("Core regression tests passed");
    return 0;
}
