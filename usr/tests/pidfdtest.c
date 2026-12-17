/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-17
 * SPDX-License-Identifier: MIT
 */

/*
 * The process descriptor test, built against mlibc: pidfd_open's
 * errors and flags, a descriptor for oneself and for a parent, a
 * child's exit seen by poll and by epoll, a descriptor opened on a
 * zombie, signals through a descriptor (and none to a zombie or a
 * reaped process), the process id until it is reaped, and many
 * descriptors made and closed.
 *
 * Exits with the number of failed checks.
 */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/pidfd.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;

#define CHECK(expr)                                                     \
        do {                                                            \
                if (!(expr)) {                                          \
                        printf("pidfdtest: %d: %s\n", __LINE__, #expr); \
                        failures++;                                     \
                }                                                       \
        } while (0)

/* Whether fd is readable within ms milliseconds. */
static int
readable(int fd, int ms)
{
        struct pollfd p = { fd, POLLIN, 0 };

        return poll(&p, 1, ms) == 1 && p.revents == POLLIN;
}

/* A child that exits with 7 once a byte comes down *go (or it closes). */
static pid_t
child_waiting(int go[2])
{
        pid_t pid;
        char c;

        if (pipe(go) != 0)
                return -1;
        fflush(stdout);
        if ((pid = fork()) == 0) {
                close(go[1]);
                (void)read(go[0], &c, 1);
                _exit(7);
        }
        close(go[0]);
        return pid;
}

static int
exited_with(pid_t pid, int code)
{
        int status;

        return waitpid(pid, &status, 0) == pid && WIFEXITED(status) &&
            WEXITSTATUS(status) == code;
}

static void
test_open(void)
{
        int fd;
        char c;

        CHECK(pidfd_open(0, 0) == -1 && errno == EINVAL);
        CHECK(pidfd_open(-1, 0) == -1 && errno == EINVAL);
        CHECK(pidfd_open(getpid(), 0x1000) == -1 && errno == EINVAL);
        CHECK(pidfd_open(29999, 0) == -1 && errno == ESRCH);
        CHECK((fd = pidfd_open(getpid(), 0)) >= 0);
        CHECK(fcntl(fd, F_GETFD) == FD_CLOEXEC);
        CHECK((fcntl(fd, F_GETFL) & O_NONBLOCK) == 0);
        CHECK(pidfd_getpid(fd) == getpid());
        CHECK(!readable(fd, 0));
        CHECK(pidfd_send_signal(fd, 0, NULL, 0) == 0);
        CHECK(pidfd_send_signal(fd, 0, NULL, 1) == -1 && errno == EINVAL);
        CHECK(pidfd_send_signal(fd, 1000, NULL, 0) == -1 && errno == EINVAL);
        CHECK(read(fd, &c, 1) == -1 && errno == EINVAL);
        close(fd);
        CHECK((fd = pidfd_open(getpid(), PIDFD_NONBLOCK)) >= 0);
        CHECK((fcntl(fd, F_GETFL) & O_NONBLOCK) != 0);
        close(fd);
        /* Not a process descriptor. */
        {
                int p[2];

                CHECK(pipe(p) == 0);
                CHECK(pidfd_send_signal(p[0], 0, NULL, 0) == -1 &&
                    errno == EBADF);
                CHECK(pidfd_getpid(p[0]) == -1 && errno == EBADF);
                close(p[0]);
                close(p[1]);
        }
        CHECK(pidfd_send_signal(999, 0, NULL, 0) == -1 && errno == EBADF);
}

static void
test_exit(void)
{
        int go[2], fd, fd2;
        pid_t pid;

        CHECK((pid = child_waiting(go)) > 0);
        CHECK((fd = pidfd_open(pid, 0)) >= 0);
        CHECK(pidfd_getpid(fd) == pid);
        CHECK(!readable(fd, 0));
        CHECK(!readable(fd, 50));
        CHECK(write(go[1], "x", 1) == 1);
        /* Its exit makes it readable, for good. */
        CHECK(readable(fd, 5000));
        CHECK(readable(fd, 0));
        /* A zombie: its id still, but no signals. */
        CHECK(pidfd_getpid(fd) == pid);
        CHECK(pidfd_send_signal(fd, SIGTERM, NULL, 0) == -1 &&
            errno == ESRCH);
        /* Opened on the zombie: readable at once. */
        CHECK((fd2 = pidfd_open(pid, 0)) >= 0);
        CHECK(readable(fd2, 0));
        CHECK(exited_with(pid, 7));
        /* Reaped: no id, no signals, still readable. */
        CHECK(pidfd_getpid(fd) == -1 && errno == ESRCH);
        CHECK(pidfd_send_signal(fd, 0, NULL, 0) == -1 && errno == ESRCH);
        CHECK(readable(fd, 0));
        CHECK(pidfd_open(pid, 0) == -1 && errno == ESRCH);
        close(fd);
        close(fd2);
        close(go[1]);
}

static void
test_epoll(void)
{
        struct epoll_event ev;
        int go[2], ep, fd;
        pid_t pid;

        CHECK((ep = epoll_create1(EPOLL_CLOEXEC)) >= 0);
        CHECK((pid = child_waiting(go)) > 0);
        CHECK((fd = pidfd_open(pid, 0)) >= 0);
        memset(&ev, 0, sizeof(ev));
        ev.events = EPOLLIN;
        ev.data.u64 = 77;
        CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev) == 0);
        CHECK(epoll_wait(ep, &ev, 1, 0) == 0);
        close(go[1]);           /* the child reads end of file and exits */
        memset(&ev, 0, sizeof(ev));
        CHECK(epoll_wait(ep, &ev, 1, 5000) == 1);
        CHECK(ev.events == EPOLLIN && ev.data.u64 == 77);
        CHECK(exited_with(pid, 7));
        close(fd);
        close(ep);
}

