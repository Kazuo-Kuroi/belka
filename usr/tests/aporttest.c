/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-17
 * SPDX-License-Identifier: MIT
 */

/*
 * aporttest: libaport, against audiod as rc.d started it (test-boot,
 * QEMU's HDA). A second of tone through ap_play takes about a second
 * and drains to its last frame, its position moving with the clock;
 * the poll loop's way (ap_write, ap_fillable, ap_event's wakes); a
 * dropout seen as an event; stop and flush; the devices; the errors;
 * and a server that goes, run here on a socket of its own and killed.
 */

#define _DEFAULT_SOURCE

#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "../lib/libaport/aport.h"

#define RATE            48000
#define PRIVATE_SOCK    "/tmp/aporttest.sock"

static int failures;

#define CHECK(expr)                                                     \
        do {                                                            \
                if (!(expr)) {                                          \
                        printf("aporttest: %d: %s (errno %d)\n",        \
                            __LINE__, #expr, errno);                    \
                        failures++;                                     \
                }                                                       \
        } while (0)

static int64_t
now_ns(void)
{
        struct timespec ts;

        clock_gettime(CLOCK_MONOTONIC, &ts);
        return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static void
sleep_ms(int ms)
{
        struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000 };

        nanosleep(&ts, NULL);
}

/* n frames of 440 Hz, stereo 16-bit. */
static int16_t *
tone(uint32_t n)
{
        int16_t *t = malloc((size_t)n * 4);

        for (uint32_t i = 0; t != NULL && i < n; i++)
                t[2 * i] = t[2 * i + 1] =
                    (int16_t)(8000 * sin(2 * M_PI * 440 * i / RATE));
        return t;
}

static const struct ap_format s16 = { AP_S16, RATE, 2 };

static void
test_errors(void)
{
        struct ap_format bad = { AP_S16, 22050, 2 };
        struct aport *ap;
        struct ap_event ev;
        uint64_t f;
        int64_t t;

        errno = 0;
        CHECK(ap_connect("/nonexistent/sock") == NULL && errno == ENOENT);
        CHECK((ap = ap_connect(NULL)) != NULL);
        if (ap == NULL)
                return;
        CHECK(ap_open(ap, &bad, 4800, 0) == -1 && errno == EINVAL);
        CHECK(ap_start(ap) == -1 && errno == EBADF);
        CHECK(ap_play(ap, "", 1) == -1 && errno == EBADF);
        CHECK(ap_position(ap, &f, &t) == -1 && errno == EBADF);
        CHECK(ap_fillable(ap) == 0 && ap_frames(ap) == 0);
        CHECK(ap_open(ap, &s16, 4800, 0) == 0);
        CHECK(ap_open(ap, &s16, 4800, 0) == -1 && errno == EBUSY);
        CHECK(ap_frames(ap) == 4800 && ap_framebytes(ap) == 4);
        CHECK(ap_fillable(ap) == 4800 && ap_written(ap) == 0);
        CHECK(ap_position(ap, &f, &t) == -1 && errno == EAGAIN);
        CHECK(ap_setvol(ap, 1, 0) == -1 && errno == EINVAL);
        CHECK(ap_setvol(ap, -300, 0) == 0);
        CHECK(ap_event(ap, &ev, 0) == 0);       /* stopped: none */
        ap_close(ap);
}

/* ap_play and ap_drain: a second of tone. */
static void
test_play(void)
{
        struct aport *ap = ap_connect(NULL);
        int16_t *t = tone(RATE);
        uint64_t f0, f1;
        int64_t t0, t1, start, ns;

        CHECK(ap != NULL && t != NULL);
        if (ap == NULL || t == NULL)
                goto out;
        CHECK(ap_open(ap, &s16, 4800, 0) == 0);
        start = now_ns();
        CHECK(ap_play(ap, t, RATE) == 0);
        ns = now_ns() - start;
        /* All but the ring's tenth of a second played meanwhile. */
        CHECK(ns > 800000000 && ns < 1300000000);
        CHECK(ap_written(ap) == RATE);
        CHECK(ap_position(ap, &f0, &t0) == 0);
        CHECK(f0 > RATE / 2 && f0 <= RATE);
        CHECK(t0 > now_ns() - 300000000 && t0 < now_ns() + 300000000);
        sleep_ms(30);
        CHECK(ap_position(ap, &f1, &t1) == 0 && f1 > f0 && t1 > t0);
        /* The position: about the clock's rate. */
        if (f1 > f0 && t1 > t0) {
                double rate = (double)(f1 - f0) * 1e9 / (double)(t1 - t0);

                CHECK(rate > 40000 && rate < 56000);
        }
        CHECK(ap_drain(ap) == 0);
        ns = now_ns() - start;
        CHECK(ns > 900000000 && ns < 1500000000);
        CHECK(ap_fillable(ap) == 4800 && ap_dropped(ap) == 0);
        CHECK(ap_position(ap, &f1, &t1) == 0 && f1 == RATE);
out:
        free(t);
        ap_close(ap);
}

/* A poll loop's way: write what fits, start, refill on each wake. */
static void
test_loop(void)
{
        struct aport *ap = ap_connect(NULL);
        int16_t *t = tone(RATE / 2);
        struct ap_event ev;
        uint32_t sent = 0;
        int wakes = 0, n;

        CHECK(ap != NULL && t != NULL);
        if (ap == NULL || t == NULL)
                goto out;
        CHECK(ap_open(ap, &s16, 2400, 1200) == 0);
        CHECK(ap_write(ap, t, RATE) == 2400);   /* as much as fits */
        sent = 2400;
        CHECK(ap_fillable(ap) == 0 && ap_write(ap, t, 10) == 0);
        CHECK(ap_start(ap) == 0);
        while (sent < RATE / 2) {
                struct pollfd p = { ap_fd(ap), POLLIN, 0 };

                if (poll(&p, 1, 1000) != 1)
                        break;
                if ((n = ap_event(ap, &ev, 0)) != 1)
                        continue;
                if (ev.type == AP_EV_WAKE) {
                        CHECK(ap_fillable(ap) >= 1200);
                        wakes++;
                }
                sent += ap_write(ap, (const char *)t + (size_t)sent * 4,
                    RATE / 2 - sent);
        }
        CHECK(sent == RATE / 2);
        CHECK(wakes >= 8);              /* 22800 frames, 1200 a wake */
        CHECK(ap_drain(ap) == 0 && ap_dropped(ap) == 0);

        /* Starved: the dropout, as an event. */
        CHECK(ap_write(ap, t, 2400) == 2400 && ap_start(ap) == 0);
        n = 0;
        for (int i = 0; i < 20 && n == 0; i++)
                while (ap_event(ap, &ev, 50) == 1)
                        if (ev.type == AP_EV_DROPOUT)
                                n++;
        CHECK(n == 1 && ev.dropout.frame == RATE / 2 + 2400);
        CHECK(ap_dropped(ap) > 0);

        /* Stopped where it is; flushed. */
        CHECK(ap_stop(ap) == 0);
        CHECK(ap_write(ap, t, 2400) == 2400);
        CHECK(ap_flush(ap) == 0 && ap_fillable(ap) == 2400);
out:
        free(t);
        ap_close(ap);
}

static void
test_devices(void)
{
        struct aport *ap = ap_connect(NULL);
        struct ap_devices d;

        CHECK(ap != NULL);
        if (ap == NULL)
                return;
        CHECK(ap_devices(ap, &d) == 0 && d.n == 1);
        CHECK(strcmp(d.dev[0].name, "hda") == 0);
        CHECK(ap_setdevice(ap, 5) == -1 && errno == ENODEV);
        CHECK(ap_setdevice(ap, 0) == 0);
        CHECK(ap_devvol(ap, 0, d.dev[0].volume.level, 1) == 0);
        CHECK(ap_devices(ap, &d) == 0 && d.dev[0].volume.mute == 1);
        CHECK(ap_devvol(ap, 0, d.dev[0].volume.level, 0) == 0);
        CHECK(ap_devices(ap, &d) == 0 && d.dev[0].volume.mute == 0);
        ap_close(ap);
}

/* A server of our own, killed under a connection. */
static void
test_gone(void)
{
        struct aport *ap = NULL;
        struct ap_event ev;
        pid_t pid;
        int st;

        if ((pid = fork()) == 0) {
                int fd = open("/dev/null", O_WRONLY);

                dup2(fd, 1);
                dup2(fd, 2);
                execl("/usr/sbin/audiod", "audiod", "-d", "-f", "", "-s",
                    PRIVATE_SOCK, (char *)NULL);
                _exit(127);
        }
        CHECK(pid > 0);
        if (pid < 0)
                return;
        CHECK(setenv(AP_SOCKET_ENV, PRIVATE_SOCK, 1) == 0);
        for (int i = 0; i < 50 && ap == NULL; i++)
                if ((ap = ap_connect(NULL)) == NULL)
                        sleep_ms(50);
        unsetenv(AP_SOCKET_ENV);
        CHECK(ap != NULL);
        if (ap != NULL) {
                CHECK(ap_open(ap, &s16, 960, 0) == 0);
                CHECK(kill(pid, SIGTERM) == 0);
                CHECK(ap_event(ap, &ev, 2000) == -1 && errno == EPIPE);
                CHECK(ap_start(ap) == -1 && errno == EPIPE);
                CHECK(ap_write(ap, "\0\0\0\0", 1) == 1);  /* ours still */
                ap_close(ap);
        } else
                kill(pid, SIGTERM);
        CHECK(waitpid(pid, &st, 0) == pid);
        CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGTERM);
        unlink(PRIVATE_SOCK);
}

int
main(void)
{
        test_errors();
        test_play();
        test_loop();
        test_devices();
        test_gone();
        printf("aporttest: %d failures\n", failures);
        return failures != 0;
}
