/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-17
 * SPDX-License-Identifier: MIT
 */

/*
 * The audio devices from user mode (<sys/audioio.h>), on QEMU's HDA
 * (test-boot's /dev/audio/0): the node and who may open it, one open
 * at a time, the format and ring checked, the ring mapped and played
 * with poll waking each period and the position going on in time, the
 * stop, the output level, and the mapping taken back when the open
 * ends. Run as the superuser; exits with the number of failed checks.
 */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "../../sys/sys/audioio.h"

#define DEV             "/dev/audio/0"
#define PERIOD          480             /* 10 ms */
#define PERIODS         4

static int failures;

#define CHECK(expr)                                                     \
        do {                                                            \
                if (!(expr)) {                                          \
                        printf("pcmtest: %d: %s (errno %d)\n", __LINE__, \
                            #expr, errno);                              \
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

/* The node is listed, and only the superuser (its owner) may open it. */
static void
test_node(void)
{
        DIR *d = opendir("/dev/audio");
        struct dirent *de;
        int found = 0, st;
        pid_t pid;

        CHECK(d != NULL);
        while (d != NULL && (de = readdir(d)) != NULL)
                if (strcmp(de->d_name, "0") == 0)
                        found = 1;
        if (d != NULL)
                closedir(d);
        CHECK(found);
        if ((pid = fork()) == 0) {
                if (setuid(100) != 0)
                        _exit(2);
                _exit(open(DEV, O_RDWR) == -1 && errno == EACCES ? 0 : 1);
        }
        CHECK(pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
            WEXITSTATUS(st) == 0);
        errno = 0;
        CHECK(open("/dev/audio/7", O_RDWR) == -1 && errno == ENOENT);
}

/* A child maps the ring, closes, and touches it: that is a fault. */
static void
test_revoke(void)
{
        pid_t pid;
        int st;

        if ((pid = fork()) == 0) {
                int fd = open(DEV, O_RDWR);
                struct audio_params ap = { { AUDIO_S16LE, 48000, 2 },
                        PERIOD, PERIODS };
                volatile uint8_t *p;

                if (fd < 0 || ioctl(fd, AUDIO_SETPARAMS, &ap) != 0)
                        _exit(2);
                p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
                    0);
                if (p == MAP_FAILED)
                        _exit(3);
                p[0] = 1;
                close(fd);
                p[1] = 1;               /* the open has ended */
                _exit(4);
        }
        CHECK(pid > 0 && waitpid(pid, &st, 0) == pid && WIFSIGNALED(st) &&
            (WTERMSIG(st) == SIGSEGV || WTERMSIG(st) == SIGBUS));
        if (pid > 0 && !WIFSIGNALED(st))
                printf("pcmtest: the child ended %d\n", WEXITSTATUS(st));
}

static void
test_play(void)
{
        struct audio_info ai;
        struct audio_params ap;
        struct audio_pos pos, last;
        struct audio_volume av;
        struct pollfd pfd;
        uint32_t ringframes;
        int16_t *ring;
        int fd, fd2, wakeups = 0, has = 0;
        int64_t t0, elapsed;
        char c;

        fd = open(DEV, O_RDWR);
        CHECK(fd >= 0);
        if (fd < 0)
                return;
        errno = 0;
        fd2 = open(DEV, O_RDWR);
        CHECK(fd2 == -1 && errno == EBUSY);

        CHECK(ioctl(fd, AUDIO_GETINFO, &ai) == 0);
        CHECK(strcmp(ai.ai_name, "hda") == 0);
        for (uint32_t i = 0; i < ai.ai_nformats && i < AUDIO_MAXFMT; i++)
                if (ai.ai_formats[i].af_encoding == AUDIO_S16LE &&
                    ai.ai_formats[i].af_rate == 48000 &&
                    ai.ai_formats[i].af_channels == 2)
                        has = 1;
        CHECK(has && ai.ai_align > 0 && ai.ai_minperiods >= 2 &&
            ai.ai_maxring >= 65536);

        memset(&ap, 0, sizeof(ap));
        ap.ap_format.af_encoding = AUDIO_S16LE;
        ap.ap_format.af_rate = 44100;
        ap.ap_format.af_channels = 2;
        ap.ap_period = PERIOD;
        ap.ap_periods = PERIODS;
        errno = 0;
        CHECK(ioctl(fd, AUDIO_SETPARAMS, &ap) == -1 && errno == EINVAL);
        ap.ap_format.af_rate = 48000;
        ap.ap_periods = 1;
        errno = 0;
        CHECK(ioctl(fd, AUDIO_SETPARAMS, &ap) == -1 && errno == EINVAL);
        ap.ap_periods = PERIODS;
        ap.ap_period = 1000000;
        errno = 0;
        CHECK(ioctl(fd, AUDIO_SETPARAMS, &ap) == -1 && errno == EINVAL);
        errno = 0;
        CHECK(ioctl(fd, AUDIO_START) == -1 && errno == EINVAL);
        ap.ap_period = PERIOD - 1;      /* rounded up */
        CHECK(ioctl(fd, AUDIO_SETPARAMS, &ap) == 0 && ap.ap_period == PERIOD);
        ringframes = ap.ap_period * ap.ap_periods;
        errno = 0;
        CHECK(read(fd, &c, 1) == -1 && errno == EINVAL);

        ring = mmap(NULL, ringframes * 4, PROT_READ | PROT_WRITE, MAP_SHARED,
            fd, 0);
        CHECK(ring != MAP_FAILED);
        errno = 0;
        CHECK(mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, ai.ai_maxring) ==
            MAP_FAILED);
        if (ring == MAP_FAILED) {
                close(fd);
                return;
        }
        for (uint32_t i = 0; i < ringframes; i++)
                ring[2 * i] = ring[2 * i + 1] = (int16_t)((i % 48) * 300 -
                    7200);

        pfd.fd = fd;
        pfd.events = POLLOUT;
        CHECK(poll(&pfd, 1, 50) == 0);  /* stopped: no periods */

        t0 = now_ns();
        CHECK(ioctl(fd, AUDIO_START) == 0);
        errno = 0;
        CHECK(ioctl(fd, AUDIO_START) == -1 && errno == EBUSY);
        memset(&last, 0, sizeof(last));
        while (now_ns() - t0 < 300000000) {
                pfd.revents = 0;
                if (poll(&pfd, 1, 1000) != 1 || pfd.revents != POLLOUT)
                        break;
                wakeups++;
                CHECK(ioctl(fd, AUDIO_GETPOS, &pos) == 0);
                CHECK(pos.ap_frames >= last.ap_frames &&
                    pos.ap_time >= last.ap_time &&
                    pos.ap_delay < ringframes);
                last = pos;
        }
        elapsed = now_ns() - t0;
        /* About one a period (10 ms) for 300 ms, and in time. */
        CHECK(wakeups >= 10 && wakeups <= 40);
        CHECK(last.ap_frames * 1000000000ULL / (uint64_t)elapsed >= 24000 &&
            last.ap_frames * 1000000000ULL / (uint64_t)elapsed <= 96000);
        if (failures)
                printf("pcmtest: %d wakeups, %llu frames in %lld ns\n",
                    wakeups, (unsigned long long)last.ap_frames,
                    (long long)elapsed);

        CHECK(ioctl(fd, AUDIO_STOP) == 0);
        CHECK(ioctl(fd, AUDIO_GETPOS, &last) == 0);
        nanosleep(&(struct timespec){ 0, 50000000 }, NULL);
        CHECK(ioctl(fd, AUDIO_GETPOS, &pos) == 0 &&
            pos.ap_frames == last.ap_frames);
        CHECK(poll(&pfd, 1, 50) == 0);

        if ((ai.ai_flags & AUDIO_HASVOL) != 0) {
                av.av_level = ai.ai_volmin;
                av.av_mute = 0;
                CHECK(ioctl(fd, AUDIO_SETVOL, &av) == 0);
                memset(&av, 0x55, sizeof(av));
                CHECK(ioctl(fd, AUDIO_GETVOL, &av) == 0 &&
                    av.av_level == ai.ai_volmin && av.av_mute == 0);
                av.av_level = 0;
                CHECK(ioctl(fd, AUDIO_SETVOL, &av) == 0);
        } else {
                errno = 0;
                CHECK(ioctl(fd, AUDIO_GETVOL, &av) == -1 && errno == ENOTSUP);
        }
        errno = 0;
        CHECK(ioctl(fd, 0x12345678, 0) == -1 && errno == ENOTTY);
        munmap(ring, ringframes * 4);
        close(fd);
}

int
main(void)
{
        test_node();
        test_play();
        test_revoke();
        /* The child's open ended with it: the device opens again. */
        {
                int fd = open(DEV, O_RDWR);

                CHECK(fd >= 0);
                if (fd >= 0)
                        close(fd);
        }
        printf("pcmtest: %d failures\n", failures);
        return failures;
}
