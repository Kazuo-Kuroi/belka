/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-27
 * SPDX-License-Identifier: MIT
 */

/*
 * audiorecord: a WAV file recorded through audiod, of 16 or 32-bit
 * samples, mono or stereo, at 44.1 or 48 kHz, for a time or until an
 * interrupt. The header's lengths are written at the end, when the
 * file can be sought; on a pipe they say "to the end".
 */

#define _DEFAULT_SOURCE

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../../lib/libaport/aport.h"

#define RING            9600            /* frames: 200 ms at 48 kHz */

static volatile sig_atomic_t stop;

static void
on_signal(int sig)
{
        (void)sig;
        stop = 1;
}

static void
put16(uint8_t *p, uint32_t v)
{
        p[0] = (uint8_t)v;
        p[1] = (uint8_t)(v >> 8);
}

static void
put32(uint8_t *p, uint32_t v)
{
        put16(p, v & 0xffff);
        put16(p + 2, v >> 16);
}

/* The 44-byte header, for bytes of data (~0: unknown). */
static void
wav_header(uint8_t *h, const struct ap_format *f, uint32_t bytes)
{
        uint32_t bits = f->encoding == AP_S16 ? 16 : 32;
        uint32_t align = bits / 8 * f->channels;

        memcpy(h, "RIFF", 4);
        put32(h + 4, bytes == UINT32_MAX ? UINT32_MAX : 36 + bytes);
        memcpy(h + 8, "WAVEfmt ", 8);
        put32(h + 16, 16);
        put16(h + 20, 1);               /* integer PCM */
        put16(h + 22, f->channels);
        put32(h + 24, f->rate);
        put32(h + 28, f->rate * align);
        put16(h + 32, align);
        put16(h + 34, bits);
        memcpy(h + 36, "data", 4);
        put32(h + 40, bytes);
}

static void
usage(void)
{
        fprintf(stderr, "usage: audiorecord [-v] [-b bits] [-c channels] "
            "[-d seconds] [-l dB] [-r rate] file\n");
        exit(2);
}

static long
number(const char *s, long lo, long hi)
{
        char *end;
        long v;

        errno = 0;
        v = strtol(s, &end, 10);
        if (errno != 0 || *s == '\0' || *end != '\0' || v < lo || v > hi)
                usage();
        return v;
}

int
main(int argc, char **argv)
{
        struct ap_format f = { AP_S16, 48000, 2 };
        struct aport *ap;
        struct sigaction sa;
        uint8_t hdr[44], *buf;
        uint64_t want = UINT64_MAX, got = 0, bytes;
        int32_t level = 0;
        int ch, verbose = 0, setlevel = 0, seekable;
        long secs = -1;
        FILE *out;

        while ((ch = getopt(argc, argv, "b:c:d:l:r:v")) != -1) {
                switch (ch) {
                case 'b':
                        f.encoding = number(optarg, 16, 32) == 16 ?
                            AP_S16 : AP_S32;
                        if (strcmp(optarg, "16") != 0 &&
                            strcmp(optarg, "32") != 0)
                                usage();
                        break;
                case 'c':
                        f.channels = (uint32_t)number(optarg, 1, 2);
                        break;
                case 'd':
                        secs = number(optarg, 0, 86400 * 7);
                        break;
                case 'l':
                        level = (int32_t)number(optarg, -96, 0) * 100;
                        setlevel = 1;
                        break;
                case 'r':
                        f.rate = (uint32_t)number(optarg, 44100, 48000);
                        if (f.rate != 44100 && f.rate != 48000)
                                usage();
                        break;
                case 'v':
                        verbose = 1;
                        break;
                default:
                        usage();
                }
        }
        if (argc - optind != 1)
                usage();
        if (secs >= 0)
                want = (uint64_t)secs * f.rate;
        if (strcmp(argv[optind], "-") == 0)
                out = stdout;
        else if ((out = fopen(argv[optind], "w")) == NULL) {
                fprintf(stderr, "audiorecord: %s: %s\n", argv[optind],
                    strerror(errno));
                return 1;
        }
        seekable = fseek(out, 0, SEEK_SET) == 0;
        if ((ap = ap_connect(NULL)) == NULL) {
                fprintf(stderr, "audiorecord: audiod: %s\n", strerror(errno));
                return 1;
        }
        if (ap_record_open(ap, &f, RING, RING / 4) != 0) {
                fprintf(stderr, "audiorecord: recording: %s\n",
                    strerror(errno));
                return 1;
        }
        if (setlevel && ap_setvol(ap, level, 0) != 0) {
                fprintf(stderr, "audiorecord: the level: %s\n",
                    strerror(errno));
                return 1;
        }
        if ((buf = malloc((size_t)RING * ap_framebytes(ap))) == NULL) {
                fprintf(stderr, "audiorecord: no memory\n");
                return 1;
        }
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = on_signal;
        (void)sigaction(SIGINT, &sa, NULL);
        (void)sigaction(SIGTERM, &sa, NULL);
        wav_header(hdr, &f, UINT32_MAX);
        if (fwrite(hdr, 1, sizeof(hdr), out) != sizeof(hdr))
                goto werr;
        if (ap_start(ap) != 0) {
                fprintf(stderr, "audiorecord: starting: %s\n",
                    strerror(errno));
                return 1;
        }
        while (!stop && got < want) {
                struct ap_event ev;
                uint32_t n = ap_read(ap, buf, RING);

                if (want - got < n)
                        n = (uint32_t)(want - got);
                if (n > 0) {
                        if (fwrite(buf, ap_framebytes(ap), n, out) != n)
                                goto werr;
                        got += n;
                        continue;
                }
                if (ap_event(ap, &ev, 1000) < 0) {
                        fprintf(stderr, "audiorecord: audiod: %s\n",
                            strerror(errno));
                        return 1;
                }
        }
        (void)ap_stop(ap);
        bytes = got * ap_framebytes(ap);
        if (seekable && bytes <= UINT32_MAX - 36) {
                wav_header(hdr, &f, (uint32_t)bytes);
                if (fseek(out, 0, SEEK_SET) != 0 ||
                    fwrite(hdr, 1, sizeof(hdr), out) != sizeof(hdr))
                        goto werr;
        }
        if (fflush(out) != 0 || (out != stdout && fclose(out) != 0))
                goto werr;
        if (verbose)
                fprintf(stderr, "audiorecord: %llu frames, %llu lost\n",
                    (unsigned long long)got,
                    (unsigned long long)ap_dropped(ap));
        ap_close(ap);
        return 0;
werr:
        fprintf(stderr, "audiorecord: %s: %s\n", argv[optind],
            strerror(errno));
        return 1;
}
