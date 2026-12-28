/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-27
 * SPDX-License-Identifier: MIT
 */

/*
 * rectest: recording through audiod, as rc.d started it (test-boot's
 * HDA, whose second codec records QEMU's silence). A second recorded
 * at 48 kHz and at 44.1 kHz takes about a second; the samples are
 * silence and in range; the position moves with the clock; a reader
 * too slow overruns, seen as an event and a count; drain and flush are
 * refused; the capture device is listed and in use while recording;
 * and only root and the group audio may record.
 */

#define _DEFAULT_SOURCE

#include <sys/wait.h>

#include <errno.h>
#include <grp.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "../lib/libaport/aport.h"

static int failures;

#define CHECK(expr)                                                     \
        do {                                                            \
                if (!(expr)) {                                          \
                        printf("rectest: %d: %s (errno %d)\n",          \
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

/* A second of the format recorded: its time, and its samples checked. */
static void
test_second(uint32_t encoding, uint32_t rate, uint32_t channels)
{
        struct ap_format f = { encoding, rate, channels };
        struct aport *ap = ap_connect(NULL);
        uint64_t frame0, frame1;
        int64_t t0, t1, start, took;
        size_t samples = (size_t)rate * channels, bad = 0;
        uint8_t *buf;

        CHECK(ap != NULL);
        if (ap == NULL)
                return;
        CHECK(ap_record_open(ap, &f, 4800, 0) == 0);
        CHECK(ap_framebytes(ap) == (encoding == AP_S16 ? 2 : 4) * channels);
        CHECK(ap_readable(ap) == 0 && ap_fillable(ap) == 0);
        buf = malloc((size_t)rate * ap_framebytes(ap));
        CHECK(buf != NULL);
        if (buf == NULL) {
                ap_close(ap);
                return;
        }
        CHECK(ap_record(ap, buf, rate / 10) == 0);      /* it runs */
        CHECK(ap_position(ap, &frame0, &t0) == 0);
        start = now_ns();
        CHECK(ap_record(ap, buf, rate) == 0);
        took = now_ns() - start;
        CHECK(ap_position(ap, &frame1, &t1) == 0);
        if (took < 700000000LL || took > 1500000000LL)
                printf("rectest: a second at %u took %lld ms\n", rate,
                    (long long)(took / 1000000));
        CHECK(took >= 700000000LL && took <= 1500000000LL);
        CHECK(ap_written(ap) == rate / 10 + rate);
        for (size_t i = 0; i < samples; i++) {
                double v;

                if (encoding == AP_S16) {
                        int16_t s;

                        memcpy(&s, buf + 2 * i, 2);
                        v = s / 32768.0;
                } else if (encoding == AP_S32) {
                        int32_t s;

                        memcpy(&s, buf + 4 * i, 4);
                        v = s / 2147483648.0;
                } else {
                        float s;

                        memcpy(&s, buf + 4 * i, 4);
                        v = isfinite(s) ? s : 9;
                }
                if (fabs(v) > 0.01)
                        bad++;
        }
        if (bad != 0)
                printf("rectest: %zu samples not silence\n", bad);
        CHECK(bad == 0);
        /* Read as it came: the position moved with the clock. */
        CHECK(frame1 > frame0 && t1 > t0);
        if (frame1 > frame0 && t1 > t0) {
                double r = (double)(frame1 - frame0) * 1e9 / (t1 - t0);

                if (r < rate * 0.9 || r > rate * 1.1)
                        printf("rectest: %u: %.0f frames a second\n", rate,
                            r);
                CHECK(r >= rate * 0.9 && r <= rate * 1.1);
        }
        CHECK(ap_dropped(ap) == 0);
        CHECK(ap_stop(ap) == 0);
        free(buf);
        ap_close(ap);
}

/* Not read for half a second, a ring of a tenth overruns. */
static void
test_overrun(void)
{
        struct ap_format f = { AP_S16, 48000, 2 };
        struct aport *ap = ap_connect(NULL);
        struct ap_event ev;
        int seen = 0;

        CHECK(ap != NULL);
        if (ap == NULL)
                return;
        CHECK(ap_record_open(ap, &f, 4800, 0) == 0);
        CHECK(ap_start(ap) == 0);
        sleep_ms(500);
        while (ap_event(ap, &ev, 200) == 1)
                if (ev.type == AP_EV_DROPOUT)
                        seen = 1;
        CHECK(seen);
        CHECK(ap_dropped(ap) > 10000);
        CHECK(ap_readable(ap) == 4800);
        errno = 0;
        CHECK(ap_drain(ap) == -1 && errno == EINVAL);
        CHECK(ap_stop(ap) == 0);
        errno = 0;
        CHECK(ap_flush(ap) == -1 && errno == EINVAL);
        ap_close(ap);
}

/* The capture device: listed as an input, and in use while recording. */
static void
test_devices(void)
{
        struct ap_format f = { AP_S16, 48000, 2 };
        struct aport *ap = ap_connect(NULL), *rec = ap_connect(NULL);
        struct ap_devices d;
        uint8_t buf[4 * 480];
        int found = 0, current = 0;

        CHECK(ap != NULL && rec != NULL);
        if (ap == NULL || rec == NULL)
                return;
        CHECK(ap_record_open(rec, &f, 4800, 0) == 0);
        CHECK(ap_record(rec, buf, 480) == 0);
        CHECK(ap_devices(ap, &d) == 0);
        for (uint32_t i = 0; i < d.n && i < AP_MAXDEVICES; i++)
                if (strcmp(d.dev[i].name, "hda-in") == 0) {
                        found = (d.dev[i].flags & AP_DEV_CAPTURE) != 0;
                        current = (d.dev[i].flags & AP_DEV_CURRENT) != 0;
                } else
                        CHECK((d.dev[i].flags & AP_DEV_CAPTURE) == 0);
        CHECK(found && current);
        ap_close(rec);
        ap_close(ap);
}

/* Recording refused (or not) to uid 100, in group gid. */
static int
child_record(gid_t gid)
{
        struct ap_format f = { AP_S16, 48000, 2 };
        struct aport *ap;
        int st;
        pid_t pid;

        if ((pid = fork()) == 0) {
                if (setgroups(1, &gid) != 0 || setgid(gid) != 0 ||
                    setuid(100) != 0)
                        _exit(9);
                if ((ap = ap_connect(NULL)) == NULL)
                        _exit(8);
                if (ap_record_open(ap, &f, 4800, 0) == 0)
                        _exit(0);
                if (errno != EACCES)
                        _exit(7);
                ap_close(ap);
                /* Playing is still for anyone. */
                if ((ap = ap_connect(NULL)) == NULL ||
                    ap_open(ap, &f, 4800, 0) != 0)
                        _exit(6);
                _exit(1);
        }
        if (pid < 0 || waitpid(pid, &st, 0) != pid || !WIFEXITED(st))
                return -1;
        return WEXITSTATUS(st);
}

static void
test_access(void)
{
        struct group *gr = getgrnam(AP_GROUP);

        CHECK(gr != NULL);
        CHECK(child_record(100) == 1);
        if (gr != NULL)
                CHECK(child_record(gr->gr_gid) == 0);
}

int
main(void)
{
        test_second(AP_S16, 48000, 2);
        test_second(AP_S32, 44100, 1);
        test_second(AP_F32, 48000, 2);
        test_overrun();
        test_devices();
        test_access();
        printf("rectest: %d failures\n", failures);
        return failures != 0;
}
