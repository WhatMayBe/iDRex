#include "audio_inbox.h"
#include "rex_args.h"

#include <AudioToolbox/AudioToolbox.h>
#include <AudioUnit/AudioUnit.h>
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
#define CHUNK_BYTES      REX_AUDIO_CHUNK_BYTES
#define NUM_AQ_BUFFERS   3
#define MAX_JIT_SAMPLES  4096

static _Atomic int g_stop;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static audio_playback_t g_audio;
/* In AudioUnit mode only the render thread touches the playback state.
 * The network thread supplies packets and reads diagnostic snapshots. */
static audio_inbox_t g_inbox;
static atomic_uint g_render_frames, g_render_target;
static atomic_ullong g_render_underruns, g_render_overruns;
_Static_assert(ATOMIC_INT_LOCK_FREE == 2 && ATOMIC_LLONG_LOCK_FREE == 2,
               "The output callback requires lock-free counters");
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

static int jitter_compare(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static double percentile(double *arr, size_t n, double p) {
    if (n == 0) return 0.0;
    size_t idx = (size_t)((double)(n - 1) * p);
    return arr[idx];
}

static void aq_output_cb(void *userdata, AudioQueueRef aq, AudioQueueBufferRef buf) {
    (void)userdata;
    /* AudioQueueStop can return pending buffers after playback has ended. */
    if (g_stop) return;
    pthread_mutex_lock(&g_lock);
    playback_render(&g_audio, buf->mAudioData, now_ms());
    pthread_mutex_unlock(&g_lock);

    buf->mAudioDataByteSize = CHUNK_BYTES;
    if (!g_stop) AudioQueueEnqueueBuffer(aq, buf, 0, NULL);
}

static OSStatus render_output(void *context, AudioUnitRenderActionFlags *flags,
                              const AudioTimeStamp *time, UInt32 bus, UInt32 frames,
                              AudioBufferList *buffers) {
    (void)context;
    (void)flags;
    (void)time;
    (void)bus;
    if (!frames) return noErr;
    if (!buffers || buffers->mNumberBuffers != 1) return kAudio_ParamError;
    AudioBuffer *out = &buffers->mBuffers[0];
    if (!out->mData || frames > out->mDataByteSize / BYTES_PER_FRAME) return kAudio_ParamError;
    out->mDataByteSize = frames * BYTES_PER_FRAME;
    if (g_stop) {
        memset(out->mData, 0, out->mDataByteSize);
        return noErr;
    }
    inbox_drain(&g_inbox, &g_audio);
    playback_render_frames(&g_audio, out->mData, frames, now_ms());
    g_render_frames = (unsigned)g_audio.buffered_frames;
    g_render_underruns = g_audio.underruns;
    g_render_overruns = g_audio.overruns;
    /* Keep the last active target across a disconnect. */
    if (g_audio.last_packet_ms >= 0) g_render_target = g_audio.jitter.target_ms;
    return noErr;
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
        "       [--exit-on-eof] [--connect-timeout SECS] [--low-latency] [--no-output]\n",
        IDREX_VERSION, prog
    );
}

static AudioStreamBasicDescription pcm_format(void) {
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
    return fmt;
}

static AudioUnit start_output_unit(void) {
    double begin_ms = now_ms();
    AudioComponentDescription desc = {
        .componentType = kAudioUnitType_Output,
        .componentSubType = kAudioUnitSubType_DefaultOutput,
        .componentManufacturer = kAudioUnitManufacturer_Apple,
    };
    AudioComponent component = AudioComponentFindNext(NULL, &desc);
    if (!component) return NULL;
    AudioUnit unit = NULL;
    AudioStreamBasicDescription fmt = pcm_format();
    AURenderCallbackStruct cb = {.inputProc = render_output};
    OSStatus st = AudioComponentInstanceNew(component, &unit);
    if (st != noErr) goto fail;
    st = AudioUnitSetProperty(unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input,
                              0, &fmt, sizeof(fmt));
    if (st != noErr) goto fail;
    st = AudioUnitSetProperty(unit, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input,
                              0, &cb, sizeof(cb));
    if (st != noErr) goto fail;
    st = AudioUnitInitialize(unit);
    if (st != noErr) goto fail;
    st = AudioOutputUnitStart(unit);
    if (st != noErr) {
        AudioUnitUninitialize(unit);
        goto fail;
    }
    fprintf(stderr, "[idrex_audio] CoreAudio ready in %.1fms (AudioUnit)\n", now_ms() - begin_ms);
    return unit;
fail:
    fprintf(stderr, "idrex_audio: cannot start AudioUnit (%d)\n", (int)st);
    if (unit) AudioComponentInstanceDispose(unit);
    return NULL;
}

