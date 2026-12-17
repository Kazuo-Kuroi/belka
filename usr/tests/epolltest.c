/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-17
 * SPDX-License-Identifier: MIT
 */

/*
 * The epoll test, built against mlibc: creating instances, the
 * errors of epoll_ctl, level-triggered, edge-triggered and one-shot
 * items, events on pipes and sockets, a hang-up, registrations going
 * with a file's last close (and staying with a duplicate), waits
 * woken by another process, timeouts, signals and the wait's signal
 * mask, more ready items than a wait takes, and poll() of an instance.
 *
 * Exits with the number of failed checks.
 */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures;

#define CHECK(expr)                                                     \
        do {                                                            \
                if (!(expr)) {                                          \
                        printf("epolltest: %d: %s\n", __LINE__, #expr); \
                        failures++;                                     \
                }                                                       \
        } while (0)

static volatile sig_atomic_t alarms;

static void
on_alarm(int sig)
{
        (void)sig;
        alarms++;
}

/* SIGALRM once, in ms milliseconds. */
static void
alarm_ms(int ms)
{
        struct itimerval it;

        memset(&it, 0, sizeof(it));
        it.it_value.tv_usec = ms * 1000;
        (void)setitimer(ITIMER_REAL, &it, NULL);
}

static long
now_ms(void)
{
        struct timespec ts;

        clock_gettime(CLOCK_MONOTONIC, &ts);
        return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static int
add(int ep, int fd, uint32_t events, uint64_t data)
{
        struct epoll_event ev;

        memset(&ev, 0, sizeof(ev));
        ev.events = events;
        ev.data.u64 = data;
        return epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev);
}

static int
mod(int ep, int fd, uint32_t events, uint64_t data)
{
        struct epoll_event ev;

        memset(&ev, 0, sizeof(ev));
        ev.events = events;
        ev.data.u64 = data;
        return epoll_ctl(ep, EPOLL_CTL_MOD, fd, &ev);
}

/* A wait for one event: its count, the event in *ev. */
static int
wait1(int ep, struct epoll_event *ev, int ms)
{
        memset(ev, 0, sizeof(*ev));
        return epoll_wait(ep, ev, 1, ms);
}

/* In a child, after ms milliseconds, write a byte to fd; its pid. */
static pid_t
write_later(int fd, int ms)
{
        pid_t pid;

        fflush(stdout);
        if ((pid = fork()) == 0) {
                usleep((useconds_t)ms * 1000);
                _exit(write(fd, "w", 1) == 1 ? 0 : 1);
        }
        return pid;
}

static int
reaped(pid_t pid)
{
        int status;

        return pid > 0 && waitpid(pid, &status, 0) == pid &&
            WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static void
test_create(void)
{
        int ep, ep2;

        CHECK((ep = epoll_create1(0)) >= 0);
        CHECK(fcntl(ep, F_GETFD) == 0);
        CHECK((ep2 = epoll_create1(EPOLL_CLOEXEC)) >= 0);
        CHECK(fcntl(ep2, F_GETFD) == FD_CLOEXEC);
        close(ep2);
        CHECK(epoll_create1(0x1234) == -1 && errno == EINVAL);
        CHECK((ep2 = epoll_create(1)) >= 0);
        close(ep2);
        /* Not readable nor writable. */
        {
                char c;

                CHECK(read(ep, &c, 1) == -1 && errno == EINVAL);
                CHECK(write(ep, &c, 1) == -1 && errno == EINVAL);
        }
        close(ep);
}

static void
test_errors(void)
{
        struct epoll_event ev;
        int ep, ep2, p[2], dir;

        CHECK((ep = epoll_create1(0)) >= 0);
        CHECK((ep2 = epoll_create1(0)) >= 0);
        CHECK(pipe(p) == 0);
        CHECK(add(ep, 999, EPOLLIN, 0) == -1 && errno == EBADF);
        CHECK(add(999, p[0], EPOLLIN, 0) == -1 && errno == EBADF);
        CHECK(add(p[1], p[0], EPOLLIN, 0) == -1 && errno == EINVAL);
        CHECK(add(ep, ep, EPOLLIN, 0) == -1 && errno == EINVAL);
        CHECK(add(ep, ep2, EPOLLIN, 0) == -1 && errno == EINVAL);
        /* A directory never waits: EPERM, as on Linux. */
        CHECK((dir = open("/", O_RDONLY)) >= 0);
        CHECK(add(ep, dir, EPOLLIN, 0) == -1 && errno == EPERM);
        close(dir);
        CHECK(add(ep, p[0], EPOLLIN, 0) == 0);
        CHECK(add(ep, p[0], EPOLLIN, 0) == -1 && errno == EEXIST);
        CHECK(mod(ep, p[1], EPOLLOUT, 0) == -1 && errno == ENOENT);
        CHECK(epoll_ctl(ep, EPOLL_CTL_DEL, p[1], NULL) == -1 &&
            errno == ENOENT);
        CHECK(epoll_ctl(ep, 42, p[0], &ev) == -1 && errno == EINVAL);
        CHECK(mod(ep, p[0], EPOLLIN | EPOLLEXCLUSIVE, 0) == -1 &&
            errno == EINVAL);
        CHECK(epoll_ctl(ep, EPOLL_CTL_DEL, p[0], NULL) == 0);
        CHECK(epoll_ctl(ep, EPOLL_CTL_DEL, p[0], NULL) == -1 &&
            errno == ENOENT);
        CHECK(epoll_wait(ep, &ev, 0, 0) == -1 && errno == EINVAL);
        CHECK(epoll_wait(p[0], &ev, 1, 0) == -1 && errno == EINVAL);
        CHECK(add(ep, p[1], EPOLLOUT, 0) == 0);
        CHECK(epoll_wait(ep, (struct epoll_event *)8, 1, 0) == -1 &&
            errno == EFAULT);
        close(p[0]);
        close(p[1]);
        close(ep2);
        close(ep);
}

static void
test_level(void)
{
        struct epoll_event ev;
        int ep, p[2];
        char c;

        CHECK((ep = epoll_create1(0)) >= 0);
        CHECK(pipe(p) == 0);
        CHECK(add(ep, p[0], EPOLLIN, 42) == 0);
        CHECK(wait1(ep, &ev, 0) == 0);
        CHECK(write(p[1], "a", 1) == 1);
        CHECK(wait1(ep, &ev, 0) == 1);
        CHECK(ev.events == EPOLLIN && ev.data.u64 == 42);
        /* Still there: reported again. */
        CHECK(wait1(ep, &ev, 0) == 1 && ev.events == EPOLLIN);
        CHECK(read(p[0], &c, 1) == 1);
        CHECK(wait1(ep, &ev, 0) == 0);
        /* MOD changes the events and the data. */
        CHECK(write(p[1], "b", 1) == 1);
        CHECK(mod(ep, p[0], EPOLLIN | EPOLLPRI, 7) == 0);
        CHECK(wait1(ep, &ev, 0) == 1 && ev.data.u64 == 7);
        CHECK(read(p[0], &c, 1) == 1);
        /* The write end: room, as EPOLLOUT and EPOLLWRNORM. */
        CHECK(add(ep, p[1], EPOLLOUT | EPOLLWRNORM, 9) == 0);
        CHECK(wait1(ep, &ev, 0) == 1);
        CHECK(ev.events == (EPOLLOUT | EPOLLWRNORM) && ev.data.u64 == 9);
        CHECK(mod(ep, p[1], EPOLLWRNORM, 9) == 0);
        CHECK(wait1(ep, &ev, 0) == 1 && ev.events == EPOLLWRNORM);
        CHECK(epoll_ctl(ep, EPOLL_CTL_DEL, p[1], NULL) == 0);
        /* A hang-up, asked for or not, with the data still to read. */
        CHECK(write(p[1], "c", 1) == 1);
        close(p[1]);
        CHECK(wait1(ep, &ev, 0) == 1);
        CHECK(ev.events == (EPOLLIN | EPOLLHUP));
        CHECK(read(p[0], &c, 1) == 1);
        CHECK(wait1(ep, &ev, 0) == 1 && ev.events == EPOLLHUP);
        close(p[0]);
        close(ep);
}

static void
test_edge_oneshot(void)
{
        struct epoll_event ev;
        int ep, p[2], q[2];
        char buf[8];

        CHECK((ep = epoll_create1(0)) >= 0);
        CHECK(pipe(p) == 0);
        CHECK(pipe(q) == 0);
        /* Edge-triggered: once for each write. */
        CHECK(add(ep, p[0], EPOLLIN | EPOLLET, 1) == 0);
        CHECK(wait1(ep, &ev, 0) == 0);
        CHECK(write(p[1], "a", 1) == 1);
        CHECK(wait1(ep, &ev, 0) == 1 && ev.data.u64 == 1);
        CHECK(wait1(ep, &ev, 0) == 0);
        CHECK(write(p[1], "b", 1) == 1);
        CHECK(wait1(ep, &ev, 0) == 1 && ev.data.u64 == 1);
        CHECK(wait1(ep, &ev, 0) == 0);
        CHECK(read(p[0], buf, sizeof(buf)) == 2);
        /* Ready when added: reported once. */
        CHECK(write(q[1], "q", 1) == 1);
        CHECK(add(ep, q[0], EPOLLIN | EPOLLET, 2) == 0);
        CHECK(wait1(ep, &ev, 0) == 1 && ev.data.u64 == 2);
        CHECK(wait1(ep, &ev, 0) == 0);
        CHECK(epoll_ctl(ep, EPOLL_CTL_DEL, q[0], NULL) == 0);
        /* One-shot: then nothing, however many writes, until MOD. */
        CHECK(mod(ep, p[0], EPOLLIN | EPOLLONESHOT, 3) == 0);
        CHECK(write(p[1], "c", 1) == 1);
        CHECK(wait1(ep, &ev, 0) == 1 && ev.data.u64 == 3);
        CHECK(wait1(ep, &ev, 0) == 0);
        CHECK(write(p[1], "d", 1) == 1);
        CHECK(wait1(ep, &ev, 0) == 0);
        CHECK(mod(ep, p[0], EPOLLIN | EPOLLONESHOT, 4) == 0);
        CHECK(wait1(ep, &ev, 0) == 1 && ev.data.u64 == 4);
        CHECK(wait1(ep, &ev, 0) == 0);
        /* Disarmed, still registered. */
        CHECK(add(ep, p[0], EPOLLIN, 0) == -1 && errno == EEXIST);
        close(p[0]);
        close(p[1]);
        close(q[0]);
        close(q[1]);
        close(ep);
}

static void
test_close(void)
{
        struct epoll_event ev;
        int ep, p[2], d;

        CHECK((ep = epoll_create1(0)) >= 0);
        CHECK(pipe(p) == 0);
        CHECK(add(ep, p[0], EPOLLIN, 5) == 0);
        CHECK(write(p[1], "a", 1) == 1);
        CHECK(wait1(ep, &ev, 0) == 1);
        /* The last close of the file removes it. */
        close(p[0]);
        CHECK(wait1(ep, &ev, 0) == 0);
        close(p[1]);
        /* A duplicate keeps it, under the first descriptor's key. */
        CHECK(pipe(p) == 0);
        CHECK(add(ep, p[0], EPOLLIN, 6) == 0);
        CHECK((d = dup(p[0])) >= 0);
        close(p[0]);
        CHECK(write(p[1], "b", 1) == 1);
        CHECK(wait1(ep, &ev, 0) == 1 && ev.data.u64 == 6);
        CHECK(epoll_ctl(ep, EPOLL_CTL_DEL, d, NULL) == -1 && errno == ENOENT);
        close(d);
        CHECK(wait1(ep, &ev, 0) == 0);
        close(p[1]);
        /* The instance closed with items: they go with it. */
        CHECK(pipe(p) == 0);
        CHECK(add(ep, p[0], EPOLLIN, 0) == 0);
        CHECK(add(ep, p[1], EPOLLOUT, 0) == 0);
        close(ep);
        CHECK(write(p[1], "c", 1) == 1);
        close(p[0]);
        close(p[1]);
        /* Many instances and items, made and closed. */
        for (int i = 0; i < 200; i++) {
                CHECK((ep = epoll_create1(0)) >= 0);
                CHECK(pipe(p) == 0);
                CHECK(add(ep, p[0], EPOLLIN, 0) == 0);
                CHECK(add(ep, p[1], EPOLLOUT, 0) == 0);
                if (i % 2 == 0) {
                        close(ep);
                        close(p[0]);
                        close(p[1]);
                } else {
                        close(p[0]);
                        close(p[1]);
                        close(ep);
                }
        }
}

static void
test_sockets(void)
{
        struct epoll_event ev[4];
        int ep, s[2], n;

        CHECK((ep = epoll_create1(0)) >= 0);
        CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, s) == 0);
        CHECK(add(ep, s[0], EPOLLIN, 10) == 0);
        CHECK(add(ep, s[1], EPOLLOUT, 11) == 0);
        n = epoll_wait(ep, ev, 4, 0);
        CHECK(n == 1 && ev[0].data.u64 == 11);
        CHECK(write(s[1], "x", 1) == 1);
        n = epoll_wait(ep, ev, 4, 0);
        CHECK(n == 2);
        close(s[1]);
        n = epoll_wait(ep, ev, 4, 0);
        CHECK(n == 1 && ev[0].events == (EPOLLIN | EPOLLHUP));
        close(s[0]);
        close(ep);
}

