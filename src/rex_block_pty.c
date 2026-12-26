#include "rex_block_pty.h"

#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <util.h>
#else
#include <pty.h>
#endif

static void fill_winsize(struct winsize *ws, int cols, int rows, int px_w, int px_h) {
    memset(ws, 0, sizeof(*ws));
    ws->ws_col = (unsigned short)(cols > 0 ? cols : 80);
    ws->ws_row = (unsigned short)(rows > 0 ? rows : 24);
    ws->ws_xpixel = (unsigned short)(px_w > 0 ? px_w : 0);
    ws->ws_ypixel = (unsigned short)(px_h > 0 ? px_h : 0);
}

pid_t rbp_pty_spawn(const rbp_spawn_t *s, int *master) {
    struct winsize ws;
    fill_winsize(&ws, s->cols, s->rows, s->px_w, s->px_h);

    int fd = -1;
    pid_t pid = forkpty(&fd, NULL, NULL, &ws);
    if (pid < 0) {
        perror("idrex-block: forkpty");
        return -1;
    }
    if (pid == 0) {
        /* Child. Dispositions set to SIG_IGN survive exec; put them back. */
        signal(SIGPIPE, SIG_DFL);
        signal(SIGCHLD, SIG_DFL);
        if (s->cwd && chdir(s->cwd) != 0) {
            perror("idrex-block: chdir");
        }
        if (s->env_add) {
            for (char *const *e = s->env_add; *e; e++) putenv(strdup(*e));
        }
        if (s->stderr_path) {
            int lfd = open(s->stderr_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
            if (lfd >= 0) {
                dup2(lfd, STDERR_FILENO);
                close(lfd);
            }
        }
        execv(s->path, s->argv);
        fprintf(stderr, "idrex-block: exec %s failed\n", s->path);
        _exit(127);
    }

    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    *master = fd;
    return pid;
}

int rbp_pty_resize(int master, int cols, int rows, int px_w, int px_h) {
    struct winsize ws;
    fill_winsize(&ws, cols, rows, px_w, px_h);
    return ioctl(master, TIOCSWINSZ, &ws);
}
