/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-01
 * SPDX-License-Identifier: MIT
 */

/*
 * libgfx: display timings, and the standard modes (VESA's Display
 * Monitor Timings) to fall back on, or to look up a display's
 * established and standard timings in.
 */

#include <stddef.h>

#include "gfx.h"

#define P(h, v) ((h) | (v))
#define HP      GFX_MODE_PHSYNC
#define VP      GFX_MODE_PVSYNC

/* Clock (kHz); horizontal and vertical display, sync start and end, total. */
static const struct gfx_mode dmt[] = {
        { 25175, 640, 656, 752, 800, 480, 490, 492, 525, P(0, 0) },
        { 31500, 640, 664, 704, 832, 480, 489, 492, 520, P(0, 0) },
        { 31500, 640, 656, 720, 840, 480, 481, 484, 500, P(0, 0) },
        { 28322, 720, 738, 846, 900, 400, 412, 414, 449, P(0, VP) },
        { 36000, 800, 824, 896, 1024, 600, 601, 603, 625, P(HP, VP) },
        { 40000, 800, 840, 968, 1056, 600, 601, 605, 628, P(HP, VP) },
        { 50000, 800, 856, 976, 1040, 600, 637, 643, 666, P(HP, VP) },
        { 49500, 800, 816, 896, 1056, 600, 601, 604, 625, P(HP, VP) },
        { 65000, 1024, 1048, 1184, 1344, 768, 771, 777, 806, P(0, 0) },
        { 75000, 1024, 1048, 1184, 1328, 768, 771, 777, 806, P(0, 0) },
        { 78750, 1024, 1040, 1136, 1312, 768, 769, 772, 800, P(HP, VP) },
        { 108000, 1152, 1216, 1344, 1600, 864, 865, 868, 900, P(HP, VP) },
        { 83500, 1280, 1352, 1480, 1680, 800, 803, 809, 831, P(0, VP) },
        { 108000, 1280, 1376, 1488, 1800, 960, 961, 964, 1000, P(HP, VP) },
        { 108000, 1280, 1328, 1440, 1688, 1024, 1025, 1028, 1066, P(HP, VP) },
        { 135000, 1280, 1296, 1440, 1688, 1024, 1025, 1028, 1066, P(HP, VP) },
        { 85500, 1366, 1436, 1579, 1792, 768, 771, 774, 798, P(HP, VP) },
        { 106500, 1440, 1520, 1672, 1904, 900, 903, 909, 934, P(0, VP) },
        { 162000, 1600, 1664, 1856, 2160, 1200, 1201, 1204, 1250, P(HP, VP) },
        { 146250, 1680, 1784, 1960, 2240, 1050, 1053, 1059, 1089, P(0, VP) },
        { 148500, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, P(HP, VP) },
};

uint32_t
gfx_mode_refresh(const struct gfx_mode *m)
{
        uint64_t pixels = (uint64_t)m->gm_htotal * m->gm_vtotal;

        if (pixels == 0)
                return 0;
        return (uint32_t)((uint64_t)m->gm_clock * 1000000 / pixels);
}

const struct gfx_mode *
gfx_dmt_find(unsigned int width, unsigned int height, unsigned int hz)
{
        const struct gfx_mode *best = NULL;
        uint32_t bestd = 0;

        /* Nominal rates are within a hertz of the real ones (72: 72.81). */
        for (size_t i = 0; i < sizeof(dmt) / sizeof(dmt[0]); i++) {
                const struct gfx_mode *m = &dmt[i];
                uint32_t r = gfx_mode_refresh(m);
                uint32_t d = hz == 0 ? r : r > hz * 1000 ? r - hz * 1000 :
                    hz * 1000 - r;

                if (m->gm_hdisplay != width || m->gm_vdisplay != height)
                        continue;
                if (hz != 0 && d > 1000)
                        continue;
                if (best == NULL || d < bestd) {
                        best = m;
                        bestd = d;
                }
        }
        return best;
}
