/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-17
 * SPDX-License-Identifier: MIT
 */

/*
 * The POSIX semaphore and message queue test, built against mlibc:
 * semaphores shared through anonymous memory and by name across fork
 * (one process sleeping until another posts), sem_open's errors and
 * repeated opens; message queues' limits and errors, priority order,
 * non-blocking and timed sends and receives, poll and epoll, a queue
 * shared by name with a child, notification by signal, permissions,
 * and many queues made and closed.
 *
 * Exits with the number of failed checks.
 */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <mqueue.h>
#include <poll.h>
#include <semaphore.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures;

#define CHECK(expr)                                                     \
        do {                                                            \
                if (!(expr)) {                                          \
                        printf("mqtest: %d: %s (errno %d)\n", __LINE__, \
                            #expr, errno);                              \
                        failures++;                                     \
                }                                                       \
        } while (0)

#define QNAME   "/mqtest.q"
#define SNAME   "/mqtest.sem"

static void
sleep_ms(long ms)
{
        struct timespec ts = { ms / 1000, (ms % 1000) * 1000000 };

        while (nanosleep(&ts, &ts) != 0 && errno == EINTR)
                continue;
}

static long
ms_since(const struct timespec *t0)
{
        struct timespec t;

        clock_gettime(CLOCK_MONOTONIC, &t);
        return (t.tv_sec - t0->tv_sec) * 1000 +
            (t.tv_nsec - t0->tv_nsec) / 1000000;
}

/* CLOCK_REALTIME ms milliseconds from now, for the timed calls. */
static struct timespec
deadline(long ms)
{
        struct timespec ts;

        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += ms / 1000;
        ts.tv_nsec += (ms % 1000) * 1000000;
        if (ts.tv_nsec >= 1000000000) {
                ts.tv_nsec -= 1000000000;
                ts.tv_sec++;
        }
        return ts;
}

static int
exited_with(pid_t pid, int code)
{
        int status;
        pid_t r;

        /* A notification's signal may come while we wait. */
        while ((r = waitpid(pid, &status, 0)) == -1 && errno == EINTR)
                continue;
        return r == pid && WIFEXITED(status) &&
            WEXITSTATUS(status) == code;
}

/* An unnamed semaphore in shared memory, waited on across fork. */
static void
test_sem_shared(void)
{
        sem_t *s = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
            MAP_SHARED | MAP_ANON, -1, 0);
        int v;
        pid_t pid;

        CHECK(s != MAP_FAILED);
        if (s == MAP_FAILED)
                return;
        CHECK(sem_init(&s[0], 1, 0) == 0);
        CHECK(sem_init(&s[1], 1, 0) == 0);

        /* The child sleeps in sem_wait until the parent posts. */
        if ((pid = fork()) == 0) {
                if (sem_wait(&s[0]) != 0)
                        _exit(1);
                _exit(sem_post(&s[1]) == 0 ? 3 : 2);
        }
        sleep_ms(100);
        CHECK(sem_getvalue(&s[1], &v) == 0 && v == 0);
        CHECK(sem_post(&s[0]) == 0);
        CHECK(sem_wait(&s[1]) == 0);
        CHECK(exited_with(pid, 3));

        /* A timed wait nobody posts to ends. */
        struct timespec t0, dl = deadline(100);

        clock_gettime(CLOCK_MONOTONIC, &t0);
        errno = 0;
        CHECK(sem_timedwait(&s[0], &dl) == -1 && errno == ETIMEDOUT);
        CHECK(ms_since(&t0) >= 90);

        /* Many posts and waits between the two. */
        if ((pid = fork()) == 0) {
                for (int i = 0; i < 1000; i++)
                        if (sem_wait(&s[0]) != 0 || sem_post(&s[1]) != 0)
                                _exit(1);
                _exit(0);
        }
        int ok = 1;

        for (int i = 0; i < 1000 && ok; i++)
                ok = sem_post(&s[0]) == 0 && sem_wait(&s[1]) == 0;
        CHECK(ok);
        CHECK(exited_with(pid, 0));
        munmap(s, 4096);
}

