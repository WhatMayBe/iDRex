#include "rex_tty.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/select.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

static int g_tty_fd = -1;
static struct termios g_orig_termios;
static int g_termios_saved = 0;
static int g_log_enabled = 0;
static int g_initialized = 0;
static volatile sig_atomic_t g_enable_status;
static volatile sig_atomic_t g_resized = 0;
static volatile sig_atomic_t g_shutting_down = 0;
static rex_tty_size_t g_cached_size = {80, 24, 0, 0};
static char g_telemetry_path[128] = "";
static char g_error[1088];

/* One in-flight transfer. A partial Kitty command cannot be replaced by
 * another frame or interrupted by a title/status escape. */
static struct {
    uint8_t *bytes;
    size_t capacity, sent, length, frame_end;
    uint64_t frame_done_us;
    int failed;
} output;

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000;
}

/*
 * Escape sequences sent to enter and exit "game mode" on /dev/tty:
 *   CSI ? 1049 h/l   alternate screen buffer (keeps shell scrollback intact)
 *   CSI ? 25 l/h     hide / restore text cursor
 *   CSI ? 1004 h/l  request / stop reporting focus changes
 *   CSI > 11 u       push Kitty keyboard mode:
 *                      bit 0 (1) = disambiguate escape codes
 *                      bit 1 (2) = report press / repeat / release events
 *                      bit 3 (8) = report all keys as escape codes (required
 *                                  so plain WASD and standalone Ctrl/Shift/Alt
 *                                  emit key-release instead of legacy bytes)
 *   CSI < u          pop Kitty keyboard mode back to shell default
 *   APC G a=d ...    delete image slot i=1 quietly (q=2)
 *   OSC 7501         clear tab-bar / session-picker status to "done"
 */
static const char k_enter_seq[] =
    "\x1b[?1049h"
    "\x1b[?25l\x1b[?1004h"
    "\x1b[>11u\x1b[?u"
    "\x1b[2J\x1b[H";

static const char k_cancel_seq[] = "\x18\x1b\\\x1b[?2026l\x1b[0m";
static const char k_status_done[] = "\x1b]7501;state=done:app=idrex\x1b\\";
static const char k_exit_seq[] =
    "\x1b_Ga=d,d=i,i=1,q=2\x1b\\"
    "\x1b[<u"
    "\x1b[?1004l\x1b[?25h"
    "\x1b[?1049l";

static void handle_sigwinch(int sig) {
    (void)sig;
    g_resized = 1;
}

static void handle_fatal_signal(int sig) {
    /* No allocation, stdio or potentially long drains from a signal handler. */
    if (g_tty_fd >= 0) {
        write(g_tty_fd, k_cancel_seq, sizeof(k_cancel_seq) - 1);
        if (g_enable_status) write(g_tty_fd, k_status_done, sizeof(k_status_done) - 1);
        write(g_tty_fd, k_exit_seq, sizeof(k_exit_seq) - 1);
        if (g_termios_saved) tcsetattr(g_tty_fd, TCSANOW, &g_orig_termios);
    }
    if (*g_telemetry_path) unlink(g_telemetry_path);
    signal(sig, SIG_DFL);
    raise(sig);
}

static void query_winsize(void) {
    struct winsize ws;
    memset(&ws, 0, sizeof(ws));
    if (g_tty_fd >= 0 && ioctl(g_tty_fd, TIOCGWINSZ, &ws) == 0) {
        if (ws.ws_col > 0) g_cached_size.cols = (int)ws.ws_col;
        if (ws.ws_row > 0) g_cached_size.rows = (int)ws.ws_row;
        g_cached_size.xpixel = (int)ws.ws_xpixel;
        g_cached_size.ypixel = (int)ws.ws_ypixel;
    }
}

/*
 * Wait until `fd` is writable, up to `timeout_ms` (0 = non-blocking check).
 * Uses select() rather than poll() because on macOS/XNU poll() on /dev/tty
 * returns POLLNVAL (0x20) instead of POLLOUT, which would drop every frame.
 */
