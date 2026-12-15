/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-13
 * SPDX-License-Identifier: MIT
 */

/*
 * Skylake display registers, as skld reads them. Offsets and fields
 * are from Intel's public Skylake PRM: Volume 2c, Command Reference:
 * Registers (parts 1 and 2), and Volume 12, Display. All are in the
 * MMIO half of BAR 0 (GTTMMADR): 16 MB, registers in its first 2 MB,
 * the global GTT in its last 8.
 *
 * A register in a power well that is off reads as zero.
 */

#ifndef _SKLREG_H_
#define _SKLREG_H_

#define SKL_BAR_MMIO            0       /* GTTMMADR */
#define SKL_BAR_APERTURE        2       /* GMADR */
#define SKL_MMIO_SIZE           0x200000

/* Power. */
#define SKL_FUSE_STATUS         0x42000
#define SKL_PWR_WELL_CTL1       0x45400 /* the firmware's requests */
#define SKL_PWR_WELL_CTL2       0x45404 /* the driver's */
#define   SKL_PW2_REQ           (1u << 31)
#define   SKL_PW2_STATE         (1u << 30)
#define   SKL_PW1_REQ           (1u << 29)
#define   SKL_PW1_STATE         (1u << 28)
#define   SKL_PW_DDI_D_REQ      (1u << 9)
#define   SKL_PW_DDI_D_STATE    (1u << 8)
#define   SKL_PW_DDI_C_REQ      (1u << 7)
#define   SKL_PW_DDI_C_STATE    (1u << 6)
#define   SKL_PW_DDI_B_REQ      (1u << 5)
#define   SKL_PW_DDI_B_STATE    (1u << 4)
#define   SKL_PW_DDI_AE_REQ     (1u << 3)
#define   SKL_PW_DDI_AE_STATE   (1u << 2)
#define   SKL_PW_MISC_IO_REQ    (1u << 1)
#define   SKL_PW_MISC_IO_STATE  (1u << 0)
#define SKL_DC_STATE_EN         0x45504
#define   SKL_DC_STATE_MASK     0x3     /* dynamic DC state enable */

/* Clocks. */
#define SKL_CDCLK_CTL           0x46000
#define   SKL_CDCLK_FREQ_SEL(v) (((v) >> 26) & 0x3)
#define   SKL_CDCLK_DECIMAL(v)  ((v) & 0x7ff)   /* U10.1, MHz less 1 */
#define SKL_LCPLL1_CTL          0x46010 /* DPLL 0 */
#define SKL_LCPLL2_CTL          0x46014 /* DPLL 1 */
#define SKL_WRPLL_CTL1          0x46040 /* DPLL 2 */
#define SKL_WRPLL_CTL2          0x46060 /* DPLL 3 */
#define   SKL_PLL_ENABLE        (1u << 31)
#define   SKL_LCPLL1_LOCK       (1u << 30)

#define SKL_DPLL_CTRL1          0x6c058 /* six bits a DPLL, DPLL n at 6n */
#define   SKL_DPLL_OVERRIDE(n)  (1u << (6 * (n)))
#define   SKL_DPLL_RATE(v, n)   (((v) >> (6 * (n) + 1)) & 0x7)
#define   SKL_DPLL_SSC(n)       (1u << (6 * (n) + 4))
#define   SKL_DPLL_HDMI(n)      (1u << (6 * (n) + 5))
#define SKL_DPLL_CTRL2          0x6c05c /* three bits a DDI, DDI n at 3n */
#define   SKL_DDI_CLK_OFF(n)    (1u << (15 + (n)))
#define   SKL_DDI_CLK_SEL(v, n) (((v) >> (3 * (n) + 1)) & 0x3)
#define   SKL_DDI_SEL_OVERRIDE(n) (1u << (3 * (n)))
#define   SKL_DPLL_MASK(n)      (0x3fu << (6 * (n)))
#define   SKL_DDI_SEL_MASK(n)   ((7u << (3 * (n))) | SKL_DDI_CLK_OFF(n))
#define   SKL_DDI_SEL(n, pll)   ((uint32_t)(pll) << (3 * (n) + 1))
#define SKL_DPLL_STATUS         0x6c060 /* eight bits a DPLL */
#define   SKL_DPLL_LOCK(n)      (1u << (8 * (n)))
#define SKL_DPLL_CFGCR1(n)      (0x6c040 + 8 * ((n) - 1))  /* DPLL 1-3 */
#define SKL_DPLL_CFGCR2(n)      (0x6c044 + 8 * ((n) - 1))
#define   SKL_CFGCR1_ENABLE     (1u << 31)
#define   SKL_CFGCR1_FRAC(v)    (((v) >> 9) & 0x7fff)   /* of 2^15 */
#define   SKL_CFGCR1_INT(v)     ((v) & 0x1ff)   /* DCO / 24 MHz */
#define   SKL_CFGCR2_QRATIO(v)  (((v) >> 8) & 0xff)
#define   SKL_CFGCR2_QMODE      (1u << 7)       /* else Q is 1 */
#define   SKL_CFGCR2_KDIV(v)    (((v) >> 5) & 0x3)      /* 5, 2, 3, 1 */
#define   SKL_CFGCR2_PDIV(v)    (((v) >> 2) & 0x7)      /* 1, 2, 3, -, 7 */

