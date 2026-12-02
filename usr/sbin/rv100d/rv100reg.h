/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-01
 * SPDX-License-Identifier: MIT
 */

/*
 * The RV100's (and R100's) registers rv100d uses: offsets into its
 * register BAR, and their fields. They come from radeon_reg.h, which
 * carries this notice:
 *
 * Copyright 2000 ATI Technologies Inc., Markham, Ontario, and
 *                VA Linux Systems Inc., Fremont, California.
 *
 * All Rights Reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining
 * a copy of this software and associated documentation files (the
 * "Software"), to deal in the Software without restriction, including
 * without limitation on the rights to use, copy, modify, merge,
 * publish, distribute, sublicense, and/or sell copies of the Software,
 * and to permit persons to whom the Software is furnished to do so,
 * subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the
 * next paragraph) shall be included in all copies or substantial
 * portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
 * NON-INFRINGEMENT.  IN NO EVENT SHALL ATI, VA LINUX SYSTEMS AND/OR
 * THEIR SUPPLIERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY,
 * WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */

#ifndef _RV100REG_H_
#define _RV100REG_H_

#define RV_BAR_FB               0       /* the framebuffer (VRAM) */
#define RV_BAR_MMIO             2       /* the registers */

/* The PLL registers, through an index and a data register. */
#define RV_CLOCK_CNTL_INDEX     0x0008
#define   RV_PLL_WR_EN          (1u << 7)
#define   RV_PLL_DIV_SEL        (3u << 8)       /* which PPLL_DIV_n is used */
#define RV_CLOCK_CNTL_DATA      0x000c

#define RV_GEN_INT_CNTL         0x0040
#define   RV_CRTC_VBLANK_MASK   (1u << 0)
#define RV_GEN_INT_STATUS       0x0044
#define   RV_CRTC_VBLANK_STAT   (1u << 0)       /* written back: acknowledged */

#define RV_CRTC_GEN_CNTL        0x0050
#define   RV_CRTC_DBL_SCAN_EN   (1u << 0)
#define   RV_CRTC_INTERLACE_EN  (1u << 1)
#define   RV_CRTC_PIX_WIDTH_SHIFT 8
#define   RV_CRTC_PIX_WIDTH_MASK (0xfu << 8)
#define   RV_CRTC_PIX_32BPP     6
#define   RV_CRTC_CUR_EN        (1u << 16)
#define   RV_CRTC_CUR_MODE_MASK (7u << 20)
#define   RV_CRTC_CUR_MODE_MONO (0u << 20)
#define   RV_CRTC_EXT_DISP_EN   (1u << 24)
#define   RV_CRTC_EN            (1u << 25)
#define   RV_CRTC_DISP_REQ_EN_B (1u << 26)
#define RV_CRTC_EXT_CNTL        0x0054
#define   RV_VGA_ATI_LINEAR     (1u << 3)
#define   RV_XCRT_CNT_EN        (1u << 6)
#define   RV_CRTC_HSYNC_DIS     (1u << 8)
#define   RV_CRTC_VSYNC_DIS     (1u << 9)
#define   RV_CRTC_DISPLAY_DIS   (1u << 10)
#define   RV_CRTC_CRT_ON        (1u << 15)
#define RV_DAC_CNTL             0x0058
#define   RV_DAC_RANGE_CNTL_MASK 0x03u
#define   RV_DAC_RANGE_CNTL_PS2 0x02u
#define   RV_DAC_BLANKING       (1u << 2)
#define   RV_DAC_8BIT_EN        (1u << 8)
#define   RV_DAC_MASK_ALL       (0xffu << 24)
#define RV_CRTC_STATUS          0x005c
#define   RV_CRTC_VBLANK_CUR    (1u << 0)

/* The DDC lines: the pins' output (A), input (Y) and drive enable (EN). */
#define RV_GPIO_VGA_DDC         0x0060
#define RV_GPIO_DVI_DDC         0x0064
#define RV_GPIO_MONID           0x0068
#define RV_GPIO_CRT2_DDC        0x006c
#define   RV_GPIO_A_0           (1u << 0)       /* data */
#define   RV_GPIO_A_1           (1u << 1)       /* clock */
#define   RV_GPIO_Y_0           (1u << 8)
#define   RV_GPIO_Y_1           (1u << 9)
#define   RV_GPIO_EN_0          (1u << 16)
#define   RV_GPIO_EN_1          (1u << 17)

#define RV_PALETTE_INDEX        0x00b0          /* write: bits 0-7 */
#define RV_PALETTE_DATA         0x00b4          /* 0x00rrggbb */

#define RV_CONFIG_MEMSIZE       0x00f8
#define RV_MC_FB_LOCATION       0x0148          /* VRAM's GPU range, 64K units */

/* PCI GART. Aperture addresses are GPU addresses; the table base is PCI. */
#define RV_AIC_CNTL             0x01d0
#define   RV_AIC_TRANSLATE      (1u << 0)
#define   RV_AIC_DIS_OUTSIDE    (1u << 1)
#define RV_AIC_PT_BASE          0x01d8
#define RV_AIC_LO_ADDR          0x01dc
#define RV_AIC_HI_ADDR          0x01e0

