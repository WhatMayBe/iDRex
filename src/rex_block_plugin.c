/*
 * idrex-block: Rex 1.1 block plugin for iDRex.
 *
 * Registers the block flavor io.github.whatmaybe.idrex.doom. One process
 * serves every block; a single poll() loop watches the control pipe, a
 * SIGCHLD self-pipe, and for each block its data socket and pty master.
 *
 * Each block with an attached terminal runs an unmodified `idrex` child on
 * a pty. Bytes are relayed both ways:
 *
 *   data socket --(0x01 input frames)--> pty master --> idrex's /dev/tty
 *   data socket <--(raw output)--------- pty master <-- idrex
 *   data socket --(0x02 resize frames)-> TIOCSWINSZ  --> SIGWINCH in idrex
 *
 * Output is buffered per block. When the socket can't keep up, the plugin
 * stops reading the pty; the pty fills, idrex's select()-based check sees
 * /dev/tty as not writable, and idrex drops frames instead of queueing them.
 */
#include "rex_block_proto.h"
#include "rex_block_pty.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <libproc.h>
#include <mach-o/dyld.h>
#endif

#define IDREX_BLOCK_VERSION "0.2.0"
#define CREATOR_NAME "io.github.whatmaybe.idrex"
#define FLAVOR_NAME "doom"
#define MAX_BLOCKS 64
#define MAX_DYING 64
#define MAX_ENV 32

#define OUT_CAP (1024 * 1024)   /* per-block output buffer */
#define OUT_HIGH (256 * 1024)   /* stop reading the pty above this */
#define KILL_GRACE_MS 2000      /* SIGHUP, then SIGKILL after this */
#define PAUSE_GRACE_MS 1000     /* unviewed this long before pausing */
#define MENU_SETTLE_MS 250      /* let the opened menu render before SIGSTOP */
#define VIEW_DEBOUNCE_MS 150    /* coalesce bursts of session_view_changed */
#define VIEW_TIMEOUT_MS 5000    /* give up on a session.view query */

/* The welcome's creator catalog. api_revision is filled in at runtime. */

typedef struct {
    int used;
    char *id;
    cJSON *options;      /* owned; never NULL once the block exists */

    /* terminal (data socket) */
    int data_fd;         /* -1 when no terminal is attached */
    double stream_id;
    int cols, rows;
    int cell_w, cell_h;  /* pixels per cell, 0 if unknown */
    char *env[MAX_ENV];  /* "KEY=VALUE" from terminal.open, NULL-terminated */
    rbp_deframer_t deframer;
    unsigned char small[64]; /* collects short non-input frames (resize) */
    size_t small_len;
    unsigned char *out;  /* pending output to the data socket */
    size_t out_len;

    /* game child */
    pid_t pid;           /* 0 when not running */
    int pty_fd;          /* pty master, -1 when none */
    int exited;          /* child ended; showing the restart prompt */
    int exit_status;

    /* pausing while no client views the block */
    char *session_id;         /* session holding the block */
    int viewed;               /* block is in its session's active window */
    char title[192];          /* latest title idrex set ("iDRex · E1M1 · 100 HP") */
    long long pause_at_ms;    /* 0, or when to start pausing */
    long long stop_at_ms;     /* 0, or when to SIGSTOP (after opening the menu) */
    int stopped;              /* child is SIGSTOPped */
} block_t;

typedef struct {
    pid_t pid;
    long long deadline_ms; /* send SIGKILL after this */
} dying_t;

static rbp_ctl_t g_ctl;
static char *g_data_endpoint;
static char *g_state_dir;
static char g_idrex_path[PATH_MAX];
static char g_wad_dir[PATH_MAX];   /* ./wads next to the binary, if present */
static char g_rex_path[PATH_MAX];  /* the rex CLI, for session.view queries */
static int g_api_rev;
static block_t g_blocks[MAX_BLOCKS];
static dying_t g_dying[MAX_DYING];
static int g_sigchld_pipe[2] = { -1, -1 };

/*
 * Visibility comes from the session's view: a block is viewed when it is in
 * the session's active window (and nothing else is zoomed over it). The
 * plugin only gets an empty session_view_changed event, so it asks with
 * `rex api call session.view`, one query at a time, in the background.
 */
#define MAX_SESSIONS 16
static struct {
    char *dirty[MAX_SESSIONS];  /* sessions whose view needs a query */
    long long due_ms;           /* when to start the next query */
    pid_t pid;                  /* running query, 0 once reaped */
    long long started_ms;       /* when the running query started */
    int fd;                     /* its stdout, -1 if none */
    char *session_id;           /* session being queried */
    char *buf;
    size_t len, cap;
} g_view = { .fd = -1 };

/* Tracing: IDREX_BLOCK_TRACE in the environment, or a file named "trace"
 * in the plugin's state_dir (checked at hello). */
static int g_trace = -1;
static int trace_enabled(void) {
    if (g_trace < 0) g_trace = getenv("IDREX_BLOCK_TRACE") != NULL;
    return g_trace;
}

static long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void set_cloexec(int fd) {
    if (fd >= 0) fcntl(fd, F_SETFD, FD_CLOEXEC);
}

static void set_nonblock(int fd) {
    if (fd >= 0) fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
}

/* --- blocks ------------------------------------------------------------- */

static block_t *find_block(const char *id) {
    if (!id) return NULL;
    for (int i = 0; i < MAX_BLOCKS; i++) {
        if (g_blocks[i].used && strcmp(g_blocks[i].id, id) == 0) return &g_blocks[i];
    }
    return NULL;
}

static block_t *get_block(const char *id) {
    block_t *b = find_block(id);
    if (b || !id) return b;
    for (int i = 0; i < MAX_BLOCKS; i++) {
        if (!g_blocks[i].used) {
            b = &g_blocks[i];
            memset(b, 0, sizeof(*b));
            b->used = 1;
            b->id = strdup(id);
            b->options = cJSON_CreateObject();
            b->data_fd = -1;
            b->pty_fd = -1;
            b->cols = 80;
            b->rows = 24;
            b->viewed = 1; /* never pause without evidence */
            return b;
        }
    }
    fprintf(stderr, "idrex-block: too many blocks, dropping %s\n", id);
    return NULL;
}

static void set_options(block_t *b, const cJSON *opts) {
    if (!b || !cJSON_IsObject(opts)) return;
    cJSON_Delete(b->options);
    b->options = cJSON_Duplicate(opts, 1);
}

static void clear_env(block_t *b) {
    for (int i = 0; i < MAX_ENV && b->env[i]; i++) {
        free(b->env[i]);
        b->env[i] = NULL;
    }
}

