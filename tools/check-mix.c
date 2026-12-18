/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-17
 * SPDX-License-Identifier: MIT
 */

/*
 * check-mix: the scene usr/tests/mixscene.sh played through audiod, in
 * test-boot's capture of QEMU's HDA (16-bit stereo at 48 kHz), checked.
 * The capture is cut into windows of 20 ms, in which each of the
 * scene's tones is a whole number of cycles, so a DFT bin gives its
 * amplitude alone. The marker (3 kHz) is found, and the rest measured
 * against it:
 *   - the two clients mixed: 500 Hz at half the marker, 1250 Hz (from
 *     44.1 kHz, at -6.02 dB) at a quarter, and little else;
 *   - 700 Hz steady for its 5 s, while 900 Hz plays, drops out, and
 *     comes back.
 * The sizes debug-exit left in the header are set, as check-audio does.
 */

#define _DEFAULT_SOURCE

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RATE    48000
#define WIN     960                     /* 20 ms */
#define WINMS   20

enum { F3000, F500, F1250, F700, F900, NF };
static const double freqs[NF] = { 3000, 500, 1250, 700, 900 };

static float *amp[NF];                  /* [window] */
static float *power;                    /* a window's mean square */
static size_t nwin;

static double
db(double r)
{
        return 20 * log10(r);
}

static int
cmpf(const void *a, const void *b)
{
        float x = *(const float *)a, y = *(const float *)b;

        return x < y ? -1 : x > y;
}

/* The median of v[a..b), less skip windows at each end. */
static double
median(const float *v, size_t a, size_t b, size_t skip)
{
        size_t n;
        float *t;
        double m;

        if (b - a > 2 * skip) {
                a += skip;
                b -= skip;
        }
        n = b - a;
        if ((t = malloc(n * sizeof(*t))) == NULL)
                return 0;
        memcpy(t, v + a, n * sizeof(*t));
        qsort(t, n, sizeof(*t), cmpf);
        m = t[n / 2];
        free(t);
        return m;
}

static int
fail(const char *why)
{
        fprintf(stderr, "check-mix: %s\n", why);
        return 0;
}

static int
put_size(FILE *wav, long off, uint32_t size)
{
        unsigned char b[4] = {
                size & 0xff, (size >> 8) & 0xff, (size >> 16) & 0xff,
                size >> 24
        };

        return fseek(wav, off, SEEK_SET) == 0 &&
            fwrite(b, 1, sizeof(b), wav) == sizeof(b);
}

