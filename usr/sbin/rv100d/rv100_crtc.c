/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-01
 * SPDX-License-Identifier: MIT
 */

/*
 * rv100d: the first CRTC and what hangs off it: the mode (timings,
 * pixel clock, pitch, the DAC and its palette), scanout and flipping
 * between two buffers at vertical sync, the hardware cursor, and the
 * vertical blank's interrupt. The CRTC's state as rv100d found it is
 * saved first and put back when it is done.
 *
 * VRAM, as rv100d lays it out: the two scanout buffers, each 4K-aligned
 * and a line every r_pitch bytes (32 bits a pixel), then the cursor's
 * image, then what is free.
 */

#include <errno.h>
#include <stddef.h>
#include <string.h>

#include "rv100.h"

#define ALIGN(x, a)     (((x) + (a) - 1) & ~(uint32_t)((a) - 1))
#define PITCH_ALIGN     256             /* the 2D engine's 64, and more */
#define BPP             4

static const uint32_t saved_mmio[] = {
        RV_GEN_INT_CNTL, RV_CRTC_GEN_CNTL, RV_CRTC_EXT_CNTL, RV_DAC_CNTL,
        RV_CRTC_H_TOTAL_DISP, RV_CRTC_H_SYNC_STRT_WID, RV_CRTC_V_TOTAL_DISP,
        RV_CRTC_V_SYNC_STRT_WID, RV_CRTC_OFFSET_CNTL, RV_CRTC_OFFSET,
        RV_CRTC_PITCH, RV_DISPLAY_BASE_ADDR, RV_CUR_OFFSET,
        RV_CUR_HORZ_VERT_POSN, RV_CUR_HORZ_VERT_OFF, RV_CUR_CLR0,
        RV_CUR_CLR1, RV_CLOCK_CNTL_INDEX,
};
#define NMMIO   (sizeof(saved_mmio) / sizeof(saved_mmio[0]))

static const uint32_t saved_pll[] = {
        RV_PLL_PPLL_CNTL, RV_PLL_PPLL_REF_DIV, RV_PLL_PPLL_DIV_3,
        RV_PLL_VCLK_ECP_CNTL, RV_PLL_HTOTAL_CNTL,
};
#define NPLL    (sizeof(saved_pll) / sizeof(saved_pll[0]))

_Static_assert(NMMIO <= sizeof(((struct rv_save *)0)->s_mmio) / 4,
    "rv_save too small");
_Static_assert(NPLL <= sizeof(((struct rv_save *)0)->s_pll) / 4,
    "rv_save too small");

static uint32_t
saved(const struct rv100 *r, uint32_t reg)
{
        for (size_t i = 0; i < NMMIO; i++)
                if (saved_mmio[i] == reg)
                        return r->r_save.s_mmio[i];
        return 0;
}

static void
display_off(const struct rv100 *r)
{
        rv_mask(r, RV_CRTC_EXT_CNTL, 0, RV_CRTC_DISPLAY_DIS |
            RV_CRTC_HSYNC_DIS | RV_CRTC_VSYNC_DIS);
        rv_mask(r, RV_CRTC_GEN_CNTL, 0, RV_CRTC_DISP_REQ_EN_B);
}

void
rv_save(struct rv100 *r)
{
        for (size_t i = 0; i < NMMIO; i++)
                r->r_save.s_mmio[i] = rv_rd(r, saved_mmio[i]);
        for (size_t i = 0; i < NPLL; i++)
                r->r_save.s_pll[i] = rv_pll_rd(r, saved_pll[i]);
        r->r_saved = 1;
}