/* --- output ------------------------------------------------------------- */

static void close_terminal(block_t *b);
static void shutdown_and_exit(int grace_ms);

/* Queue bytes for the data socket. Drops output if the buffer is full. */
static void out_append(block_t *b, const void *data, size_t len) {
    if (b->data_fd < 0 || len == 0) return;
    if (!b->out) b->out = (unsigned char *)malloc(OUT_CAP);
    if (!b->out) return;
    if (len > OUT_CAP - b->out_len) {
        fprintf(stderr, "idrex-block: output buffer full for %s, dropping %zu bytes\n", b->id, len);
        return;
    }
    memcpy(b->out + b->out_len, data, len);
    b->out_len += len;
}

static void out_flush(block_t *b) {
    while (b->data_fd >= 0 && b->out_len > 0) {
        ssize_t n = write(b->data_fd, b->out, b->out_len);
        if (n > 0) {
            memmove(b->out, b->out + n, b->out_len - (size_t)n);
            b->out_len -= (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return;
        } else {
            fprintf(stderr, "idrex-block: data socket write failed for %s: %s\n",
                    b->id, strerror(errno));
            close_terminal(b);
            return;
        }
    }
}

static void out_str(block_t *b, const char *s) {
    out_append(b, s, strlen(s));
}

/* Screen shown while no game is running (exited, or failed to start). */
static void draw_prompt(block_t *b, const char *headline) {
    char buf[1024];
    snprintf(buf, sizeof(buf),
        "\x1b_Ga=d,d=A,q=2\x1b\\"   /* drop any leftover images */
        "\x1b[<u"                   /* pop kitty keyboard mode if idrex left it pushed */
        "\x1b[?1049h\x1b[?25l\x1b[H\x1b[2J"
        "\x1b[2;3H\x1b[1miDRex\x1b[0m"
        "\x1b[4;3H%s"
        "\x1b[6;3HPress Enter to start a new game, or close this pane."
        "\x1b[8;3H\x1b[2mLog: %s/blocks/<block>/idrex.log\x1b[0m",
        headline, g_state_dir ? g_state_dir : "(state dir)");
    out_str(b, buf);
    out_flush(b);
}

/* --- game child --------------------------------------------------------- */

static void kill_later(pid_t pid) {
    kill(pid, SIGHUP);
    for (int i = 0; i < MAX_DYING; i++) {
        if (g_dying[i].pid == 0) {
            g_dying[i].pid = pid;
            g_dying[i].deadline_ms = now_ms() + KILL_GRACE_MS;
            return;
        }
    }
    kill(pid, SIGKILL); /* no slot; don't leave it running */
}

static void stop_game(block_t *b) {
    if (b->pty_fd >= 0) close(b->pty_fd);
    b->pty_fd = -1;
    if (b->pid > 0) {
        kill_later(b->pid);
        if (b->stopped) kill(b->pid, SIGCONT); /* a stopped child can't act on SIGHUP */
    }
    b->pid = 0;
    b->stopped = 0;
    b->pause_at_ms = b->stop_at_ms = 0;
}

/* "block:0123-..." -> "block_0123-..." for use as a directory name. */
static void block_dir(const block_t *b, char *out, size_t cap) {
    char name[256];
    size_t n = 0;
    for (const char *p = b->id; *p && n + 1 < sizeof(name); p++) {
        char c = *p;
        name[n++] = (c == '/' || c == ':' || c == '\\') ? '_' : c;
    }
    name[n] = '\0';
    snprintf(out, cap, "%s/blocks/%s", g_state_dir ? g_state_dir : ".", name);
}

static void mkdir_p(const char *path) {
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
    mkdir(tmp, 0755);
}

static int start_game(block_t *b) {
    char dir[PATH_MAX], log_path[PATH_MAX + 16], fps[16];
    block_dir(b, dir, sizeof(dir));
    mkdir_p(dir);
    snprintf(log_path, sizeof(log_path), "%s/idrex.log", dir);

    /* argv from the block's options */
    char *argv[48];
    int argc = 0;
    argv[argc++] = g_idrex_path;
    const cJSON *o = b->options;
    double f = rbp_num(o, "fps", 0);
    if (f >= 1 && f <= 70) {
        snprintf(fps, sizeof(fps), "%d", (int)f);
        argv[argc++] = "--fps";
        argv[argc++] = fps;
    }
    if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(o, "halfblock"))) {
        argv[argc++] = "--halfblock";
    }
    if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(o, "no_zlib"))) argv[argc++] = "--no-zlib";
    const char *wad = rbp_str(o, "wad");
    if (wad && *wad) {
        argv[argc++] = "-iwad";
        argv[argc++] = (char *)wad;
    }
    const cJSON *pw = cJSON_GetObjectItemCaseSensitive(o, "pwads");
    const cJSON *item;
    int have_file = 0;
    cJSON_ArrayForEach(item, pw) {
        if (argc >= (int)(sizeof(argv) / sizeof(argv[0])) - 1) break;
        if (!cJSON_IsString(item) || !item->valuestring[0]) continue;
        if (!have_file) {
            argv[argc++] = "-file";
            have_file = 1;
            if (argc >= (int)(sizeof(argv) / sizeof(argv[0])) - 1) break;
        }
        argv[argc++] = item->valuestring;
    }
    argv[argc] = NULL;

    /* environment: the terminal's (TERM, COLORTERM) plus a WAD dir */
    char *env[MAX_ENV + 2];
    char wad_env[PATH_MAX + 16];
    int envc = 0;
    for (int i = 0; i < MAX_ENV && b->env[i]; i++) env[envc++] = b->env[i];
    if (g_wad_dir[0] && !getenv("IDREX_WAD_DIR")) {
        snprintf(wad_env, sizeof(wad_env), "IDREX_WAD_DIR=%s", g_wad_dir);
        env[envc++] = wad_env;
    }
    env[envc] = NULL;

    rbp_spawn_t s = {
        .path = g_idrex_path,
        .argv = argv,
        .cwd = dir,
        .env_add = env,
        .stderr_path = log_path,
        .cols = b->cols,
        .rows = b->rows,
        .px_w = b->cols * b->cell_w,
        .px_h = b->rows * b->cell_h,
    };
    int master = -1;
    pid_t pid = rbp_pty_spawn(&s, &master);
    if (pid < 0) {
        b->exited = 1;
        draw_prompt(b, "Could not start idrex.");
        return -1;
    }
    b->pid = pid;
    b->pty_fd = master;
    b->exited = 0;
    b->stopped = 0;
    b->title[0] = '\0';
    if (!b->viewed) b->pause_at_ms = now_ms() + PAUSE_GRACE_MS;
    fprintf(stderr, "idrex-block: started idrex pid=%d for %s (%dx%d, %dx%d px) wad=%s\n",
            (int)pid, b->id, b->cols, b->rows, s.px_w, s.px_h, wad ? wad : "(auto)");
    return 0;
}