/* The CRTC's timings, scanout and pitch. */
#define RV_CRTC_H_TOTAL_DISP    0x0200
#define RV_CRTC_H_SYNC_STRT_WID 0x0204
#define   RV_CRTC_H_SYNC_POL    (1u << 23)      /* the pulse is negative */
#define RV_CRTC_V_TOTAL_DISP    0x0208
#define RV_CRTC_V_SYNC_STRT_WID 0x020c
#define   RV_CRTC_V_SYNC_POL    (1u << 23)
#define RV_CRTC_VLINE_CRNT_VLINE 0x0210
#define RV_CRTC_OFFSET          0x0224
#define   RV_CRTC_OFFSET_GUI_TRIG (1u << 30)    /* the new offset is pending */
#define   RV_CRTC_OFFSET_LOCK   (1u << 31)
#define RV_CRTC_OFFSET_CNTL     0x0228
#define   RV_CRTC_OFFSET_FLIP_CNTL (1u << 16)   /* taken at vertical sync */
#define RV_CRTC_PITCH           0x022c          /* in units of 8 pixels */
#define RV_DISPLAY_BASE_ADDR    0x023c

/* The hardware cursor: 64 by 64, two bits a pixel. */
#define RV_CUR_OFFSET           0x0260
#define   RV_CUR_LOCK           (1u << 31)
#define RV_CUR_HORZ_VERT_POSN   0x0264
#define RV_CUR_HORZ_VERT_OFF    0x0268
#define RV_CUR_CLR0             0x026c
#define RV_CUR_CLR1             0x0270

#define RV_RBBM_STATUS          0x0e40
#define   RV_RBBM_FIFOCNT_MASK  0x7fu
#define   RV_RBBM_ACTIVE        (1u << 31)

/* The 2D engine. */
#define RV_DST_PITCH_OFFSET     0x142c
#define RV_SRC_PITCH_OFFSET     0x1428
#define   RV_PITCH_SHIFT        22              /* pitch in 64 bytes */
#define RV_SRC_Y_X              0x1434
#define RV_DST_Y_X              0x1438
#define RV_DST_HEIGHT_WIDTH     0x143c          /* starts a blit */
#define RV_DP_GUI_MASTER_CNTL   0x146c
#define   RV_GMC_SRC_PITCH_OFFSET_CNTL (1u << 0)
#define   RV_GMC_DST_PITCH_OFFSET_CNTL (1u << 1)
#define   RV_GMC_BRUSH_SOLID_COLOR (13u << 4)
#define   RV_GMC_BRUSH_NONE     (15u << 4)
#define   RV_GMC_DST_32BPP      (6u << 8)
#define   RV_GMC_SRC_DATATYPE_COLOR (3u << 12)
#define   RV_ROP3_S             0x00cc0000u
#define   RV_ROP3_P             0x00f00000u
#define   RV_DP_SRC_SOURCE_MEMORY (2u << 24)
#define   RV_GMC_CLR_CMP_CNTL_DIS (1u << 28)
#define   RV_GMC_WR_MSK_DIS     (1u << 30)
#define RV_DP_BRUSH_FRGD_CLR    0x147c
#define RV_DST_WIDTH_HEIGHT     0x1598          /* starts a fill */
#define RV_DP_CNTL              0x16c0
#define   RV_DST_X_LEFT_TO_RIGHT (1u << 0)
#define   RV_DST_Y_TOP_TO_BOTTOM (1u << 1)
#define RV_DP_WRITE_MASK        0x16cc
#define RV_DEFAULT_SC_BOTTOM_RIGHT 0x16e8
#define RV_SC_TOP_LEFT          0x16ec
#define RV_SC_BOTTOM_RIGHT      0x16f0
#define RV_RB2D_DSTCACHE_CTLSTAT 0x342c
#define   RV_RB2D_DC_FLUSH_ALL  0xfu
#define   RV_RB2D_DC_BUSY       (1u << 31)

/* The PLL's own registers (through RV_CLOCK_CNTL_INDEX). */
#define RV_PLL_PPLL_CNTL        0x02
#define   RV_PPLL_RESET         (1u << 0)
#define   RV_PPLL_SLEEP         (1u << 1)
#define   RV_PPLL_ATOMIC_UPDATE_EN (1u << 16)
#define   RV_PPLL_VGA_ATOMIC_UPDATE_EN (1u << 17)
#define RV_PLL_PPLL_REF_DIV     0x03
#define   RV_PPLL_REF_DIV_MASK  0x3ffu
#define   RV_PPLL_ATOMIC_UPDATE (1u << 15)      /* written: take; read: pending */
#define RV_PLL_PPLL_DIV_3       0x07
#define   RV_PPLL_FB3_DIV_MASK  0x7ffu
#define   RV_PPLL_POST3_DIV_SHIFT 16
#define   RV_PPLL_POST3_DIV_MASK (7u << 16)
#define RV_PLL_VCLK_ECP_CNTL    0x08
#define   RV_VCLK_SRC_SEL_MASK  0x03u
#define   RV_VCLK_SRC_SEL_CPUCLK 0x00u
#define   RV_VCLK_SRC_SEL_PPLLCLK 0x03u
#define RV_PLL_HTOTAL_CNTL      0x09

#endif /* _RV100REG_H_ */