/* Named semaphores. */
static void
test_sem_named(void)
{
        sem_t *a, *b;
        pid_t pid;
        int v;

        (void)sem_unlink(SNAME);
        errno = 0;
        CHECK(sem_open(SNAME, 0) == SEM_FAILED && errno == ENOENT);
        errno = 0;
        CHECK(sem_open("", O_CREAT, 0600, 0) == SEM_FAILED && errno == EINVAL);
        errno = 0;
        CHECK(sem_open("/a/b", O_CREAT, 0600, 0) == SEM_FAILED &&
            errno == EINVAL);
        errno = 0;
        CHECK(sem_open(SNAME, O_CREAT, 0600, (unsigned)SEM_VALUE_MAX + 1) ==
            SEM_FAILED && errno == EINVAL);

        a = sem_open(SNAME, O_CREAT | O_EXCL, 0600, 2);
        CHECK(a != SEM_FAILED);
        if (a == SEM_FAILED)
                return;
        CHECK(sem_getvalue(a, &v) == 0 && v == 2);
        errno = 0;
        CHECK(sem_open(SNAME, O_CREAT | O_EXCL, 0600, 0) == SEM_FAILED &&
            errno == EEXIST);
        /* Opened again in this process: the same address. */
        b = sem_open(SNAME, O_CREAT, 0600, 0);
        CHECK(b == a);
        CHECK(sem_trywait(a) == 0 && sem_trywait(a) == 0);
        errno = 0;
        CHECK(sem_trywait(a) == -1 && errno == EAGAIN);

        /* A child opens it by name and posts to wake the parent. */
        if ((pid = fork()) == 0) {
                sem_t *c = sem_open(SNAME, 0);

                if (c == SEM_FAILED)
                        _exit(1);
                sleep_ms(50);
                _exit(sem_post(c) == 0 && sem_close(c) == 0 ? 0 : 2);
        }
        CHECK(sem_wait(a) == 0);
        CHECK(exited_with(pid, 0));

        CHECK(sem_close(b) == 0);
        CHECK(sem_getvalue(a, &v) == 0 && v == 0);      /* still mapped */
        CHECK(sem_close(a) == 0);
        errno = 0;
        CHECK(sem_close(a) == -1 && errno == EINVAL);
        CHECK(sem_unlink(SNAME) == 0);
        errno = 0;
        CHECK(sem_unlink(SNAME) == -1 && errno == ENOENT);
        errno = 0;
        CHECK(sem_open(SNAME, 0) == SEM_FAILED && errno == ENOENT);
}

