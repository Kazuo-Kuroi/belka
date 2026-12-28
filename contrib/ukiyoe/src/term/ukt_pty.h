/* SPDX-License-Identifier: MIT */
/*
 * ukt_pty.h - pseudo-terminals for ukiyoe-term.
 *
 * This is the whole of what the terminal needs from the system: a
 * program running on the slave side of a pty, the master side's
 * descriptor to read its output from and write keys to, the window size
 * passed on, and the program's exit. ukt_pty_unix.c implements it for
 * Unix systems, choosing at build time among the ways they open a pty
 * (see ukt_pty_methods); a platform that does it differently provides
 * its own file with these functions instead.
 *
 * Programs start with fork and execve (no posix_spawn): the child makes
 * only async-signal-safe calls before execve.
 */
#ifndef UKIYOE_UKT_PTY_H
#define UKIYOE_UKT_PTY_H

#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

typedef struct ukt_pty ukt_pty;

typedef struct ukt_pty_spec {
    /* The program and its arguments; NULL runs the user's shell ($SHELL,
     * else the password file's, else /bin/sh). */
    const char *const *argv;
    /* Start it as a login shell (argv[0] with a leading '-'). */
    bool               login;
    /* TERM for the program; NULL leaves the environment's. */
    const char        *term;
    /* More "NAME=value" settings for its environment, NULL-terminated;
     * they replace variables of the same name. May be NULL. */
    const char *const *env;
    /* Folder to start in; NULL: the caller's. */
    const char        *cwd;
    /* Initial size in characters, and in pixels (0 if unknown). */
    int                cols, rows, px_w, px_h;
    /* The erase character the line discipline starts with (what
     * Backspace sends), or -1 to leave the system's default. */
    int                erase;
} ukt_pty_spec;

/* Open a pty and start the program on it. Returns NULL with errno set
 * if no pty could be opened or the program could not be started (then
 * ENOENT, EACCES, ... from execve). */
ukt_pty   *ukt_pty_spawn(const ukt_pty_spec *spec);

/* The master side: non-blocking and close-on-exec. Read the program's
 * output from it and write input to it. A read failing with EIO (or
 * returning 0) means the slave side was closed: the program ended. */
int        ukt_pty_fd(const ukt_pty *p);
pid_t      ukt_pty_pid(const ukt_pty *p);

/* Tell the program its new size (it gets SIGWINCH). Returns 0, or -1
 * with errno ENOTSUP where the system cannot pass sizes on. */
int        ukt_pty_resize(ukt_pty *p, int cols, int rows, int px_w, int px_h);

/* Has the program exited? 1 with its wait status in *status (may be
 * NULL), 0 if it is still running, -1 on error. Never blocks. */
int        ukt_pty_reap(ukt_pty *p, int *status);

/* Close the master side (the program's session gets SIGHUP), reap the
 * program if it has exited, and free p. A program that ignores the
 * hang-up is left to init. */
void       ukt_pty_close(ukt_pty *p);

/* ---- Methods ------------------------------------------------------------
 *
 * The ways this build can open a pty, tried in this order:
 *   "posix_openpt"   posix_openpt, grantpt, unlockpt, ptsname (XSI)
 *   "ptmx"           the SVR4 clone device /dev/ptmx, then the same
 *   "openpty"        the BSD openpty()
 *   "bsd"            the old BSD /dev/ptyXY and /dev/ttyXY pairs
 * On a STREAMS system the slave gets ptem, ldterm and ttcompat pushed
 * when it has no line discipline yet. */

/* The names of the methods built in, in the order they are tried;
 * returns how many there are. */
int         ukt_pty_methods(const char **names, int max);
/* Try only the method named (for tests and for --pty-method); NULL tries
 * them all again. Returns 0, or -1 if this build has no such method. */
int         ukt_pty_use_method(const char *name);
/* The method that opened p. */
const char *ukt_pty_method(const ukt_pty *p);
/* The slave side's device name, as the program sees it (its tty). */
const char *ukt_pty_name(const ukt_pty *p);

#endif /* UKIYOE_UKT_PTY_H */