/*
 * The GT driver mailbox to the power controller (pcode): command 6
 * reads the memory latencies, four levels a set, a byte each in us.
 */
#define SKL_MBOX                0x138124
#define   SKL_MBOX_BUSY         (1u << 31)
#define   SKL_MBOX_ERR(v)       ((v) & 0xff)
#define   SKL_MBOX_READ_MEM_LATENCY 0x6
#define SKL_MBOX_DATA0          0x138128
#define SKL_MBOX_DATA1          0x13812c
#define SKL_HDMI_MAX_KHZ        300000  /* HDMI's 3 GHz, 10 bits a pixel */

/* Ports: DDI A to E (0-4). */
#define SKL_DDI_BUF_CTL(d)      (0x64000 + 0x100 * (d))
#define   SKL_DDI_BUF_ENABLE    (1u << 31)
#define   SKL_DDI_BUF_IDLE      (1u << 7)
#define   SKL_DDI_BUF_WIDTH(v)  (((v) >> 1) & 0x7)  /* lanes less 1 */
#define   SKL_DDI_INIT_DETECTED (1u << 0)
#define SKL_SFUSE_STRAP         0xc2014
#define   SKL_STRAP_PORT_B      (1u << 2)
#define   SKL_STRAP_PORT_C      (1u << 1)
#define   SKL_STRAP_PORT_D      (1u << 0)

/*
 * Transcoders A, B, C (0-2) and EDP (3): timings at 0x60000 + 0x1000 t,
 * EDP's at 0x6f000; the configuration at 0x70008 + 0x1000 t, EDP's at
 * 0x7f008.
 */
#define SKL_TRANS_EDP           3
#define SKL_TRANS_BASE(t)       ((t) == SKL_TRANS_EDP ? 0x6f000 : \
                                    0x60000 + 0x1000 * (t))