static void
test_mq_basic(void)
{
        struct mq_attr attr = { .mq_maxmsg = 4, .mq_msgsize = 64 }, got;
        char buf[64];
        unsigned int prio;
        mqd_t q;

        (void)mq_unlink(QNAME);
        errno = 0;
        CHECK(mq_open(QNAME, O_RDWR) == -1 && errno == ENOENT);
        errno = 0;
        CHECK(mq_open("/", O_RDWR | O_CREAT, 0600, NULL) == -1 &&
            errno == EINVAL);
        errno = 0;
        CHECK(mq_open("/a/b", O_RDWR | O_CREAT, 0600, NULL) == -1 &&
            errno == EINVAL);
        struct mq_attr bad = { .mq_maxmsg = 0, .mq_msgsize = 64 };

        errno = 0;
        CHECK(mq_open(QNAME, O_RDWR | O_CREAT, 0600, &bad) == -1 &&
            errno == EINVAL);
        bad.mq_maxmsg = 100000;
        errno = 0;
        CHECK(mq_open(QNAME, O_RDWR | O_CREAT, 0600, &bad) == -1 &&
            errno == EINVAL);

        q = mq_open(QNAME, O_RDWR | O_CREAT | O_EXCL, 0600, &attr);
        CHECK(q >= 0);
        if (q < 0)
                return;
        CHECK((fcntl(q, F_GETFD) & FD_CLOEXEC) != 0);
        errno = 0;
        CHECK(mq_open(QNAME, O_RDWR | O_CREAT | O_EXCL, 0600, &attr) == -1 &&
            errno == EEXIST);
        CHECK(mq_getattr(q, &got) == 0 && got.mq_maxmsg == 4 &&
            got.mq_msgsize == 64 && got.mq_curmsgs == 0 && got.mq_flags == 0);

        /* A queue opened with no attributes has the defaults. */
        mqd_t d = mq_open("/mqtest.default", O_RDWR | O_CREAT, 0600, NULL);

        CHECK(d >= 0 && mq_getattr(d, &got) == 0 && got.mq_maxmsg == 10 &&
            got.mq_msgsize == 8192);
        CHECK(mq_close(d) == 0 && mq_unlink("/mqtest.default") == 0);

        /* Errors. */
        memset(buf, 'x', sizeof(buf));
        errno = 0;
        CHECK(mq_send(q, buf, 65, 0) == -1 && errno == EMSGSIZE);
        errno = 0;
        CHECK(mq_send(q, buf, 1, 32) == -1 && errno == EINVAL);
        errno = 0;
        CHECK(mq_receive(q, buf, 63, NULL) == -1 && errno == EMSGSIZE);

        /* Highest priority first, in order within a priority. */
        CHECK(mq_send(q, "one", 3, 1) == 0);
        CHECK(mq_send(q, "five-a", 6, 5) == 0);
        CHECK(mq_send(q, "zero", 4, 0) == 0);
        CHECK(mq_send(q, "five-b", 6, 5) == 0);
        CHECK(mq_getattr(q, &got) == 0 && got.mq_curmsgs == 4);
        CHECK(mq_receive(q, buf, sizeof(buf), &prio) == 6 && prio == 5 &&
            memcmp(buf, "five-a", 6) == 0);
        CHECK(mq_receive(q, buf, sizeof(buf), &prio) == 6 && prio == 5 &&
            memcmp(buf, "five-b", 6) == 0);
        CHECK(mq_receive(q, buf, sizeof(buf), &prio) == 3 && prio == 1 &&
            memcmp(buf, "one", 3) == 0);
        CHECK(mq_receive(q, buf, sizeof(buf), NULL) == 4 &&
            memcmp(buf, "zero", 4) == 0);
        CHECK(mq_send(q, "", 0, 0) == 0);
        CHECK(mq_receive(q, buf, sizeof(buf), NULL) == 0);

        /* Full and empty: non-blocking and timed. */
        for (int i = 0; i < 4; i++)
                CHECK(mq_send(q, "m", 1, 0) == 0);
        struct mq_attr nb = { .mq_flags = O_NONBLOCK }, old;

        CHECK(mq_setattr(q, &nb, &old) == 0 && old.mq_flags == 0 &&
            old.mq_curmsgs == 4);
        errno = 0;
        CHECK(mq_send(q, "m", 1, 0) == -1 && errno == EAGAIN);
        CHECK(mq_getattr(q, &got) == 0 && got.mq_flags == O_NONBLOCK);
        nb.mq_flags = 0;
        CHECK(mq_setattr(q, &nb, NULL) == 0);

        struct timespec t0, dl = deadline(100);

        clock_gettime(CLOCK_MONOTONIC, &t0);
        errno = 0;
        CHECK(mq_timedsend(q, "m", 1, 0, &dl) == -1 && errno == ETIMEDOUT);
        CHECK(ms_since(&t0) >= 90);
        dl.tv_nsec = 1000000000;
        errno = 0;
        CHECK(mq_timedsend(q, "m", 1, 0, &dl) == -1 && errno == EINVAL);
        for (int i = 0; i < 4; i++)
                CHECK(mq_receive(q, buf, sizeof(buf), NULL) == 1);
        /* A bad timeout is not looked at when there is no wait. */
        CHECK(mq_timedsend(q, "m", 1, 0, &dl) == 0);
        CHECK(mq_timedreceive(q, buf, sizeof(buf), NULL, &dl) == 1);
        dl = deadline(100);
        clock_gettime(CLOCK_MONOTONIC, &t0);
        errno = 0;
        CHECK(mq_timedreceive(q, buf, sizeof(buf), NULL, &dl) == -1 &&
            errno == ETIMEDOUT);
        CHECK(ms_since(&t0) >= 90);

        /* Opened for reading only, or writing only. */
        mqd_t r = mq_open(QNAME, O_RDONLY), w = mq_open(QNAME, O_WRONLY);

        CHECK(r >= 0 && w >= 0);
        errno = 0;
        CHECK(mq_send(r, "m", 1, 0) == -1 && errno == EBADF);
        errno = 0;
        CHECK(mq_receive(w, buf, sizeof(buf), NULL) == -1 && errno == EBADF);
        CHECK(mq_send(w, "w", 1, 0) == 0);
        CHECK(mq_receive(r, buf, sizeof(buf), NULL) == 1 && buf[0] == 'w');
        mq_close(r);
        mq_close(w);
        errno = 0;
        CHECK(mq_send(0, "m", 1, 0) == -1 && errno == EBADF);

        /* Unlinked while open: the name goes, the queue stays. */
        CHECK(mq_unlink(QNAME) == 0);
        errno = 0;
        CHECK(mq_unlink(QNAME) == -1 && errno == ENOENT);
        errno = 0;
        CHECK(mq_open(QNAME, O_RDWR) == -1 && errno == ENOENT);
        CHECK(mq_send(q, "kept", 4, 0) == 0);
        CHECK(mq_receive(q, buf, sizeof(buf), NULL) == 4);
        CHECK(mq_close(q) == 0);
}

