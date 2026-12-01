/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-01
 * SPDX-License-Identifier: MIT
 */

/*
 * rv100d: the pixel clock, from the pixel PLL (PPLL). Its output is
 *
 *      reference / reference divider * feedback divider / post divider
 *
 * with the voltage-controlled oscillator (before the post divider) kept
 * within its range. Of the PLL's four divider sets the third is used.
 *
 * The reference clock and the oscillator's range are the board's, in
 * its video BIOS; rv100d takes the usual ones (27 MHz, 125 to 350 MHz),
 * and the reference divider as the BIOS left it, or 12.
 */

#include <stddef.h>

#include "rv100.h"

#define REF_KHZ         27000
#define VCO_MIN_KHZ     125000
#define VCO_MAX_KHZ     350000
#define REF_DIV_DEFAULT 12
#define WAIT_LOOPS      10000

/* The post dividers in the order to try them, and their codes. */
static const struct {
        uint32_t        div, code;
} post[] = {
        { 1, 0 }, { 2, 1 }, { 4, 2 }, { 8, 3 }, { 3, 4 }, { 6, 6 }, { 12, 7 },
};

uint32_t
rv_pll_rd(const struct rv100 *r, uint32_t reg)
{
        rv_mask(r, RV_CLOCK_CNTL_INDEX, 0x3f | RV_PLL_WR_EN, reg & 0x3f);
        return rv_rd(r, RV_CLOCK_CNTL_DATA);
}

void
rv_pll_wr(const struct rv100 *r, uint32_t reg, uint32_t v)
{
        rv_mask(r, RV_CLOCK_CNTL_INDEX, 0x3f, (reg & 0x3f) | RV_PLL_WR_EN);
        rv_wr(r, RV_CLOCK_CNTL_DATA, v);
        rv_mask(r, RV_CLOCK_CNTL_INDEX, RV_PLL_WR_EN, 0);
}

/*
 * The feedback and post divider codes for a clock (kHz), the reference
 * divider given: the smallest post divider that keeps the oscillator in
 * range. 0, or -1 if none does.
 */
int
rv_pll_calc(uint32_t khz, uint32_t ref_khz, uint32_t ref_div, uint32_t *fb,
    uint32_t *code)
{
        if (khz == 0 || ref_div == 0)
                return -1;
        for (size_t i = 0; i < sizeof(post) / sizeof(post[0]); i++) {
                uint64_t vco = (uint64_t)khz * post[i].div;
                uint64_t f;

                if (vco < VCO_MIN_KHZ || vco > VCO_MAX_KHZ)
                        continue;
                f = (vco * ref_div + ref_khz / 2) / ref_khz;
                if (f == 0 || f > RV_PPLL_FB3_DIV_MASK)
                        continue;
                *fb = (uint32_t)f;
                *code = post[i].code;
                return 0;
        }
        return -1;
}

static void
wait_atomic(const struct rv100 *r)
{
        for (int i = 0; i < WAIT_LOOPS; i++)
                if ((rv_pll_rd(r, RV_PLL_PPLL_REF_DIV) &
                    RV_PPLL_ATOMIC_UPDATE) == 0)
                        return;
}

int
rv_pll_set(struct rv100 *r, uint32_t khz)
{
        uint32_t ref_div, fb, code;

        ref_div = rv_pll_rd(r, RV_PLL_PPLL_REF_DIV) & RV_PPLL_REF_DIV_MASK;
        if (ref_div == 0)
                ref_div = REF_DIV_DEFAULT;
        if (rv_pll_calc(khz, REF_KHZ, ref_div, &fb, &code) != 0)
                return -1;

        /* The CPU's clock drives the CRTC while the PLL is reset. */
        rv_pll_wr(r, RV_PLL_VCLK_ECP_CNTL,
            (rv_pll_rd(r, RV_PLL_VCLK_ECP_CNTL) & ~RV_VCLK_SRC_SEL_MASK) |
            RV_VCLK_SRC_SEL_CPUCLK);
        rv_pll_wr(r, RV_PLL_PPLL_CNTL, rv_pll_rd(r, RV_PLL_PPLL_CNTL) |
            RV_PPLL_RESET | RV_PPLL_ATOMIC_UPDATE_EN |
            RV_PPLL_VGA_ATOMIC_UPDATE_EN);
        rv_mask(r, RV_CLOCK_CNTL_INDEX, 0, RV_PLL_DIV_SEL);

        rv_pll_wr(r, RV_PLL_PPLL_REF_DIV,
            (rv_pll_rd(r, RV_PLL_PPLL_REF_DIV) & ~RV_PPLL_REF_DIV_MASK) |
            ref_div);
        rv_pll_wr(r, RV_PLL_PPLL_DIV_3,
            (rv_pll_rd(r, RV_PLL_PPLL_DIV_3) &
            ~(RV_PPLL_FB3_DIV_MASK | RV_PPLL_POST3_DIV_MASK)) |
            fb | code << RV_PPLL_POST3_DIV_SHIFT);

        /* Take the new dividers, all at once. */
        wait_atomic(r);
        rv_pll_wr(r, RV_PLL_PPLL_REF_DIV,
            rv_pll_rd(r, RV_PLL_PPLL_REF_DIV) | RV_PPLL_ATOMIC_UPDATE);
        wait_atomic(r);

        rv_pll_wr(r, RV_PLL_HTOTAL_CNTL, 0);
        rv_pll_wr(r, RV_PLL_PPLL_CNTL, rv_pll_rd(r, RV_PLL_PPLL_CNTL) &
            ~(RV_PPLL_RESET | RV_PPLL_SLEEP | RV_PPLL_ATOMIC_UPDATE_EN |
            RV_PPLL_VGA_ATOMIC_UPDATE_EN));
        rv_udelay(5000);                /* the PLL locks */
        rv_pll_wr(r, RV_PLL_VCLK_ECP_CNTL,
            (rv_pll_rd(r, RV_PLL_VCLK_ECP_CNTL) & ~RV_VCLK_SRC_SEL_MASK) |
            RV_VCLK_SRC_SEL_PPLLCLK);

        r->r_pll_ref = ref_div;
        r->r_pll_fb = fb;
        r->r_pll_post = code;
        return 0;
}
