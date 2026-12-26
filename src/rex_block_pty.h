/*
 * rex_block_pty: run a program on a pseudo-terminal for one block.
 *
 * The child gets the pty slave as its controlling terminal, so a program
 * that opens /dev/tty, sets raw mode, reads TIOCGWINSZ and handles SIGWINCH
 * (as idrex does) behaves exactly as it would in a normal terminal pane.
 */
#ifndef REX_BLOCK_PTY_H
#define REX_BLOCK_PTY_H

#include <sys/types.h>

typedef struct {
    const char *path;        /* program to exec */
    char *const *argv;       /* NULL-terminated, argv[0] included */
    const char *cwd;         /* working directory, or NULL */
    char *const *env_add;    /* "KEY=VALUE" entries to set, NULL-terminated, or NULL */
    const char *stderr_path; /* file for the child's stderr, or NULL */
    int cols, rows;
    int px_w, px_h;          /* pane size in pixels, 0 if unknown */
} rbp_spawn_t;

/*
 * Fork the program on a new pty. On success returns the child's pid and
 * stores the non-blocking, close-on-exec master fd in *master. Returns -1
 * on failure.
 */
pid_t rbp_pty_spawn(const rbp_spawn_t *s, int *master);

/* Set the pty size; the kernel sends SIGWINCH to the child if it changed. */
int rbp_pty_resize(int master, int cols, int rows, int px_w, int px_h);

#endif
