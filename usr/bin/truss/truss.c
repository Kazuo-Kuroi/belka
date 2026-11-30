/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-29
 * SPDX-License-Identifier: MIT
 */

/*
 * truss [-f] [-o file] command [argument ...]
 * truss [-f] [-o file] -p pid
 *
 * The system calls a process makes, and the signals it receives, as
 * System V's truss shows them, through /proc (<sys/procfs.h>): each
 * call's name and arguments, then "= result", or "Err#n NAME" if it
 * failed; strings are shown for the calls that take a path. A command
 * is started held until its tracing is set up (a pipe), so its first
 * exec is seen; -p takes a running process instead, and lets it go
 * when truss ends (run on last close). -f follows children: each is
 * traced by a truss process of its own, its lines marked with its pid.
 * Output goes to standard error, or to -o's file.
 *
 * truss exits with the command's exit status, or 0 with -p.
 */

#define _XOPEN_SOURCE 700

#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../../../sys/sys/procfs.h"

#include "sysnames.h"           /* sysname[n], from mlibc's numbers */

#define NNAMES  (sizeof(sysname) / sizeof(sysname[0]))

static const char *prog = "truss";
static FILE *out;
static int follow;
static int show_pid;

/* Calls whose first argument (or second, for the *at calls) is a path. */
static const char *const path1[] = {
        "open", "creat", "unlink", "chdir", "chmod", "chown", "mkdir",
        "rmdir", "stat", "lstat", "access", "execve", "rename", "link",
        "symlink", "readlink", "chroot", "truncate", "mknod", "lchown",
        "statvfs", "utime", "mount", "umount", NULL,
};
static const char *const path2[] = {
        "openat", "fstatat", "unlinkat", "mkdirat", "fchmodat",
        "fchownat", "faccessat", "renameat", "readlinkat", "utimensat",
        NULL,
};

static int
in(const char *const *list, const char *name)
{
        for (; *list != NULL; list++)
                if (strcmp(*list, name) == 0)
                        return 1;
        return 0;
}

static const char *
callname(int n, char *buf, size_t len)
{
        if (n >= 0 && (size_t)n < NNAMES && sysname[n] != NULL)
                return sysname[n];
        snprintf(buf, len, "syscall#%d", n);
        return buf;
}

static void
line(pid_t pid, const char *fmt, ...)
{
        va_list ap;

        if (show_pid)
                fprintf(out, "%5d: ", (int)pid);
        va_start(ap, fmt);
        vfprintf(out, fmt, ap);
        va_end(ap);
        fflush(out);
}

/* A string of the traced process's, at addr, quoted (at most 40 bytes). */
static void
string(int fd, uint64_t addr, char *buf, size_t len)
{
        char s[41];
        ssize_t n;
        size_t k = 0;

        if (addr == 0) {
                snprintf(buf, len, "NULL");
                return;
        }
        n = pread(fd, s, sizeof(s) - 1, (off_t)addr);
        if (n <= 0) {
                snprintf(buf, len, "0x%llx", (unsigned long long)addr);
                return;
        }
        s[n] = '\0';
        buf[k++] = '"';
        for (ssize_t i = 0; i < n && s[i] != '\0' && k + 5 < len; i++) {
                unsigned char c = (unsigned char)s[i];

                if (c == '\n') {
                        buf[k++] = '\\';
                        buf[k++] = 'n';
                } else if (c < 32 || c > 126) {
                        k += (size_t)snprintf(buf + k, len - k, "\\%03o", c);
                } else {
                        buf[k++] = (char)c;
                }
        }
        if (strlen(s) == sizeof(s) - 1)
                k += (size_t)snprintf(buf + k, len - k, "...");
        buf[k++] = '"';
        buf[k] = '\0';
}

/* The arguments of a call stopped at its entry. */
static void
arguments(int fd, const struct prstatus *st, char *buf, size_t len)
{
        char nb[24], s[64];
        const char *name = callname(st->pr_syscall, nb, sizeof(nb));
        int strarg = in(path1, name) ? 0 : in(path2, name) ? 1 : -1;
        size_t k = 0;

        for (int i = 0; i < 3 && k < len; i++) {
                if (i == strarg)
                        string(fd, (uint64_t)st->pr_sysarg[i], s, sizeof(s));
                else if (st->pr_sysarg[i] >= -4096 &&
                    st->pr_sysarg[i] <= 0x100000)
                        snprintf(s, sizeof(s), "%lld",
                            (long long)st->pr_sysarg[i]);
                else
                        snprintf(s, sizeof(s), "0x%llx",
                            (unsigned long long)st->pr_sysarg[i]);
                k += (size_t)snprintf(buf + k, len - k, "%s%s",
                    i > 0 ? ", " : "", s);
        }
}

static void trace(pid_t, int, int);

/* -f: a new child, traced by a process of truss's own. */
static void
follow_child(pid_t child)
{
        char path[32];
        int fd;

        snprintf(path, sizeof(path), "/proc/%05d", (int)child);
        if ((fd = open(path, O_RDWR)) < 0) {
                line(child, "    *** cannot follow: %s\n", strerror(errno));
                return;
        }
        if (fork() == 0) {
                trace(child, fd, 1);
                _exit(0);
        }
        close(fd);
}

/*
 * Trace pid through fd until it ends. started: report from the first
 * event (a command's events before its exec are truss's own).
 */