/* poll and epoll on a queue. */
static void
test_mq_poll(void)
{
        struct mq_attr attr = { .mq_maxmsg = 1, .mq_msgsize = 16 };
        struct epoll_event ev = { .events = EPOLLIN, .data.u32 = 9 }, out;
        char buf[16];
        mqd_t q;
        int ep;

        q = mq_open("/mqtest.poll", O_RDWR | O_CREAT | O_EXCL, 0600, &attr);
        CHECK(q >= 0);
        if (q < 0)
                return;
        mq_unlink("/mqtest.poll");
        struct pollfd p = { q, POLLIN | POLLOUT, 0 };

        CHECK(poll(&p, 1, 0) == 1 && p.revents == POLLOUT);
        ep = epoll_create1(EPOLL_CLOEXEC);
        CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, q, &ev) == 0);
        CHECK(epoll_wait(ep, &out, 1, 0) == 0);

        /* A child sends; the parent's epoll_wait wakes. */
        pid_t pid = fork();

        if (pid == 0) {
                sleep_ms(50);
                _exit(mq_send(q, "hi", 2, 0) == 0 ? 0 : 1);
        }
        CHECK(epoll_wait(ep, &out, 1, 5000) == 1 && out.data.u32 == 9 &&
            (out.events & EPOLLIN) != 0);
        CHECK(exited_with(pid, 0));
        CHECK(poll(&p, 1, 0) == 1 && p.revents == POLLIN);
        CHECK(mq_receive(q, buf, sizeof(buf), NULL) == 2);
        CHECK(epoll_wait(ep, &out, 1, 0) == 0);
        close(ep);
        mq_close(q);
}

/* A child opens the queue by name and waits; the parent sends. */
static void
test_mq_shared(void)
{
        struct mq_attr attr = { .mq_maxmsg = 2, .mq_msgsize = 32 };
        mqd_t q;
        pid_t pid;

        q = mq_open(QNAME, O_WRONLY | O_CREAT | O_EXCL, 0644, &attr);
        CHECK(q >= 0);
        if (q < 0)
                return;
        if ((pid = fork()) == 0) {
                char buf[32];
                unsigned int prio;
                mqd_t r = mq_open(QNAME, O_RDONLY);
                int bad = 0;

                if (r < 0)
                        _exit(1);
                for (int i = 0; i < 100; i++)
                        if (mq_receive(r, buf, sizeof(buf), &prio) != 4 ||
                            prio != 7 || memcmp(buf, &i, 4) != 0)
                                bad++;
                _exit(bad != 0 ? 2 : 0);
        }
        /*
         * Two at a time fit; the sender waits for the receiver. One
         * priority, so they come out in the order they went in.
         */
        int ok = 1;

        for (int i = 0; i < 100 && ok; i++)
                ok = mq_send(q, (const char *)&i, 4, 7) == 0;
        CHECK(ok);
        CHECK(exited_with(pid, 0));
        mq_close(q);
        CHECK(mq_unlink(QNAME) == 0);
}

static volatile sig_atomic_t notified, notified_code;
static volatile long notified_value;

static void
on_notify(int sig __attribute__((unused)), siginfo_t *si,
    void *ctx __attribute__((unused)))
{
        notified++;
        notified_code = si->si_code;
        notified_value = (long)si->si_value.sival_int;
}