static void
test_waits(void)
{
        struct epoll_event ev;
        struct sigaction sa;
        sigset_t mask;
        struct pollfd pfd;
        int ep, p[2];
        pid_t pid;
        long t;
        char c;

        CHECK((ep = epoll_create1(0)) >= 0);
        CHECK(pipe(p) == 0);
        CHECK(add(ep, p[0], EPOLLIN, 1) == 0);
        /* A timeout. */
        t = now_ms();
        CHECK(wait1(ep, &ev, 60) == 0);
        CHECK(now_ms() - t >= 60);
        /* Woken by another process. */
        pid = write_later(p[1], 100);
        CHECK(wait1(ep, &ev, -1) == 1 && ev.data.u64 == 1);
        CHECK(reaped(pid));
        CHECK(read(p[0], &c, 1) == 1);
        /* poll() of the instance, ready or not, and woken. */
        pfd.fd = ep;
        pfd.events = POLLIN;
        CHECK(poll(&pfd, 1, 0) == 0);
        CHECK(write(p[1], "a", 1) == 1);
        CHECK(poll(&pfd, 1, 0) == 1 && pfd.revents == POLLIN);
        CHECK(read(p[0], &c, 1) == 1);
        CHECK(poll(&pfd, 1, 0) == 0);
        pid = write_later(p[1], 100);
        CHECK(poll(&pfd, 1, 5000) == 1 && pfd.revents == POLLIN);
        CHECK(reaped(pid));
        CHECK(read(p[0], &c, 1) == 1);
        /* A signal ends a wait. */
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = on_alarm;
        CHECK(sigaction(SIGALRM, &sa, NULL) == 0);
        alarms = 0;
        alarm_ms(50);
        CHECK(wait1(ep, &ev, -1) == -1 && errno == EINTR);
        CHECK(alarms == 1);
        /* The wait's mask holds it off until the wait is over. */
        sigemptyset(&mask);
        sigaddset(&mask, SIGALRM);
        alarms = 0;
        alarm_ms(50);
        memset(&ev, 0, sizeof(ev));
        CHECK(epoll_pwait(ep, &ev, 1, 200, &mask) == 0);
        CHECK(alarms == 1);
        close(p[0]);
        close(p[1]);
        close(ep);
}

