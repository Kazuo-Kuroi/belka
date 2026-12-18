/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-17
 * SPDX-License-Identifier: MIT
 */

/*
 * audioplay: WAV files played through audiod. Integer samples of 8,
 * 16, 24 and 32 bits and floats of 32 and 64, mono or stereo, at 44.1
 * or 48 kHz; each is given to the server in the nearest format it
 * takes (s16, s32 or f32).
 */

#define _DEFAULT_SOURCE

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../../lib/libaport/aport.h"

#define CHUNK           4800            /* frames read at a time */

#define WAV_PCM         1
#define WAV_FLOAT       3
#define WAV_EXTENSIBLE  0xfffe

struct wav {
        uint32_t        tag, channels, rate, bits, align;
        uint64_t        left;           /* bytes of data; ~0: to the end */
};

static int verbose;
static int32_t level;                   /* -l, hundredths of a dB */
static int setlevel;

static uint32_t
le16(const uint8_t *p)
{
        return (uint32_t)p[0] | (uint32_t)p[1] << 8;
}

static uint32_t
le32(const uint8_t *p)
{
        return le16(p) | le16(p + 2) << 16;
}

/* n bytes skipped: 0, or -1. */
static int
skip(FILE *f, uint32_t n)
{
        while (n-- > 0)
                if (getc(f) == EOF)
                        return -1;
        return 0;
}

/* The header, up to the data: 0, or -1 with a message in *why. */
static int
wav_header(FILE *f, struct wav *w, const char **why)
{
        uint8_t b[40];
        int fmt = 0;

        *why = "not a WAV file";
        if (fread(b, 1, 12, f) != 12 || memcmp(b, "RIFF", 4) != 0 ||
            memcmp(b + 8, "WAVE", 4) != 0)
                return -1;
        for (;;) {
                uint32_t len;

                if (fread(b, 1, 8, f) != 8) {
                        *why = "no data";
                        return -1;
                }
                len = le32(b + 4);
                if (memcmp(b, "fmt ", 4) == 0) {
                        if (len < 16 || len > sizeof(b) ||
                            fread(b, 1, len, f) != len)
                                return -1;
                        w->tag = le16(b);
                        w->channels = le16(b + 2);
                        w->rate = le32(b + 4);
                        w->align = le16(b + 12);
                        w->bits = le16(b + 14);
                        if (w->tag == WAV_EXTENSIBLE && len >= 26)
                                w->tag = le16(b + 24);  /* the subformat */
                        if ((len & 1) != 0 && skip(f, 1) != 0)
                                return -1;
                        fmt = 1;
                } else if (memcmp(b, "data", 4) == 0) {
                        if (!fmt)
                                return -1;
                        /* 0 or ~0: written as a stream; to the end. */
                        w->left = len == 0 || len == 0xffffffffu ?
                            ~(uint64_t)0 : len;
                        return 0;
                } else if (skip(f, len + (len & 1)) != 0)
                        return -1;
        }
}

/* The server's format for the file's: 0, or -1 with *why. */
static int
wav_format(const struct wav *w, struct ap_format *af, const char **why)
{
        static char msg[64];

        if (w->channels != 1 && w->channels != 2) {
                snprintf(msg, sizeof(msg), "%u channels: not 1 or 2",
                    w->channels);
                *why = msg;
                return -1;
        }
        if (w->rate != 44100 && w->rate != 48000) {
                snprintf(msg, sizeof(msg), "%u Hz: not 44100 or 48000",
                    w->rate);
                *why = msg;
                return -1;
        }
        af->rate = w->rate;
        af->channels = w->channels;
        if (w->tag == WAV_PCM && (w->bits == 8 || w->bits == 16))
                af->encoding = AP_S16;
        else if (w->tag == WAV_PCM && (w->bits == 24 || w->bits == 32))
                af->encoding = AP_S32;
        else if (w->tag == WAV_FLOAT && (w->bits == 32 || w->bits == 64))
                af->encoding = AP_F32;
        else {
                snprintf(msg, sizeof(msg), "%s of %u bits: not played",
                    w->tag == WAV_FLOAT ? "floats" : w->tag == WAV_PCM ?
                    "samples" : "a coding", w->bits);
                *why = msg;
                return -1;
        }
        if (w->align != w->channels * (w->bits / 8)) {
                *why = "its block size is not its frame's";
                return -1;
        }
        return 0;
}