static void
test_mq_notify(void)
{
        struct mq_attr attr = { .mq_maxmsg = 4, .mq_msgsize = 16 };
        struct sigevent sev;
        struct sigaction sa;
        char buf[16];
        mqd_t q;
        pid_t pid;

        memset(&sa, 0, sizeof(sa));
        sa.sa_sigaction = on_notify;
        sa.sa_flags = SA_SIGINFO;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGUSR1, &sa, NULL);

        q = mq_open(QNAME, O_RDWR | O_CREAT | O_EXCL, 0600, &attr);
        CHECK(q >= 0);
        if (q < 0)
                return;
        memset(&sev, 0, sizeof(sev));
        sev.sigev_notify = SIGEV_SIGNAL;
        sev.sigev_signo = SIGUSR1;
        sev.sigev_value.sival_int = 42;
        CHECK(mq_notify(q, &sev) == 0);
        errno = 0;
        CHECK(mq_notify(q, &sev) == -1 && errno == EBUSY);

        /* Another process cannot register while this one is. */
        if ((pid = fork()) == 0) {
                struct sigevent none = { .sigev_notify = SIGEV_NONE };

                _exit(mq_notify(q, &none) == -1 && errno == EBUSY ? 0 : 1);
        }
        CHECK(exited_with(pid, 0));

        /* A child's message to the empty queue tells the parent, once. */
        if ((pid = fork()) == 0)
                _exit(mq_send(q, "n", 1, 0) == 0 ? 0 : 1);
        CHECK(exited_with(pid, 0));
        for (int i = 0; i < 100 && notified == 0; i++)
                sleep_ms(10);
        CHECK(notified == 1 && notified_code == SI_MESGQ &&
            notified_value == 42);
        CHECK(mq_send(q, "n", 1, 0) == 0);      /* registration is gone */
        sleep_ms(20);
        CHECK(notified == 1);
        CHECK(mq_receive(q, buf, sizeof(buf), NULL) == 1);
        CHECK(mq_receive(q, buf, sizeof(buf), NULL) == 1);

        /* Registered again, then removed: nothing is sent. */
        CHECK(mq_notify(q, &sev) == 0);
        CHECK(mq_notify(q, NULL) == 0);
        CHECK(mq_send(q, "n", 1, 0) == 0);
        sleep_ms(20);
        CHECK(notified == 1);
        CHECK(mq_receive(q, buf, sizeof(buf), NULL) == 1);

        /* A registration lapses when its process exits. */
        if ((pid = fork()) == 0)
                _exit(mq_notify(q, &sev) == 0 ? 0 : 1);
        CHECK(exited_with(pid, 0));
        CHECK(mq_notify(q, &sev) == 0);
        CHECK(mq_notify(q, NULL) == 0);

        /* SIGEV_THREAD is not offered. */
        struct sigevent th = { .sigev_notify = SIGEV_THREAD };

        errno = 0;
        CHECK(mq_notify(q, &th) == -1 && errno == EINVAL);
        mq_close(q);
        mq_unlink(QNAME);
        signal(SIGUSR1, SIG_DFL);
}

/* Another user is held to the queue's mode and cannot unlink it. */
static void
test_mq_perm(void)
{
        mqd_t q;
        pid_t pid;

        if (geteuid() != 0)
                return;
        q = mq_open(QNAME, O_RDWR | O_CREAT | O_EXCL, 0640, NULL);
        CHECK(q >= 0);
        if ((pid = fork()) == 0) {
                if (setgid(1) != 0 || setuid(1) != 0)
                        _exit(1);
                if (mq_open(QNAME, O_RDONLY) != -1 || errno != EACCES)
                        _exit(2);
                if (mq_unlink(QNAME) != -1 || errno != EACCES)
                        _exit(3);
                _exit(0);
        }
        CHECK(exited_with(pid, 0));
        mq_close(q);
        CHECK(mq_unlink(QNAME) == 0);
}

/* Many queues made, used and closed; the table's limit. */
static void
test_mq_many(void)
{
        struct mq_attr attr = { .mq_maxmsg = 2, .mq_msgsize = 8 };
        char name[32], buf[8];
        mqd_t q[64];
        int made = 0;

        for (int round = 0; round < 20; round++) {
                for (int i = 0; i < 64; i++) {
                        snprintf(name, sizeof(name), "/mqtest.%d", i);
                        q[i] = mq_open(name, O_RDWR | O_CREAT, 0600, &attr);
                        if (q[i] >= 0 && mq_send(q[i], "x", 1, 0) == 0)
                                made++;
                }
                for (int i = 0; i < 64; i++) {
                        snprintf(name, sizeof(name), "/mqtest.%d", i);
                        if (q[i] >= 0) {
                                (void)mq_receive(q[i], buf, sizeof(buf), NULL);
                                if (i % 2 == 0)         /* left holding one */
                                        (void)mq_send(q[i], "y", 1, 0);
                                mq_close(q[i]);
                        }
                        mq_unlink(name);
                }
        }
        CHECK(made == 20 * 64);
}

int
main(void)
{
        setvbuf(stdout, NULL, _IONBF, 0);
        alarm(60);
        test_sem_shared();
        test_sem_named();
        test_mq_basic();
        test_mq_poll();
        test_mq_shared();
        test_mq_notify();
        test_mq_perm();
        test_mq_many();
        printf("mqtest: %d failures\n", failures);
        return failures;
}
