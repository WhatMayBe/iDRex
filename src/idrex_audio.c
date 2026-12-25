#include "audio_jitter.h"
#include "rex_sound.h"
#include "rex_args.h"

#include <AudioToolbox/AudioToolbox.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <stdatomic.h>
#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define SAMPLE_RATE      REX_AUDIO_RATE
#define CHANNELS         REX_AUDIO_CHANNELS
#define BYTES_PER_FRAME  (CHANNELS * 2)
#define CHUNK_FRAMES     REX_AUDIO_CHUNK_FRAMES
#define CHUNK_BYTES      (CHUNK_FRAMES * BYTES_PER_FRAME) /* 1,764 B = 20 ms */
#define NUM_AQ_BUFFERS   3
#define RING_CAP_FRAMES  (SAMPLE_RATE * 1) /* 1 second safety ring buffer */
#define MAX_JIT_SAMPLES  4096

static _Atomic int g_stop;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static int16_t g_ring[RING_CAP_FRAMES * CHANNELS];
static size_t g_read_idx = 0;
static size_t g_write_idx = 0;
static size_t g_buffered_frames = 0;

static size_t g_target_frames;
static size_t g_max_frames;
static double g_fraction;
static int g_playing = 0;

static uint64_t g_underruns = 0;
static uint64_t g_overruns = 0;
static uint64_t g_chunks_rx = 0;
static uint64_t g_non_silent_chunks = 0;
static uint64_t g_bytes_rx = 0;

static double g_jit_samples[MAX_JIT_SAMPLES];
static size_t g_jit_count = 0, g_jit_write = 0;

static void handle_sig(int sig) {
    (void)sig;
    g_stop = 1;
}

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static void reset_ring(void) {
    pthread_mutex_lock(&g_lock);
    g_read_idx = g_write_idx = g_buffered_frames = 0;
    g_fraction = 0;
    g_playing = 0;
    pthread_mutex_unlock(&g_lock);
}

static double percentile(double *arr, size_t n, double p) {
    if (n == 0) return 0.0;
    size_t idx = (size_t)((double)(n - 1) * p);
    return arr[idx];
}

static void ring_push(const int16_t *pcm, size_t frames, int target_ms) {
    pthread_mutex_lock(&g_lock);
    g_target_frames = (size_t)(SAMPLE_RATE * target_ms / 1000);
    g_max_frames = g_target_frames + SAMPLE_RATE * 60 / 1000;
    for (size_t i = 0; i < frames; i++) {
        g_ring[g_write_idx * 2]     = pcm[i * 2];
        g_ring[g_write_idx * 2 + 1] = pcm[i * 2 + 1];
        g_write_idx = (g_write_idx + 1) % RING_CAP_FRAMES;
        if (g_buffered_frames < RING_CAP_FRAMES) {
            g_buffered_frames++;
        } else {
            g_read_idx = (g_read_idx + 1) % RING_CAP_FRAMES;
            g_overruns++;
        }
    }
    if (g_buffered_frames > g_max_frames) {
        size_t drop = g_buffered_frames - g_target_frames;
        g_read_idx = (g_read_idx + drop) % RING_CAP_FRAMES;
        g_buffered_frames -= drop;
        g_overruns += (uint64_t)drop;
    }
    pthread_mutex_unlock(&g_lock);
}