/* n samples from the file's coding into the server's. */
static void
convert(const struct wav *w, const uint8_t *in, void *out, size_t n)
{
        int16_t *s16 = out;
        int32_t *s32 = out;
        float *f32 = out;

        for (size_t i = 0; i < n; i++) {
                switch (w->bits * (w->tag == WAV_FLOAT ? -1 : 1)) {
                case 8:
                        s16[i] = (int16_t)((in[i] - 128) * 256);
                        break;
                case 16:
                        s16[i] = (int16_t)le16(in + 2 * i);
                        break;
                case 24:
                        s32[i] = (int32_t)(le16(in + 3 * i) << 8 |
                            (uint32_t)in[3 * i + 2] << 24);
                        break;
                case 32:
                        s32[i] = (int32_t)le32(in + 4 * i);
                        break;
                case -32:
                        memcpy(&f32[i], in + 4 * i, 4);
                        break;
                case -64: {
                        double d;

                        memcpy(&d, in + 8 * i, 8);
                        f32[i] = (float)d;
                        break;
                }
                }
        }
}

static int
play(const char *name)
{
        static uint8_t in[CHUNK * 2 * 8];
        static uint8_t out[CHUNK * 2 * 4];
        FILE *f = strcmp(name, "-") == 0 ? stdin : fopen(name, "rb");
        struct aport *ap = NULL;
        struct ap_format af;
        struct wav w;
        const char *why;
        int ret = -1;

        if (f == NULL) {
                fprintf(stderr, "audioplay: %s: %s\n", name, strerror(errno));
                return -1;
        }
        memset(&w, 0, sizeof(w));
        if (wav_header(f, &w, &why) != 0 || wav_format(&w, &af, &why) != 0) {
                fprintf(stderr, "audioplay: %s: %s\n", name, why);
                goto out;
        }
        if (verbose)
                printf("%s: %u Hz, %u channel%s, %u-bit %s\n", name, w.rate,
                    w.channels, w.channels == 1 ? "" : "s", w.bits,
                    w.tag == WAV_FLOAT ? "float" : "integer");
        if ((ap = ap_connect(NULL)) == NULL ||
            ap_open(ap, &af, w.rate / 5, 0) != 0 ||
            (setlevel && ap_setvol(ap, level, 0) != 0)) {
                fprintf(stderr, "audioplay: %s: the server: %s\n", name,
                    strerror(errno));
                goto out;
        }
        for (;;) {
                size_t want = CHUNK * (size_t)w.align, got;

                if (w.left < want)
                        want = (size_t)w.left;
                got = fread(in, 1, want, f);
                w.left -= got;
                got /= w.align;
                if (got == 0)
                        break;
                convert(&w, in, out, got * w.channels);
                if (ap_play(ap, out, (uint32_t)got) != 0) {
                        fprintf(stderr, "audioplay: %s: %s\n", name,
                            strerror(errno));
                        goto out;
                }
        }
        if (ferror(f)) {
                fprintf(stderr, "audioplay: %s: %s\n", name, strerror(errno));
                goto out;
        }
        if (ap_drain(ap) != 0) {
                fprintf(stderr, "audioplay: %s: %s\n", name, strerror(errno));
                goto out;
        }
        if (verbose)
                printf("%s: %llu frames, %llu dropped\n", name,
                    (unsigned long long)ap_written(ap),
                    (unsigned long long)ap_dropped(ap));
        ret = 0;
out:
        ap_close(ap);
        if (f != stdin)
                fclose(f);
        return ret;
}

static void
usage(void)
{
        fprintf(stderr, "usage: audioplay [-v] [-l dB] file ...\n");
        exit(2);
}

int
main(int argc, char **argv)
{
        int ch, ret = 0;

        while ((ch = getopt(argc, argv, "l:v")) != -1) {
                switch (ch) {
                case 'l': {
                        char *end;
                        double db = strtod(optarg, &end);

                        if (*end != '\0' || end == optarg || !(db <= 0) ||
                            db < -200) {
                                fprintf(stderr, "audioplay: -l %s: a level "
                                    "of 0 dB or less\n", optarg);
                                return 2;
                        }
                        level = (int32_t)lround(db * 100);
                        setlevel = 1;
                        break;
                }
                case 'v':
                        verbose = 1;
                        break;
                default:
                        usage();
                }
        }
        if (optind == argc)
                usage();
        for (; optind < argc; optind++)
                if (play(argv[optind]) != 0)
                        ret = 1;
        return ret;
}