#define SKL_TRANS_HTOTAL(t)     (SKL_TRANS_BASE(t) + 0x00)
#define SKL_TRANS_HBLANK(t)     (SKL_TRANS_BASE(t) + 0x04)
#define SKL_TRANS_HSYNC(t)      (SKL_TRANS_BASE(t) + 0x08)
#define SKL_TRANS_VTOTAL(t)     (SKL_TRANS_BASE(t) + 0x0c)
#define SKL_TRANS_VBLANK(t)     (SKL_TRANS_BASE(t) + 0x10)
#define SKL_TRANS_VSYNC(t)      (SKL_TRANS_BASE(t) + 0x14)
#define   SKL_TIMING_LO(v)      ((v) & 0x1fff)          /* less 1 */
#define   SKL_TIMING_HI(v)      (((v) >> 16) & 0x1fff)  /* less 1 */
#define SKL_TRANS_DDI_FUNC_CTL(t) (SKL_TRANS_BASE(t) + 0x400)
#define   SKL_DDI_FUNC_ENABLE   (1u << 31)
#define   SKL_DDI_FUNC_PORT(v)  (((v) >> 28) & 0x7)     /* 0 none, 1 B .. */
#define   SKL_DDI_FUNC_MODE(v)  (((v) >> 24) & 0x7)
#define   SKL_DDI_FUNC_BPC(v)   (((v) >> 20) & 0x7)
#define   SKL_DDI_FUNC_PORT_MASK (7u << 28)
#define   SKL_DDI_FUNC_VS_HIGH  (1u << 17)
#define   SKL_DDI_FUNC_HS_HIGH  (1u << 16)
#define   SKL_DDI_FUNC_MODE_HDMI 0
#define   SKL_DDI_FUNC_MODE_DVI 1
#define SKL_TRANS_CLK_SEL(t)    (0x46140 + 4 * (t))     /* A-C */
#define   SKL_TRANS_CLK_DDI(d)  ((uint32_t)((d) + 1) << 29)  /* DDI B-E */
#define SKL_WM_LINETIME(p)      (0x45270 + 4 * (p))     /* 1/8 us units */
#define SKL_TRANS_CONF(t)       ((t) == SKL_TRANS_EDP ? 0x7f008 : \
                                    0x70008 + 0x1000 * (t))
#define   SKL_TRANS_CONF_ENABLE (1u << 31)
#define   SKL_TRANS_CONF_STATE  (1u << 30)

/* Pipes A, B, C (0-2). */
#define SKL_PIPE_SRCSZ(p)       (0x6001c + 0x1000 * (p))

/* Pipe scalers (Volume 2c): 2 on pipes A and B, 1 on C. */
#define SKL_PS_N(p)             ((p) == 2 ? 1u : 2u)
#define SKL_PS_CTRL(p, s)       (0x68180 + 0x800 * (p) + 0x100 * (s))
#define SKL_PS_WIN_POS(p, s)    (SKL_PS_CTRL(p, s) - 0x10)
#define SKL_PS_WIN_SZ(p, s)     (SKL_PS_CTRL(p, s) - 0x0c)  /* arms */
#define SKL_PS_ENABLE           (1u << 31)
#define SKL_PS_BIND(v)          ((v) >> 25 & 0x7)   /* 0 pipe, n plane n */
#define SKL_PS_HI(v)            ((v) >> 16 & 0x1fff)  /* X pos, X size */
#define SKL_PS_LO(v)            ((v) & 0xfff)         /* Y pos, Y size */
#define   SKL_SRCSZ_W(v)        (((v) >> 16) & 0x1fff)  /* less 1 */
#define   SKL_SRCSZ_H(v)        ((v) & 0xfff)           /* less 1 */
#define SKL_PIPE_FRMCNT(p)      (0x70040 + 0x1000 * (p))
#define SKL_CUR_CTL(p)          (0x70080 + 0x1000 * (p))
#define SKL_CUR_BASE(p)         (0x70084 + 0x1000 * (p))
#define SKL_CUR_POS(p)          (0x70088 + 0x1000 * (p))
#define   SKL_CUR_MODE_ARGB64   0x27    /* 64x64, 32 bits, A:R:G:B */
#define   SKL_CUR_Y_NEG         (1u << 31)      /* sign and magnitude */
#define   SKL_CUR_X_NEG         (1u << 15)
#define SKL_CUR_SURFLIVE(p)     (0x700ac + 0x1000 * (p))