/* Copy whatever the child has written to the output buffer. */
static void pump_pty(block_t *b) {
    unsigned char buf[65536];
    while (b->pty_fd >= 0 && b->out_len < OUT_HIGH) {
        ssize_t n = read(b->pty_fd, buf, sizeof(buf));
        if (n > 0) {
            out_append(b, buf, (size_t)n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            break;
        } else {
            /* EOF or EIO: the child closed the pty (it exited). */
            close(b->pty_fd);
            b->pty_fd = -1;
            break;
        }
    }
    out_flush(b);
}

static void on_child_exit(pid_t pid, int status) {
    if (pid == g_view.pid) {
        g_view.pid = 0;
        return;
    }
    for (int i = 0; i < MAX_DYING; i++) {
        if (g_dying[i].pid == pid) {
            g_dying[i].pid = 0;
            return;
        }
    }
    for (int i = 0; i < MAX_BLOCKS; i++) {
        block_t *b = &g_blocks[i];
        if (!b->used || b->pid != pid) continue;
        /* Forget the pid first: if forwarding the exit output fails, the
         * cleanup path must not signal a process that is already reaped. */
        b->pid = 0;
        b->stopped = 0;
        b->pause_at_ms = b->stop_at_ms = 0;
        pump_pty(b); /* forward the exit sequence idrex wrote */
        if (b->pty_fd >= 0) close(b->pty_fd);
        b->pty_fd = -1;
        b->exited = 1;
        b->exit_status = status;
        char msg[128];
        if (WIFEXITED(status)) {
            snprintf(msg, sizeof(msg), "The game exited (status %d).", WEXITSTATUS(status));
        } else if (WIFSIGNALED(status)) {
            snprintf(msg, sizeof(msg), "The game was stopped by signal %d.", WTERMSIG(status));
        } else {
            snprintf(msg, sizeof(msg), "The game ended.");
        }
        fprintf(stderr, "idrex-block: idrex pid=%d for %s: %s\n", (int)pid, b->id, msg);
        draw_prompt(b, msg);
        return;
    }
}

static void reap_children(void) {
    int status;
    pid_t pid;
    while ((pid = waitpid(-1, &status, WNOHANG)) > 0) on_child_exit(pid, status);
}

static void sigchld_handler(int sig) {
    (void)sig;
    int saved = errno;
    if (g_sigchld_pipe[1] >= 0) {
        ssize_t r = write(g_sigchld_pipe[1], "c", 1);
        (void)r;
    }
    errno = saved;
}

/* --- pausing unviewed games -------------------------------------------- */

/*
 * While no client owns a block's terminal, the game is paused: if it is
 * mid-level, the plugin presses Esc to open Doom's menu (which stops game
 * logic in single player), then SIGSTOPs the process. Opening the menu
 * first matters because Doom's clock keeps running while the process is
 * stopped, and on resume it catches up on up to ~2 seconds of tics; with
 * the menu open those tics don't advance the game. The menu stays open on
 * resume, so the player presses Esc to continue.
 */

static int title_is_playing(const char *t) {
    return strstr(t, " HP") && !strstr(t, "Menu") && !strstr(t, "Paused") && !strstr(t, "Dead");
}

static void resume_game(block_t *b, const char *why) {
    b->pause_at_ms = b->stop_at_ms = 0;
    if (b->stopped && b->pid > 0) {
        kill(b->pid, SIGCONT);
        fprintf(stderr, "idrex-block: resumed %s (%s)\n", b->id, why);
    }
    b->stopped = 0;
}

static void set_viewed(block_t *b, int viewed, const char *why) {
    if (b->viewed == viewed) return;
    b->viewed = viewed;
    fprintf(stderr, "idrex-block: %s %s (%s)\n", b->id, viewed ? "viewed" : "not viewed", why);
    if (viewed) {
        resume_game(b, why);
    } else if (b->pid > 0 && !b->stopped) {
        b->pause_at_ms = now_ms() + PAUSE_GRACE_MS;
    }
}

/* Advance pending pauses; returns ms until the next deadline, or -1. */
static int pause_tick(long long now) {
    int next = -1;
    for (int i = 0; i < MAX_BLOCKS; i++) {
        block_t *b = &g_blocks[i];
        if (!b->used) continue;
        if (b->viewed || b->pid <= 0 || b->stopped) {
            b->pause_at_ms = b->stop_at_ms = 0;
            continue;
        }
        if (b->pause_at_ms && now >= b->pause_at_ms) {
            b->pause_at_ms = 0;
            if (title_is_playing(b->title) && b->pty_fd >= 0) {
                /* Esc press + release, kitty keyboard encoding */
                static const char esc[] = "\x1b[27u\x1b[27;1:3u";
                rbp_write_all(b->pty_fd, esc, sizeof(esc) - 1);
                fprintf(stderr, "idrex-block: opened the menu in %s before pausing\n", b->id);
            }
            b->stop_at_ms = now + MENU_SETTLE_MS;
        }
        if (b->stop_at_ms && now >= b->stop_at_ms) {
            b->stop_at_ms = 0;
            kill(b->pid, SIGSTOP);
            b->stopped = 1;
            fprintf(stderr, "idrex-block: paused %s (pid %d)\n", b->id, (int)b->pid);
        }
        long long due = b->pause_at_ms ? b->pause_at_ms : b->stop_at_ms;
        if (due) {
            int left = (int)(due - now);
            if (left < 0) left = 0;
            if (next < 0 || left < next) next = left;
        }
    }
    return next;
}

static void set_session(block_t *b, const char *sid) {
    if (!b || !sid || (b->session_id && strcmp(b->session_id, sid) == 0)) return;
    free(b->session_id);
    b->session_id = strdup(sid);
}

static void view_mark_dirty(const char *sid) {
    if (!sid) return;
    int free_slot = -1;
    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (g_view.dirty[i] && strcmp(g_view.dirty[i], sid) == 0) free_slot = -2;
        else if (!g_view.dirty[i] && free_slot == -1) free_slot = i;
    }
    if (free_slot >= 0) g_view.dirty[free_slot] = strdup(sid);
    if (!g_view.due_ms) g_view.due_ms = now_ms() + VIEW_DEBOUNCE_MS;
}

