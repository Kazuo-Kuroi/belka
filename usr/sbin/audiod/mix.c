/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-17
 * SPDX-License-Identifier: MIT
 */

/*
 * audiod's mixing: the clients' encodings to floats, the 44.1 kHz
 * resamplers, and the mix to the devices' encodings. The mix is 32-bit
 * float, two channels at 48 kHz; it is clipped only on the way out. A
 * recording goes the other way: the device's frames as floats, then
 * into each recording client's encoding.
 */

#define _DEFAULT_SOURCE

#include <math.h>
#include <string.h>

#include "../../lib/libaport/aport_proto.h"
#include "audiod.h"

/* rs_coef[phase][k] multiplies the input k frames before the newest. */
static float rs_coef[RS_L][RS_TAPS];
static float rd_coef[RD_L][RD_TAPS];

/* The modified Bessel function I0, by its series. */
static double
bessel_i0(double x)
{
        double sum = 1, term = 1, q = x * x / 4;

        for (int k = 1; k < 64 && term > sum * 1e-12; k++) {
                term *= q / ((double)k * k);
                sum += term;
        }
        return sum;
}

/*
 * The filter at 7.056 MHz, in nphase phases of ntaps taps: coef[ph][k]
 * is tap ph + k * nphase.
 */
static void
fir_split(float *coef, int nphase, int ntaps)
{
        const int n = nphase * ntaps;
        const double fc = 20025.0 / 7056000.0;          /* cycles a sample */
        const double beta = 6.76;                       /* about 70 dB */
        const double mid = (n - 1) / 2.0, i0b = bessel_i0(beta);

        for (int ph = 0; ph < nphase; ph++) {
                float *c = coef + (size_t)ph * ntaps;
                double sum = 0;

                for (int k = 0; k < ntaps; k++) {
                        int i = ph + k * nphase;
                        double x = i - mid, r = x / mid, h;

                        h = x == 0 ? 2 * fc :
                            sin(2 * M_PI * fc * x) / (M_PI * x);
                        h *= bessel_i0(beta *
                            sqrt(r * r < 1 ? 1 - r * r : 0)) / i0b;
                        c[k] = (float)h;
                        sum += h;
                }
                /* Each phase passes DC whole: no ripple at the phase rate. */
                for (int k = 0; k < ntaps && sum != 0; k++)
                        c[k] = (float)(c[k] / sum);
        }
}

void
rs_setup(void)
{
        fir_split(&rs_coef[0][0], RS_L, RS_TAPS);
        fir_split(&rd_coef[0][0], RD_L, RD_TAPS);
}

void
rd_reset(struct rd *rd)
{
        memset(rd, 0, sizeof(*rd));
        rd->need = 1;
}

uint32_t
rd_run(struct rd *rd, const float *in, uint32_t n, float *out)
{
        uint32_t made = 0;

        for (uint32_t i = 0; i < n; i++) {
                rd->newest = (rd->newest + 1) % RD_TAPS;
                rd->hist[0][rd->newest] = rd->hist[0][rd->newest + RD_TAPS] =
                    in[2 * i];
                rd->hist[1][rd->newest] = rd->hist[1][rd->newest + RD_TAPS] =
                    in[2 * i + 1];
                if (--rd->need > 0)
                        continue;
                do {
                        const float *c = rd_coef[rd->phase];
                        const float *hl = &rd->hist[0][rd->newest + RD_TAPS];
                        const float *hr = &rd->hist[1][rd->newest + RD_TAPS];
                        float l = 0, r = 0;

                        for (int k = 0; k < RD_TAPS; k++) {
                                l += c[k] * hl[-k];
                                r += c[k] * hr[-k];
                        }
                        out[2 * made] = l;
                        out[2 * made + 1] = r;
                        made++;
                        rd->phase += RD_M;
                        rd->need = rd->phase / RD_L;
                        rd->phase %= RD_L;
                } while (rd->need == 0);
        }
        return made;
}

void
rs_reset(struct rs *rs)
{
        memset(rs, 0, sizeof(*rs));
        rs->need = 1;
}

uint32_t
rs_inputs(const struct rs *rs, uint32_t n)
{
        uint32_t need = rs->need, phase = rs->phase, total = 0;

        for (uint32_t i = 0; i < n; i++) {
                total += need;
                phase += RS_M;
                need = phase / RS_L;
                phase %= RS_L;
        }
        return total;
}