static void
trace(pid_t pid, int fd, int started)
{
        struct prstatus st;
        char entry[256] = "", nb[24];

        (void)ioctl(fd, PIOCSRLC, 0);
        for (;;) {
                const char *name;

                if (ioctl(fd, PIOCWSTOP, &st) != 0) {
                        if (errno == EINTR)
                                continue;
                        return;         /* it has ended */
                }
                name = callname(st.pr_syscall, nb, sizeof(nb));
                switch (st.pr_why) {
                case PR_SYSENTRY:
                        if (!started && strcmp(name, "execve") == 0)
                                started = 1;
                        arguments(fd, &st, entry, sizeof(entry));
                        if (started && (strcmp(name, "exit") == 0 ||
                            strcmp(name, "execve") == 0))
                                line(pid, "%s(%s)\n", name, entry);
                        break;
                case PR_SYSEXIT:
                        if (!started || strcmp(name, "execve") == 0)
                                break;
                        if (st.pr_errno != 0)
                                line(pid, "%s(%s) Err#%d %s\n", name, entry,
                                    st.pr_errno, strerror(st.pr_errno));
                        else
                                line(pid, "%s(%s) = %lld\n", name, entry,
                                    (long long)st.pr_rval1);
                        if (follow && (strcmp(name, "fork") == 0 ||
                            strcmp(name, "fork1") == 0 ||
                            strcmp(name, "vfork") == 0 ||
                            strcmp(name, "forkall") == 0) &&
                            st.pr_rval2 == 0 && st.pr_rval1 > 0)
                                follow_child((pid_t)st.pr_rval1);
                        break;
                case PR_SIGNALLED:
                        if (started)
                                line(pid, "    Received signal #%d, %s\n",
                                    st.pr_what, strsignal(st.pr_what));
                        break;
                default:
                        break;
                }
                if (ioctl(fd, PIOCRUN, 0) != 0 && errno == ENOENT)
                        return;
        }
}

/* Every call at entry and exit, every signal but SIGKILL. */
static int
trace_all(int fd)
{
        sysset_t set;
        uint64_t sigs = ~(uint64_t)0 & ~((uint64_t)1 << (SIGKILL - 1));

        prfillset(&set);
        if (ioctl(fd, PIOCSENTRY, &set) != 0 ||
            ioctl(fd, PIOCSEXIT, &set) != 0 ||
            ioctl(fd, PIOCSTRACE, &sigs) != 0 ||
            (follow && ioctl(fd, PIOCSFORK, 0) != 0))
                return -1;
        return 0;
}

static void
usage(void)
{
        fprintf(stderr, "usage: %s [-f] [-o file] command [argument ...]\n"
            "       %s [-f] [-o file] -p pid\n", prog, prog);
        exit(2);
}

int
main(int argc, char **argv)
{
        pid_t pid = 0, target = 0;
        int c, fd, gate[2], status;
        char path[32], go = 'g';

        out = stderr;
        while ((c = getopt(argc, argv, "fo:p:")) != -1) {
                switch (c) {
                case 'f':
                        follow = show_pid = 1;
                        break;
                case 'o':
                        if ((out = fopen(optarg, "w")) == NULL) {
                                fprintf(stderr, "%s: %s: %s\n", prog, optarg,
                                    strerror(errno));
                                return 2;
                        }
                        break;
                case 'p':
                        target = (pid_t)strtol(optarg, NULL, 10);
                        break;
                default:
                        usage();
                }
        }
        argc -= optind;
        argv += optind;
        if ((target == 0) == (argc == 0))
                usage();

        if (target != 0) {
                snprintf(path, sizeof(path), "/proc/%05d", (int)target);
                if ((fd = open(path, O_RDWR | O_EXCL)) < 0 ||
                    trace_all(fd) != 0) {
                        fprintf(stderr, "%s: %d: %s\n", prog, (int)target,
                            strerror(errno));
                        return 2;
                }
                signal(SIGINT, SIG_DFL);        /* the last close lets go */
                trace(target, fd, 1);
                return 0;
        }

        /* A command, held on a pipe until it is traced. */
        if (pipe(gate) != 0 || (pid = fork()) < 0) {
                perror(prog);
                return 2;
        }
        if (pid == 0) {
                close(gate[1]);
                if (read(gate[0], &go, 1) != 1)
                        _exit(127);
                close(gate[0]);
                execvp(argv[0], argv);
                fprintf(stderr, "%s: %s: %s\n", prog, argv[0],
                    strerror(errno));
                _exit(127);
        }
        close(gate[0]);
        snprintf(path, sizeof(path), "/proc/%05d", (int)pid);
        if ((fd = open(path, O_RDWR | O_EXCL)) < 0 || trace_all(fd) != 0) {
                fprintf(stderr, "%s: %s: %s\n", prog, path, strerror(errno));
                kill(pid, SIGKILL);
                return 2;
        }
        (void)write(gate[1], &go, 1);
        close(gate[1]);
        trace(pid, fd, 0);
        close(fd);
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
                continue;
        while (wait(NULL) > 0)                  /* -f's tracers */
                continue;
        if (WIFSIGNALED(status)) {
                line(pid, "    *** killed by signal %d\n", WTERMSIG(status));
                return 128 + WTERMSIG(status);
        }
        return WEXITSTATUS(status);
}