static AudioQueueRef start_coreaudio(void) {
    double begin_ms = now_ms();
    AudioStreamBasicDescription fmt = pcm_format();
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
    st = AudioQueueStart(aq, NULL);
    if (st != noErr) goto fail;
    fprintf(stderr, "[idrex_audio] CoreAudio ready in %.1fms\n", now_ms() - begin_ms);
    return aq;
fail:
    fprintf(stderr, "idrex_audio: cannot start CoreAudio output (%d)\n", (int)st);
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
    int low_latency = 0;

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
        } else if (strcmp(argv[i], "--low-latency") == 0) {
            low_latency = 1;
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

    playback_reset(&g_audio, buffer_ms);
    int target_ms = g_audio.jitter.target_ms;

    fprintf(stderr, "[idrex_audio] target=%s:%d buffer=%dms adaptive=%d output=%s exit_on_eof=%d\n",
            host, port, target_ms, !buffer_ms, no_output ? "none" : "coreaudio", exit_on_eof);

    /* Device startup itself can block longer than the jitter buffer. */
    g_render_target = target_ms;
    AudioUnit unit = NULL;
    AudioQueueRef aq = NULL;
    if (!no_output) {
        if (low_latency) {
            unit = start_output_unit();
            if (!unit) fprintf(stderr, "idrex_audio: falling back to AudioQueue\n");
        }
        if (!unit) {
            aq = start_coreaudio();
            if (!aq) return 1;
        }
    }

    double start_ms = now_ms();
    double last_report_ms = start_ms;
    double last_rx_ms = -1;
    int16_t chunk[CHUNK_FRAMES * CHANNELS];

    int fd = -1;
    double end = duration_s > 0 ? start_ms + duration_s * 1000 : INFINITY;
    double timeout = connect_timeout_s > 0 ? connect_timeout_s * 1000 : INFINITY;
    double connect_by = start_ms + timeout;
    unsigned reconnects = 0;
    int result = 0;
    while (!g_stop && now_ms() < end) {
        if (last_rx_ms < 0 && now_ms() >= connect_by) {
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
        if (last_rx_ms < 0) deadline = fmin(deadline, connect_by);
        int rc = read_exact(fd, (uint8_t *)chunk, sizeof(chunk), deadline);
        if (rc <= 0) {
            close(fd);
            fd = -1;
            if (g_stop || now_ms() >= end) break;
            if (last_rx_ms >= 0) {
                if (exit_on_eof) {
                    if (rc < 0) result = 1;
                    break;
                }
                connect_by = now_ms() + timeout;
                last_rx_ms = -1;
                if (unit) {
                    inbox_reset(&g_inbox);
                } else {
                    pthread_mutex_lock(&g_lock);
                    playback_reset(&g_audio, buffer_ms);
                    pthread_mutex_unlock(&g_lock);
                }
            }
            wait_socket(-1, 0, fmin(end, fmin(connect_by, now_ms() + 100)));
            continue;
        }

        double rx_ms = now_ms();
        if (last_rx_ms < 0 && g_chunks_rx) reconnects++;
        if (last_rx_ms >= 0) {
            double j = fabs(rx_ms - last_rx_ms - 20.0);
            g_jit_samples[g_jit_write] = j;
            g_jit_write = (g_jit_write + 1) % MAX_JIT_SAMPLES;
            if (g_jit_count < MAX_JIT_SAMPLES) g_jit_count++;
        }
        last_rx_ms = rx_ms;
        if (unit) {
            inbox_send(&g_inbox, chunk, rx_ms);
        } else {
            pthread_mutex_lock(&g_lock);
            playback_receive(&g_audio, no_output ? NULL : chunk, rx_ms);
            target_ms = g_audio.jitter.target_ms;
            pthread_mutex_unlock(&g_lock);
        }

        int non_silent = 0;
        for (size_t i = 0; i < CHUNK_FRAMES * CHANNELS; i++) {
            if (chunk[i] != 0) { non_silent = 1; break; }
        }
        g_chunks_rx++;
        if (non_silent) g_non_silent_chunks++;
        g_bytes_rx += sizeof(chunk);

        if (rx_ms - last_report_ms >= 1000.0) {
            size_t frames;
            uint64_t ur, ov;
            if (unit) {
                frames = g_render_frames;
                ur = g_render_underruns;
                ov = g_render_overruns + g_inbox.dropped_frames;
                target_ms = g_render_target;
            } else {
                pthread_mutex_lock(&g_lock);
                frames = g_audio.buffered_frames;
                ur = g_audio.underruns;
                ov = g_audio.overruns;
                pthread_mutex_unlock(&g_lock);
            }
            double buf_ms = (double)frames * 1000.0 / SAMPLE_RATE;

            fprintf(stderr,
                    "[idrex_audio] chunks=%llu buf=%.1fms target=%dms ur=%llu ov=%llu ns=%.1f%%\n",
                    (unsigned long long)g_chunks_rx,
                    buf_ms, target_ms,
                    (unsigned long long)ur,
                    (unsigned long long)ov,
                    g_chunks_rx ? (100.0 * (double)g_non_silent_chunks / (double)g_chunks_rx) : 0.0);
            last_report_ms = rx_ms;
        }
    }

    if (fd >= 0) close(fd);
    if (unit) {
        g_stop = 1;
        AudioOutputUnitStop(unit);
        AudioUnitUninitialize(unit);
        AudioComponentInstanceDispose(unit);
        target_ms = g_render_target;
    }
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
            reconnects, target_ms,
            ((double)g_bytes_rx / 1024.0) / elapsed_s,
            percentile(g_jit_samples, g_jit_count, 0.50),
            percentile(g_jit_samples, g_jit_count, 0.95),
            percentile(g_jit_samples, g_jit_count, 1.00),
            (unsigned long long)g_audio.underruns,
            (unsigned long long)(g_audio.overruns + g_inbox.dropped_frames),
            g_chunks_rx ? (100.0 * (double)g_non_silent_chunks / (double)g_chunks_rx) : 0.0);

    return result;
}
