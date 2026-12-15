/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-15
 * SPDX-License-Identifier: MIT
 */

/*
 * Modes: the monitor's (its EDID's detailed timings and the CTA-861
 * video formats it lists), one chosen within the port's limit; an HDMI
 * DPLL's programming for a mode's clock; and a plane's level 0
 * watermark.
 *
 * The CTA-861 timings are the standard's, for the progressive formats
 * a monitor is likely to list. The HDMI DPLL algorithm and the level 0
 * watermark (method 1) are Volume 12's: Formula and Algorithm for HDMI
 * and DVI DPLL Programming, and Watermark Calculations.
 */

#include <stdio.h>
#include <string.h>

#include "skl.h"

/* CTA-861 video formats, progressive, by their video identification code. */
/* khz; h display, sync start, sync end, total; v the same; syncs + or -. */
#define VIC(n, khz, h0, h1, h2, h3, v0, v1, v2, v3, pos)                 \
        { n, { .sm_khz = khz, .sm_hdisp = h0, .sm_hss = h1, .sm_hse = h2,  \
            .sm_htot = h3, .sm_vdisp = v0, .sm_vss = v1, .sm_vse = v2,    \
            .sm_vtot = v3, .sm_hpos = pos, .sm_vpos = pos } }

static const struct {
        unsigned int    vic;
        struct skl_mode m;
} vics[] = {
        VIC(1, 25175, 640, 656, 752, 800, 480, 490, 492, 525, 0),
        VIC(2, 27000, 720, 736, 798, 858, 480, 489, 495, 525, 0),
        VIC(3, 27000, 720, 736, 798, 858, 480, 489, 495, 525, 0),
        VIC(4, 74250, 1280, 1390, 1430, 1650, 720, 725, 730, 750, 1),
        VIC(16, 148500, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, 1),
        VIC(17, 27000, 720, 732, 796, 864, 576, 581, 586, 625, 0),
        VIC(18, 27000, 720, 732, 796, 864, 576, 581, 586, 625, 0),
        VIC(19, 74250, 1280, 1720, 1760, 1980, 720, 725, 730, 750, 1),
        VIC(31, 148500, 1920, 2448, 2492, 2640, 1080, 1084, 1089, 1125, 1),
        VIC(32, 74250, 1920, 2558, 2602, 2750, 1080, 1084, 1089, 1125, 1),
        VIC(33, 74250, 1920, 2448, 2492, 2640, 1080, 1084, 1089, 1125, 1),
        VIC(34, 74250, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, 1),
        VIC(93, 297000, 3840, 5116, 5204, 5500, 2160, 2168, 2178, 2250, 1),
        VIC(94, 297000, 3840, 4896, 4984, 5280, 2160, 2168, 2178, 2250, 1),
        VIC(95, 297000, 3840, 4016, 4104, 4400, 2160, 2168, 2178, 2250, 1),
        VIC(96, 594000, 3840, 4896, 4984, 5280, 2160, 2168, 2178, 2250, 1),
        VIC(97, 594000, 3840, 4016, 4104, 4400, 2160, 2168, 2178, 2250, 1),
};

int
skl_vic_mode(unsigned int vic, struct skl_mode *m)
{
        for (size_t i = 0; i < sizeof(vics) / sizeof(vics[0]); i++) {
                if (vics[i].vic == vic) {
                        *m = vics[i].m;
                        m->sm_vic = vic;
                        return 0;
                }
        }
        return -1;
}

static int
same_mode(const struct skl_mode *a, const struct skl_mode *b)
{
        return a->sm_khz == b->sm_khz && a->sm_hdisp == b->sm_hdisp &&
            a->sm_hss == b->sm_hss && a->sm_hse == b->sm_hse &&
            a->sm_htot == b->sm_htot && a->sm_vdisp == b->sm_vdisp &&
            a->sm_vss == b->sm_vss && a->sm_vse == b->sm_vse &&
            a->sm_vtot == b->sm_vtot && a->sm_interlaced == b->sm_interlaced;
}

static void
add(struct skl_mode *list, unsigned int *n, unsigned int max,
    const struct skl_mode *m, char src)
{
        if (m->sm_interlaced || m->sm_khz == 0 || m->sm_htot == 0 ||
            m->sm_vtot == 0)
                return;
        for (unsigned int i = 0; i < *n; i++)
                if (same_mode(&list[i], m))
                        return;
        if (*n < max) {
                list[*n] = *m;
                list[*n].sm_src = src;
                (*n)++;
        }
}

unsigned int
skl_mode_list(const struct skl_edid *e, const struct skl_mode *fw,
    struct skl_mode *list, unsigned int max)
{
        unsigned int n = 0;

        if (fw != NULL)
                add(list, &n, max, fw, 'F');
        for (unsigned int i = 0; e != NULL && i < e->se_nmodes; i++)
                add(list, &n, max, &e->se_modes[i], i == 0 &&
                    e->se_nbase > 0 ? 'P' : 'D');
        for (unsigned int i = 0; e != NULL && i < e->se_nvics; i++) {
                struct skl_mode m;

                if (skl_vic_mode(e->se_vics[i], &m) == 0)
                        add(list, &n, max, &m, 'V');
        }
        return n;
}

/*
 * The mode asked for: w by h (at hz, if not 0, within 1 Hz), or with w
 * 0 the best: the preferred mode if it fits, else the largest of those
 * at 50 Hz or more, the fastest refresh among equals; all within maxkhz.
 * Its index, or -1.
 */