void
rv_restore(struct rv100 *r)
{
        if (!r->r_saved)
                return;
        rv_wr(r, RV_GEN_INT_CNTL, 0);
        rv_wr(r, RV_GEN_INT_STATUS, RV_CRTC_VBLANK_STAT);
        display_off(r);

        /* The PLL's, taken at once as when it was set. */
        rv_pll_wr(r, RV_PLL_PPLL_CNTL, rv_pll_rd(r, RV_PLL_PPLL_CNTL) |
            RV_PPLL_RESET | RV_PPLL_ATOMIC_UPDATE_EN);
        for (size_t i = 1; i < NPLL; i++)
                rv_pll_wr(r, saved_pll[i], r->r_save.s_pll[i] &
                    ~(saved_pll[i] == RV_PLL_PPLL_REF_DIV ?
                    RV_PPLL_ATOMIC_UPDATE : 0));
        rv_pll_wr(r, RV_PLL_PPLL_REF_DIV,
            rv_pll_rd(r, RV_PLL_PPLL_REF_DIV) | RV_PPLL_ATOMIC_UPDATE);
        rv_pll_wr(r, RV_PLL_PPLL_CNTL, r->r_save.s_pll[0]);

        /* Then the rest, the display last, the interrupts after it. */
        for (size_t i = 1; i < NMMIO; i++) {
                if (saved_mmio[i] == RV_CRTC_GEN_CNTL ||
                    saved_mmio[i] == RV_CRTC_EXT_CNTL)
                        continue;
                rv_wr(r, saved_mmio[i], r->r_save.s_mmio[i] &
                    ~(saved_mmio[i] == RV_CRTC_OFFSET ?
                    RV_CRTC_OFFSET_GUI_TRIG | RV_CRTC_OFFSET_LOCK :
                    saved_mmio[i] == RV_CLOCK_CNTL_INDEX ? RV_PLL_WR_EN : 0));
        }
        rv_wr(r, RV_CRTC_GEN_CNTL, saved(r, RV_CRTC_GEN_CNTL));
        rv_wr(r, RV_CRTC_EXT_CNTL, saved(r, RV_CRTC_EXT_CNTL));
        rv_wr(r, RV_GEN_INT_CNTL, saved(r, RV_GEN_INT_CNTL));
        r->r_saved = 0;
}

/* The CRTC's registers for a mode: what rv_mode_set writes. */
struct crtc_regs {
        uint32_t        htd, hsw, vtd, vsw, pitch;
};

static void
crtc_regs(const struct gfx_mode *m, uint32_t pitch, struct crtc_regs *c)
{
        uint32_t hwid = (uint32_t)(m->gm_hsync_end - m->gm_hsync_start) / 8;
        uint32_t vwid = (uint32_t)(m->gm_vsync_end - m->gm_vsync_start);

        if (hwid == 0)
                hwid = 1;
        if (hwid > 0x3f)
                hwid = 0x3f;
        if (vwid == 0)
                vwid = 1;
        if (vwid > 0x1f)
                vwid = 0x1f;
        /* Horizontally in characters of 8 pixels, less one. */
        c->htd = ((uint32_t)(m->gm_htotal / 8 - 1) & 0x3ff) |
            ((uint32_t)(m->gm_hdisplay / 8 - 1) & 0x1ff) << 16;
        /* The sync's start in pixels, less the CRTC's 8 of delay. */
        c->hsw = ((uint32_t)(m->gm_hsync_start - 8) & 0x1fff) | hwid << 16 |
            ((m->gm_flags & GFX_MODE_PHSYNC) == 0 ? RV_CRTC_H_SYNC_POL : 0);
        c->vtd = ((uint32_t)(m->gm_vtotal - 1) & 0x7ff) |
            ((uint32_t)(m->gm_vdisplay - 1) & 0x7ff) << 16;
        c->vsw = ((uint32_t)(m->gm_vsync_start - 1) & 0x7ff) | vwid << 16 |
            ((m->gm_flags & GFX_MODE_PVSYNC) == 0 ? RV_CRTC_V_SYNC_POL : 0);
        c->pitch = pitch / BPP / 8;
}

