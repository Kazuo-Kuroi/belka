/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-29
 * SPDX-License-Identifier: MIT
 */

/*
 * proctest: /proc control, on a forked child of this program (the same
 * addresses): a requested stop and its status and registers; the
 * child's memory read and written through its file; a stop at a call's
 * entry, then one at its exit with the result; a call aborted at its
 * entry; a traced signal the tracer clears; a second exclusive opener
 * refused; and the child let go on the last close. Prints "proctest: N
 * failures" and exits with N.
 */

#define _XOPEN_SOURCE 700

#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "../../sys/sys/procfs.h"

#define SYS_GETPID      20

static int failures;

#define CHECK(e)                                                        \
        do {                                                            \
                if (!(e)) {                                             \
                        printf("proctest: %d: %s\n", __LINE__, #e);     \
                        failures++;                                     \
                }                                                       \
        } while (0)

static char marker[32] = "belka-proctest";
static volatile int got_usr1;
static volatile long result;
static volatile int result_errno;

static void
on_usr1(int sig)
{
        (void)sig;
        got_usr1 = 1;
}

/* The child: steps when its pipe says, reporting through the parent. */
static void
child(int rfd, int wfd)
{
        char c;

        signal(SIGUSR1, on_usr1);
        for (;;) {
                if (read(rfd, &c, 1) != 1)
                        _exit(0);
                switch (c) {
                case 'p':               /* a getpid, to be stopped at */
                        errno = 0;
                        result = (long)getpid();
                        result_errno = errno;
                        break;
                case 'm':               /* the marker, as now */
                        break;
                case 'q':
                        _exit(marker[0] == 'B' ? 7 : 1);
                }
                c = got_usr1 ? 'U' : marker[0];
                (void)write(wfd, &c, 1);
        }
}

static int
step(int tochild, int fromchild, char c)
{
        char r = 0;

        if (write(tochild, &c, 1) != 1 || read(fromchild, &r, 1) != 1)
                return -1;
        return r;
}

int
main(void)
{
        int down[2], up[2], fd, fd2, status, sig;
        struct prstatus st;
        struct prrun run;
        sysset_t set;
        int64_t regs[PRNGREG];
        char path[32], buf[32];
        uint64_t mask;
        pid_t pid;

        if (pipe(down) != 0 || pipe(up) != 0)
                return 1;
        if ((pid = fork()) == 0) {
                close(down[1]);
                close(up[0]);
                child(down[0], up[1]);
        }
        close(down[0]);
        close(up[1]);
        snprintf(path, sizeof(path), "/proc/%05d", (int)pid);
        fd = open(path, O_RDWR | O_EXCL);
        CHECK(fd >= 0);
        if (fd < 0) {
                kill(pid, SIGKILL);
                printf("proctest: %d failures\n", failures);
                return failures;
        }
        CHECK(open(path, O_RDWR) < 0 && errno == EBUSY);    /* excluded */
        CHECK(ioctl(fd, PIOCSRLC, 0) == 0);

        /* A requested stop: it is blocked in read, which the stop ends. */
        CHECK(ioctl(fd, PIOCSTOP, &st) == 0);
        CHECK((st.pr_flags & PR_STOPPED) != 0 && st.pr_why == PR_REQUESTED);
        CHECK(st.pr_pid == pid && st.pr_ppid == getpid());
        CHECK(ioctl(fd, PIOCGREG, regs) == 0 && regs[17] != 0); /* RIP */
        CHECK(ioctl(fd, PIOCSTATUS, &st) == 0 &&
            (st.pr_flags & PR_STOPPED) != 0);

        /* Its memory: read, then written. */
        CHECK(pread(fd, buf, sizeof(marker), (off_t)(uintptr_t)marker) ==
            (ssize_t)sizeof(marker) && strcmp(buf, "belka-proctest") == 0);
        CHECK(pwrite(fd, "B", 1, (off_t)(uintptr_t)marker) == 1);
        CHECK(pread(fd, buf, 1, 0) < 0);                /* nothing at 0 */
        CHECK(ioctl(fd, PIOCRUN, 0) == 0);
        CHECK(ioctl(fd, PIOCRUN, 0) < 0 && errno == EBUSY);    /* running */
        CHECK(step(down[1], up[0], 'm') == 'B');

        /* A stop at getpid's entry, then at its exit with its result. */
        premptyset(&set);
        praddset(&set, SYS_GETPID);
        CHECK(ioctl(fd, PIOCSENTRY, &set) == 0);
        CHECK(ioctl(fd, PIOCSEXIT, &set) == 0);
        CHECK(write(down[1], "p", 1) == 1);
        CHECK(ioctl(fd, PIOCWSTOP, &st) == 0);
        CHECK(st.pr_why == PR_SYSENTRY && st.pr_what == SYS_GETPID);
        CHECK(ioctl(fd, PIOCRUN, 0) == 0);
        CHECK(ioctl(fd, PIOCWSTOP, &st) == 0);
        CHECK(st.pr_why == PR_SYSEXIT && st.pr_what == SYS_GETPID &&
            st.pr_rval1 == pid && st.pr_errno == 0);
        CHECK(ioctl(fd, PIOCRUN, 0) == 0);
        CHECK(read(up[0], buf, 1) == 1);

        /* Aborted at its entry: the call fails with EINTR. */
        premptyset(&set);
        CHECK(ioctl(fd, PIOCSEXIT, &set) == 0);
        CHECK(write(down[1], "p", 1) == 1);
        CHECK(ioctl(fd, PIOCWSTOP, &st) == 0 && st.pr_why == PR_SYSENTRY);
        memset(&run, 0, sizeof(run));
        run.pr_flags = PRSABORT;
        CHECK(ioctl(fd, PIOCRUN, &run) == 0);
        CHECK(read(up[0], buf, 1) == 1);
        CHECK(ioctl(fd, PIOCSENTRY, &set) == 0);        /* none now */
        CHECK(ioctl(fd, PIOCSTOP, &st) == 0);
        CHECK(pread(fd, buf, sizeof(long), (off_t)(uintptr_t)&result) ==
            (ssize_t)sizeof(long) && *(long *)buf == -1);

        /* A traced signal, cleared: the handler never runs. */
        mask = (uint64_t)1 << (SIGUSR1 - 1);
        CHECK(ioctl(fd, PIOCSTRACE, &mask) == 0);
        CHECK(ioctl(fd, PIOCRUN, 0) == 0);
        sig = SIGUSR1;
        CHECK(ioctl(fd, PIOCKILL, &sig) == 0);
        CHECK(ioctl(fd, PIOCWSTOP, &st) == 0 &&
            st.pr_why == PR_SIGNALLED && st.pr_what == SIGUSR1 &&
            st.pr_cursig == SIGUSR1);
        memset(&run, 0, sizeof(run));
        run.pr_flags = PRCSIG;
        CHECK(ioctl(fd, PIOCRUN, &run) == 0);
        CHECK(step(down[1], up[0], 'm') == 'B');        /* not 'U' */

        /* Let go on the last close: it runs on, and ends as asked. */
        CHECK(ioctl(fd, PIOCSTOP, &st) == 0);
        close(fd);
        fd2 = open(path, O_RDONLY);
        CHECK(fd2 >= 0 && ioctl(fd2, PIOCSTATUS, &st) == 0 &&
            (st.pr_flags & PR_STOPPED) == 0 && st.pr_sigtrace == 0);
        CHECK(ioctl(fd2, PIOCSTOP, &st) < 0 && errno == EBADF);
        if (fd2 >= 0)
                close(fd2);
        CHECK(write(down[1], "q", 1) == 1);
        CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) &&
            WEXITSTATUS(status) == 7);
        CHECK(open(path, O_RDONLY) < 0 && errno == ENOENT);

        printf("proctest: %d failures\n", failures);
        return failures;
}