int
skl_mode_pick(const struct skl_mode *list, unsigned int n, unsigned int w,
    unsigned int h, unsigned int hz, unsigned int maxkhz)
{
        int best = -1;

        for (unsigned int i = 0; i < n; i++) {
                const struct skl_mode *m = &list[i];
                unsigned int mhz = skl_mode_mhz(m);

                if (m->sm_khz > maxkhz)
                        continue;
                if (w != 0) {
                        if (m->sm_hdisp != w || m->sm_vdisp != h ||
                            (hz != 0 && (mhz + 1000 < hz * 1000 ||
                            mhz > hz * 1000 + 1000)))
                                continue;
                        if (best < 0 || mhz > skl_mode_mhz(&list[best]))
                                best = (int)i;
                        continue;
                }
                if (m->sm_src == 'P')
                        return (int)i;
                if (best < 0) {
                        best = (int)i;
                        continue;
                }
                {
                        const struct skl_mode *b = &list[best];
                        int fast = mhz >= 50000, bfast =
                            skl_mode_mhz(b) >= 50000;
                        unsigned long area = (unsigned long)m->sm_hdisp *
                            m->sm_vdisp, barea = (unsigned long)b->sm_hdisp *
                            b->sm_vdisp;

                        if (fast != bfast ? fast : area != barea ?
                            area > barea : mhz > skl_mode_mhz(b))
                                best = (int)i;
                }
        }
        return best;
}

/*
 * A divider that Volume 12's getMultiplier can split into P0 * P1 * P2:
 * those values, and 1; else 0.
 */
static int
split(unsigned int num, unsigned int *p0, unsigned int *p1, unsigned int *p2)
{
        if (num % 2 == 0) {
                unsigned int h = num / 2;

                if (h == 1 || h == 2 || h == 3 || h == 5) {
                        *p0 = 2, *p1 = 1, *p2 = h;
                } else if (h % 2 == 0) {
                        *p0 = 2, *p1 = h / 2, *p2 = 2;
                } else if (h % 3 == 0) {
                        *p0 = 3, *p1 = h / 3, *p2 = 2;
                } else if (h % 7 == 0) {
                        *p0 = 7, *p1 = h / 7, *p2 = 2;
                } else {
                        return 0;
                }
                return *p1 <= 255;
        }
        if (num == 3 || num == 9)
                *p0 = 3, *p1 = 1, *p2 = num / 3;
        else if (num == 5 || num == 7)
                *p0 = num, *p1 = 1, *p2 = 1;
        else if (num == 15)
                *p0 = 3, *p1 = 1, *p2 = 5;
        else if (num == 21)
                *p0 = 7, *p1 = 1, *p2 = 3;
        else if (num == 35)
                *p0 = 7, *p1 = 1, *p2 = 5;
        else
                return 0;
        return 1;
}

#define DIV_MAX         98

int
skl_hdmi_dpll(unsigned int khz, uint32_t *cfgcr1, uint32_t *cfgcr2,
    const char **why)
{
        static const uint64_t central[3] = { 8400000, 9000000, 9600000 };
        static const uint32_t central_code[3] = { 3, 1, 0 };
        uint64_t afe = 5ull * khz, dco = 0;
        uint64_t minpos = 10000, minneg = 60000;        /* ppm: 1%, 6% */
        unsigned int chosen = 0, div = 0, p0, p1, p2;

        for (int parity = 0; parity < 2 && chosen == 0; parity++) {
                for (unsigned int c = 0; c < 3; c++) {
                        for (unsigned int d = 1; d <= DIV_MAX; d++) {
                                uint64_t f = d * afe, dev;

                                if ((int)(d % 2) != parity ||
                                    !split(d, &p0, &p1, &p2))
                                        continue;
                                if (f > central[c]) {
                                        dev = (f - central[c]) * 1000000 /
                                            central[c];
                                        if (dev >= minpos)
                                                continue;
                                        minpos = dev;
                                } else {
                                        dev = (central[c] - f) * 1000000 /
                                            central[c];
                                        if (dev >= minneg)
                                                continue;
                                        minneg = dev;
                                }
                                chosen = c + 1;
                                dco = f;
                                div = d;
                        }
                }
        }
        if (chosen == 0) {
                *why = "no DPLL setting makes that clock";
                return -1;
        }
        (void)split(div, &p0, &p1, &p2);
        *cfgcr1 = SKL_CFGCR1_ENABLE |
            (uint32_t)((dco % 24000) * 32768 / 24000) << 9 |
            (uint32_t)(dco / 24000);
        *cfgcr2 = p1 << 8 | (p1 != 1 ? SKL_CFGCR2_QMODE : 0) |
            (p2 == 5 ? 0u : p2 == 2 ? 1u : p2 == 3 ? 2u : 3u) << 5 |
            (p0 == 1 ? 0u : p0 == 2 ? 1u : p0 == 3 ? 2u : 4u) << 2 |
            central_code[chosen - 1];
        return 0;
}

/*
 * A linear plane's level 0 watermark, in blocks, by Volume 12's method
 * 1: memory latency (us) times pixel rate (MHz) times bytes a pixel,
 * over 512, rounded up. Method 1 alone is what Volume 12 selects when
 * the plane's buffer holds less than a line, and it is never less than
 * the result chosen otherwise, so it errs toward fetching early.
 */
unsigned int
skl_wm0_blocks(unsigned int latency_us, unsigned int khz, unsigned int bpp)
{
        uint64_t num = (uint64_t)latency_us * khz * bpp;

        return (unsigned int)((num + 512000 - 1) / 512000);
}

/* WM_LINETIME: a line's time in eighths of a microsecond, rounded up. */
unsigned int
skl_linetime(const struct skl_mode *m)
{
        uint64_t num = 8000ull * m->sm_htot;

        return (unsigned int)((num + m->sm_khz - 1) / m->sm_khz);
}
