/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-01
 * SPDX-License-Identifier: MIT
 */

/*
 * rv100d: the display's EDID, read over DDC. The chip has its DDC lines
 * on GPIO pins, a register a pair: bit 0 data and bit 1 clock, each with
 * an output (A), an input (Y) and an output enable (EN). Open-drain, a
 * line is pulled low by enabling its output with A at 0, and let go by
 * disabling it; libgfx does the I2C over that. Which pair has the display
 * depends on the board, so each is tried, VGA's first.
 */

#include <errno.h>
#include <stddef.h>

#include "rv100.h"

struct ddc {
        const struct rv100 *d_r;
        uint32_t        d_reg;
};

static void
line(const struct ddc *d, uint32_t en, int high)
{
        uint32_t v = rv_rd(d->d_r, d->d_reg) & ~(RV_GPIO_A_0 | RV_GPIO_A_1);

        if (high)
                v &= ~en;
        else
                v |= en;
        rv_wr(d->d_r, d->d_reg, v);
}

static void
set_scl(void *a, int v)
{
        line(a, RV_GPIO_EN_1, v);
}

static void
set_sda(void *a, int v)
{
        line(a, RV_GPIO_EN_0, v);
}

static int
get_scl(void *a)
{
        const struct ddc *d = a;

        return (rv_rd(d->d_r, d->d_reg) & RV_GPIO_Y_1) != 0;
}

static int
get_sda(void *a)
{
        const struct ddc *d = a;

        return (rv_rd(d->d_r, d->d_reg) & RV_GPIO_Y_0) != 0;
}

/* A quarter of a 100 kHz clock's period, give or take. */
static void
delay(void *a)
{
        (void)a;
        rv_udelay(3);
}

int
rv_ddc_read(struct rv100 *r, uint8_t *edid)
{
        static const uint32_t ports[] = {
                RV_GPIO_VGA_DDC, RV_GPIO_DVI_DDC, RV_GPIO_MONID,
                RV_GPIO_CRT2_DDC,
        };

        for (size_t i = 0; i < sizeof(ports) / sizeof(ports[0]); i++) {
                struct ddc d = { r, ports[i] };
                struct gfx_i2c bus = {
                        set_scl, set_sda, get_scl, get_sda, delay, &d,
                };
                uint32_t was = rv_rd(r, ports[i]);
                int ok;

                /* Both let go, then read. */
                rv_wr(r, ports[i], was & ~(RV_GPIO_A_0 | RV_GPIO_A_1 |
                    RV_GPIO_EN_0 | RV_GPIO_EN_1));
                ok = gfx_ddc_read_edid(&bus, edid) == 0 &&
                    gfx_edid_parse(edid, GFX_EDID_LEN, &r->r_edid) == 0;
                rv_wr(r, ports[i], was);
                if (ok) {
                        r->r_ddc = ports[i];
                        r->r_has_edid = 1;
                        return 0;
                }
        }
        errno = ENODEV;
        return -1;
}
