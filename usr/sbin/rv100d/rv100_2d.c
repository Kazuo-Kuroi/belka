/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-01
 * SPDX-License-Identifier: MIT
 */

/*
 * rv100d: the 2D engine, driven through its registers: solid fills and
 * screen-to-screen copies, 32 bits a pixel, in any buffer in VRAM.
 *
 * Writes to the engine's registers go into a FIFO of 64 entries; one
 * written into a full FIFO stalls the bus, so each operation first waits
 * for room for all its writes (rv_fifo). The last write of each starts
 * it. rv_2d_idle waits for the engine to finish and its destination
 * cache to be flushed to VRAM, after which the CPU sees what it drew.
 *
 * Every wait is bounded; an engine that never answers marks r_hung and
 * makes the operations fail.
 */

#include <errno.h>

#include "rv100.h"

#define SPINS           2000000

static int
rv_fifo(struct rv100 *r, unsigned int n)
{
        if (r->r_hung)
                return -1;
        for (int i = 0; i < SPINS; i++)
                if ((rv_rd(r, RV_RBBM_STATUS) & RV_RBBM_FIFOCNT_MASK) >= n)
                        return 0;
        r->r_hung = 1;
        return -1;
}

/* A buffer's pitch and offset as the engine takes them. */
static uint32_t
pitch_offset(const struct rv100 *r, uint32_t buf)
{
        return (r->r_pitch / 64) << RV_PITCH_SHIFT |
            ((r->r_fbbase + buf) >> 10);
}

void
rv_2d_init(struct rv100 *r)
{
        if (rv_fifo(r, 5) != 0)
                return;
        rv_wr(r, RV_DEFAULT_SC_BOTTOM_RIGHT, 0x1fff << 16 | 0x1fff);
        rv_wr(r, RV_SC_TOP_LEFT, 0);
        rv_wr(r, RV_SC_BOTTOM_RIGHT, 0x1fff << 16 | 0x1fff);
        rv_wr(r, RV_DP_WRITE_MASK, 0xffffffff);
        rv_wr(r, RV_DP_CNTL, RV_DST_X_LEFT_TO_RIGHT | RV_DST_Y_TOP_TO_BOTTOM);
}

int
rv_2d_fill(struct rv100 *r, uint32_t buf, unsigned int x, unsigned int y,
    unsigned int w, unsigned int h, uint32_t color)
{
        if (w == 0 || h == 0)
                return 0;
        if (rv_fifo(r, 6) != 0) {
                errno = EIO;
                return -1;
        }
        rv_wr(r, RV_DP_GUI_MASTER_CNTL, RV_GMC_DST_PITCH_OFFSET_CNTL |
            RV_GMC_BRUSH_SOLID_COLOR | RV_GMC_DST_32BPP |
            RV_GMC_SRC_DATATYPE_COLOR | RV_ROP3_P | RV_DP_SRC_SOURCE_MEMORY |
            RV_GMC_CLR_CMP_CNTL_DIS | RV_GMC_WR_MSK_DIS);
        rv_wr(r, RV_DP_BRUSH_FRGD_CLR, color);
        rv_wr(r, RV_DP_CNTL, RV_DST_X_LEFT_TO_RIGHT | RV_DST_Y_TOP_TO_BOTTOM);
        rv_wr(r, RV_DST_PITCH_OFFSET, pitch_offset(r, buf));
        rv_wr(r, RV_DST_Y_X, y << 16 | x);
        rv_wr(r, RV_DST_WIDTH_HEIGHT, w << 16 | h);
        return 0;
}

/*
 * A copy of a w by h rectangle. Where source and destination overlap in
 * one buffer the engine goes the way that reads each pixel before it is
 * written over: from the far edge, starting at the far corner.
 */
int
rv_2d_copy(struct rv100 *r, uint32_t sbuf, unsigned int sx, unsigned int sy,
    uint32_t dbuf, unsigned int dx, unsigned int dy, unsigned int w,
    unsigned int h)
{
        uint32_t dir = 0;

        if (w == 0 || h == 0)
                return 0;
        if (sbuf != dbuf || sx >= dx) {
                dir |= RV_DST_X_LEFT_TO_RIGHT;
        } else {
                sx += w - 1;
                dx += w - 1;
        }
        if (sbuf != dbuf || sy >= dy) {
                dir |= RV_DST_Y_TOP_TO_BOTTOM;
        } else {
                sy += h - 1;
                dy += h - 1;
        }
        if (rv_fifo(r, 7) != 0) {
                errno = EIO;
                return -1;
        }
        rv_wr(r, RV_DP_GUI_MASTER_CNTL, RV_GMC_SRC_PITCH_OFFSET_CNTL |
            RV_GMC_DST_PITCH_OFFSET_CNTL | RV_GMC_BRUSH_NONE |
            RV_GMC_DST_32BPP | RV_GMC_SRC_DATATYPE_COLOR | RV_ROP3_S |
            RV_DP_SRC_SOURCE_MEMORY | RV_GMC_CLR_CMP_CNTL_DIS |
            RV_GMC_WR_MSK_DIS);
        rv_wr(r, RV_DP_CNTL, dir);
        rv_wr(r, RV_SRC_PITCH_OFFSET, pitch_offset(r, sbuf));
        rv_wr(r, RV_DST_PITCH_OFFSET, pitch_offset(r, dbuf));
        rv_wr(r, RV_SRC_Y_X, sy << 16 | sx);
        rv_wr(r, RV_DST_Y_X, dy << 16 | dx);
        rv_wr(r, RV_DST_HEIGHT_WIDTH, h << 16 | w);
        return 0;
}

int
rv_2d_idle(struct rv100 *r)
{
        int i;

        if (rv_fifo(r, 64) != 0)
                goto hung;
        for (i = 0; i < SPINS; i++)
                if ((rv_rd(r, RV_RBBM_STATUS) & RV_RBBM_ACTIVE) == 0)
                        break;
        if (i == SPINS)
                goto hung;
        rv_mask(r, RV_RB2D_DSTCACHE_CTLSTAT, 0, RV_RB2D_DC_FLUSH_ALL);
        for (i = 0; i < SPINS; i++)
                if ((rv_rd(r, RV_RB2D_DSTCACHE_CTLSTAT) &
                    RV_RB2D_DC_BUSY) == 0)
                        return 0;
hung:
        r->r_hung = 1;
        errno = EIO;
        return -1;
}
