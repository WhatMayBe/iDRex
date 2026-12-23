#include <AudioToolbox/AudioToolbox.h>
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

#define SAMPLE_RATE      22050
#define CHANNELS         2
#define BYTES_PER_FRAME  (CHANNELS * 2)
#define CHUNK_FRAMES     441
#define CHUNK_BYTES      (CHUNK_FRAMES * BYTES_PER_FRAME) /* 1,764 B = 20 ms */
#define NUM_AQ_BUFFERS   3
#define RING_CAP_FRAMES  (SAMPLE_RATE * 1) /* 1 second safety ring buffer */
#define MAX_JIT_SAMPLES  4096

static volatile sig_atomic_t g_stop = 0;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static int16_t g_ring[RING_CAP_FRAMES * CHANNELS];
static size_t g_read_idx = 0;
static size_t g_write_idx = 0;
static size_t g_buffered_frames = 0;

static size_t g_target_frames = (SAMPLE_RATE * 70) / 1000;
static size_t g_max_frames = (SAMPLE_RATE * 130) / 1000;
static int g_playing = 0;

static uint64_t g_underruns = 0;
static uint64_t g_overruns = 0;
static uint64_t g_chunks_rx = 0;
static uint64_t g_non_silent_chunks = 0;
static uint64_t g_bytes_rx = 0;

static double g_jit_samples[MAX_JIT_SAMPLES];
static size_t g_jit_count = 0;

static void handle_sig(int sig) {
    (void)sig;
    g_stop = 1;
}

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static int cmp_double(const void *a, const void *b) {
    double da = *(const double *)a;
    double db = *(const double *)b;
    return (da > db) - (da < db);
}

static double percentile(double *arr, size_t n, double p) {
    if (n == 0) return 0.0;
    size_t idx = (size_t)((double)(n - 1) * p);
    return arr[idx];
}