static void
test_many(void)
{
        struct epoll_event ev[4];
        int ep, p[3][2], seen[3] = { 0, 0, 0 }, n;

        CHECK((ep = epoll_create1(0)) >= 0);
        for (int i = 0; i < 3; i++) {
                CHECK(pipe(p[i]) == 0);
                CHECK(add(ep, p[i][0], EPOLLIN, (uint64_t)i) == 0);
                CHECK(write(p[i][1], "m", 1) == 1);
        }
        /* Two at a time: the third comes in the next. */
        n = epoll_wait(ep, ev, 2, 0);
        CHECK(n == 2);
        for (int i = 0; i < n; i++)
                if (ev[i].data.u64 < 3)
                        seen[ev[i].data.u64]++;
        n = epoll_wait(ep, ev, 2, 0);
        CHECK(n == 2);
        for (int i = 0; i < n; i++)
                if (ev[i].data.u64 < 3)
                        seen[ev[i].data.u64]++;
        CHECK(seen[0] >= 1 && seen[1] >= 1 && seen[2] >= 1);
        n = epoll_wait(ep, ev, 4, 0);
        CHECK(n == 3);
        for (int i = 0; i < 3; i++) {
                close(p[i][0]);
                close(p[i][1]);
        }
        close(ep);
}

int
main(void)
{
        setvbuf(stdout, NULL, _IONBF, 0);
        alarm(60);
        test_create();
        test_errors();
        test_level();
        test_edge_oneshot();
        test_close();
        test_sockets();
        test_waits();
        test_many();
        printf("epolltest: %d failures\n", failures);
        return failures;
}