static void view_start_query(void) {
    char *sid = NULL;
    for (int i = 0; i < MAX_SESSIONS && !sid; i++) {
        if (g_view.dirty[i]) {
            sid = g_view.dirty[i];
            g_view.dirty[i] = NULL;
        }
    }
    if (!sid) return;

    char args[512];
    const char *rex = g_rex_path;
    snprintf(args, sizeof(args), "{\"session_id\":\"%s\"}", sid);
    const char *server = getenv("REX_SERVER");

    int p[2];
    if (pipe(p) != 0) {
        free(sid);
        return;
    }
    pid_t pid = fork();
    if (pid == 0) {
        signal(SIGPIPE, SIG_DFL);
        signal(SIGCHLD, SIG_DFL);
        dup2(p[1], STDOUT_FILENO); /* stderr stays the plugin's: the server log */
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) dup2(devnull, STDIN_FILENO);
        if (server && *server) {
            execlp(rex, "rex", "-S", server, "api", "call", "session.view", args, (char *)NULL);
        } else {
            execlp(rex, "rex", "api", "call", "session.view", args, (char *)NULL);
        }
        fprintf(stderr, "exec %s: %s\n", rex, strerror(errno));
        _exit(127);
    }
    close(p[1]);
    if (pid < 0) {
        close(p[0]);
        free(sid);
        return;
    }
    set_cloexec(p[0]);
    set_nonblock(p[0]);
    if (trace_enabled()) fprintf(stderr, "idrex-block: querying view of %s via %s\n", sid, rex);
    g_view.pid = pid;
    g_view.started_ms = now_ms();
    g_view.fd = p[0];
    g_view.session_id = sid;
    g_view.len = 0;
}

static void set_viewed(block_t *b, int viewed, const char *why);

/* Does this window hold block_id in any layer? */
static int window_holds(const cJSON *win, const char *block_id) {
    const cJSON *layer;
    cJSON_ArrayForEach(layer, cJSON_GetObjectItemCaseSensitive(win, "layers")) {
        const cJSON *blk;
        cJSON_ArrayForEach(blk, cJSON_GetObjectItemCaseSensitive(layer, "blocks")) {
            const char *id = rbp_str(blk, "block_id");
            if (id && strcmp(id, block_id) == 0) return 1;
        }
    }
    return 0;
}

static void view_apply(const char *sid, const char *json) {
    cJSON *v = cJSON_Parse(json);
    if (!v) {
        fprintf(stderr, "idrex-block: could not read the view of %s: %.300s\n", sid, json);
        return;
    }
    const char *active = rbp_str(v, "active_window_id");
    const cJSON *windows = cJSON_GetObjectItemCaseSensitive(v, "windows");
    if (!cJSON_IsArray(windows)) {
        /* An error or an unexpected shape: change nothing. */
        fprintf(stderr, "idrex-block: unexpected view of %s: %.300s\n", sid, json);
        cJSON_Delete(v);
        return;
    }
    if (trace_enabled()) {
        fprintf(stderr, "idrex-block: view of %s: active=%s\n", sid, active ? active : "none");
    }
    for (int i = 0; i < MAX_BLOCKS; i++) {
        block_t *b = &g_blocks[i];
        if (!b->used || !b->session_id || strcmp(b->session_id, sid) != 0) continue;
        const cJSON *win;
        int found = 0;
        cJSON_ArrayForEach(win, windows) {
            if (!window_holds(win, b->id)) continue;
            found = 1;
            const char *wid = rbp_str(win, "window_id");
            const char *zoomed = rbp_str(win, "zoomed_block_id");
            int shown = active && wid && strcmp(active, wid) == 0 &&
                        !(zoomed && strcmp(zoomed, b->id) != 0);
            set_viewed(b, shown, shown ? "in the active window" : "window not shown");
            break;
        }
        /* In no window: e.g. closed with x but kept for undo. */
        if (!found) set_viewed(b, 0, "in no window");
    }
    cJSON_Delete(v);
}

/* Read the running query's output; apply it when the query finishes. */
static void view_pump(void) {
    char tmp[8192];
    for (;;) {
        ssize_t n = read(g_view.fd, tmp, sizeof(tmp));
        if (n > 0) {
            if (g_view.len + (size_t)n + 1 > g_view.cap) {
                size_t ncap = (g_view.cap ? g_view.cap * 2 : 65536);
                while (ncap < g_view.len + (size_t)n + 1) ncap *= 2;
                char *nb = (char *)realloc(g_view.buf, ncap);
                if (!nb) break;
                g_view.buf = nb;
                g_view.cap = ncap;
            }
            memcpy(g_view.buf + g_view.len, tmp, (size_t)n);
            g_view.len += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        break; /* EOF or error: the query is done */
    }
    close(g_view.fd);
    g_view.fd = -1;
    if (g_view.buf && g_view.len) {
        g_view.buf[g_view.len] = '\0';
        view_apply(g_view.session_id, g_view.buf);
    } else {
        fprintf(stderr, "idrex-block: session.view query for %s returned nothing\n",
                g_view.session_id);
    }
    free(g_view.session_id);
    g_view.session_id = NULL;
}

/* Abandon a query that has run too long, and try again later. */
static void view_abandon(void) {
    fprintf(stderr, "idrex-block: session.view query for %s timed out\n", g_view.session_id);
    if (g_view.pid > 0) kill(g_view.pid, SIGKILL); /* reaped by reap_children */
    close(g_view.fd);
    g_view.fd = -1;
    view_mark_dirty(g_view.session_id);
    free(g_view.session_id);
    g_view.session_id = NULL;
}

/* Start a due query, or time out a running one; returns ms until the next
 * deadline, or -1. */
static int view_tick(long long now) {
    if (g_view.fd >= 0) {
        long long left = g_view.started_ms + VIEW_TIMEOUT_MS - now;
        if (left > 0) return (int)left;
        view_abandon();
        return VIEW_DEBOUNCE_MS;
    }
    if (!g_view.due_ms) return -1;
    if (now < g_view.due_ms) return (int)(g_view.due_ms - now);
    g_view.due_ms = 0;
    view_start_query();
    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (g_view.dirty[i]) { g_view.due_ms = now + VIEW_DEBOUNCE_MS; break; }
    }
    return -1;
}