static void aq_output_cb(void *userdata, AudioQueueRef aq, AudioQueueBufferRef buf) {
    (void)userdata;
    /* AudioQueueStop can return pending buffers after playback has ended. */
    if (g_stop) return;
    int16_t *dst = (int16_t *)buf->mAudioData;
    size_t want_frames = CHUNK_FRAMES;

    pthread_mutex_lock(&g_lock);
    if (!g_playing) {
        if (g_target_frames && g_buffered_frames >= g_target_frames) {
            g_playing = 1;
        } else {
            memset(dst, 0, want_frames * BYTES_PER_FRAME);
            pthread_mutex_unlock(&g_lock);
            buf->mAudioDataByteSize = (UInt32)(want_frames * BYTES_PER_FRAME);
            if (!g_stop) AudioQueueEnqueueBuffer(aq, buf, 0, NULL);
            return;
        }
    }

    if (g_buffered_frames < want_frames) {
        g_playing = 0;
        g_underruns++;
        memset(dst, 0, want_frames * BYTES_PER_FRAME);
    } else {
        double step = playback_step(g_buffered_frames * 1000.0 / SAMPLE_RATE,
                                    g_target_frames * 1000.0 / SAMPLE_RATE);
        for (size_t i = 0; i < want_frames; i++) {
            size_t next = g_buffered_frames > 1 ? (g_read_idx + 1) % RING_CAP_FRAMES : g_read_idx;
            for (size_t ch = 0; ch < CHANNELS; ch++) {
                int a = g_ring[g_read_idx * CHANNELS + ch];
                int b = g_ring[next * CHANNELS + ch];
                dst[i * CHANNELS + ch] = (int16_t)(a + (b - a) * g_fraction);
            }
            g_fraction += step;
            size_t consumed = (size_t)g_fraction;
            g_fraction -= consumed;
            g_read_idx = (g_read_idx + consumed) % RING_CAP_FRAMES;
            g_buffered_frames -= consumed;
        }
    }
    pthread_mutex_unlock(&g_lock);

    buf->mAudioDataByteSize = (UInt32)(want_frames * BYTES_PER_FRAME);
    if (!g_stop) AudioQueueEnqueueBuffer(aq, buf, 0, NULL);
}

/* All waits use monotonic deadlines. Poll periodically even for unlimited
 * sessions so a signal handled on a different thread stops this one too. */
static int wait_socket(int fd, short events, double deadline) {
    while (!g_stop) {
        double left = deadline - now_ms();
        if (left <= 0) return 0;
        struct pollfd pfd = {.fd = fd, .events = events};
        int rc = poll(&pfd, 1, left > 100 ? 100 : (int)ceil(left));
        if (rc > 0) return 1;
        if (rc < 0 && errno != EINTR) return 0;
    }
    return 0;
}

static int connect_tcp(const char *host, int port, double deadline) {
    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%d", port);

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo *res = NULL;
    if (getaddrinfo(host, port_str, &hints, &res) != 0) return -1;

    int fd = -1;
    for (struct addrinfo *ai = res; ai != NULL; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
        int flags = fcntl(fd, F_GETFL, 0);
        if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
            close(fd);
            fd = -1;
            continue;
        }
        int rc = connect(fd, ai->ai_addr, ai->ai_addrlen);
        if (rc < 0 && errno == EINPROGRESS && wait_socket(fd, POLLOUT, deadline)) {
            int err;
            socklen_t size = sizeof(err);
            rc = getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &size) == 0 && !err ? 0 : -1;
        }
        if (rc == 0 && !g_stop) {
            int one = 1;
            setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
            break;
        }
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    return fd;
}

static int read_exact(int fd, uint8_t *buf, size_t len, double deadline) {
    size_t got = 0;
    while (got < len && !g_stop) {
        ssize_t n = recv(fd, buf + got, len - got, 0);
        if (n > 0) got += (size_t)n;
        else if (n == 0) return 0;
        else if (errno == EINTR) continue;
        else if ((errno == EAGAIN || errno == EWOULDBLOCK) && wait_socket(fd, POLLIN, deadline)) continue;
        else return -1;
    }
    return (got == len) ? 1 : 0;
}

static void print_usage(const char *prog) {
    fprintf(
        stderr,
        "idrex_audio %s\n"
        "Usage: %s [--version] [--host HOST] [--port PORT] [--buffer-ms MS] [--duration SECS]\n"
        "       [--exit-on-eof] [--connect-timeout SECS] [--no-output]\n",
        IDREX_VERSION, prog
    );
}

static AudioQueueRef prepare_coreaudio(void) {
    AudioStreamBasicDescription fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.mSampleRate = SAMPLE_RATE;
    fmt.mFormatID = kAudioFormatLinearPCM;
    fmt.mFormatFlags = kLinearPCMFormatFlagIsSignedInteger | kLinearPCMFormatFlagIsPacked;
    fmt.mFramesPerPacket = 1;
    fmt.mChannelsPerFrame = CHANNELS;
    fmt.mBitsPerChannel = 16;
    fmt.mBytesPerFrame = BYTES_PER_FRAME;
    fmt.mBytesPerPacket = BYTES_PER_FRAME;

    AudioQueueRef aq = NULL;
    OSStatus st = AudioQueueNewOutput(&fmt, aq_output_cb, NULL, NULL, NULL, 0, &aq);
    if (st != noErr) goto fail;
    for (int i = 0; i < NUM_AQ_BUFFERS; i++) {
        AudioQueueBufferRef abuf = NULL;
        st = AudioQueueAllocateBuffer(aq, CHUNK_BYTES, &abuf);
        if (st != noErr) goto fail;
        memset(abuf->mAudioData, 0, CHUNK_BYTES);
        abuf->mAudioDataByteSize = CHUNK_BYTES;
        st = AudioQueueEnqueueBuffer(aq, abuf, 0, NULL);
        if (st != noErr) goto fail;
    }
    return aq;
fail:
    fprintf(stderr, "idrex_audio: cannot prepare CoreAudio output (%d)\n", (int)st);
    if (aq) AudioQueueDispose(aq, true);
    return NULL;
}

