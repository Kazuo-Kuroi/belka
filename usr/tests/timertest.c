/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-23
 * SPDX-License-Identifier: MIT
 */

/*
 * POSIX timers: signals with their information, overruns, intervals,
 * absolute times, SIGEV_NONE and SIGEV_THREAD, the limit, and the
 * timers' going at fork and exec. Prints "timertest: N failures".
 */

#include <sys/wait.h>

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int failures;

#define CHECK(e)                                                        \
        do {                                                            \
                if (!(e)) {                                             \
                        printf("timertest: %d: %s\n", __LINE__, #e);    \
                        failures++;                                     \
                }                                                       \
        } while (0)

static void
pause_ms(long ms)
{
        struct timespec ts = { ms / 1000, (ms % 1000) * 1000000 };

        while (nanosleep(&ts, &ts) != 0 && errno == EINTR)
                continue;
}

static void
set(timer_t t, int flags, long value_ms, long ival_ms)
{
        struct itimerspec its;

        its.it_value.tv_sec = value_ms / 1000;
        its.it_value.tv_nsec = (value_ms % 1000) * 1000000;
        its.it_interval.tv_sec = ival_ms / 1000;
        its.it_interval.tv_nsec = (ival_ms % 1000) * 1000000;
        CHECK(timer_settime(t, flags, &its, NULL) == 0);
}

static long
left_ms(timer_t t)
{
        struct itimerspec its;

        if (timer_gettime(t, &its) != 0)
                return -1;
        return its.it_value.tv_sec * 1000 + its.it_value.tv_nsec / 1000000;
}

/* Wait up to ms for sig, blocked; its information in *si. */
static int
wait_for(int sig, long ms, siginfo_t *si)
{
        sigset_t set;
        struct timespec ts = { ms / 1000, (ms % 1000) * 1000000 };

        sigemptyset(&set);
        sigaddset(&set, sig);
        return sigtimedwait(&set, si, &ts);
}

static void
block(int sig)
{
        sigset_t set;

        sigemptyset(&set);
        sigaddset(&set, sig);
        sigprocmask(SIG_BLOCK, &set, NULL);
}

static void
test_signal(void)
{
        struct sigevent ev;
        struct itimerspec its;
        siginfo_t si;
        timer_t t;
        int id;

        memset(&ev, 0, sizeof(ev));
        ev.sigev_notify = SIGEV_SIGNAL;
        ev.sigev_signo = SIGUSR1;
        ev.sigev_value.sival_int = 42;
        CHECK(timer_create(CLOCK_MONOTONIC, &ev, &t) == 0);
        id = (int)(intptr_t)t;

        /* Not set: no time left. */
        CHECK(left_ms(t) == 0);

        /* Once, after 100 ms: its signal, with the timer's information. */
        set(t, 0, 100, 0);
        CHECK(left_ms(t) > 50 && left_ms(t) <= 100);
        memset(&si, 0, sizeof(si));
        CHECK(wait_for(SIGUSR1, 1000, &si) == SIGUSR1);
        CHECK(si.si_code == SI_TIMER && si.si_value.sival_int == 42 &&
            si.si_timerid == id && si.si_overrun == 0);
        CHECK(left_ms(t) == 0);
        CHECK(wait_for(SIGUSR1, 200, &si) < 0 && errno == EAGAIN);

        /* Every 10 ms, the signal held off: one signal, the rest overruns. */
        set(t, 0, 10, 10);
        pause_ms(300);
        CHECK(wait_for(SIGUSR1, 0, &si) == SIGUSR1);
        CHECK(si.si_overrun >= 10 && si.si_overrun <= 40);
        CHECK(timer_getoverrun(t) == si.si_overrun);
        CHECK(timer_gettime(t, &its) == 0 &&
            its.it_interval.tv_nsec == 10000000 && its.it_interval.tv_sec == 0);

        /* Re-set: disarmed, the old setting given back. */
        memset(&its, 0, sizeof(its));
        {
                struct itimerspec old;

                CHECK(timer_settime(t, 0, &its, &old) == 0 &&
                    old.it_interval.tv_nsec == 10000000);
        }
        (void)wait_for(SIGUSR1, 0, &si);
        CHECK(wait_for(SIGUSR1, 100, &si) < 0);

        /* Malformed times. */
        its.it_value.tv_nsec = 1000000000;
        CHECK(timer_settime(t, 0, &its, NULL) < 0 && errno == EINVAL);
        its.it_value.tv_nsec = 0;
        its.it_value.tv_sec = -1;
        CHECK(timer_settime(t, 0, &its, NULL) < 0 && errno == EINVAL);

        CHECK(timer_delete(t) == 0);
        CHECK(timer_delete(t) < 0 && errno == EINVAL);
        CHECK(timer_gettime(t, &its) < 0 && errno == EINVAL);
}

static void
test_realtime(void)
{
        struct sigevent ev;
        struct itimerspec its;
        struct timespec now;
        siginfo_t si;
        timer_t t;

        memset(&ev, 0, sizeof(ev));
        ev.sigev_notify = SIGEV_SIGNAL;
        ev.sigev_signo = SIGUSR2;
        CHECK(timer_create(CLOCK_REALTIME, &ev, &t) == 0);

        /* At a time of day 150 ms from now. */
        clock_gettime(CLOCK_REALTIME, &now);
        memset(&its, 0, sizeof(its));
        its.it_value = now;
        its.it_value.tv_nsec += 150000000;
        if (its.it_value.tv_nsec >= 1000000000) {
                its.it_value.tv_nsec -= 1000000000;
                its.it_value.tv_sec++;
        }
        CHECK(timer_settime(t, TIMER_ABSTIME, &its, NULL) == 0);
        CHECK(left_ms(t) > 50 && left_ms(t) <= 160);
        CHECK(wait_for(SIGUSR2, 1000, &si) == SIGUSR2);

        /* A time of day already past: at once. */
        its.it_value.tv_sec = 1;
        its.it_value.tv_nsec = 0;
        CHECK(timer_settime(t, TIMER_ABSTIME, &its, NULL) == 0);
        CHECK(wait_for(SIGUSR2, 200, &si) == SIGUSR2);
        CHECK(timer_delete(t) == 0);

        /* No sigevent: SIGALRM, with the timer's id as its value. */
        CHECK(timer_create(CLOCK_REALTIME, NULL, &t) == 0);
        set(t, 0, 20, 0);
        CHECK(wait_for(SIGALRM, 1000, &si) == SIGALRM);
        CHECK(si.si_code == SI_TIMER &&
            si.si_value.sival_int == (int)(intptr_t)t);
        CHECK(timer_delete(t) == 0);

        /* Clocks there are no timers on. */
        CHECK(timer_create(CLOCK_PROCESS_CPUTIME_ID, NULL, &t) < 0 &&
            errno == EINVAL);
        CHECK(timer_create(99, NULL, &t) < 0 && errno == EINVAL);
}

/* A real-time signal is queued once per timer, however many expire. */
static void
test_queued(void)
{
        struct sigevent ev;
        siginfo_t si;
        timer_t t;

        memset(&ev, 0, sizeof(ev));
        ev.sigev_notify = SIGEV_SIGNAL;
        ev.sigev_signo = SIGRTMIN;
        CHECK(timer_create(CLOCK_MONOTONIC, &ev, &t) == 0);
        set(t, 0, 10, 10);
        pause_ms(200);
        set(t, 0, 0, 0);
        CHECK(wait_for(SIGRTMIN, 0, &si) == SIGRTMIN && si.si_overrun >= 5);
        CHECK(wait_for(SIGRTMIN, 0, &si) < 0 && errno == EAGAIN);
        CHECK(timer_delete(t) == 0);
}

static void
test_none(void)
{
        struct sigevent ev;
        timer_t t;

        memset(&ev, 0, sizeof(ev));
        ev.sigev_notify = SIGEV_NONE;
        CHECK(timer_create(CLOCK_MONOTONIC, &ev, &t) == 0);
        set(t, 0, 500, 0);
        pause_ms(200);
        CHECK(left_ms(t) > 200 && left_ms(t) < 400);
        CHECK(timer_delete(t) == 0);
}

static volatile int calls;
static volatile int lastval;

static void
callback(union sigval v)
{
        lastval = v.sival_int;
        __atomic_add_fetch(&calls, 1, __ATOMIC_RELAXED);
}

static void
test_thread(void)
{
        struct sigevent ev;
        timer_t t;
        int n;

        memset(&ev, 0, sizeof(ev));
        ev.sigev_notify = SIGEV_THREAD;
        ev.sigev_notify_function = callback;
        ev.sigev_value.sival_int = 7;
        CHECK(timer_create(CLOCK_MONOTONIC, &ev, &t) == 0);
        set(t, 0, 20, 20);
        pause_ms(300);
        n = calls;
        CHECK(n >= 5 && n <= 20 && lastval == 7);
        CHECK(timer_delete(t) == 0);
        pause_ms(50);
        n = calls;
        pause_ms(100);
        CHECK(calls == n);

        ev.sigev_notify_function = NULL;
        CHECK(timer_create(CLOCK_MONOTONIC, &ev, &t) < 0 && errno == EINVAL);
}

static void
test_limits(char *self)
{
        struct sigevent ev;
        struct itimerspec its;
        timer_t ts[40], t;
        int n = 0, st;
        pid_t pid;

        memset(&ev, 0, sizeof(ev));
        ev.sigev_notify = SIGEV_NONE;
        while (n < 40 && timer_create(CLOCK_MONOTONIC, &ev, &ts[n]) == 0)
                n++;
        CHECK(n == 32 && errno == EAGAIN);
        for (int i = 0; i < n; i++)
                CHECK(timer_delete(ts[i]) == 0);

        /* A slot used again has a new id; the old one names nothing. */
        CHECK(timer_create(CLOCK_MONOTONIC, &ev, &t) == 0);
        CHECK(t != ts[0]);
        CHECK(timer_gettime(ts[0], &its) < 0 && errno == EINVAL);
        set(t, 0, 5000, 0);

        /* Not inherited by fork. */
        if ((pid = fork()) == 0)
                _exit(timer_gettime(t, &its) < 0 && errno == EINVAL ? 0 : 1);
        CHECK(waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
            WEXITSTATUS(st) == 0);

        /* Gone at exec. */
        if ((pid = fork()) == 0) {
                char id[16];

                snprintf(id, sizeof(id), "%d", (int)(intptr_t)t);
                execl(self, self, "afterexec", id, (char *)NULL);
                _exit(2);
        }
        CHECK(waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
            WEXITSTATUS(st) == 0);
        CHECK(left_ms(t) > 4000);
        CHECK(timer_delete(t) == 0);
}

int
main(int argc, char **argv)
{
        if (argc == 3 && strcmp(argv[1], "afterexec") == 0) {
                struct itimerspec its;
                timer_t t = (timer_t)(intptr_t)atoi(argv[2]);

                return timer_gettime(t, &its) < 0 && errno == EINVAL ? 0 : 1;
        }
        setvbuf(stdout, NULL, _IONBF, 0);
        block(SIGUSR1);
        block(SIGUSR2);
        block(SIGALRM);
        block(SIGRTMIN);
        test_signal();
        test_realtime();
        test_queued();
        test_none();
        test_thread();
        test_limits(argv[0]);
        printf("timertest: %d failures\n", failures);
        return failures;
}