static void handle_block_event(block_t *b, const cJSON *ev) {
    const char *etype = rbp_str(ev, "type");
    const cJSON *payload = cJSON_GetObjectItemCaseSensitive(ev, "payload");
    if (!b || !etype) return;
    if (strcmp(etype, "session_attached") == 0) {
        set_session(b, rbp_str(payload, "session_id"));
        view_mark_dirty(b->session_id);
    } else if (strcmp(etype, "session_view_changed") == 0) {
        view_mark_dirty(b->session_id);
    } else if (strcmp(etype, "block_event") == 0) {
        const char *name = rbp_str(payload, "name");
        const cJSON *inner = cJSON_GetObjectItemCaseSensitive(payload, "payload");
        const char *title = rbp_str(inner, "title");
        if (name && strcmp(name, "title_changed") == 0 && title) {
            snprintf(b->title, sizeof(b->title), "%s", title);
        }
    }
}

/* --- terminal ----------------------------------------------------------- */

static void close_terminal(block_t *b) {
    if (b->data_fd >= 0) close(b->data_fd);
    b->data_fd = -1;
    memset(&b->deframer, 0, sizeof(b->deframer));
    b->small_len = 0;
    b->out_len = 0;
    /* No terminal, no game: the pane is gone or the stream was cancelled. */
    stop_game(b);
    b->exited = 0;
}

/* The block is gone for good: stop its game and forget it. */
static void free_block(block_t *b) {
    close_terminal(b);
    clear_env(b);
    free(b->out);
    free(b->id);
    free(b->session_id);
    cJSON_Delete(b->options);
    memset(b, 0, sizeof(*b));
    b->data_fd = b->pty_fd = -1;
}