int
rv_mode_fits(const struct rv100 *r, const struct gfx_mode *m)
{
        uint32_t pitch = ALIGN((uint32_t)m->gm_hdisplay * BPP, PITCH_ALIGN);
        uint64_t need = 3 * (uint64_t)ALIGN(pitch * m->gm_vdisplay, 4096) +
            4096;
        uint32_t fb, code;

        return m->gm_hdisplay % 8 == 0 && m->gm_htotal % 8 == 0 &&
            m->gm_hdisplay > 0 && m->gm_hdisplay <= 2048 &&
            m->gm_htotal <= 8192 && m->gm_hsync_start >= 8 &&
            m->gm_vdisplay > 0 && m->gm_vtotal <= 2048 &&
            (m->gm_flags & GFX_MODE_INTERLACE) == 0 &&
            need <= r->r_vram &&
            rv_pll_calc(m->gm_clock, 27000, 12, &fb, &code) == 0;
}

int
rv_mode_set(struct rv100 *r, const struct gfx_mode *m)
{
        struct crtc_regs c;
        uint32_t size;

        if (!rv_mode_fits(r, m)) {
                errno = EINVAL;
                return -1;
        }
        r->r_mode = *m;
        r->r_pitch = ALIGN((uint32_t)m->gm_hdisplay * BPP, PITCH_ALIGN);
        size = ALIGN(r->r_pitch * m->gm_vdisplay, 4096);
        r->r_buf[0] = 0;
        r->r_buf[1] = size;
        r->r_cons = 2 * size;
        r->r_cursor = 3 * size;
        r->r_free = r->r_cursor + 4096;
        r->r_front = 0;
        crtc_regs(m, r->r_pitch, &c);

        rv_wr(r, RV_GEN_INT_CNTL, 0);
        display_off(r);
        if (rv_pll_set(r, m->gm_clock) != 0) {
                errno = EINVAL;
                return -1;
        }

        rv_wr(r, RV_CRTC_H_TOTAL_DISP, c.htd);
        rv_wr(r, RV_CRTC_H_SYNC_STRT_WID, c.hsw);
        rv_wr(r, RV_CRTC_V_TOTAL_DISP, c.vtd);
        rv_wr(r, RV_CRTC_V_SYNC_STRT_WID, c.vsw);
        rv_wr(r, RV_DISPLAY_BASE_ADDR, r->r_fbbase);
        rv_wr(r, RV_CRTC_OFFSET_CNTL, RV_CRTC_OFFSET_FLIP_CNTL);
        rv_wr(r, RV_CRTC_OFFSET, r->r_buf[0]);
        rv_wr(r, RV_CRTC_PITCH, c.pitch);
        rv_wr(r, RV_CRTC_GEN_CNTL, RV_CRTC_EXT_DISP_EN | RV_CRTC_EN |
            RV_CRTC_PIX_32BPP << RV_CRTC_PIX_WIDTH_SHIFT);

        /* The DAC at 8 bits a gun, its palette a straight ramp. */
        rv_mask(r, RV_DAC_CNTL, RV_DAC_RANGE_CNTL_MASK | RV_DAC_BLANKING,
            RV_DAC_8BIT_EN | RV_DAC_RANGE_CNTL_PS2 | RV_DAC_MASK_ALL);
        rv_wr(r, RV_PALETTE_INDEX, 0);
        for (uint32_t i = 0; i < 256; i++)
                rv_wr(r, RV_PALETTE_DATA, i << 16 | i << 8 | i);

        rv_mask(r, RV_CRTC_EXT_CNTL, RV_CRTC_DISPLAY_DIS |
            RV_CRTC_HSYNC_DIS | RV_CRTC_VSYNC_DIS,
            RV_VGA_ATI_LINEAR | RV_XCRT_CNT_EN | RV_CRTC_CRT_ON);
        return 0;
}

/* The CRTC's registers read back against what the mode should give. */
int
rv_mode_check(const struct rv100 *r)
{
        struct crtc_regs c;

        crtc_regs(&r->r_mode, r->r_pitch, &c);
        return rv_rd(r, RV_CRTC_H_TOTAL_DISP) == c.htd &&
            rv_rd(r, RV_CRTC_H_SYNC_STRT_WID) == c.hsw &&
            rv_rd(r, RV_CRTC_V_TOTAL_DISP) == c.vtd &&
            rv_rd(r, RV_CRTC_V_SYNC_STRT_WID) == c.vsw &&
            (rv_rd(r, RV_CRTC_PITCH) & 0x7ff) == c.pitch ? 0 : -1;
}

