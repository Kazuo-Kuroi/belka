/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-17
 * SPDX-License-Identifier: MIT
 */

/*
 * mixtest: audiod's mixing (usr/sbin/audiod/mix.c) by itself. The
 * 44.1 kHz resampler: tones at 1 and 15 kHz come out at their own
 * frequency and level with little else (a least-squares fit of the
 * tone, and what is left), DC passes whole, and 48000 frames take
 * 44100. The clients' encodings in, the devices' out, and the gains.
 * -v: the levels measured.
 */

#define _DEFAULT_SOURCE

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../lib/libaport/aport_proto.h"
#include "../sbin/audiod/audiod.h"

static int failures;
static int verbose;

#define CHECK(expr)                                                     \
        do {                                                            \
                if (!(expr)) {                                          \
                        printf("mixtest: %d: %s\n", __LINE__, #expr);   \
                        failures++;                                     \
                }                                                       \
        } while (0)

struct tone {
        double  freq, amp, dc;
        long    n;
};

static int
tone_fetch(void *arg, float *l, float *r)
{
        struct tone *t = arg;
        double v = t->dc + t->amp * sin(2 * M_PI * t->freq * t->n / 44100.0);

        t->n++;
        *l = (float)v;
        *r = (float)-v;
        return 1;
}

/*
 * A tone through the resampler: its level (dB, as given), and what is
 * left once the tone at freq is fitted (dB below the tone).
 */
static void
resample(double freq, double *gaindb, double *restdb)
{
        enum { N = 48000, SKIP = 2400 };
        struct tone t = { freq, 0.5, 0, 0 };
        struct rs rs;
        float *out = calloc(2 * N, sizeof(float));
        double ss = 0, sc = 0, cc = 0, ys = 0, yc = 0, a, b, rest = 0;
        uint32_t need;

        rs_reset(&rs);
        need = rs_inputs(&rs, N);
        CHECK(need >= 44099 && need <= 44101);
        rs_run(&rs, out, N, 1, tone_fetch, &t);
        CHECK(t.n == (long)need);
        CHECK(out[2 * 1000] == -out[2 * 1000 + 1]);
        /* The fit, past the filter's start. */
        for (int i = SKIP; i < N; i++) {
                double s = sin(2 * M_PI * freq * i / 48000.0);
                double c = cos(2 * M_PI * freq * i / 48000.0);

                ss += s * s;
                sc += s * c;
                cc += c * c;
                ys += out[2 * i] * s;
                yc += out[2 * i] * c;
        }
        a = (ys * cc - yc * sc) / (ss * cc - sc * sc);
        b = (yc * ss - ys * sc) / (ss * cc - sc * sc);
        for (int i = SKIP; i < N; i++) {
                double e = out[2 * i] -
                    a * sin(2 * M_PI * freq * i / 48000.0) -
                    b * cos(2 * M_PI * freq * i / 48000.0);

                rest += e * e;
        }
        rest = sqrt(rest / (N - SKIP));
        *gaindb = 20 * log10(sqrt(a * a + b * b) / 0.5);
        *restdb = 20 * log10(rest / (0.5 / sqrt(2)));
        free(out);
}

static void
test_resampler(void)
{
        struct tone t = { 0, 0, 0.25, 0 };
        struct rs rs;
        float out[2 * 200];
        double g, r;

        rs_setup();
        resample(1000, &g, &r);
        if (verbose)
                printf("mixtest: 1 kHz: %.3f dB, the rest %.1f dB\n", g, r);
        CHECK(fabs(g) < 0.1 && r < -60);
        resample(15000, &g, &r);
        if (verbose)
                printf("mixtest: 15 kHz: %.3f dB, the rest %.1f dB\n", g,
                    r);
        CHECK(fabs(g) < 0.5 && r < -50);

        rs_reset(&rs);
        memset(out, 0, sizeof(out));
        rs_run(&rs, out, 200, 1, tone_fetch, &t);
        for (int i = 100; i < 200; i++)
                CHECK(fabs(out[2 * i] - 0.25) < 1e-4);
        memset(out, 0, sizeof(out));
        rs_run(&rs, out, 100, 0.5f, tone_fetch, &t);    /* gain, and adds */
        CHECK(fabs(out[0] - 0.125) < 1e-4 && fabs(out[1] + 0.125) < 1e-4);
}

static void
test_decode(void)
{
        int16_t s16[2] = { -32768, 16384 };
        int32_t s32[2] = { INT32_MIN, 1 << 30 };
        float f32[2] = { 2.0f, -0.25f }, l, r;
        float nan = (float)NAN;

        mix_decode((const uint8_t *)s16, AP_S16, 2, &l, &r);
        CHECK(l == -1.0f && r == 0.5f);
        mix_decode((const uint8_t *)s16, AP_S16, 1, &l, &r);
        CHECK(l == -1.0f && r == -1.0f);
        mix_decode((const uint8_t *)s32, AP_S32, 2, &l, &r);
        CHECK(l == -1.0f && r == 0.5f);
        mix_decode((const uint8_t *)f32, AP_F32, 2, &l, &r);
        CHECK(l == 1.0f && r == -0.25f);
        mix_decode((const uint8_t *)&nan, AP_F32, 1, &l, &r);
        CHECK(l == 0 && r == 0);
}

static void
test_encode(void)
{
        float mix[6] = { 1.5f, -1.5f, 0.5f, -0.5f, 0, 0.25f };
        int16_t s16[6];
        int32_t s32[6];

        mix_encode_s16(mix, s16, 3, 1);
        CHECK(s16[0] == 32767 && s16[1] == -32768);
        CHECK(s16[2] == 16384 && s16[3] == -16384 && s16[4] == 0);
        mix_encode_s16(mix, s16, 3, 0.5f);
        CHECK(s16[2] == 8192 && s16[5] == 4096);
        mix_encode_s32(mix, s32, 3, 1);
        CHECK(s32[0] == INT32_MAX && s32[1] == INT32_MIN);
        CHECK(s32[2] == 1 << 30 && s32[3] == -(1 << 30));
}

static void
test_gain(void)
{
        CHECK(mix_gain(0, 0) == 1 && mix_gain(500, 0) == 1);
        CHECK(mix_gain(0, 1) == 0 && mix_gain(-600, 1) == 0);
        CHECK(fabs(mix_gain(-600, 0) - 0.5012) < 0.001);
        CHECK(fabs(mix_gain(-2000, 0) - 0.1) < 0.0001);
}

int
main(int argc, char **argv)
{
        verbose = argc > 1 && strcmp(argv[1], "-v") == 0;
        test_resampler();
        test_decode();
        test_encode();
        test_gain();
        printf("mixtest: %d failures\n", failures);
        return failures != 0;
}