static uint32_t be32(const unsigned char *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static void on_resize(block_t *b, const unsigned char *p, size_t len) {
    if (len < 8) return;
    int cols = (int)be32(p), rows = (int)be32(p + 4);
    if (cols <= 0 || rows <= 0) return;
    b->cols = cols;
    b->rows = rows;
    if (len >= 16) {
        b->cell_w = (int)be32(p + 8);
        b->cell_h = (int)be32(p + 12);
    }
    if (b->pty_fd >= 0) {
        rbp_pty_resize(b->pty_fd, b->cols, b->rows, b->cols * b->cell_w, b->rows * b->cell_h);
    }
}

/* Enter, as legacy bytes or as a kitty keyboard CSI 13 ... u sequence. */
static int has_enter(const unsigned char *d, size_t len) {
    for (size_t i = 0; i < len; i++) {
        if (d[i] == '\r' || d[i] == '\n') return 1;
        if (d[i] == 0x1b && i + 4 < len && d[i + 1] == '[' && d[i + 2] == '1' && d[i + 3] == '3' &&
            (d[i + 4] == 'u' || d[i + 4] == ';')) {
            return 1;
        }
    }
    return 0;
}

static void on_input(block_t *b, const unsigned char *data, size_t len) {
    if (b->pid > 0 && (b->stopped || !b->viewed)) {
        /* Someone is typing into it, so someone is looking: never write to
         * a stopped game (its pty fills up and the write would block). */
        set_viewed(b, 1, "input");
        view_mark_dirty(b->session_id);
    }
    if (b->pty_fd >= 0) {
        if (rbp_write_all(b->pty_fd, data, len) != 0) {
            fprintf(stderr, "idrex-block: pty write failed for %s\n", b->id);
        }
        return;
    }
    if (b->exited && has_enter(data, len)) {
        out_str(b, "\x1b[H\x1b[2J");
        start_game(b);
    }
}

static void on_frame(void *ctx, unsigned char type, const unsigned char *data,
                     size_t len, int done) {
    block_t *b = (block_t *)ctx;
    if (trace_enabled()) {
        fprintf(stderr, "idrex-block: frame type=0x%02x len=%zu done=%d:", type, len, done);
        for (size_t i = 0; i < len && i < 24; i++) fprintf(stderr, " %02x", data[i]);
        fprintf(stderr, "\n");
    }
    if (type == RBP_FRAME_INPUT) {
        on_input(b, data, len);
        return;
    }
    /* Other frame types are short; collect them whole. */
    size_t room = sizeof(b->small) - b->small_len;
    size_t take = len < room ? len : room;
    if (take) memcpy(b->small + b->small_len, data, take);
    b->small_len += take;
    if (!done) return;
    if (type == RBP_FRAME_RESIZE) on_resize(b, b->small, b->small_len);
    b->small_len = 0;
}

/* --- control messages --------------------------------------------------- */

/* Add {"type": type, "description": desc} as properties[name]; returns it. */
static cJSON *add_option(cJSON *properties, const char *name, const char *type,
                         const char *desc) {
    cJSON *o = cJSON_AddObjectToObject(properties, name);
    cJSON_AddStringToObject(o, "type", type);
    cJSON_AddStringToObject(o, "description", desc);
    return o;
}

/* The options a Doom block accepts (JSON Schema), as saved per block. */
static cJSON *options_schema(void) {
    cJSON *schema = cJSON_CreateObject();
    cJSON_AddStringToObject(schema, "type", "object");
    cJSON *props = cJSON_AddObjectToObject(schema, "properties");

    add_option(props, "wad", "string",
               "IWAD name or path, e.g. freedoom1.wad. Unset: idrex picks one.");

    cJSON *pwads = add_option(props, "pwads", "array",
                              "Add-on WAD paths, loaded with -file.");
    cJSON_AddStringToObject(cJSON_AddObjectToObject(pwads, "items"), "type", "string");
    cJSON_AddNumberToObject(pwads, "maxItems", 32);

    cJSON *fps = add_option(props, "fps", "integer", "Frame cap (default 35).");
    cJSON_AddNumberToObject(fps, "minimum", 1);
    cJSON_AddNumberToObject(fps, "maximum", 70);

    add_option(props, "halfblock", "boolean",
               "Render with 24-bit half-block text instead of kitty graphics.");
    add_option(props, "no_zlib", "boolean", "Send raw frames (more bandwidth, less CPU).");

    cJSON_AddFalseToObject(schema, "additionalProperties");
    return schema;
}

/* Reply to hello: declare the iDRex creator and its one flavor, Doom. */
static void send_welcome(int host_rev) {
    g_api_rev = host_rev < RBP_MAX_API_REVISION ? host_rev : RBP_MAX_API_REVISION;

    cJSON *flavor = cJSON_CreateObject();
    cJSON_AddStringToObject(flavor, "name", FLAVOR_NAME);
    cJSON_AddStringToObject(flavor, "title", "Doom");
    cJSON_AddStringToObject(flavor, "description",
                            "Play Doom-engine games (Freedoom, shareware Doom, your own WADs).");
    cJSON *ui = cJSON_AddArrayToObject(flavor, "ui");
    cJSON_AddItemToArray(ui, cJSON_CreateString("terminal"));
    cJSON_AddItemToObject(flavor, "options_schema", options_schema());

    cJSON *creator = cJSON_CreateObject();
    cJSON_AddStringToObject(creator, "name", CREATOR_NAME);
    cJSON_AddStringToObject(creator, "title", "iDRex");
    cJSON_AddStringToObject(creator, "description",
                            "Doom in a Rex block: doomgeneric over kitty graphics.");
    cJSON_AddItemToArray(cJSON_AddArrayToObject(creator, "flavors"), flavor);

    cJSON *w = cJSON_CreateObject();
    cJSON_AddStringToObject(w, "type", "welcome");
    cJSON_AddStringToObject(w, "version", IDREX_BLOCK_VERSION);
    cJSON_AddItemToArray(cJSON_AddArrayToObject(w, "creators"), creator);
    cJSON_AddNumberToObject(w, "api_revision", g_api_rev);
    rbp_send(&g_ctl, w);
}

static char *join_path(const char *dir, const char *name) {
    size_t n = strlen(dir) + strlen(name) + 2;
    char *p = (char *)malloc(n);
    if (p) snprintf(p, n, "%s/%s", dir, name);
    return p;
}

/* Per-block snapshot: just the options, as state.json in the server's dir. */
static void write_snapshot(block_t *b, const char *dir) {
    if (!b || !dir || !*dir) return;
    char *path = join_path(dir, "state.json");
    char *s = cJSON_PrintUnformatted(b->options);
    FILE *f = path ? fopen(path, "w") : NULL;
    if (f && s) fputs(s, f);
    if (f) fclose(f);
    free(s);
    free(path);
}

static void read_snapshot(block_t *b, const char *dir) {
    if (!b || !dir || !*dir) return;
    char *path = join_path(dir, "state.json");
    FILE *f = path ? fopen(path, "r") : NULL;
    free(path);
    if (!f) return;
    char buf[8192];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    cJSON *opts = cJSON_Parse(buf);
    set_options(b, opts);
    cJSON_Delete(opts);
}

static void handle_terminal_open(const cJSON *m, double id) {
    block_t *b = get_block(rbp_str(m, "block_id"));
    rbp_reply(&g_ctl, id, NULL);
    if (!b) return;

    const cJSON *size = cJSON_GetObjectItemCaseSensitive(m, "size");
    b->cols = (int)rbp_num(size, "columns", 80);
    b->rows = (int)rbp_num(size, "rows", 24);
    b->cell_w = (int)rbp_num(size, "cell_width", 0);
    b->cell_h = (int)rbp_num(size, "cell_height", 0);

    clear_env(b);
    const cJSON *env = cJSON_GetObjectItemCaseSensitive(m, "env");
    int envc = 0;
    const cJSON *e;
    cJSON_ArrayForEach(e, env) {
        if (envc < MAX_ENV - 1 && cJSON_IsString(e) && strchr(e->valuestring, '=')) {
            b->env[envc++] = strdup(e->valuestring);
        }
    }

    int fd = rbp_data_dial(g_data_endpoint, rbp_str(m, "token"));
    if (fd < 0) return;
    set_cloexec(fd);
    set_nonblock(fd);

    if (b->data_fd >= 0 && b->pid > 0) {
        /* A new stream for a block whose game is running: keep the game,
         * move it to the new stream, and make it redraw from scratch. */
        close(b->data_fd);
        memset(&b->deframer, 0, sizeof(b->deframer));
        b->small_len = 0;
        b->out_len = 0;
        b->data_fd = fd;
        b->stream_id = rbp_num(m, "stream_id", 0);
        rbp_pty_resize(b->pty_fd, b->cols, b->rows, b->cols * b->cell_w, b->rows * b->cell_h);
        kill(b->pid, SIGWINCH);
        fprintf(stderr, "idrex-block: terminal reattached %s\n", b->id);
        view_mark_dirty(b->session_id);
        return;
    }

    if (b->data_fd >= 0) close_terminal(b);
    b->data_fd = fd;
    b->stream_id = rbp_num(m, "stream_id", 0);
    fprintf(stderr, "idrex-block: terminal open %s %dx%d cell %dx%d\n",
            b->id, b->cols, b->rows, b->cell_w, b->cell_h);
    start_game(b);
    view_mark_dirty(b->session_id);
}

static void handle_message(const char *line) {
    cJSON *m = cJSON_Parse(line);
    if (!m) {
        fprintf(stderr, "idrex-block: unparsable message: %.200s\n", line);
        return;
    }
    const char *type = rbp_str(m, "type");
    double id = rbp_num(m, "id", 0);
    const char *block_id = rbp_str(m, "block_id");
    if (!type) type = "";
    if (trace_enabled()) fprintf(stderr, "idrex-block: <- %.300s\n", line);

    if (strcmp(type, "hello") == 0) {
        free(g_data_endpoint);
        free(g_state_dir);
        g_data_endpoint = rbp_str(m, "data_endpoint") ? strdup(rbp_str(m, "data_endpoint")) : NULL;
        g_state_dir = rbp_str(m, "state_dir") ? strdup(rbp_str(m, "state_dir")) : NULL;
        if (g_state_dir) {
            char tp[PATH_MAX];
            snprintf(tp, sizeof(tp), "%s/trace", g_state_dir);
            if (access(tp, F_OK) == 0) g_trace = 1;
        }
        int host_rev = (int)rbp_num(m, "api_revision", 0);
        send_welcome(host_rev);
        fprintf(stderr, "idrex-block: handshake ok host_rev=%d using_rev=%d rex=%s idrex=%s\n",
                host_rev, g_api_rev, rbp_str(m, "rex_version") ? rbp_str(m, "rex_version") : "?",
                g_idrex_path);
    } else if (strcmp(type, "ping") == 0) {
        rbp_reply(&g_ctl, id, NULL);
    } else if (strcmp(type, "block.create") == 0) {
        block_t *b = get_block(block_id);
        set_options(b, cJSON_GetObjectItemCaseSensitive(m, "options"));
        set_session(b, rbp_str(m, "session_id"));
        rbp_reply(&g_ctl, id, NULL);
        if (b) rbp_request_checkpoint(&g_ctl, b->id);
    } else if (strcmp(type, "block.restore") == 0) {
        block_t *b = get_block(block_id);
        set_session(b, rbp_str(m, "session_id"));
        const cJSON *opts = cJSON_GetObjectItemCaseSensitive(m, "options");
        if (cJSON_IsObject(opts)) {
            set_options(b, opts);
        } else {
            read_snapshot(b, rbp_str(m, "dir"));
        }
        rbp_reply(&g_ctl, id, NULL);
    } else if (strcmp(type, "block.snapshot") == 0) {
        write_snapshot(find_block(block_id), rbp_str(m, "dir"));
        rbp_reply(&g_ctl, id, NULL);
    } else if (strcmp(type, "block.event") == 0) {
        handle_block_event(find_block(block_id), cJSON_GetObjectItemCaseSensitive(m, "event"));
        rbp_ack(&g_ctl, block_id, rbp_num(m, "seq", 0));
    } else if (strcmp(type, "block.call") == 0) {
        /* No custom methods yet. Resize arrives on the data socket (0x02). */
        rbp_reply(&g_ctl, id, cJSON_CreateObject());
    } else if (strcmp(type, "terminal.open") == 0) {
        handle_terminal_open(m, id);
    } else if (strcmp(type, "data.cancel") == 0) {
        block_t *b = find_block(block_id);
        const char *cause = rbp_str(m, "cause");
        fprintf(stderr, "idrex-block: stream cancelled %s (cause=%s)\n",
                block_id ? block_id : "?", cause ? cause : "?");
        if (b && rbp_num(m, "stream_id", -1) == b->stream_id) close_terminal(b);
    } else if (strcmp(type, "shutdown") == 0) {
        /* Rex saves the blocks first, then waits grace_ms for us to exit. */
        double grace = rbp_num(m, "grace_ms", 5000);
        cJSON_Delete(m);
        shutdown_and_exit((int)grace);
    } else if (strcmp(type, "block.close") == 0) {
        block_t *b = find_block(block_id);
        fprintf(stderr, "idrex-block: block closed %s\n", block_id ? block_id : "?");
        if (b) free_block(b);
        rbp_reply(&g_ctl, id, NULL);
    } else if (cJSON_GetObjectItemCaseSensitive(m, "id")) {
        rbp_reply(&g_ctl, id, cJSON_CreateObject());
    }
    cJSON_Delete(m);
}

/* --- startup ------------------------------------------------------------ */

/* idrex lives next to idrex-block unless IDREX_BIN says otherwise. */
/* Find a bare command name on PATH. */
static int search_path(const char *name, char *out, size_t outsz) {
    const char *path = getenv("PATH");
    if (!path) return -1;
    while (*path) {
        size_t n = strcspn(path, ":");
        snprintf(out, outsz, "%.*s/%s", (int)n, n ? path : ".", name);
        if (access(out, X_OK) == 0) return 0;
        path += n;
        if (*path == ':') path++;
    }
    return -1;
}

/* The plugin's own executable, resolved. */
static int self_path(const char *argv0, char *out) {
    char raw[PATH_MAX];
#if defined(__APPLE__)
    uint32_t sz = sizeof(raw);
    if (_NSGetExecutablePath(raw, &sz) == 0 && realpath(raw, out)) return 0;
#else
    ssize_t n = readlink("/proc/self/exe", raw, sizeof(raw) - 1);
    if (n > 0) {
        raw[n] = '\0';
        if (realpath(raw, out)) return 0;
    }
#endif
    if (strchr(argv0, '/')) return realpath(argv0, out) ? 0 : -1;
    return search_path(argv0, raw, sizeof(raw)) == 0 && realpath(raw, out) ? 0 : -1;
}

/*
 * Find idrex: $IDREX_BIN (a bare name is looked up on PATH), else idrex next
 * to this binary. execv does no PATH search, so the result is a path.
 */
static void locate_idrex(const char *argv0) {
    const char *env = getenv("IDREX_BIN");
    if (env && *env) {
        if (strchr(env, '/') || search_path(env, g_idrex_path, sizeof(g_idrex_path)) != 0) {
            snprintf(g_idrex_path, sizeof(g_idrex_path), "%s", env);
        }
        return;
    }
    char self[PATH_MAX];
    if (self_path(argv0, self) != 0) snprintf(self, sizeof(self), "%s", argv0);
    char *slash = strrchr(self, '/');
    if (slash) {
        *slash = '\0';
        snprintf(g_idrex_path, sizeof(g_idrex_path), "%s/idrex", self);
        /* A development checkout keeps its WADs in ./wads. */
        struct stat st;
        snprintf(g_wad_dir, sizeof(g_wad_dir), "%s/wads", self);
        if (stat(g_wad_dir, &st) != 0 || !S_ISDIR(st.st_mode)) g_wad_dir[0] = '\0';
    } else {
        snprintf(g_idrex_path, sizeof(g_idrex_path), "idrex");
    }
}

/*
 * Find the rex CLI: $REX_BIN_DIR/rex if set, else the binary of the server
 * that launched us (the Rex server is the rex binary), else "rex" on PATH.
 */
static void locate_rex(void) {
    const char *bindir = getenv("REX_BIN_DIR");
    if (bindir && *bindir) {
        snprintf(g_rex_path, sizeof(g_rex_path), "%s/rex", bindir);
        return;
    }
#if defined(__APPLE__)
    char path[PROC_PIDPATHINFO_MAXSIZE];
    if (proc_pidpath(getppid(), path, sizeof(path)) > 0) {
        snprintf(g_rex_path, sizeof(g_rex_path), "%s", path);
        return;
    }
#else
    char link[64], path[PATH_MAX];
    snprintf(link, sizeof(link), "/proc/%d/exe", (int)getppid());
    ssize_t n = readlink(link, path, sizeof(path) - 1);
    if (n > 0) {
        path[n] = '\0';
        snprintf(g_rex_path, sizeof(g_rex_path), "%s", path);
        return;
    }
#endif
    snprintf(g_rex_path, sizeof(g_rex_path), "rex");
}

/* atexit: hang up every game. A stopped game can't act on SIGHUP, so
 * wake it too, or it would be left frozen forever. */
static void shutdown_all(void) {
    for (int i = 0; i < MAX_BLOCKS; i++) {
        block_t *b = &g_blocks[i];
        if (!b->used || b->pid <= 0) continue;
        kill(b->pid, SIGHUP);
        if (b->stopped) kill(b->pid, SIGCONT);
    }
}

/*
 * Stop every game and exit. Children get SIGHUP; any still running when
 * half the server's grace time has passed get SIGKILL, so we always exit
 * before Rex gives up on us.
 */
static void shutdown_and_exit(int grace_ms) {
    fprintf(stderr, "idrex-block: shutting down (grace %d ms)\n", grace_ms);
    for (int i = 0; i < MAX_BLOCKS; i++) {
        if (!g_blocks[i].used) continue;
        if (g_blocks[i].data_fd >= 0) close(g_blocks[i].data_fd);
        g_blocks[i].data_fd = -1;
        stop_game(&g_blocks[i]);
    }
    long long deadline = now_ms() + (grace_ms > 0 ? grace_ms / 2 : 1000);
    for (;;) {
        int alive = 0;
        for (int i = 0; i < MAX_DYING; i++) {
            if (g_dying[i].pid == 0) continue;
            if (waitpid(g_dying[i].pid, NULL, WNOHANG) != 0) g_dying[i].pid = 0;
            else alive++;
        }
        if (!alive) break;
        if (now_ms() >= deadline) {
            for (int i = 0; i < MAX_DYING; i++) {
                if (g_dying[i].pid) {
                    kill(g_dying[i].pid, SIGKILL);
                    waitpid(g_dying[i].pid, NULL, 0);
                }
            }
            break;
        }
        usleep(20000);
    }
    exit(0);
}

/* --- main loop ---------------------------------------------------------- */

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "--version") == 0) {
        printf("idrex-block %s (api revision <= %d)\n", IDREX_BLOCK_VERSION, RBP_MAX_API_REVISION);
        return 0;
    }
    signal(SIGPIPE, SIG_IGN);
    if (rbp_ctl_open_from_env(&g_ctl) != 0) return 2;
    set_cloexec(g_ctl.rfd);
    set_cloexec(g_ctl.wfd);
    locate_idrex(argv[0]);
    locate_rex();

    if (pipe(g_sigchld_pipe) != 0) {
        perror("idrex-block: pipe");
        return 1;
    }
    for (int i = 0; i < 2; i++) {
        set_cloexec(g_sigchld_pipe[i]);
        set_nonblock(g_sigchld_pipe[i]);
    }
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = sigchld_handler;
    sa.sa_flags = SA_RESTART | SA_NOCLDSTOP;
    sigaction(SIGCHLD, &sa, NULL);
    atexit(shutdown_all);

    fprintf(stderr, "idrex-block: start pid=%d rex=%s\n", (int)getpid(), g_rex_path);

    enum { KIND_CTL, KIND_SIG, KIND_DATA, KIND_PTY, KIND_VIEW };
    for (;;) {
        struct pollfd pfds[3 + 2 * MAX_BLOCKS];
        block_t *owners[3 + 2 * MAX_BLOCKS];
        int kinds[3 + 2 * MAX_BLOCKS];
        int n = 0;
        pfds[n] = (struct pollfd){ .fd = g_ctl.rfd, .events = POLLIN };
        owners[n] = NULL;
        kinds[n++] = KIND_CTL;
        pfds[n] = (struct pollfd){ .fd = g_sigchld_pipe[0], .events = POLLIN };
        owners[n] = NULL;
        kinds[n++] = KIND_SIG;
        if (g_view.fd >= 0) {
            pfds[n] = (struct pollfd){ .fd = g_view.fd, .events = POLLIN };
            owners[n] = NULL;
            kinds[n++] = KIND_VIEW;
        }
        for (int i = 0; i < MAX_BLOCKS; i++) {
            block_t *b = &g_blocks[i];
            if (!b->used) continue;
            if (b->data_fd >= 0) {
                pfds[n] = (struct pollfd){ .fd = b->data_fd,
                                           .events = (short)(POLLIN | (b->out_len ? POLLOUT : 0)) };
                owners[n] = b;
                kinds[n++] = KIND_DATA;
            }
            if (b->pty_fd >= 0 && b->out_len < OUT_HIGH) {
                pfds[n] = (struct pollfd){ .fd = b->pty_fd, .events = POLLIN };
                owners[n] = b;
                kinds[n++] = KIND_PTY;
            }
        }

        /* Wake up for the earliest SIGKILL deadline, if any. */
        int timeout = -1;
        long long now = now_ms();
        for (int i = 0; i < MAX_DYING; i++) {
            if (g_dying[i].pid == 0) continue;
            long long left = g_dying[i].deadline_ms - now;
            if (left <= 0) {
                kill(g_dying[i].pid, SIGKILL);
                g_dying[i].deadline_ms = now + 60 * 60 * 1000; /* wait for reap */
                continue;
            }
            if (timeout < 0 || left < timeout) timeout = (int)left;
        }

        int pause_wait = pause_tick(now);
        if (pause_wait >= 0 && (timeout < 0 || pause_wait < timeout)) timeout = pause_wait;
        int view_wait = view_tick(now);
        if (view_wait >= 0 && (timeout < 0 || view_wait < timeout)) timeout = view_wait;

        if (poll(pfds, (nfds_t)n, timeout) < 0) {
            if (errno == EINTR) continue;
            perror("idrex-block: poll");
            return 1;
        }

        for (int i = 0; i < n; i++) {
            short rev = pfds[i].revents;
            if (!rev) continue;
            block_t *b = owners[i];
            switch (kinds[i]) {
            case KIND_CTL: {
                if (rbp_ctl_fill(&g_ctl) != 0) {
                    fprintf(stderr, "idrex-block: control pipe closed, exiting\n");
                    return 0;
                }
                char *line;
                while ((line = rbp_ctl_next_line(&g_ctl)) != NULL) {
                    handle_message(line);
                    free(line);
                }
                break;
            }
            case KIND_SIG: {
                char drain[64];
                while (read(g_sigchld_pipe[0], drain, sizeof(drain)) > 0) {}
                reap_children();
                break;
            }
            case KIND_DATA: {
                if (!b->used || b->data_fd != pfds[i].fd) break; /* closed or replaced this round */
                if (rev & POLLOUT) out_flush(b);
                if (b->data_fd < 0 || !(rev & (POLLIN | POLLHUP | POLLERR))) break;
                unsigned char buf[16384];
                ssize_t r = read(b->data_fd, buf, sizeof(buf));
                if (r > 0) {
                    rbp_deframe(&b->deframer, buf, (size_t)r, on_frame, b);
                    out_flush(b);
                } else if (r == 0 || (errno != EINTR && errno != EAGAIN)) {
                    fprintf(stderr, "idrex-block: terminal closed %s\n", b->id);
                    close_terminal(b);
                }
                break;
            }
            case KIND_PTY:
                if (b->used && b->pty_fd == pfds[i].fd) pump_pty(b);
                break;
            case KIND_VIEW:
                if (g_view.fd == pfds[i].fd) view_pump();
                break;
            }
        }
    }
}