static int wait_writable(int fd, int timeout_ms) {
    if (fd < 0 || fd >= FD_SETSIZE) return -1;
    for (;;) {
        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(fd, &wfds);
        struct timeval tv;
        tv.tv_sec = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;
        int rc = select(fd + 1, NULL, &wfds, NULL, &tv);
        if (rc < 0 && errno == EINTR) {
            if (timeout_ms == 0) return 0;
            continue;
        }
        if (rc > 0 && FD_ISSET(fd, &wfds)) return 1;
        return rc < 0 ? -1 : 0;
    }
}

static void write_best_effort(int fd, const char *data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = write(fd, data + sent, len - sent);
        if (n > 0) {
            sent += (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (wait_writable(fd, 20) <= 0) break;
        } else {
            break;
        }
    }
}

int rex_tty_init(int enable_status) {
    if (g_initialized) return 0;
    g_enable_status = enable_status;

    /*
     * Open /dev/tty directly instead of writing frames to STDOUT_FILENO.
     * That keeps the terminal graphics/input stream completely isolated from
     * Doom's own printf()/puts() calls and our stderr diagnostic logs.
     */
    g_tty_fd = open("/dev/tty", O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (g_tty_fd < 0) {
        fprintf(stderr, "rex_tty: failed to open /dev/tty: %s\n", strerror(errno));
        return -1;
    }

    /*
     * Stream isolation for stdout and per-PID telemetry capture:
     * - If stderr is already redirected (e.g. `2> doom.log` or launcher log),
     *   route stdout into stderr and, when IDREX_LOG_FILE is set, publish a
     *   /tmp/idrex_telemetry_<pid>.log symlink so an on-demand telemetry pane
     *   can attach to any running session.
     * - If stderr is attached to the live terminal pane, redirect both stdout
     *   and stderr into /tmp/idrex_telemetry_<pid>.log (falling back to
     *   /dev/null for stdout if that file cannot be opened) so stray prints
     *   never corrupt Kitty APC chunks and telemetry is always available.
     */
    if (!isatty(STDERR_FILENO)) {
        g_log_enabled = 1;
        dup2(STDERR_FILENO, STDOUT_FILENO);
        setvbuf(stdout, NULL, _IOLBF, 0);
        setvbuf(stderr, NULL, _IOLBF, 0);

        const char *ext_log = getenv("IDREX_LOG_FILE");
        if (ext_log && ext_log[0]) {
            char link_path[sizeof(g_telemetry_path)];
            int n = snprintf(link_path, sizeof(link_path), "/tmp/idrex_telemetry_%ld.log", (long)getpid());
            if (n > 0 && (size_t)n < sizeof(link_path)) {
                unlink(link_path);
                if (symlink(ext_log, link_path) == 0) {
                    strncpy(g_telemetry_path, link_path, sizeof(g_telemetry_path) - 1);
                    g_telemetry_path[sizeof(g_telemetry_path) - 1] = '\0';
                }
            }
        }
    } else {
        char log_path[sizeof(g_telemetry_path)];
        int n = snprintf(log_path, sizeof(log_path), "/tmp/idrex_telemetry_%ld.log", (long)getpid());
        int tfd = -1;
        if (n > 0 && (size_t)n < sizeof(log_path)) {
            tfd = open(log_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        }
        if (tfd >= 0) {
            strncpy(g_telemetry_path, log_path, sizeof(g_telemetry_path) - 1);
            g_telemetry_path[sizeof(g_telemetry_path) - 1] = '\0';
            dup2(tfd, STDERR_FILENO);
            dup2(tfd, STDOUT_FILENO);
            close(tfd);
            setvbuf(stdout, NULL, _IOLBF, 0);
            setvbuf(stderr, NULL, _IOLBF, 0);
            g_log_enabled = 1;
        } else {
            g_log_enabled = 0;
            int devnull = open("/dev/null", O_WRONLY);
            if (devnull >= 0) {
                dup2(devnull, STDOUT_FILENO);
                close(devnull);
            }
        }
    }

    /* Save original terminal settings so shutdown can restore the shell. */
    if (tcgetattr(g_tty_fd, &g_orig_termios) != 0) {
        fprintf(stderr, "rex_tty: tcgetattr failed: %s\n", strerror(errno));
        close(g_tty_fd);
        g_tty_fd = -1;
        if (g_telemetry_path[0] != '\0') {
            unlink(g_telemetry_path);
            g_telemetry_path[0] = '\0';
        }
        return -1;
    }
    g_termios_saved = 1;

    /*
     * Put /dev/tty into raw mode:
     * - ICANON off: deliver every keypress immediately (no waiting for Enter)
     * - ECHO off:   don't print typed keys over the rendered frame
     * - ISIG off:   let Ctrl reach Doom as a key (Ctrl+Q/C handled in parser)
     * - IEXTEN off: disable implementation-defined input processing
     * - IXON off:   disable Ctrl+S / Ctrl+Q software flow control
     * - ICRNL off:  keep CR (13) distinct from LF (10)
     * - VMIN=0, VTIME=0: read() returns immediately when no input is queued
     */
    struct termios raw = g_orig_termios;
    raw.c_lflag &= (tcflag_t)~(ICANON | ECHO | ISIG | IEXTEN);
    raw.c_iflag &= (tcflag_t)~(IXON | ICRNL | BRKINT | INPCK | ISTRIP);
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(g_tty_fd, TCSANOW, &raw) != 0) {
        fprintf(stderr, "rex_tty: tcsetattr(raw) failed: %s\n", strerror(errno));
        close(g_tty_fd);
        g_tty_fd = -1;
        g_termios_saved = 0;
        if (g_telemetry_path[0] != '\0') {
            unlink(g_telemetry_path);
            g_telemetry_path[0] = '\0';
        }
        return -1;
    }

    /* Make tty_fd non-blocking for input polling and pre-frame backpressure. */
    int flags = fcntl(g_tty_fd, F_GETFL, 0);
    if (flags < 0 || fcntl(g_tty_fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        rex_tty_shutdown();
        return -1;
    }

    query_winsize();

    /* Install resize and cleanup signal handlers. */
    struct sigaction sa_winch;
    memset(&sa_winch, 0, sizeof(sa_winch));
    sa_winch.sa_handler = handle_sigwinch;
    sigemptyset(&sa_winch.sa_mask);
    sigaction(SIGWINCH, &sa_winch, NULL);

    struct sigaction sa_exit;
    memset(&sa_exit, 0, sizeof(sa_exit));
    sa_exit.sa_handler = handle_fatal_signal;
    sigemptyset(&sa_exit.sa_mask);
    sigaction(SIGINT, &sa_exit, NULL);
    sigaction(SIGTERM, &sa_exit, NULL);
    sigaction(SIGHUP, &sa_exit, NULL);
    sigaction(SIGQUIT, &sa_exit, NULL);

    g_initialized = 1;
    g_shutting_down = 0;
    atexit(rex_tty_shutdown);

    if (rex_tty_control(k_enter_seq, sizeof(k_enter_seq) - 1) != 0 ||
        !rex_tty_drain(100)) {
        rex_tty_shutdown();
        return -1;
    }

    return 0;
}

void rex_tty_set_error(const char *message) {
    snprintf(g_error, sizeof(g_error), "idrex: %s\n", message);
}

void rex_tty_shutdown(void) {
    if (g_shutting_down) return;
    g_shutting_down = 1;

    if (g_tty_fd >= 0) {
        if (g_initialized) {
            if (!rex_tty_drain(100)) {
                write_best_effort(g_tty_fd, k_cancel_seq, sizeof(k_cancel_seq) - 1);
            }
            if (g_enable_status) write_best_effort(g_tty_fd, k_status_done, sizeof(k_status_done) - 1);
            write_best_effort(g_tty_fd, k_exit_seq, sizeof(k_exit_seq) - 1);
        }
        if (g_termios_saved) {
            tcsetattr(g_tty_fd, TCSANOW, &g_orig_termios);
            g_termios_saved = 0;
        }
        if (*g_error) write_best_effort(g_tty_fd, g_error, strlen(g_error));
        close(g_tty_fd);
        g_tty_fd = -1;
    }
    if (g_telemetry_path[0] != '\0') {
        unlink(g_telemetry_path);
        g_telemetry_path[0] = '\0';
    }
    free(output.bytes);
    memset(&output, 0, sizeof(output));
    g_error[0] = 0;
    g_initialized = 0;
}

int rex_tty_fd(void) {
    return g_tty_fd;
}

int rex_tty_log_enabled(void) {
    return g_log_enabled;
}

rex_tty_size_t rex_tty_get_size(void) {
    query_winsize();
    return g_cached_size;
}

int rex_tty_consume_resize(rex_tty_size_t *out_size) {
    if (!g_resized) {
        if (out_size) *out_size = g_cached_size;
        return 0;
    }
    g_resized = 0;
    query_winsize();
    if (out_size) *out_size = g_cached_size;
    return 1;
}

/* No waits in the game/input path. Only spend time draining during a
 * sleep the engine was already going to take, or at startup/teardown. */
static void pump(void) {
    while (!output.failed && output.sent < output.length) {
        ssize_t n = write(g_tty_fd, output.bytes + output.sent, output.length - output.sent);
        if (n > 0) {
            output.sent += (size_t)n;
            if (output.frame_end && output.sent >= output.frame_end && !output.frame_done_us) {
                output.frame_done_us = now_us();
            }
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return;
        } else {
            output.failed = 1;
            return;
        }
    }
    if (output.sent == output.length) {
        output.sent = output.length = output.frame_end = 0;
    }
}

int rex_tty_drain(unsigned ms) {
    uint64_t end = now_us() + (uint64_t)ms * 1000;
    for (;;) {
        pump();
        if (output.failed) return 0;
        if (!output.length) return 1;
        uint64_t now = now_us();
        if (now >= end || wait_writable(g_tty_fd, (int)((end - now + 999) / 1000)) <= 0) {
            return 0;
        }
    }
}

void rex_tty_sleep(unsigned ms) {
    if (!ms) return;
    uint64_t start = now_us();
    if (output.length) rex_tty_drain(ms);
    uint64_t elapsed = now_us() - start;
    if (elapsed < (uint64_t)ms * 1000) usleep((useconds_t)((uint64_t)ms * 1000 - elapsed));
}

int rex_tty_can_write(void) {
    pump();
    return !output.failed && !output.length && wait_writable(g_tty_fd, 0) == 1;
}

static int append(const void *buf, size_t len) {
    if (g_tty_fd < 0 || output.failed || len > SIZE_MAX - output.length) return -1;
    size_t needed = output.length + len;
    if (needed > output.capacity) {
        size_t cap = needed + 4096;
        if (cap < needed) return -1;
        uint8_t *p = realloc(output.bytes, cap);
        if (!p) return -1;
        output.bytes = p;
        output.capacity = cap;
    }
    memcpy(output.bytes + output.length, buf, len);
    output.length = needed;
    return 0;
}

int rex_tty_submit_frame(const void *buf, size_t len) {
    if (output.length || append(buf, len) != 0) return -1;
    output.frame_end = len;
    output.frame_done_us = 0;
    pump();
    return output.failed ? -1 : 0;
}

uint64_t rex_tty_frame_done_us(void) {
    pump();
    return output.frame_done_us;
}

int rex_tty_control(const void *buf, size_t len) {
    pump();
    /* Bound control traffic too. The caller can retry the latest status. */
    if (len > 1024 || output.length - output.frame_end > 1024 - len) return -1;
    if (append(buf, len) != 0) return -1;
    pump();
    return output.failed ? -1 : 0;
}

uint64_t rex_tty_now_ms(void) {
    return now_us() / 1000;
}
