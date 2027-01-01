/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-31
 * SPDX-License-Identifier: MIT
 */

/*
 * sndiotest: libsndio (contrib/sndio) against audiod as rc.d started it
 * (test-boot). Parameters come back as audiod takes them; a second
 * played with blocking writes takes about a second and moves the
 * position that far; a poll loop with non-blocking writes, and writes
 * of part frames, play in time too; the volume is reported; recording
 * takes its time as root and is refused to others; both ways at once
 * has two descriptors; and there is no MIDI or control device.
 */

#define _DEFAULT_SOURCE

#include <sys/wait.h>

#include <errno.h>
#include <grp.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <sndio.h>

static int failures;

#define CHECK(expr)                                                     \
        do {                                                            \
                if (!(expr)) {                                          \
                        printf("sndiotest: %d: %s (errno %d)\n",        \
                            __LINE__, #expr, errno);                    \
                        failures++;                                     \
                }                                                       \
        } while (0)

static int64_t moved;
static unsigned int lastvol = ~0U;

static int64_t
now_ms(void)
{
        struct timespec ts;

        clock_gettime(CLOCK_MONOTONIC, &ts);
        return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void
onmove(void *arg, int delta)
{
        (void)arg;
        moved += delta;
}

static void
onvol(void *arg, unsigned int vol)
{
        (void)arg;
        lastvol = vol;
}

/* n frames of a quiet 1 kHz tone, ch channels, 16-bit. */
static short *
tone(unsigned int n, unsigned int ch, unsigned int rate)
{
        short *b = malloc((size_t)n * ch * sizeof(short));

        for (unsigned int i = 0; b != NULL && i < n; i++)
                for (unsigned int c = 0; c < ch; c++)
                        b[i * ch + c] = (short)(3000 *
                            sin(2 * M_PI * 1000.0 * i / rate));
        return b;
}

static struct sio_hdl *
open_as(unsigned int mode, int nbio, unsigned int bits, unsigned int ch,
    unsigned int rate, struct sio_par *got)
{
        struct sio_hdl *h = sio_open(SIO_DEVANY, mode, nbio);
        struct sio_par p;

        if (h == NULL)
                return NULL;
        sio_initpar(&p);
        p.bits = bits;
        p.pchan = p.rchan = ch;
        p.rate = rate;
        p.appbufsz = rate / 10;
        if (!sio_setpar(h, &p) || !sio_getpar(h, got)) {
                sio_close(h);
                return NULL;
        }
        return h;
}

static void
parameters(void)
{
        struct sio_par got;
        struct sio_cap cap;
        struct sio_hdl *h;

        h = open_as(SIO_PLAY, 0, 16, 2, 44100, &got);
        CHECK(h != NULL);
        if (h == NULL)
                return;
        CHECK(got.bits == 16 && got.bps == 2 && got.sig == 1 &&
            got.le == 1 && got.pchan == 2 && got.rate == 44100);
        CHECK(got.round == 441 && got.bufsz % got.round == 0 &&
            got.bufsz >= 4410);
        CHECK(sio_getcap(h, &cap) && cap.nconf == 1 &&
            cap.rate[0] == 44100 && cap.rate[1] == 48000);
        sio_close(h);

        /* What audiod has not, as near as it has. */
        h = open_as(SIO_PLAY, 0, 8, 6, 22050, &got);
        CHECK(h != NULL && got.bits == 16 && got.pchan == 2 &&
            got.rate == 44100);
        if (h != NULL)
                sio_close(h);
        h = open_as(SIO_PLAY, 0, 24, 1, 96000, &got);
        CHECK(h != NULL && got.bits == 24 && got.bps == 4 &&
            got.msb == 1 && got.pchan == 1 && got.rate == 48000);
        if (h != NULL)
                sio_close(h);
}

/* A second played with blocking writes, in blocks of the given bytes. */
static void
blocking(size_t block)
{
        struct sio_par got;
        struct sio_hdl *h;
        short *b;
        int64_t t0, ms;
        size_t len, off = 0;

        h = open_as(SIO_PLAY, 0, 16, 2, 48000, &got);
        b = tone(48000, 2, 48000);
        CHECK(h != NULL && b != NULL);
        if (h == NULL || b == NULL)
                goto out;
        moved = 0;
        sio_onmove(h, onmove, NULL);
        CHECK(sio_onvol(h, onvol, NULL) == 1 && lastvol == SIO_MAXVOL);
        CHECK(sio_setvol(h, 64) == 1 && lastvol == 64);
        CHECK(sio_start(h) == 1);
        len = 48000 * 4;
        t0 = now_ms();
        while (off < len) {
                size_t k = len - off < block ? len - off : block;
                size_t n = sio_write(h, (char *)b + off, k);

                CHECK(n == k);
                if (n != k)
                        break;
                off += n;
        }
        CHECK(sio_stop(h) == 1);
        ms = now_ms() - t0;
        CHECK(ms >= 900 && ms < 3000);
        CHECK(moved >= 48000 - (int64_t)got.bufsz - (int64_t)got.round &&
            moved <= 48000);
        CHECK(!sio_eof(h));
        if (ms < 900 || ms >= 3000)
                printf("sndiotest: blocks of %zu: %lld ms, moved %lld\n",
                    block, (long long)ms, (long long)moved);
out:
        if (h != NULL)
                sio_close(h);
        free(b);
}

/* Half a second, mono, from a poll loop with non-blocking writes. */
static void
polled(void)
{
        struct pollfd pfd[4];
        struct sio_par got;
        struct sio_hdl *h;
        short *b;
        unsigned int done = 0, total = 24000;
        int64_t t0, ms;

        h = open_as(SIO_PLAY, 1, 16, 1, 48000, &got);
        b = tone(total, 1, 48000);
        CHECK(h != NULL && b != NULL && got.pchan == 1);
        if (h == NULL || b == NULL)
                goto out;
        CHECK(sio_nfds(h) == 1);
        moved = 0;
        sio_onmove(h, onmove, NULL);
        CHECK(sio_start(h) == 1);
        t0 = now_ms();
        while (done < total && now_ms() - t0 < 5000) {
                int n = sio_pollfd(h, pfd, POLLOUT), ev;

                if (poll(pfd, n, 1000) < 0)
                        break;
                ev = sio_revents(h, pfd);
                if (ev & POLLHUP)
                        break;
                if (ev & POLLOUT)
                        done += (unsigned int)(sio_write(h, b + done,
                            (total - done) * 2) / 2);
        }
        CHECK(done == total);
        CHECK(sio_stop(h) == 1);
        ms = now_ms() - t0;
        CHECK(ms >= 400 && ms < 2000);
        CHECK(moved > 0 && moved <= total);
out:
        if (h != NULL)
                sio_close(h);
        free(b);
}

/* A quarter second recorded: its time (root, as rc.d's audiod is). */
static void
recording(void)
{
        struct sio_par got;
        struct sio_hdl *h;
        char *b = malloc(12000 * 4);
        size_t got_bytes = 0, n;
        int64_t t0, ms;

        h = open_as(SIO_REC, 0, 16, 2, 48000, &got);
        CHECK(h != NULL && b != NULL);
        if (h == NULL || b == NULL)
                goto out;
        CHECK(sio_start(h) == 1);
        t0 = now_ms();
        /* A blocking read may be short: it waits for some. */
        while (got_bytes < 12000 * 4 &&
            (n = sio_read(h, b + got_bytes, 12000 * 4 - got_bytes)) > 0)
                got_bytes += n;
        CHECK(got_bytes == 12000 * 4);
        ms = now_ms() - t0;
        CHECK(ms >= 200 && ms < 2000);
        CHECK(sio_stop(h) == 1);
out:
        if (h != NULL)
                sio_close(h);
        free(b);
}

/* Not in the group audio: the recording port is refused at the start. */
static void
refused(void)
{
        pid_t pid = fork();
        int st = -1;

        if (pid == 0) {
                struct sio_par got;
                struct sio_hdl *h;

                if (setgroups(0, NULL) != 0 || setgid(100) != 0 ||
                    setuid(100) != 0)
                        _exit(2);
                h = open_as(SIO_REC, 0, 16, 2, 48000, &got);
                if (h == NULL)
                        _exit(3);
                _exit(sio_start(h) == 0 && sio_eof(h) ? 0 : 1);
        }
        CHECK(pid > 0 && waitpid(pid, &st, 0) == pid);
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
}

int
main(void)
{
        struct sio_par got;
        struct sio_hdl *h;

        parameters();
        blocking(4096);
        blocking(6);            /* a frame and a half at a time */
        polled();
        recording();
        refused();
        h = open_as(SIO_PLAY | SIO_REC, 0, 16, 2, 48000, &got);
        CHECK(h != NULL && sio_nfds(h) == 2);
        if (h != NULL)
                sio_close(h);
        CHECK(mio_open(MIO_PORTANY, MIO_OUT, 0) == NULL);
        CHECK(sioctl_open(SIO_DEVANY, SIOCTL_READ, 0) == NULL);
        printf("sndiotest: %d failures\n", failures);
        return failures != 0;
}