static void
rs_push(struct rs *rs, float l, float r)
{
        rs->newest = (rs->newest + 1) % RS_TAPS;
        rs->hist[0][rs->newest] = rs->hist[0][rs->newest + RS_TAPS] = l;
        rs->hist[1][rs->newest] = rs->hist[1][rs->newest + RS_TAPS] = r;
}

void
rs_run(struct rs *rs, float *out, uint32_t n, float gain, mix_fetch fetch,
    void *arg)
{
        for (uint32_t i = 0; i < n; i++) {
                const float *c, *hl, *hr;
                float l = 0, r = 0;

                for (; rs->need > 0; rs->need--) {
                        float fl = 0, fr = 0;

                        (void)fetch(arg, &fl, &fr);
                        rs_push(rs, fl, fr);
                }
                c = rs_coef[rs->phase];
                hl = &rs->hist[0][rs->newest + RS_TAPS];
                hr = &rs->hist[1][rs->newest + RS_TAPS];
                for (int k = 0; k < RS_TAPS; k++) {
                        l += c[k] * hl[-k];
                        r += c[k] * hr[-k];
                }
                out[2 * i] += l * gain;
                out[2 * i + 1] += r * gain;
                rs->phase += RS_M;
                rs->need = rs->phase / RS_L;
                rs->phase %= RS_L;
        }
}

/* A float from a client: not a number is silence; beyond 1, clipped. */
static float
sane(float f)
{
        if (!(f == f))
                return 0;
        return f > 1 ? 1 : f < -1 ? -1 : f;
}

void
mix_decode(const uint8_t *p, uint32_t encoding, uint32_t channels, float *l,
    float *r)
{
        float v[2] = { 0, 0 };

        for (uint32_t c = 0; c < channels && c < 2; c++) {
                switch (encoding) {
                case AP_S16: {
                        int16_t s;

                        memcpy(&s, p + 2 * c, sizeof(s));
                        v[c] = s / 32768.0f;
                        break;
                }
                case AP_S32: {
                        int32_t s;

                        memcpy(&s, p + 4 * c, sizeof(s));
                        v[c] = (float)s / 2147483648.0f;
                        break;
                }
                default: {
                        float s;

                        memcpy(&s, p + 4 * c, sizeof(s));
                        v[c] = sane(s);
                        break;
                }
                }
        }
        *l = v[0];
        *r = channels == 2 ? v[1] : v[0];
}

void
mix_encode_s16(const float *mix, int16_t *dst, uint32_t n, float gain)
{
        for (uint32_t i = 0; i < 2 * n; i++) {
                float v = mix[i] * gain * 32768.0f;

                v = v > 32767.0f ? 32767.0f : v < -32768.0f ? -32768.0f : v;
                dst[i] = (int16_t)lrintf(v);
        }
}

void
mix_encode_s32(const float *mix, int32_t *dst, uint32_t n, float gain)
{
        for (uint32_t i = 0; i < 2 * n; i++) {
                double v = (double)mix[i] * gain * 2147483648.0;

                v = v > 2147483647.0 ? 2147483647.0 :
                    v < -2147483648.0 ? -2147483648.0 : v;
                dst[i] = (int32_t)lrint(v);
        }
}

void
mix_put(uint8_t *p, uint32_t encoding, uint32_t channels, float l, float r)
{
        float v[2];

        v[0] = channels == 2 ? l : (l + r) / 2;
        v[1] = r;
        for (uint32_t c = 0; c < channels && c < 2; c++) {
                float f = v[c] > 1 ? 1 : v[c] < -1 ? -1 : v[c];

                switch (encoding) {
                case AP_S16: {
                        float s = f * 32768.0f;
                        int16_t x = (int16_t)lrintf(s > 32767.0f ?
                            32767.0f : s);

                        memcpy(p + 2 * c, &x, sizeof(x));
                        break;
                }
                case AP_S32: {
                        double s = (double)f * 2147483648.0;
                        int32_t x = (int32_t)lrint(s > 2147483647.0 ?
                            2147483647.0 : s);

                        memcpy(p + 4 * c, &x, sizeof(x));
                        break;
                }
                default:
                        memcpy(p + 4 * c, &f, sizeof(f));
                        break;
                }
        }
}

float
mix_gain(int32_t level, int32_t mute)
{
        if (mute)
                return 0;
        if (level >= 0)
                return 1;
        return (float)pow(10.0, level / 2000.0);
}