/* Universal planes 1-3 of each pipe. */
#define SKL_PLANE(p, n, r)      (0x70000 + 0x1000 * (p) + 0x100 * (n) + (r))
#define SKL_PLANE_CTL(p, n)     SKL_PLANE(p, n, 0x80)
#define   SKL_PLANE_ENABLE      (1u << 31)
#define   SKL_PLANE_FORMAT(v)   (((v) >> 24) & 0xf)
#define   SKL_PLANE_TILING(v)   (((v) >> 10) & 0x7)
#define   SKL_PLANE_FORMAT_MASK (0xfu << 24)
#define   SKL_PLANE_XRGB8888    (4u << 24)
#define   SKL_PLANE_RGBX        (1u << 20)      /* else X:R:G:B from the MSB */
#define   SKL_PLANE_TILING_MASK (7u << 10)      /* 0: linear */
#define   SKL_PLANE_ALPHA_MASK  (3u << 4)       /* 0: alpha ignored */
#define   SKL_PLANE_ROT_MASK    3u
#define SKL_PLANE_STRIDE(p, n)  SKL_PLANE(p, n, 0x88)
#define   SKL_STRIDE(v)         ((v) & 0x3ff)   /* 64 B lines, or tiles */
#define SKL_PLANE_POS(p, n)     SKL_PLANE(p, n, 0x8c)
#define SKL_PLANE_SIZE(p, n)    SKL_PLANE(p, n, 0x90)
#define   SKL_PSIZE_W(v)        ((v) & 0x1fff)          /* less 1 */
#define   SKL_PSIZE_H(v)        (((v) >> 16) & 0xfff)   /* less 1 */
#define SKL_PLANE_SURF(p, n)    SKL_PLANE(p, n, 0x9c)
#define   SKL_SURF_ADDR(v)      ((v) & 0xfffff000u)     /* graphics address */
#define SKL_PLANE_OFFSET(p, n)  SKL_PLANE(p, n, 0xa4)
#define SKL_PLANE_SURFLIVE(p, n) SKL_PLANE(p, n, 0xac)
/*
 * The display buffer (DDB) and watermarks: one set per plane n, and the
 * cursor's as n = 0. Their registers sit 0x100 below the plane's own:
 * plane 1 of pipe A's buffer at 0x7027c, the cursor's at 0x7017c.
 */
#define SKL_BUF_CFG(p, n)       (0x7017c + 0x1000 * (p) + 0x100 * (n))
#define   SKL_BUF_START(v)      ((v) & 0x3ff)           /* blocks */
#define   SKL_BUF_END(v)        (((v) >> 16) & 0x3ff)
#define SKL_WM(p, n, l)         (0x70140 + 0x1000 * (p) + 0x100 * (n) + 4 * (l))
#define SKL_WM_TRANS(p, n)      (0x70168 + 0x1000 * (p) + 0x100 * (n))
#define   SKL_WM_ENABLE         (1u << 31)
#define   SKL_WM_LINES(v)       (((v) >> 14) & 0x1f)
#define   SKL_WM_BLOCKS(v)      ((v) & 0x3ff)   /* 8 cache lines each */
#define SKL_WM_LEVELS           8
#define SKL_DDB_LAST            891     /* blocks 0-891 for planes, cursors */
#define SKL_CUR_BLOCKS          32      /* a cursor's, as Volume 12 suggests */
#define SKL_DBUF_CTL            0x45008
#define   SKL_DBUF_REQ          (1u << 31)
#define   SKL_DBUF_STATE        (1u << 30)

/*
 * The display engine's pipe interrupts: status (ISR), mask (IMR),
 * identity (IIR, sticky for the unmasked, a 1 written clears) and
 * enable (IER). With IER left alone, an unmasked event is latched in
 * IIR without raising an interrupt.
 */
#define SKL_DE_PIPE_ISR(p)      (0x44400 + 0x10 * (p))
#define SKL_DE_PIPE_IMR(p)      (0x44404 + 0x10 * (p))
#define SKL_DE_PIPE_IIR(p)      (0x44408 + 0x10 * (p))
#define   SKL_DE_UNDERRUN       (1u << 31)
#define   SKL_DE_CUR_FAULT      (1u << 11)      /* GTT faults */
#define   SKL_DE_PLANE1_FAULT   (1u << 7)
#define   SKL_DE_WATCH          (SKL_DE_UNDERRUN | SKL_DE_CUR_FAULT | \
                                    SKL_DE_PLANE1_FAULT)

/*
 * GMBUS: the DDC (I2C) controller on the GPIO pin pairs. Always powered.
 * GMBUS2's INUSE is a semaphore: read as 0, it is taken; 1 written
 * gives it back.
 */