static void ring_push(const int16_t *pcm, size_t frames) {
    pthread_mutex_lock(&g_lock);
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
    int16_t *dst = (int16_t *)buf->mAudioData;
    size_t want_frames = CHUNK_FRAMES;

    pthread_mutex_lock(&g_lock);
    if (!g_playing) {
        if (g_buffered_frames >= g_target_frames) {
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
        for (size_t i = 0; i < want_frames; i++) {
            dst[i * 2]     = g_ring[g_read_idx * 2];
            dst[i * 2 + 1] = g_ring[g_read_idx * 2 + 1];
            g_read_idx = (g_read_idx + 1) % RING_CAP_FRAMES;
        }
        g_buffered_frames -= want_frames;
    }
    pthread_mutex_unlock(&g_lock);

    buf->mAudioDataByteSize = (UInt32)(want_frames * BYTES_PER_FRAME);
    if (!g_stop) AudioQueueEnqueueBuffer(aq, buf, 0, NULL);
}

static int connect_tcp(const char *host, int port) {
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
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) {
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

static int read_exact(int fd, uint8_t *buf, size_t len) {
    size_t got = 0;
    while (got < len && !g_stop) {
        ssize_t n = recv(fd, buf + got, len - got, 0);
        if (n > 0) got += (size_t)n;
        else if (n == 0) return 0;
        else if (errno == EINTR) continue;
        else return -1;
    }
    return (got == len) ? 1 : 0;
}

static void print_usage(const char *prog) {
    fprintf(
        stderr,
        "Usage: %s [--host HOST] [--port PORT] [--buffer-ms MS] [--duration SECS]\n"
        "       [--exit-on-eof] [--connect-timeout SECS] [--no-output]\n",
        prog
    );
}

static AudioQueueRef start_coreaudio(int *no_output_ptr) {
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
    if (st != noErr) {
        fprintf(stderr, "idrex_audio: AudioQueueNewOutput failed (%d); falling back to --no-output\n", (int)st);
        *no_output_ptr = 1;
        return NULL;
    }
    for (int i = 0; i < NUM_AQ_BUFFERS; i++) {
        AudioQueueBufferRef abuf = NULL;
        if (AudioQueueAllocateBuffer(aq, CHUNK_BYTES, &abuf) == noErr && abuf) {
            memset(abuf->mAudioData, 0, CHUNK_BYTES);
            abuf->mAudioDataByteSize = CHUNK_BYTES;
            AudioQueueEnqueueBuffer(aq, abuf, 0, NULL);
        }
    }
    AudioQueueStart(aq, NULL);
    return aq;
}

int main(int argc, char **argv) {
    const char *host = "127.0.0.1";
    int port = 1993;
    int buffer_ms = 70;
    double duration_s = 0.0;
    double connect_timeout_s = 0.0;
    int connect_timeout_set = 0;
    int exit_on_eof = 0;
    int no_output = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--host") == 0 && i + 1 < argc) {
            host = argv[++i];
        } else if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            port = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--buffer-ms") == 0 && i + 1 < argc) {
            buffer_ms = atoi(argv[++i]);
            if (buffer_ms < 20) buffer_ms = 20;
            if (buffer_ms > 500) buffer_ms = 500;
        } else if (strcmp(argv[i], "--duration") == 0 && i + 1 < argc) {
            duration_s = atof(argv[++i]);
        } else if (strcmp(argv[i], "--connect-timeout") == 0 && i + 1 < argc) {
            connect_timeout_s = atof(argv[++i]);
            if (connect_timeout_s < 0.0) connect_timeout_s = 0.0;
            connect_timeout_set = 1;
        } else if (strcmp(argv[i], "--exit-on-eof") == 0) {
            exit_on_eof = 1;
        } else if (strcmp(argv[i], "--no-output") == 0) {
            no_output = 1;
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

    g_target_frames = (size_t)((SAMPLE_RATE * buffer_ms) / 1000);
    g_max_frames = g_target_frames + (size_t)((SAMPLE_RATE * 60) / 1000);

    AudioQueueRef aq = NULL;

    fprintf(stderr, "[idrex_audio] target=%s:%d buffer=%dms output=%s exit_on_eof=%d\n",
            host, port, buffer_ms, no_output ? "none" : "coreaudio", exit_on_eof);

    double start_ms = now_ms();
    double last_report_ms = start_ms;
    double last_pkt_ms = 0.0;
    uint8_t chunk[CHUNK_BYTES];

    int fd = -1;
    int ever_received = 0;
    while (!g_stop) {
        double now = now_ms();
        if (duration_s > 0.0 && (now - start_ms) >= duration_s * 1000.0) break;

        if (fd < 0) {
            if (connect_timeout_s > 0.0 && !ever_received &&
                (now - start_ms) >= connect_timeout_s * 1000.0) {
                break;
            }
            fd = connect_tcp(host, port);
            if (fd < 0) {
                usleep(100000);
                continue;
            }
            if (exit_on_eof) {
                struct timeval tv = { .tv_sec = 5, .tv_usec = 0 };
                setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            }
            last_pkt_ms = 0.0;
        }

        int rc = read_exact(fd, chunk, sizeof(chunk));
        if (rc <= 0) {
            close(fd);
            fd = -1;
            if (exit_on_eof && ever_received) {
                break;
            }
            if (connect_timeout_s > 0.0 &&
                (now_ms() - start_ms) >= connect_timeout_s * 1000.0) {
                break;
            }
            usleep(100000);
            continue;
        }

        ever_received = 1;
        if (!no_output && !aq) {
            aq = start_coreaudio(&no_output);
        }

        double rx_ms = now_ms();
        if (last_pkt_ms > 0.0 && g_jit_count < MAX_JIT_SAMPLES) {
            double dt = rx_ms - last_pkt_ms;
            double j = dt - 20.0;
            if (j < 0.0) j = -j;
            g_jit_samples[g_jit_count++] = j;
        }
        last_pkt_ms = rx_ms;

        const int16_t *pcm = (const int16_t *)chunk;
        int non_silent = 0;
        for (size_t i = 0; i < CHUNK_FRAMES * CHANNELS; i++) {
            if (pcm[i] != 0) { non_silent = 1; break; }
        }
        g_chunks_rx++;
        if (non_silent) g_non_silent_chunks++;
        g_bytes_rx += sizeof(chunk);

        if (!no_output) {
            ring_push(pcm, CHUNK_FRAMES);
        }

        if (rx_ms - last_report_ms >= 1000.0) {
            double buf_ms;
            pthread_mutex_lock(&g_lock);
            buf_ms = (double)g_buffered_frames * 1000.0 / (double)SAMPLE_RATE;
            uint64_t ur = g_underruns;
            uint64_t ov = g_overruns;
            pthread_mutex_unlock(&g_lock);

            fprintf(stderr,
                    "[idrex_audio] chunks=%llu buf=%.1fms ur=%llu ov=%llu ns=%.1f%%\n",
                    (unsigned long long)g_chunks_rx,
                    buf_ms,
                    (unsigned long long)ur,
                    (unsigned long long)ov,
                    g_chunks_rx ? (100.0 * (double)g_non_silent_chunks / (double)g_chunks_rx) : 0.0);
            last_report_ms = rx_ms;
        }
    }

    double elapsed_s = (now_ms() - start_ms) / 1000.0;
    if (elapsed_s < 0.001) elapsed_s = 0.001;
    qsort(g_jit_samples, g_jit_count, sizeof(double), cmp_double);

    fprintf(stderr,
            "[idrex_audio] SUMMARY elapsed=%.2fs chunks=%llu kbps=%.1f "
            "jitter_p50=%.2fms jitter_p95=%.2fms jitter_max=%.2fms "
            "underruns=%llu overruns=%llu non_silent=%.1f%%\n",
            elapsed_s,
            (unsigned long long)g_chunks_rx,
            ((double)g_bytes_rx / 1024.0) / elapsed_s,
            percentile(g_jit_samples, g_jit_count, 0.50),
            percentile(g_jit_samples, g_jit_count, 0.95),
            percentile(g_jit_samples, g_jit_count, 1.00),
            (unsigned long long)g_underruns,
            (unsigned long long)g_overruns,
            g_chunks_rx ? (100.0 * (double)g_non_silent_chunks / (double)g_chunks_rx) : 0.0);

    if (fd >= 0) close(fd);
    if (aq) {
        AudioQueueStop(aq, true);
        AudioQueueDispose(aq, true);
    }
    return 0;
}
