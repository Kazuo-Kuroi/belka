/* SPDX-License-Identifier: MIT */
/*
 * uk_spawn.c - starting programs with fork and execve only.
 *
 * posix_spawn is not used: some target platforms predate POSIX 2008.
 * Everything the child needs (arguments, environment, home folder) is
 * prepared before fork, and the child makes only async-signal-safe calls
 * before execve.
 */
/* Nothing newer than POSIX.1-2001 is used. */
#define _POSIX_C_SOURCE 200112L

#include "uk_spawn.h"

#include <errno.h>
#include <stdbool.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

#define VAR "UKIYOE_DISPLAY="

/* Signals reset to their default action: every one up to this number
 * (enough for the realtime signals on Linux and the BSDs). */
#define SIG_LIMIT 65

/* Descriptors closed in the child, at most: they are all close-on-exec
 * already, so this only catches ones a library opened without it. */
#define FD_LIMIT 4096

/* The server's environment with UKIYOE_DISPLAY replaced. malloc'd: the
 * array and the one new string. */
static char **make_env(const char *display, char **var)
{
    size_t n = 0;
    while (environ && environ[n])
        n++;
    char **env = malloc((n + 2) * sizeof *env);
    size_t dl = strlen(display);
    *var = malloc(sizeof VAR + dl);
    if (!env || !*var) {
        free(env);
        free(*var);
        *var = NULL;
        return NULL;
    }
    memcpy(*var, VAR, sizeof VAR - 1);
    memcpy(*var + sizeof VAR - 1, display, dl + 1);
    size_t k = 0;
    for (size_t i = 0; i < n; i++)
        if (strncmp(environ[i], VAR, sizeof VAR - 1))
            env[k++] = environ[i];
    env[k++] = *var;
    env[k] = NULL;
    return env;
}

/* In the child: report errno on the pipe and exit. */
static void child_fail(int fd)
{
    int e = errno;
    ssize_t w = write(fd, &e, sizeof e);
    (void)w;
    _exit(127);
}

static void child(char *const argv[], char *const env[], const char *home,
                  int report)
{
    if (setsid() < 0)
        child_fail(report);

    sigset_t none;
    sigemptyset(&none);
    if (sigprocmask(SIG_SETMASK, &none, NULL) < 0)
        child_fail(report);
    struct sigaction dfl;
    memset(&dfl, 0, sizeof dfl);
    dfl.sa_handler = SIG_DFL;
    sigemptyset(&dfl.sa_mask);
    for (int sig = 1; sig < SIG_LIMIT; sig++)
        if (sig != SIGKILL && sig != SIGSTOP)
            sigaction(sig, &dfl, NULL); /* fails for invalid numbers */

    int null = open("/dev/null", O_RDONLY);
    if (null < 0)
        child_fail(report);
    if (null != 0) {
        if (dup2(null, 0) < 0)
            child_fail(report);
        close(null);
    }
    long max = sysconf(_SC_OPEN_MAX);
    if (max < 0 || max > FD_LIMIT)
        max = FD_LIMIT;
    for (int fd = 3; fd < max; fd++)
        if (fd != report)
            close(fd);

    if (home && chdir(home) < 0) {
        /* No home folder: run where the server runs. */
    }
    execve("/bin/sh", argv, env);
    child_fail(report);
}

static pid_t spawn(const char *command, const char *display, bool detached)
{
    if (!command || !*command) {
        errno = EINVAL;
        return -1;
    }
    char *argv[] = { "sh", "-c", (char *)command, NULL };
    const char *home = getenv("HOME");
    if (home && !*home)
        home = NULL;
    char *var = NULL;
    char **env = display ? make_env(display, &var) : environ;
    if (!env)
        return -1;

    /* The child writes errno here if it cannot exec; a successful exec
     * closes it (close-on-exec), and the parent reads end of file. */
    int p[2];
    if (pipe(p) < 0) {
        if (display)
            free(env);
        free(var);
        return -1;
    }
    if (fcntl(p[0], F_SETFD, FD_CLOEXEC) < 0 ||
        fcntl(p[1], F_SETFD, FD_CLOEXEC) < 0) {
        int e = errno;
        close(p[0]);
        close(p[1]);
        if (display)
            free(env);
        free(var);
        errno = e;
        return -1;
    }

    pid_t pid = fork();
    if (pid == 0) {
        close(p[0]);
        if (detached) {
            /* The middle child exits at once; the grandchild runs the
             * command, an orphan from the start. */
            pid_t g = fork();
            if (g < 0)
                child_fail(p[1]);
            if (g > 0)
                _exit(0);
        }
        child(argv, env, home, p[1]);
    }
    int e = errno;
    close(p[1]);
    if (display)
        free(env);
    free(var);
    if (pid < 0) {
        close(p[0]);
        errno = e;
        return -1;
    }

    int child_errno = 0;
    ssize_t r;
    do
        r = read(p[0], &child_errno, sizeof child_errno);
    while (r < 0 && errno == EINTR);
    close(p[0]);
    if (detached || r == (ssize_t)sizeof child_errno) {
        /* The middle child, or one that never ran the command: collect
         * it now. */
        while (waitpid(pid, NULL, 0) < 0 && errno == EINTR)
            ;
    }
    if (r == (ssize_t)sizeof child_errno) {
        errno = child_errno;
        return -1;
    }
    return pid;
}

pid_t uk_spawn(const char *command, const char *display)
{
    return spawn(command, display, false);
}

int uk_spawn_detached(const char *command, const char *display)
{
    return spawn(command, display, true) < 0 ? -1 : 0;
}