#define SKL_GMBUS0              0xc5100 /* rate and pin pair */
#define   SKL_GMBUS_RATE_100K   (0u << 8)
#define   SKL_GMBUS_PIN_DDIC    4
#define   SKL_GMBUS_PIN_DDIB    5
#define   SKL_GMBUS_PIN_DDID    6
#define SKL_GMBUS1              0xc5104 /* command */
#define   SKL_GMBUS_SW_CLR_INT  (1u << 31)
#define   SKL_GMBUS_SW_RDY      (1u << 30)
#define   SKL_GMBUS_ENT         (1u << 29)      /* slave stall timeout */
#define   SKL_GMBUS_INDEX_STOP  (7u << 25)      /* index, then a stop */
#define   SKL_GMBUS_COUNT(n)    ((uint32_t)(n) << 16)
#define   SKL_GMBUS_INDEX(i)    ((uint32_t)(i) << 8)
#define   SKL_GMBUS_READ(a)     ((uint32_t)(a) << 1 | 1)
#define SKL_GMBUS2              0xc5108 /* status */
#define   SKL_GMBUS_INUSE       (1u << 15)
#define   SKL_GMBUS_STALL_TO    (1u << 13)
#define   SKL_GMBUS_HW_RDY      (1u << 11)
#define   SKL_GMBUS_NAK         (1u << 10)
#define   SKL_GMBUS_ACTIVE      (1u << 9)
#define SKL_GMBUS3              0xc510c /* data, byte 0 in bits 7:0 */

/*
 * The AUX channels of DDI A-D (0-3): A's in power well 1, the others'
 * in power well 2. A message (header and data, 1-20 bytes) goes in
 * AUX_DATA's five words, the first byte in each word's bits 31:24.
 */
#define SKL_AUX_CTL(port)       (0x64010 + 0x100 * (port))
#define   SKL_AUX_BUSY          (1u << 31)      /* 1 written: send */
#define   SKL_AUX_DONE          (1u << 30)      /* sticky; 1 clears */
#define   SKL_AUX_TIMEOUT       (1u << 28)      /* sticky; 1 clears */
#define   SKL_AUX_TIMEOUT_1600  (3u << 26)
#define   SKL_AUX_RX_ERR        (1u << 25)      /* sticky; 1 clears */
#define   SKL_AUX_SIZE(v)       (((v) >> 20) & 0x1f)
#define   SKL_AUX_SET_SIZE(n)   ((uint32_t)(n) << 20)
#define   SKL_AUX_SYNC          0x23f   /* the default: 18 and 32 pulses */
#define SKL_AUX_DATA(port, i)   (0x64014 + 0x100 * (port) + 4 * (i))
#define SKL_AUX_MAX             20

/*
 * The global GTT (Volume 5, Memory Views): 8-byte entries, written
 * through BAR 0 from 8 MB, each the physical address of a 4 KB page
 * (bits 38:12) and bit 0 for present. The graphics memory aperture
 * (BAR 2) shows graphics addresses from 0 through it. Its size, as
 * the GTT stolen memory, is GGC's field (config 0x50, bits 7:6): 0,
 * 2, 4 or 8 MB, a GB of graphics memory for each 2 MB.
 */
#define SKL_GGTT                0x800000
#define SKL_GGTT_PTE(i)         (SKL_GGTT + 8 * (uint32_t)(i))
#define   SKL_PTE_PRESENT       1u
#define   SKL_PTE_ADDR          0x7ffffff000ULL /* bits 38:12 */
#define SKL_GGC                 0x50
#define   SKL_GGC_GGMS(v)       (((v) >> 6) & 0x3)

/*
 * A plane's surface must be 256 KB aligned (linear or X-tiled), and
 * 136 entries past its end must be mapped, though their pages are
 * never read; a cursor's, 64 KB aligned with 2 past its end (the
 * PRM's workaround for false VT-d faults).
 */
#define SKL_SURF_ALIGN          0x40000
#define SKL_SURF_GUARD          136
#define SKL_CUR_ALIGN           0x10000
#define SKL_CUR_GUARD           2

/*
 * The blitter's command streamer (BCS), in ring buffer mode (Volume 6;
 * the registers from Volume 2c, the commands from Volume 2a).
 */