int main(int argc, char **argv) {
    const char *host = "127.0.0.1";
    int port = 1993;
    int buffer_ms = 0; /* zero internally means adaptive */
    double duration_s = 0.0;
    double connect_timeout_s = 0.0;
    int connect_timeout_set = 0;
    int exit_on_eof = 0;
    int no_output = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--host") == 0 && i + 1 < argc) {
            host = argv[++i];
        } else if (strcmp(argv[i], "--port") == 0) {
            if (!rex_int_arg("--port", argv[++i], 1, 65535, &port)) return 1;
        } else if (strcmp(argv[i], "--buffer-ms") == 0) {
            if (!rex_int_arg("--buffer-ms", argv[++i], 20, 500, &buffer_ms)) return 1;
        } else if (strcmp(argv[i], "--duration") == 0) {
            if (!rex_seconds_arg("--duration", argv[++i], &duration_s)) return 1;
        } else if (strcmp(argv[i], "--connect-timeout") == 0) {
            if (!rex_seconds_arg("--connect-timeout", argv[++i], &connect_timeout_s)) return 1;
            connect_timeout_set = 1;
        } else if (strcmp(argv[i], "--exit-on-eof") == 0) {
            exit_on_eof = 1;
        } else if (strcmp(argv[i], "--no-output") == 0) {
            no_output = 1;
        } else if (strcmp(argv[i], "--version") == 0) {
            printf("idrex_audio %s\n", IDREX_VERSION);
            return 0;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage(argv[0]);
            return 0;
        } else {
            print_usage(argv[0]);
            return 1;
        }
    }

    if (exit_on_eof && !connect_timeout_set) {
        connect_timeout_s = 15.0;
    }

    signal(SIGINT, handle_sig);
    signal(SIGTERM, handle_sig);
    signal(SIGHUP, handle_sig);
    signal(SIGPIPE, SIG_IGN);

    audio_jitter_t jitter = {.target_ms = buffer_ms ? buffer_ms : JITTER_START_MS};

    fprintf(stderr, "[idrex_audio] target=%s:%d buffer=%dms adaptive=%d output=%s exit_on_eof=%d\n",
            host, port, jitter.target_ms, !buffer_ms, no_output ? "none" : "coreaudio", exit_on_eof);

    /* Allocate the device queue before the server starts sending. Preparing
     * it on the first packet can take longer than the entire jitter buffer.
     * Wait for real data before starting playback. */
    AudioQueueRef aq = no_output ? NULL : prepare_coreaudio();
    if (!no_output && !aq) return 1;

    double start_ms = now_ms();
    double last_report_ms = start_ms;
    double last_pkt_ms = 0.0;
    int16_t chunk[CHUNK_FRAMES * CHANNELS];

    int fd = -1;
    double end = duration_s > 0 ? start_ms + duration_s * 1000 : INFINITY;
    double timeout = connect_timeout_s > 0 ? connect_timeout_s * 1000 : INFINITY;
    double connect_by = start_ms + timeout;
    unsigned reconnects = 0;
    uint64_t last_underruns = 0;
    int result = 0;
    while (!g_stop && now_ms() < end) {
        if (!last_pkt_ms && now_ms() >= connect_by) {
            fprintf(stderr, "idrex_audio: timed out waiting for a complete audio packet\n");
            result = 1;
            break;
        }
        if (fd < 0) {
            fd = connect_tcp(host, port, fmin(end, fmin(connect_by, now_ms() + 2000)));
            if (fd < 0) {
                wait_socket(-1, 0, fmin(end, fmin(connect_by, now_ms() + 100)));
                continue;
            }
        }

        double deadline = fmin(end, now_ms() + 5000);
        if (!last_pkt_ms) deadline = fmin(deadline, connect_by);
        int rc = read_exact(fd, (uint8_t *)chunk, sizeof(chunk), deadline);
        if (rc <= 0) {
            close(fd);
            fd = -1;
            if (g_stop || now_ms() >= end) break;
            if (last_pkt_ms) {
                if (exit_on_eof) {
                    if (rc < 0) result = 1;
                    break;
                }
                last_pkt_ms = 0;
                connect_by = now_ms() + timeout;
                reset_ring();
                jitter.count = jitter.calm = 0;
            }
            wait_socket(-1, 0, fmin(end, fmin(connect_by, now_ms() + 100)));
            continue;
        }

        double rx_ms = now_ms();
        if (!last_pkt_ms && g_chunks_rx) reconnects++;
        if (last_pkt_ms > 0.0) {
            double j = fabs(rx_ms - last_pkt_ms - 20.0);
            g_jit_samples[g_jit_write] = j;
            g_jit_write = (g_jit_write + 1) % MAX_JIT_SAMPLES;
            if (g_jit_count < MAX_JIT_SAMPLES) g_jit_count++;
            if (!buffer_ms) {
                pthread_mutex_lock(&g_lock);
                uint64_t ur = g_underruns;
                pthread_mutex_unlock(&g_lock);
                jitter_observe(&jitter, j, ur > last_underruns);
                last_underruns = ur;
            }
        }
        last_pkt_ms = rx_ms;
        if (aq && !g_chunks_rx) {
            OSStatus st = AudioQueueStart(aq, NULL);
            if (st != noErr) {
                fprintf(stderr, "idrex_audio: cannot start CoreAudio output (%d)\n", (int)st);
                result = 1;
                break;
            }
        }

        const int16_t *pcm = chunk;
        int non_silent = 0;
        for (size_t i = 0; i < CHUNK_FRAMES * CHANNELS; i++) {
            if (pcm[i] != 0) { non_silent = 1; break; }
        }
        g_chunks_rx++;
        if (non_silent) g_non_silent_chunks++;
        g_bytes_rx += sizeof(chunk);

        if (!no_output) {
            ring_push(pcm, CHUNK_FRAMES, jitter.target_ms);
        }

        if (rx_ms - last_report_ms >= 1000.0) {
            double buf_ms;
            pthread_mutex_lock(&g_lock);
            buf_ms = (double)g_buffered_frames * 1000.0 / (double)SAMPLE_RATE;
            uint64_t ur = g_underruns;
            uint64_t ov = g_overruns;
            pthread_mutex_unlock(&g_lock);

            fprintf(stderr,
                    "[idrex_audio] chunks=%llu buf=%.1fms target=%dms ur=%llu ov=%llu ns=%.1f%%\n",
                    (unsigned long long)g_chunks_rx,
                    buf_ms, jitter.target_ms,
                    (unsigned long long)ur,
                    (unsigned long long)ov,
                    g_chunks_rx ? (100.0 * (double)g_non_silent_chunks / (double)g_chunks_rx) : 0.0);
            last_report_ms = rx_ms;
        }
    }

    if (fd >= 0) close(fd);
    if (aq) {
        g_stop = 1;
        AudioQueueStop(aq, true);
        AudioQueueDispose(aq, true);
    }
    double elapsed_s = (now_ms() - start_ms) / 1000.0;
    if (elapsed_s < 0.001) elapsed_s = 0.001;
    qsort(g_jit_samples, g_jit_count, sizeof(double), jitter_compare);

    fprintf(stderr,
            "[idrex_audio] SUMMARY elapsed=%.2fs chunks=%llu reconnects=%u target=%dms KiB/s=%.1f "
            "jitter_p50=%.2fms jitter_p95=%.2fms jitter_max=%.2fms "
            "underruns=%llu overruns=%llu non_silent=%.1f%%\n",
            elapsed_s,
            (unsigned long long)g_chunks_rx,
            reconnects, jitter.target_ms,
            ((double)g_bytes_rx / 1024.0) / elapsed_s,
            percentile(g_jit_samples, g_jit_count, 0.50),
            percentile(g_jit_samples, g_jit_count, 0.95),
            percentile(g_jit_samples, g_jit_count, 1.00),
            (unsigned long long)g_underruns,
            (unsigned long long)g_overruns,
            g_chunks_rx ? (100.0 * (double)g_non_silent_chunks / (double)g_chunks_rx) : 0.0);

    return result;
}
