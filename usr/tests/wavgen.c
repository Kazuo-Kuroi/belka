/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-17
 * SPDX-License-Identifier: MIT
 */

/*
 * wavgen: a WAV file of a sine tone, for audioplay's tests.
 *
 * usage: wavgen [-r rate] [-c channels] [-b bits] [-F] [-f Hz]
 *     [-a amplitude] [-t ms] file
 *
 * -F: floats (32 or 64 bits); else integers (8, 16, 24 or 32 bits).
 * The amplitude is of full scale (0 to 1). Defaults: 48000 Hz, two
 * channels, 16-bit integers, 1000 Hz, 0.25, 1000 ms.
 */

#define _DEFAULT_SOURCE

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void
put16(FILE *f, uint32_t v)
{
        putc(v & 0xff, f);
        putc(v >> 8 & 0xff, f);
}

static void
put32(FILE *f, uint32_t v)
{
        put16(f, v & 0xffff);
        put16(f, v >> 16);
}

int
main(int argc, char **argv)
{
        unsigned long rate = 48000, channels = 2, bits = 16, ms = 1000;
        double freq = 1000, amp = 0.25;
        int ch, isfloat = 0;
        uint32_t frames, bytes, align;
        FILE *f;

        while ((ch = getopt(argc, argv, "a:b:c:f:Fr:t:")) != -1) {
                switch (ch) {
                case 'a': amp = atof(optarg); break;
                case 'b': bits = strtoul(optarg, NULL, 10); break;
                case 'c': channels = strtoul(optarg, NULL, 10); break;
                case 'f': freq = atof(optarg); break;
                case 'F': isfloat = 1; break;
                case 'r': rate = strtoul(optarg, NULL, 10); break;
                case 't': ms = strtoul(optarg, NULL, 10); break;
                default: return 2;
                }
        }
        if (optind + 1 != argc || channels < 1 || channels > 8 ||
            (isfloat ? bits != 32 && bits != 64 :
            bits != 8 && bits != 16 && bits != 24 && bits != 32)) {
                fprintf(stderr, "usage: wavgen [-r rate] [-c channels] "
                    "[-b bits] [-F] [-f Hz] [-a amplitude] [-t ms] file\n");
                return 2;
        }
        if ((f = fopen(argv[optind], "wb")) == NULL) {
                perror(argv[optind]);
                return 1;
        }
        frames = (uint32_t)(rate * ms / 1000);
        align = (uint32_t)(channels * bits / 8);
        bytes = frames * align;
        fwrite("RIFF", 1, 4, f);
        put32(f, 36 + bytes);
        fwrite("WAVEfmt ", 1, 8, f);
        put32(f, 16);
        put16(f, isfloat ? 3 : 1);
        put16(f, (uint32_t)channels);
        put32(f, (uint32_t)rate);
        put32(f, (uint32_t)(rate * align));
        put16(f, align);
        put16(f, (uint32_t)bits);
        fwrite("data", 1, 4, f);
        put32(f, bytes);
        for (uint32_t i = 0; i < frames; i++) {
                double v = amp * sin(2 * M_PI * freq * i / rate);

                for (unsigned long c = 0; c < channels; c++) {
                        if (isfloat && bits == 32) {
                                float x = (float)v;
                                uint32_t u;

                                memcpy(&u, &x, 4);
                                put32(f, u);
                        } else if (isfloat) {
                                uint64_t u;

                                memcpy(&u, &v, 8);
                                put32(f, (uint32_t)u);
                                put32(f, (uint32_t)(u >> 32));
                        } else if (bits == 8) {
                                putc((int)lround(v * 127) + 128, f);
                        } else if (bits == 16) {
                                put16(f, (uint32_t)(int32_t)lround(v * 32767));
                        } else if (bits == 24) {
                                uint32_t u = (uint32_t)(int32_t)
                                    lround(v * 8388607);

                                put16(f, u & 0xffff);
                                putc(u >> 16 & 0xff, f);
                        } else {
                                put32(f, (uint32_t)(int32_t)
                                    lround(v * 2147483647.0));
                        }
                }
        }
        if (fclose(f) != 0) {
                perror(argv[optind]);
                return 1;
        }
        return 0;
}