/*
 * Show a buffer: its offset is taken at the next vertical sync, so the
 * flip is done by the next vertical blank's interrupt.
 */
void
rv_flip(struct rv100 *r, int buf)
{
        rv_wr(r, RV_CRTC_OFFSET, r->r_buf[buf]);
        r->r_front = buf;
}

int
rv_flip_pending(const struct rv100 *r)
{
        return (rv_rd(r, RV_CRTC_OFFSET) & RV_CRTC_OFFSET_GUI_TRIG) != 0;
}

/*
 * The kernel console lent the third buffer, which nothing else draws
 * on, and told how to show it should the system panic: the buffer
 * taken at the next vertical sync, the display on, the cursor off.
 * With show, it is shown now, too.
 */
int
rv_cons_lend(struct rv100 *r, int show)
{
        struct pci_iocons pc;

        memset(&pc, 0, sizeof(pc));
        pc.pc_bar = RV_BAR_FB;
        pc.pc_flags = show ? PCI_CONS_SHOW : 0;
        pc.pc_offset = r->r_cons;
        pc.pc_width = r->r_mode.gm_hdisplay;
        pc.pc_height = r->r_mode.gm_vdisplay;
        pc.pc_pitch = r->r_pitch;
        pc.pc_shift[0] = 16;
        pc.pc_shift[1] = 8;
        pc.pc_shift[2] = 0;
        pc.pc_show[0] = (struct pci_ioreg){ RV_BAR_MMIO, RV_CRTC_OFFSET,
            r->r_cons, 0xffffffffU };
        pc.pc_show[1] = (struct pci_ioreg){ RV_BAR_MMIO, RV_CRTC_EXT_CNTL,
            0, RV_CRTC_DISPLAY_DIS | RV_CRTC_HSYNC_DIS | RV_CRTC_VSYNC_DIS };
        pc.pc_show[2] = (struct pci_ioreg){ RV_BAR_MMIO, RV_CRTC_GEN_CNTL,
            0, RV_CRTC_DISP_REQ_EN_B | RV_CRTC_CUR_EN };
        pc.pc_nshow = 3;
        gfx_wc_flush();
        if (gfx_console_lend(r->r_gd, &pc) != 0)
                return -1;
        r->r_cons_lent = 1;
        return 0;
}

/* The console's display taken back. */
int
rv_cons_reclaim(struct rv100 *r)
{
        if (!r->r_cons_lent)
                return 0;
        r->r_cons_lent = 0;
        return gfx_console_reclaim(r->r_gd);
}

/*
 * The cursor's image: 64 lines, each 8 bytes of the AND mask then 8 of
 * the XOR mask, the leftmost pixel the high bit of the first byte. AND
 * set shows the screen (XOR set inverts it); AND clear shows colour 0,
 * or with XOR set colour 1. The masks given are 64 lines of 8 bytes.
 */
void
rv_cursor_image(struct rv100 *r, const uint8_t *and, const uint8_t *xor)
{
        volatile uint8_t *p = r->r_fb->gb_va + r->r_cursor;

        for (int y = 0; y < RV_CURSOR_SIZE; y++)
                for (int b = 0; b < 8; b++) {
                        p[y * 16 + b] = and[y * 8 + b];
                        p[y * 16 + 8 + b] = xor[y * 8 + b];
                }
}

void
rv_cursor_colors(struct rv100 *r, uint32_t c0, uint32_t c1)
{
        rv_wr(r, RV_CUR_CLR0, c0 & 0xffffff);
        rv_wr(r, RV_CUR_CLR1, c1 & 0xffffff);
}

/*
 * The cursor's top left at (x, y), on the screen or off its top or left
 * edge, where the part off it is skipped. The registers are locked while
 * they change so that a frame never shows half of the move.
 */