#define SKL_BCS_TAIL            0x22030
#define   SKL_RING_TAIL_MASK    0x1ffff8        /* bits 20:3, a QWord */
#define SKL_BCS_HEAD            0x22034
#define   SKL_RING_HEAD_MASK    0x1ffffc        /* bits 20:2; 31:21 wraps */
#define SKL_BCS_START           0x22038         /* 4 KB aligned, GGTT */
#define SKL_BCS_CTL             0x2203c
#define   SKL_RING_ENABLE       1u
#define   SKL_RING_PAGES(n)     (((uint32_t)(n) - 1) << 12)
#define SKL_BCS_ACTHD           0x22074
#define SKL_BCS_HWS_PGA         0x22080
#define SKL_BCS_MI_MODE         0x2209c         /* masked */
#define   SKL_MI_MODE_STOP      (1u << 8)
#define   SKL_MI_MODE_IDLE      (1u << 9)       /* read only */
#define SKL_BCS_GFX_MODE        0x2229c         /* masked */
#define   SKL_GFX_MODE_EXECLIST (1u << 15)
#define SKL_BCS_IMR             0x220a8         /* the engine's own mask */
#define   SKL_BCS_USER          1u              /* MI_USER_INTERRUPT */
#define SKL_BCS_RESET_CTRL      0x220d0         /* masked */
#define   SKL_RESET_REQUEST     1u
#define   SKL_RESET_READY       2u
#define SKL_MASKED(b)           ((uint32_t)(b) << 16 | (b))
#define SKL_UNMASKED(b)         ((uint32_t)(b) << 16)

/*
 * Waking the GT: MULTIFORCEWAKE (0xa188, masked) asks, and GTSP1's low
 * half (0x130044) says what the GT has granted (Volume 2c gives only
 * these two references).
 */
#define SKL_MULTIFORCEWAKE      0xa188
#define SKL_GTSP1               0x130044
#define   SKL_FORCEWAKE_KERNEL  1u

/* A soft reset of one domain; the bit clears when it is done. */
#define SKL_GDRST               0x941c
#define   SKL_GDRST_BLITTER     (1u << 3)

/*
 * Interrupts: GT Interrupt 0's ISR, IMR, IIR and IER (bits 31:16 the
 * blitter's, as its engine's bits 15:0), and the master enable.
 */
#define SKL_MASTER_INT_CTL      0x44200
#define   SKL_MASTER_ENABLE     (1u << 31)
#define SKL_GT0_ISR             0x44300
#define SKL_GT0_IMR             0x44304
#define SKL_GT0_IIR             0x44308
#define SKL_GT0_IER             0x4430c
#define   SKL_GT0_BCS_USER      (1u << 16)

/* Commands: MI (client 0) and 2D (client 2). */
#define SKL_MI_NOOP             0u
#define SKL_MI_USER_INTERRUPT   (0x02u << 23)
#define SKL_MI_LOAD_REGISTER_IMM (0x22u << 23) /* + 1: one register */
#define SKL_MI_SEMAPHORE_WAIT   (0x1cu << 23)   /* 4 DWords */
#define   SKL_SEM_GGTT          (1u << 22)
#define   SKL_SEM_POLL          (1u << 15)
#define   SKL_SEM_EQUAL         (4u << 12)      /* go on when equal */
#define SKL_MI_FLUSH_DW         (0x26u << 23)
#define   SKL_FLUSH_POST_QWORD  (1u << 14)      /* write the immediate data */
#define   SKL_FLUSH_LEN_QWORD   3u              /* 5 DWords in all */
#define SKL_XY_COLOR_BLT        (2u << 29 | 0x50u << 22 | 5u)   /* 7 */
#define SKL_XY_SRC_COPY_BLT     (2u << 29 | 0x53u << 22 | 8u)   /* 10 */
#define   SKL_BLT_WRITE_ARGB    (3u << 20)      /* 32 bpp: alpha and RGB */
#define   SKL_BR13_32BPP        (3u << 24)
#define   SKL_BR13_ROP(r)       ((uint32_t)(r) << 16)
#define   SKL_ROP_PATCOPY       0xf0
#define   SKL_ROP_SRCCOPY       0xcc

#endif /* _SKLREG_H_ */
