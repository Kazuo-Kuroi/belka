/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-01
 * SPDX-License-Identifier: MIT
 */

/*
 * libgfx: I2C, by bit-banging two open-drain lines the driver gives
 * (a GPU's DDC pins, usually), and DDC's EDID read over it. A line is
 * driven only low; high, it is let go, and read back, so that a slave
 * holding the clock low (stretching it) is waited for.
 */

#include <errno.h>
#include <stddef.h>

#include "gfx.h"

#define SCL_WAIT        1000            /* quarter periods, for stretching */
#define DDC_ADDR        0x50

static void
scl_lo(const struct gfx_i2c *i)
{
        i->gi_set_scl(i->gi_arg, 0);
        i->gi_delay(i->gi_arg);
}

/* The clock let go high, once the slave lets it: 0, or -1. */
static int
scl_hi(const struct gfx_i2c *i)
{
        i->gi_set_scl(i->gi_arg, 1);
        for (int n = 0; n < SCL_WAIT; n++) {
                if (i->gi_get_scl(i->gi_arg))
                        break;
                i->gi_delay(i->gi_arg);
        }
        i->gi_delay(i->gi_arg);
        return i->gi_get_scl(i->gi_arg) ? 0 : -1;
}

static void
sda(const struct gfx_i2c *i, int v)
{
        i->gi_set_sda(i->gi_arg, v);
        i->gi_delay(i->gi_arg);
}

/* A start (or a repeated one): SDA falls while SCL is high. */
static int
start(const struct gfx_i2c *i)
{
        sda(i, 1);
        if (scl_hi(i) != 0)
                return -1;
        sda(i, 0);
        scl_lo(i);
        return 0;
}

/* A stop: SDA rises while SCL is high. */
static void
stop(const struct gfx_i2c *i)
{
        sda(i, 0);
        (void)scl_hi(i);
        sda(i, 1);
}

/* A byte out, most significant bit first: 0 if acknowledged, else -1. */
static int
put_byte(const struct gfx_i2c *i, uint8_t b)
{
        int ack;

        for (int bit = 7; bit >= 0; bit--) {
                sda(i, (b >> bit) & 1);
                if (scl_hi(i) != 0)
                        return -1;
                scl_lo(i);
        }
        sda(i, 1);                      /* let it go for the slave */
        if (scl_hi(i) != 0)
                return -1;
        ack = !i->gi_get_sda(i->gi_arg);
        scl_lo(i);
        return ack ? 0 : -1;
}

/* A byte in, acknowledged (ack) or not (the last). */
static int
get_byte(const struct gfx_i2c *i, uint8_t *b, int ack)
{
        unsigned int v = 0;

        sda(i, 1);
        for (int bit = 0; bit < 8; bit++) {
                if (scl_hi(i) != 0)
                        return -1;
                v = v << 1 | (i->gi_get_sda(i->gi_arg) ? 1 : 0);
                scl_lo(i);
        }
        sda(i, ack ? 0 : 1);
        if (scl_hi(i) != 0)
                return -1;
        scl_lo(i);
        sda(i, 1);
        *b = (uint8_t)v;
        return 0;
}

int
gfx_i2c_xfer(const struct gfx_i2c *i, unsigned int addr, const uint8_t *w,
    size_t wlen, uint8_t *r, size_t rlen)
{
        if (wlen > 0) {
                if (start(i) != 0 || put_byte(i, (uint8_t)(addr << 1)) != 0)
                        goto fail;
                for (size_t k = 0; k < wlen; k++)
                        if (put_byte(i, w[k]) != 0)
                                goto fail;
        }
        if (rlen > 0) {
                if (start(i) != 0 ||
                    put_byte(i, (uint8_t)(addr << 1 | 1)) != 0)
                        goto fail;
                for (size_t k = 0; k < rlen; k++)
                        if (get_byte(i, &r[k], k + 1 < rlen) != 0)
                                goto fail;
        }
        stop(i);
        return 0;

fail:
        stop(i);
        errno = EIO;
        return -1;
}

int
gfx_ddc_read_edid(const struct gfx_i2c *i, uint8_t *edid)
{
        uint8_t offset = 0;

        return gfx_i2c_xfer(i, DDC_ADDR, &offset, 1, edid, GFX_EDID_LEN);
}