void
rv_cursor_move(struct rv100 *r, int x, int y)
{
        uint32_t xo = 0, yo = 0;

        if (x < 0) {
                xo = (uint32_t)(-x > RV_CURSOR_SIZE - 1 ?
                    RV_CURSOR_SIZE - 1 : -x);
                x = 0;
        }
        if (y < 0) {
                yo = (uint32_t)(-y > RV_CURSOR_SIZE - 1 ?
                    RV_CURSOR_SIZE - 1 : -y);
                y = 0;
        }
        rv_wr(r, RV_CUR_HORZ_VERT_OFF, RV_CUR_LOCK | xo << 16 | yo);
        rv_wr(r, RV_CUR_HORZ_VERT_POSN, RV_CUR_LOCK | (uint32_t)x << 16 |
            (uint32_t)y);
        rv_wr(r, RV_CUR_OFFSET, r->r_cursor + yo * 16);
}

void
rv_cursor_show(struct rv100 *r, int on)
{
        rv_mask(r, RV_CRTC_GEN_CNTL, RV_CRTC_CUR_EN | RV_CRTC_CUR_MODE_MASK,
            on ? RV_CRTC_CUR_EN | RV_CRTC_CUR_MODE_MONO : 0);
}

void
rv_vblank_enable(struct rv100 *r, int on)
{
        rv_wr(r, RV_GEN_INT_STATUS, RV_CRTC_VBLANK_STAT);
        rv_mask(r, RV_GEN_INT_CNTL, RV_CRTC_VBLANK_MASK,
            on ? RV_CRTC_VBLANK_MASK : 0);
}

/*
 * Wait up to ms for an interrupt: 1 if it was vertical blank's (taken
 * and acknowledged), 0 if it was not or none came, -1 if the claim is
 * gone. The line is unmasked again once the chip has let it go.
 */
int
rv_vblank_wait(struct rv100 *r, int ms)
{
        uint64_t count;
        uint32_t st;
        int n;

        if ((n = gfx_irq_wait(r->r_gd, ms, &count, 1)) <= 0)
                return n;
        st = rv_rd(r, RV_GEN_INT_STATUS);
        if ((st & RV_CRTC_VBLANK_STAT) != 0) {
                rv_wr(r, RV_GEN_INT_STATUS, RV_CRTC_VBLANK_STAT);
                r->r_vblanks++;
        }
        if (r->r_gd->gd_intx && gfx_irq_unmask(r->r_gd) != 0)
                return -1;
        return (st & RV_CRTC_VBLANK_STAT) != 0;
}

/*
 * After rv_restore: the first saved register that does not read back as
 * it was found (its offset, and what it reads and should), or 0 if all
 * do. A pending offset's and the PLL index's write bits are not state;
 * nor, if the CRTC was found in VGA mode (its extended display off),
 * are its timings, which then read as the VGA CRTC's.
 */
uint32_t
rv_restore_check(const struct rv100 *r, uint32_t *got, uint32_t *want)
{
        int vga = (saved(r, RV_CRTC_GEN_CNTL) & RV_CRTC_EXT_DISP_EN) == 0;

        for (size_t i = 0; i < NMMIO; i++) {
                uint32_t reg = saved_mmio[i];
                uint32_t ign;

                if (vga && (reg == RV_CRTC_H_TOTAL_DISP ||
                    reg == RV_CRTC_H_SYNC_STRT_WID ||
                    reg == RV_CRTC_V_TOTAL_DISP ||
                    reg == RV_CRTC_V_SYNC_STRT_WID))
                        continue;
                ign = reg == RV_CRTC_OFFSET ?
                    RV_CRTC_OFFSET_GUI_TRIG | RV_CRTC_OFFSET_LOCK :
                    reg == RV_CLOCK_CNTL_INDEX ? RV_PLL_WR_EN : 0;

                *got = rv_rd(r, reg) & ~ign;
                *want = r->r_save.s_mmio[i] & ~ign;
                if (*got != *want)
                        return reg;
        }
        return 0;
}
