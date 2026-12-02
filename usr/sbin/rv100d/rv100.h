/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-01
 * SPDX-License-Identifier: MIT
 */

/*
 * rv100d: a user-mode driver for ATI's RV100 (the Radeon 7000/VE) and
 * its R100 kin, on libgfx. It is the reference the drivers for later
 * chips follow, its parts kept apart as theirs will be:
 *
 *      rv100d.c        the device found and claimed, the program
 *      rv100_ddc.c     the display's EDID, over the chip's DDC lines
 *      rv100_pll.c     the pixel clock
 *      rv100_crtc.c    the mode, scanout, page flips, the cursor,
 *                      vertical blank's interrupt, what was there before
 *      rv100_2d.c      the 2D engine: fills and copies
 *      rv100_gart.c    the PCI aperture and its page table
 */

#ifndef _RV100_H_
#define _RV100_H_

#include <stdint.h>

#include "../../lib/libgfx/gfx.h"
#include "rv100reg.h"

#define RV_CURSOR_SIZE  64              /* pixels a side */
#define RV_CURSOR_BYTES (RV_CURSOR_SIZE * 16)   /* two masks, 8 bytes each */

/* What rv100d changes, as it found it, to put back when it is done. */
struct rv_save {
        uint32_t        s_mmio[24];
        uint32_t        s_pll[6];
};

#define RV_GART_PAGE    4096u
#define RV_GART_SIZE    (4u * 1024 * 1024)

struct rv_gart {
        struct gfx_dma  *rg_table;
        struct gfx_dma  *rg_store;
        uint32_t        rg_base;       /* GPU address of the aperture */
        uint32_t        rg_ctl, rg_lo, rg_hi, rg_pt;
        int             rg_active;
};

struct rv100 {
        struct gfx_dev  *r_gd;
        const struct gfx_bar *r_fb;     /* VRAM, write-combining */
        const struct gfx_bar *r_mmio;   /* the registers, uncached */
        const char      *r_chip;
        size_t          r_vram;         /* bytes */
        uint32_t        r_fbbase;       /* VRAM's address to the GPU */
        int             r_verbose;
        int             r_hung;         /* the 2D engine stopped answering */

        int             r_has_edid;
        uint32_t        r_ddc;          /* the GPIO register it came over */
        struct gfx_edid r_edid;

        struct gfx_mode r_mode;         /* the mode set */
        uint32_t        r_pitch;        /* bytes a line, both buffers */
        uint32_t        r_buf[2];       /* the scanout buffers (VRAM offsets) */
        int             r_front;        /* which is shown */
        uint32_t        r_cons;         /* the display lent the console */
        int             r_cons_lent;
        uint32_t        r_cursor;       /* the cursor's image */
        uint32_t        r_free;         /* VRAM past all of that */
        uint32_t        r_pll_fb, r_pll_post, r_pll_ref;

        uint64_t        r_vblanks;      /* interrupts taken */
        struct rv_save  r_save;
        int             r_saved;
        struct rv_gart  r_gart;
};

static inline uint32_t
rv_rd(const struct rv100 *r, uint32_t off)
{
        return gfx_rd32(r->r_mmio, off);
}

static inline void
rv_wr(const struct rv100 *r, uint32_t off, uint32_t v)
{
        gfx_wr32(r->r_mmio, off, v);
}

static inline void
rv_mask(const struct rv100 *r, uint32_t off, uint32_t clear, uint32_t set)
{
        rv_wr(r, off, (rv_rd(r, off) & ~clear) | set);
}

/* A pixel of a buffer, through the CPU's view of VRAM. */
static inline volatile uint32_t *
rv_pixel(const struct rv100 *r, uint32_t buf, unsigned int x, unsigned int y)
{
        return (volatile uint32_t *)(volatile void *)(r->r_fb->gb_va + buf +
            (size_t)y * r->r_pitch + (size_t)x * 4);
}

void rv_udelay(unsigned int);

/* rv100_ddc.c */
int rv_ddc_read(struct rv100 *, uint8_t *);

/* rv100_pll.c */
uint32_t rv_pll_rd(const struct rv100 *, uint32_t);
void rv_pll_wr(const struct rv100 *, uint32_t, uint32_t);
int rv_pll_calc(uint32_t, uint32_t, uint32_t, uint32_t *, uint32_t *);
int rv_pll_set(struct rv100 *, uint32_t);

/* rv100_crtc.c */
void rv_save(struct rv100 *);
void rv_restore(struct rv100 *);
uint32_t rv_restore_check(const struct rv100 *, uint32_t *, uint32_t *);
int rv_mode_fits(const struct rv100 *, const struct gfx_mode *);
int rv_mode_set(struct rv100 *, const struct gfx_mode *);
int rv_mode_check(const struct rv100 *);
int rv_cons_lend(struct rv100 *, int);
int rv_cons_reclaim(struct rv100 *);
void rv_flip(struct rv100 *, int);
int rv_flip_pending(const struct rv100 *);
void rv_cursor_image(struct rv100 *, const uint8_t *, const uint8_t *);
void rv_cursor_colors(struct rv100 *, uint32_t, uint32_t);
void rv_cursor_move(struct rv100 *, int, int);
void rv_cursor_show(struct rv100 *, int);
void rv_vblank_enable(struct rv100 *, int);
int rv_vblank_wait(struct rv100 *, int);

/* rv100_2d.c */
void rv_2d_init(struct rv100 *);
int rv_2d_fill(struct rv100 *, uint32_t, unsigned int, unsigned int,
    unsigned int, unsigned int, uint32_t);
int rv_2d_copy(struct rv100 *, uint32_t, unsigned int, unsigned int,
    uint32_t, unsigned int, unsigned int, unsigned int, unsigned int);
int rv_2d_idle(struct rv100 *);

/* rv100_gart.c */
int rv_gart_prepare(struct rv100 *);
int rv_gart_enable(struct rv100 *);
int rv_gart_fini(struct rv100 *);

#endif /* _RV100_H_ */