static int
analyse(FILE *wav)
{
        static const unsigned char format[] = {
                'W', 'A', 'V', 'E', 'f', 'm', 't', ' ', 16, 0, 0, 0,
                1, 0, 2, 0, 0x80, 0xbb, 0, 0, 0, 0xee, 2, 0,
                4, 0, 16, 0, 'd', 'a', 't', 'a'
        };
        unsigned char header[44], *raw = NULL;
        double cosv[NF][WIN], sinv[NF][WIN];
        size_t cap = 0, len = 0, got, frames, w, a, b, m1;
        double mk, m500, m1250, m700, rest;
        int maxabs = 0;
        char *st;

        if (fread(header, 1, sizeof(header), wav) != sizeof(header) ||
            memcmp(header, "RIFF", 4) != 0 ||
            memcmp(header + 8, format, sizeof(format)) != 0)
                return fail("not QEMU's 48 kHz 16-bit stereo capture");
        do {
                if (len == cap) {
                        unsigned char *n;

                        cap = cap == 0 ? 1 << 20 : cap * 2;
                        if ((n = realloc(raw, cap)) == NULL)
                                return fail("out of memory");
                        raw = n;
                }
                got = fread(raw + len, 1, cap - len, wav);
                len += got;
        } while (got > 0);
        frames = len / 4;
        nwin = frames / WIN;
        if (nwin < 100)
                return fail("too short");
        for (int k = 0; k < NF; k++) {
                for (int n = 0; n < WIN; n++) {
                        cosv[k][n] = cos(2 * M_PI * freqs[k] * n / RATE);
                        sinv[k][n] = sin(2 * M_PI * freqs[k] * n / RATE);
                }
                amp[k] = calloc(nwin, sizeof(float));
        }
        power = calloc(nwin, sizeof(float));
        for (w = 0; w < nwin; w++) {
                double re[NF] = { 0 }, im[NF] = { 0 }, pw = 0;

                for (int n = 0; n < WIN; n++) {
                        const unsigned char *p = raw + 4 * (w * WIN + n);
                        int l = (int16_t)(p[0] | p[1] << 8);
                        int r = (int16_t)(p[2] | p[3] << 8);
                        double x = (l + r) / 65536.0;

                        pw += x * x;
                        for (int k = 0; k < NF; k++) {
                                re[k] += x * cosv[k][n];
                                im[k] += x * sinv[k][n];
                        }
                }
                power[w] = (float)(pw / WIN);
                for (int k = 0; k < NF; k++)
                        amp[k][w] = (float)(2 * sqrt(re[k] * re[k] +
                            im[k] * im[k]) / WIN);
        }

        /* The marker: the first long run near the loudest 3 kHz. */
        mk = 0;
        for (w = 0; w < nwin; w++)
                if (amp[F3000][w] > mk)
                        mk = amp[F3000][w];
        if (mk < 0.01)
                return fail("no marker (3 kHz)");
        for (a = 0; a < nwin; a = b + 1) {
                for (; a < nwin && amp[F3000][a] < mk / 2; a++)
                        ;
                for (b = a; b < nwin && amp[F3000][b] >= mk / 2; b++)
                        ;
                if (b - a >= 20)
                        break;
        }
        if (a >= nwin)
                return fail("no marker of half a second");
        mk = median(amp[F3000], a, b, 2);
        printf("check-mix: marker at %.2f s, %.1f dB of full scale\n",
            (double)a * WINMS / 1000, db(mk));

        /* The two clients mixed. */
        for (a = b; a < nwin && !(amp[F500][a] > mk / 4 &&
            amp[F1250][a] > mk / 16); a++)
                ;
        for (b = a; b < nwin && amp[F500][b] > mk / 4 &&
            amp[F1250][b] > mk / 16; b++)
                ;
        if (b - a < 50)
                return fail("no second of 500 Hz and 1250 Hz together");
        m1 = b;
        m500 = median(amp[F500], a, b, 2);
        m1250 = median(amp[F1250], a, b, 2);
        {
                float *r = calloc(b - a, sizeof(float));

                for (w = a; w < b; w++) {
                        double tones = (amp[F500][w] * amp[F500][w] +
                            amp[F1250][w] * amp[F1250][w]) / 2;
                        double left = power[w] - tones;

                        r[w - a] = (float)(10 * log10((left > 1e-12 ? left :
                            1e-12) / tones));
                }
                rest = median(r, 0, b - a, 2);
                free(r);
        }
        printf("check-mix: mixed for %.2f s: 500 Hz %.2f dB, 1250 Hz %.2f dB "
            "of the marker; the rest %.1f dB\n", (double)(b - a) * WINMS /
            1000, db(m500 / mk), db(m1250 / mk), rest);
        for (w = a; w < b; w++)
                for (size_t i = 0; i < WIN; i++) {
                        const unsigned char *p = raw + 4 * (w * WIN + i);
                        int l = (int16_t)(p[0] | p[1] << 8);

                        if (abs(l) > maxabs)
                                maxabs = abs(l);
                }
        if (fabs(db(m500 / mk) + 6.02) > 1)
                return fail("500 Hz is not at half the marker");
        if (fabs(db(m1250 / mk) + 12.04) > 1)
                return fail("1250 Hz is not at a quarter of the marker");
        if (fabs(db(m500 / m1250) - 6.02) > 0.5)
                return fail("the -6.02 dB port is not at half the other");
        if (rest > -40)
                return fail("too much besides the two tones");
        if (maxabs >= 32767)
                return fail("clipped");

        /* 700 Hz on; 900 Hz in, out, and in again beside it. */
        for (a = m1; a < nwin && amp[F700][a] <= mk / 4; a++)
                ;
        for (b = a; b < nwin && amp[F700][b] > mk / 4; b++)
                ;
        if (b - a < 225)
                return fail("700 Hz did not play on for 4.5 s");
        m700 = median(amp[F700], a, b, 2);
        printf("check-mix: 700 Hz for %.2f s at %.2f dB of the marker\n",
            (double)(b - a) * WINMS / 1000, db(m700 / mk));
        if (fabs(db(m700 / mk) + 6.02) > 1)
                return fail("700 Hz is not at half the marker");
        for (w = a + 2; w + 2 < b; w++)
                if (fabs(db(amp[F700][w] / m700)) > 1)
                        return fail("700 Hz wavered");
        if ((st = calloc(b - a + 1, 1)) == NULL)
                return fail("out of memory");
        for (w = a; w < b; w++)
                st[w - a] = amp[F900][w] > mk / 4 ? 'O' :
                    amp[F900][w] < mk / 40 ? '.' : '?';
        /* The runs: on, off, on (each at least 0.6, 0.4 and 0.6 s). */
        {
                const char *p = st;
                size_t on1, off, on2;

                p += strspn(p, ".?");
                on1 = strspn(p, "O");
                p += on1;
                p += strspn(p, "?");
                off = strspn(p, ".");
                p += off;
                p += strspn(p, "?");
                on2 = strspn(p, "O");
                printf("check-mix: 900 Hz for %.2f s, out for %.2f s, back "
                    "for %.2f s\n", (double)on1 * WINMS / 1000,
                    (double)off * WINMS / 1000, (double)on2 * WINMS / 1000);
                free(st);
                if (on1 < 30 || off < 20 || on2 < 30)
                        return fail("900 Hz did not drop out and come back");
        }
        free(raw);
        return put_size(wav, 4, (uint32_t)(36 + frames * 4)) &&
            put_size(wav, 40, (uint32_t)(frames * 4));
}

int
main(int argc, char **argv)
{
        FILE *wav;
        int ok;

        if (argc != 2) {
                fprintf(stderr, "usage: check-mix capture.wav\n");
                return 1;
        }
        if ((wav = fopen(argv[1], "r+b")) == NULL) {
                perror(argv[1]);
                return 1;
        }
        ok = analyse(wav);
        if (fclose(wav) != 0 || !ok) {
                fprintf(stderr, "%s: the mixing scene failed\n", argv[1]);
                return 1;
        }
        printf("%s: verified the mixing scene\n", argv[1]);
        return 0;
}