static void
test_signal(void)
{
        int go[2], fd, status;
        pid_t pid;

        CHECK((pid = child_waiting(go)) > 0);
        CHECK((fd = pidfd_open(pid, 0)) >= 0);
        CHECK(pidfd_send_signal(fd, SIGTERM, NULL, 0) == 0);
        CHECK(readable(fd, 5000));
        CHECK(waitpid(pid, &status, 0) == pid && WIFSIGNALED(status) &&
            WTERMSIG(status) == SIGTERM);
        close(fd);
        close(go[1]);
}

/* A child's descriptor for its parent: open, not readable. */
static void
test_parent(void)
{
        pid_t pid;

        fflush(stdout);
        if ((pid = fork()) == 0) {
                int fd = pidfd_open(getppid(), 0);

                _exit(fd >= 0 && !readable(fd, 0) &&
                    pidfd_getpid(fd) == getppid() ? 0 : 1);
        }
        CHECK(pid > 0 && exited_with(pid, 0));
}

static void
test_many(void)
{
        for (int i = 0; i < 100; i++) {
                int go[2], fd[3];
                pid_t pid;

                CHECK((pid = child_waiting(go)) > 0);
                for (int j = 0; j < 3; j++)
                        CHECK((fd[j] = pidfd_open(pid, 0)) >= 0);
                if (i % 3 == 0)
                        for (int j = 0; j < 3; j++)
                                close(fd[j]);
                close(go[1]);
                CHECK(exited_with(pid, 7));
                if (i % 3 != 0) {
                        CHECK(readable(fd[0], 0));
                        for (int j = 0; j < 3; j++)
                                close(fd[j]);
                }
        }
}

int
main(void)
{
        setvbuf(stdout, NULL, _IONBF, 0);
        alarm(60);
        test_open();
        test_exit();
        test_epoll();
        test_signal();
        test_parent();
        test_many();
        printf("pidfdtest: %d failures\n", failures);
        return failures;
}
