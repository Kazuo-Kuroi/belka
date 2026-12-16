/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-15
 * SPDX-License-Identifier: MIT
 */

/*
 * Setting the mode of the output the firmware left running: an HDMI or
 * DVI port (DDI B-D), the transcoder of the pipe skld found, and the
 * DPLL (1-3) that clocks the port, which no other port may use. The
 * port, the transcoder's clock select, its DDI function (but for its
 * sync polarities) and the port's buffer settings stay as the firmware
 * set them; what changes is the DPLL's frequency, the transcoder's
 * timings, the pipe's source size, and the display buffer, watermarks
 * and line time of plane 1 and the cursor.
 *
 * The order is Volume 12's (Sequences for HDMI and DVI, and HDMI and DVI
 * PLL Enable and Disable Sequences):
 *   disable: planes off; TRANS_CONF off, and wait for it; the DDI
 *   function off with no port; no clock to the transcoder; the port's
 *   buffer off, and wait for it to idle; the port's clock off; the DPLL
 *   off.
 *   enable: the DPLL in HDMI mode, its frequency and dividers read back,
 *   enabled, and waited on to lock; the port's clock on from it; the
 *   transcoder's clock; timings, source size, display buffer and
 *   watermarks; the DDI function; TRANS_CONF, waited on; the port's
 *   buffer.
 * The power wells, CD clock and port buffer translations are left as
 * the firmware set them: the port is already running.
 *
 * The display buffer is laid out as Volume 12's basic single-pipe method
 * does: 32 blocks for the cursor at the top, the rest for plane 1. So
 * every other pipe must be off. The level 0 watermark (for plane 1 and
 * the cursor, which share the pipe's pixel rate and 4 bytes a pixel) is
 * Volume 12's method 1 with pcode's memory latency, and never less than
 * the firmware's, scaled to the new pixel rate; the levels above stay
 * off, as the firmware left them.
 */

#include <string.h>

#include "skl.h"

#define MBOX_US         10000           /* Volume 12: 100 us; 10 ms here */
#define PLL_US          5000            /* lock and unlock */
#define BUF_IDLE_US     1000            /* Volume 12: 8 us */
#define TRANS_FRAMES    3               /* Volume 12: two frames */

static uint32_t
rd(const struct skl_disp *d, uint32_t off)
{
        return d->sd_io.rd(d->sd_io.arg, off);
}

static void
wr(const struct skl_disp *d, uint32_t off, uint32_t v)
{
        d->sd_io.wr(d->sd_io.arg, off, v);
}

/* Till (reg & mask) == want, or us pass: 0, or -1. */
static int
wait_for(const struct skl_disp *d, uint32_t reg, uint32_t mask, uint32_t want,
    uint64_t us)
{
        uint64_t until = skl_now_us() + us;

        for (;;) {
                if ((rd(d, reg) & mask) == want)
                        return 0;
                if (skl_now_us() >= until)
                        return -1;
        }
}

static uint32_t
pll_ctl(unsigned int dpll)
{
        return dpll == 1 ? SKL_LCPLL2_CTL : dpll == 2 ? SKL_WRPLL_CTL1 :
            SKL_WRPLL_CTL2;
}

int
skl_pcode_latency(const struct skl_io *io, unsigned int *lat)
{
        for (unsigned int set = 0; set < 2; set++) {
                uint64_t until = skl_now_us() + MBOX_US;
                uint32_t v;

                while ((io->rd(io->arg, SKL_MBOX) & SKL_MBOX_BUSY) != 0)
                        if (skl_now_us() >= until)
                                return -1;
                io->wr(io->arg, SKL_MBOX_DATA0, set);
                io->wr(io->arg, SKL_MBOX_DATA1, 0);
                io->wr(io->arg, SKL_MBOX, SKL_MBOX_BUSY |
                    SKL_MBOX_READ_MEM_LATENCY);
                until = skl_now_us() + MBOX_US;
                while (((v = io->rd(io->arg, SKL_MBOX)) & SKL_MBOX_BUSY) !=
                    0)
                        if (skl_now_us() >= until)
                                return -1;
                if (SKL_MBOX_ERR(v) != 0)
                        return -1;
                v = io->rd(io->arg, SKL_MBOX_DATA0);
                for (unsigned int k = 0; k < 4; k++)
                        lat[4 * set + k] = v >> (8 * k) & 0xff;
        }
        /*
         * Volume 12: pcode may leave out the memory read latency;
         * when level 0 reads 0 us, add 2 us to each valid level
         * (level 0, and those above it up to the first 0).
         */
        if (lat[0] == 0)
                for (unsigned int k = 0; k < 8 && (k == 0 || lat[k] != 0);
                    k++)
                        lat[k] += 2;
        return 0;
}

/* The mode the transcoder's timings, the DPLL and the syncs give. */
static void
decode(const struct skl_out *o, struct skl_mode *m)
{
        unsigned int dco, div;

        memset(m, 0, sizeof(*m));
        m->sm_khz = skl_hdmi_khz(o->so_cfgcr1, o->so_cfgcr2, &dco, &div);
        m->sm_hdisp = SKL_TIMING_LO(o->so_t[0]) + 1;
        m->sm_htot = SKL_TIMING_HI(o->so_t[0]) + 1;
        m->sm_hss = SKL_TIMING_LO(o->so_t[2]) + 1;
        m->sm_hse = SKL_TIMING_HI(o->so_t[2]) + 1;
        m->sm_vdisp = SKL_TIMING_LO(o->so_t[3]) + 1;
        m->sm_vtot = SKL_TIMING_HI(o->so_t[3]) + 1;
        m->sm_vss = SKL_TIMING_LO(o->so_t[5]) + 1;
        m->sm_vse = SKL_TIMING_HI(o->so_t[5]) + 1;
        m->sm_hpos = (o->so_func & SKL_DDI_FUNC_HS_HIGH) != 0;
        m->sm_vpos = (o->so_func & SKL_DDI_FUNC_VS_HIGH) != 0;
        m->sm_src = 'F';
}

int
skl_out_save(struct skl_disp *d, const char **why)
{
        struct skl_out *o = &d->sd_out;
        unsigned int p = d->sd_pipe, mode;

        memset(o, 0, sizeof(*o));
        o->so_func = rd(d, SKL_TRANS_DDI_FUNC_CTL(p));
        o->so_ddi = SKL_DDI_FUNC_PORT(o->so_func);
        mode = SKL_DDI_FUNC_MODE(o->so_func);
        if ((o->so_func & SKL_DDI_FUNC_ENABLE) == 0 || o->so_ddi < 1 ||
            o->so_ddi > 3 || (mode != SKL_DDI_FUNC_MODE_HDMI &&
            mode != SKL_DDI_FUNC_MODE_DVI)) {
                *why = "the pipe's transcoder drives no HDMI or DVI port "
                    "on DDI B-D";
                return -1;
        }
        o->so_ctrl1 = rd(d, SKL_DPLL_CTRL1);
        o->so_ctrl2 = rd(d, SKL_DPLL_CTRL2);
        o->so_dpll = SKL_DDI_CLK_SEL(o->so_ctrl2, o->so_ddi);
        if ((o->so_ctrl2 & SKL_DDI_SEL_OVERRIDE(o->so_ddi)) == 0 ||
            (o->so_ctrl2 & SKL_DDI_CLK_OFF(o->so_ddi)) != 0 ||
            o->so_dpll == 0 ||
            (o->so_ctrl1 & SKL_DPLL_HDMI(o->so_dpll)) == 0) {
                *why = "the port is not clocked by DPLL 1-3 in HDMI mode";
                return -1;
        }
        for (unsigned int k = 0; k < 5; k++) {
                if (k != o->so_ddi &&
                    (o->so_ctrl2 & SKL_DDI_SEL_OVERRIDE(k)) != 0 &&
                    (o->so_ctrl2 & SKL_DDI_CLK_OFF(k)) == 0 &&
                    SKL_DDI_CLK_SEL(o->so_ctrl2, k) == o->so_dpll) {
                        *why = "another port shares the DPLL";
                        return -1;
                }
        }
        for (unsigned int t = 0; t <= SKL_TRANS_EDP; t++) {
                if (t != p && (rd(d, SKL_TRANS_CONF(t)) &
                    SKL_TRANS_CONF_STATE) != 0) {
                        *why = "another transcoder runs";
                        return -1;
                }
        }
        o->so_cfgcr1 = rd(d, SKL_DPLL_CFGCR1(o->so_dpll));
        o->so_cfgcr2 = rd(d, SKL_DPLL_CFGCR2(o->so_dpll));
        o->so_pllctl = rd(d, pll_ctl(o->so_dpll));
        for (unsigned int i = 0; i < 6; i++)
                o->so_t[i] = rd(d, SKL_TRANS_HTOTAL(p) + 4 * i);
        o->so_conf = rd(d, SKL_TRANS_CONF(p));
        o->so_clksel = rd(d, SKL_TRANS_CLK_SEL(p));
        o->so_buf = rd(d, SKL_DDI_BUF_CTL(o->so_ddi));
        o->so_srcsz = rd(d, SKL_PIPE_SRCSZ(p));
        o->so_linetime = rd(d, SKL_WM_LINETIME(p));
        o->so_pbuf = rd(d, SKL_BUF_CFG(p, 1));
        for (unsigned int l = 0; l < SKL_WM_LEVELS; l++)
                o->so_pwm[l] = rd(d, SKL_WM(p, 1, l));
        o->so_ptrans = rd(d, SKL_WM_TRANS(p, 1));
        for (unsigned int s = 0; s < SKL_PS_N(p); s++) {
                o->so_ps[s][0] = rd(d, SKL_PS_CTRL(p, s));
                o->so_ps[s][1] = rd(d, SKL_PS_WIN_POS(p, s));
                o->so_ps[s][2] = rd(d, SKL_PS_WIN_SZ(p, s));
        }
        decode(o, &o->so_fw);
        if (o->so_fw.sm_khz == 0) {
                *why = "the DPLL's dividers are not valid";
                return -1;
        }
        o->so_saved = 1;
        return 0;
}

unsigned int
skl_out_maxkhz(const struct skl_disp *d)
{
        uint32_t cd = rd(d, SKL_CDCLK_CTL);
        unsigned int cdkhz = SKL_CDCLK_DECIMAL(cd) * 500u + 1000u;

        return cdkhz < SKL_HDMI_MAX_KHZ ? cdkhz : SKL_HDMI_MAX_KHZ;
}

/*
 * Whether skl_out_set can set m on this output: its clock within the
 * port's, and a linear plane that large. 1, or 0 with *why.
 */
int
skl_out_fits(const struct skl_disp *d, const struct skl_mode *m,
    const char **why)
{
        uint32_t pitch = (m->sm_hdisp * 4 + 63) / 64 * 64;

        if (m->sm_khz > skl_out_maxkhz(d)) {
                *why = "the mode's clock is beyond the port's";
                return 0;
        }
        if (pitch / 64 > 0x3ff || m->sm_vdisp > 4096) {
                *why = "the mode is too large for a linear plane";
                return 0;
        }
        return 1;
}

/* Volume 12's disable sequence, from the planes to the DPLL. */
static int
out_off(struct skl_disp *d)
{
        struct skl_out *o = &d->sd_out;
        unsigned int p = d->sd_pipe;
        int bad = 0;

        wr(d, SKL_PLANE_CTL(p, 1), 0);
        wr(d, SKL_PLANE_SURF(p, 1), rd(d, SKL_PLANE_SURF(p, 1)));
        wr(d, SKL_CUR_CTL(p), 0);
        wr(d, SKL_CUR_BASE(p), rd(d, SKL_CUR_BASE(p)));
        (void)skl_frame_wait(d, 1, 100);
        wr(d, SKL_TRANS_CONF(p), rd(d, SKL_TRANS_CONF(p)) &
            ~SKL_TRANS_CONF_ENABLE);
        if (wait_for(d, SKL_TRANS_CONF(p), SKL_TRANS_CONF_STATE, 0,
            TRANS_FRAMES * 1000000u / 24) != 0)
                bad = 1;
        wr(d, SKL_TRANS_DDI_FUNC_CTL(p), o->so_func &
            ~(SKL_DDI_FUNC_ENABLE | SKL_DDI_FUNC_PORT_MASK));
        wr(d, SKL_TRANS_CLK_SEL(p), 0);
        wr(d, SKL_DDI_BUF_CTL(o->so_ddi), o->so_buf & ~SKL_DDI_BUF_ENABLE);
        if (wait_for(d, SKL_DDI_BUF_CTL(o->so_ddi), SKL_DDI_BUF_IDLE,
            SKL_DDI_BUF_IDLE, BUF_IDLE_US) != 0)
                bad = 1;
        wr(d, SKL_DPLL_CTRL2, rd(d, SKL_DPLL_CTRL2) |
            SKL_DDI_CLK_OFF(o->so_ddi));
        wr(d, pll_ctl(o->so_dpll), o->so_pllctl & ~SKL_PLL_ENABLE);
        if (wait_for(d, SKL_DPLL_STATUS, SKL_DPLL_LOCK(o->so_dpll), 0,
            PLL_US) != 0)
                bad = 1;
        return bad ? -1 : 0;
}

/*
 * Volume 12's enable sequence with these registers: the DPLL's, the
 * transcoder's six timings, the source size, the line time, plane 1's
 * display buffer and level 0 watermark, and the syncs (DDI function
 * bits 17:16). Planes stay off. 0, or -1 if the DPLL does not lock or
 * the transcoder does not start.
 */
static int
out_on(struct skl_disp *d, uint32_t cfgcr1, uint32_t cfgcr2,
    const uint32_t *t, uint32_t srcsz, uint32_t linetime, uint32_t pbuf,
    const uint32_t *pwm, uint32_t ptrans, uint32_t syncs, int scalers)
{
        struct skl_out *o = &d->sd_out;
        unsigned int p = d->sd_pipe, n = o->so_dpll;
        int bad = 0;

        wr(d, SKL_DPLL_CTRL1, (rd(d, SKL_DPLL_CTRL1) & ~SKL_DPLL_MASK(n)) |
            (o->so_ctrl1 & SKL_DPLL_MASK(n) & ~(SKL_DPLL_SSC(n) |
            (0x7u << (6 * n + 1)))) | SKL_DPLL_OVERRIDE(n) |
            SKL_DPLL_HDMI(n));
        wr(d, SKL_DPLL_CFGCR1(n), cfgcr1);
        wr(d, SKL_DPLL_CFGCR2(n), cfgcr2);
        (void)rd(d, SKL_DPLL_CTRL1);
        (void)rd(d, SKL_DPLL_CFGCR1(n));
        (void)rd(d, SKL_DPLL_CFGCR2(n));
        wr(d, pll_ctl(n), o->so_pllctl | SKL_PLL_ENABLE);
        if (wait_for(d, SKL_DPLL_STATUS, SKL_DPLL_LOCK(n), SKL_DPLL_LOCK(n),
            PLL_US) != 0)
                bad = 1;
        wr(d, SKL_DPLL_CTRL2, (rd(d, SKL_DPLL_CTRL2) &
            ~SKL_DDI_SEL_MASK(o->so_ddi)) | SKL_DDI_SEL_OVERRIDE(o->so_ddi) |
            SKL_DDI_SEL(o->so_ddi, n));
        wr(d, SKL_TRANS_CLK_SEL(p), o->so_clksel);
        for (unsigned int i = 0; i < 6; i++)
                wr(d, SKL_TRANS_HTOTAL(p) + 4 * i, t[i]);
        wr(d, SKL_PIPE_SRCSZ(p), srcsz);
        /*
         * The scalers: the firmware's at its mode, else off (a mode set
         * here is shown 1:1). The window size write arms them, last.
         */
        for (unsigned int s = 0; s < SKL_PS_N(p); s++) {
                wr(d, SKL_PS_CTRL(p, s), scalers ? o->so_ps[s][0] : 0);
                wr(d, SKL_PS_WIN_POS(p, s), scalers ? o->so_ps[s][1] : 0);
                wr(d, SKL_PS_WIN_SZ(p, s), scalers ? o->so_ps[s][2] : 0);
        }
        wr(d, SKL_WM_LINETIME(p), linetime);
        wr(d, SKL_BUF_CFG(p, 1), pbuf);
        for (unsigned int l = 0; l < SKL_WM_LEVELS; l++)
                wr(d, SKL_WM(p, 1, l), pwm[l]);
        wr(d, SKL_WM_TRANS(p, 1), ptrans);
        wr(d, SKL_TRANS_DDI_FUNC_CTL(p), (o->so_func &
            ~(SKL_DDI_FUNC_VS_HIGH | SKL_DDI_FUNC_HS_HIGH)) | syncs);
        wr(d, SKL_TRANS_CONF(p), o->so_conf | SKL_TRANS_CONF_ENABLE);
        if (wait_for(d, SKL_TRANS_CONF(p), SKL_TRANS_CONF_STATE,
            SKL_TRANS_CONF_STATE, TRANS_FRAMES * 1000000u / 24) != 0)
                bad = 1;
        wr(d, SKL_DDI_BUF_CTL(o->so_ddi), o->so_buf | SKL_DDI_BUF_ENABLE);
        return bad ? -1 : 0;
}

static uint32_t
timing(unsigned int lo, unsigned int hi)
{
        return (uint32_t)(hi - 1) << 16 | (lo - 1);
}

int
skl_out_set(struct skl_disp *d, const struct skl_mode *m, const char **why)
{
        struct skl_out *o = &d->sd_out;
        unsigned int lat[SKL_WM_LEVELS], wm0, fwm0, bpl, lines;
        uint32_t cfgcr1, cfgcr2, t[6], pwm[SKL_WM_LEVELS] = { 0 };
        uint32_t pitch = (m->sm_hdisp * 4 + 63) / 64 * 64;
        unsigned int cstart = SKL_DDB_LAST + 1 - SKL_CUR_BLOCKS;

        if (!o->so_saved) {
                *why = "the output was not saved";
                return -1;
        }
        if (!skl_out_fits(d, m, why))
                return -1;
        if (skl_hdmi_dpll(m->sm_khz, &cfgcr1, &cfgcr2, why) != 0)
                return -1;
        if (skl_pcode_latency(&d->sd_io, lat) != 0) {
                *why = "pcode did not give the memory latencies";
                return -1;
        }
        /*
         * Level 0: method 1, and never below the firmware's own,
         * scaled from its pixel rate to the new one.
         */
        wm0 = skl_wm0_blocks(lat[0], m->sm_khz, 4);
        fwm0 = (o->so_pwm[0] & SKL_WM_ENABLE) != 0 ?
            (unsigned int)(((uint64_t)SKL_WM_BLOCKS(o->so_pwm[0]) *
            m->sm_khz + o->so_fw.sm_khz - 1) / o->so_fw.sm_khz) : 0;
        if (fwm0 > wm0)
                wm0 = fwm0;
        if (wm0 >= SKL_CUR_BLOCKS) {
                *why = "the level 0 watermark does not fit the cursor's "
                    "share";
                return -1;
        }
        bpl = (m->sm_hdisp * 4 + 511) / 512;
        lines = (wm0 + bpl - 1) / bpl;
        pwm[0] = SKL_WM_ENABLE | (lines > 31 ? 31u : lines) << 14 | wm0;
        t[0] = timing(m->sm_hdisp, m->sm_htot);
        t[1] = timing(m->sm_hdisp, m->sm_htot);
        t[2] = timing(m->sm_hss, m->sm_hse);
        t[3] = timing(m->sm_vdisp, m->sm_vtot);
        t[4] = timing(m->sm_vdisp, m->sm_vtot);
        t[5] = timing(m->sm_vss, m->sm_vse);
        o->so_latency = lat[0];
        o->so_wm0 = wm0;
        o->so_mode = *m;
        o->so_set = 1;
        (void)out_off(d);
        if (out_on(d, cfgcr1, cfgcr2, t, timing(m->sm_vdisp,
            m->sm_hdisp), skl_linetime(m), (uint32_t)(cstart - 1) << 16,
            pwm, 0, (m->sm_hpos ? SKL_DDI_FUNC_HS_HIGH : 0) |
            (m->sm_vpos ? SKL_DDI_FUNC_VS_HIGH : 0), 0) != 0) {
                *why = "the DPLL did not lock or the transcoder did not "
                    "start";
                (void)skl_out_restore(d);
                return -1;
        }
        d->sd_width = m->sm_hdisp;
        d->sd_height = m->sm_vdisp;
        d->sd_pitch = pitch;
        d->sd_fbpages = (pitch * m->sm_vdisp + 4095) / 4096;
        d->sd_cbuf = (uint32_t)SKL_DDB_LAST << 16 | cstart;
        d->sd_cwm0 = pwm[0];
        return 0;
}

int
skl_out_restore(struct skl_disp *d)
{
        struct skl_out *o = &d->sd_out;
        unsigned int p = d->sd_pipe;
        int bad;

        if (!o->so_set)
                return 0;
        (void)out_off(d);
        bad = out_on(d, o->so_cfgcr1, o->so_cfgcr2, o->so_t, o->so_srcsz,
            o->so_linetime, o->so_pbuf, o->so_pwm, o->so_ptrans,
            o->so_func & (SKL_DDI_FUNC_VS_HIGH | SKL_DDI_FUNC_HS_HIGH), 1) != 0;
        wr(d, SKL_BUF_CFG(p, 0), d->sd_s_cbuf);
        for (unsigned int l = 0; l < SKL_WM_LEVELS; l++)
                wr(d, SKL_WM(p, 0, l), d->sd_s_cwm[l]);
        wr(d, SKL_WM_TRANS(p, 0), d->sd_s_ctrans);
        wr(d, SKL_CUR_CTL(p), d->sd_s_cctl);
        wr(d, SKL_CUR_POS(p), d->sd_s_cpos);
        wr(d, SKL_CUR_BASE(p), d->sd_s_cbase);
        wr(d, SKL_PLANE_CTL(p, 1), d->sd_s_ctl);
        wr(d, SKL_PLANE_STRIDE(p, 1), d->sd_s_stride);
        wr(d, SKL_PLANE_POS(p, 1), d->sd_s_pos);
        wr(d, SKL_PLANE_SIZE(p, 1), d->sd_s_size);
        wr(d, SKL_PLANE_OFFSET(p, 1), d->sd_s_offset);
        wr(d, SKL_PLANE_SURF(p, 1), d->sd_s_surf);
        (void)skl_frame_wait(d, 2, 200);
        o->so_set = 0;
        return bad ? -1 : 0;
}

struct reg {
        uint32_t        off, val, mask;
};

uint32_t
skl_out_check(const struct skl_disp *d, uint32_t *got, uint32_t *want)
{
        const struct skl_out *o = &d->sd_out;
        unsigned int p = d->sd_pipe;
        struct reg regs[11 + 6 + SKL_WM_LEVELS + 6] = {
                { SKL_DPLL_CTRL1, o->so_ctrl1, SKL_DPLL_MASK(o->so_dpll) },
                { SKL_DPLL_CTRL2, o->so_ctrl2, SKL_DDI_SEL_MASK(o->so_ddi) },
                { SKL_DPLL_CFGCR1(o->so_dpll), o->so_cfgcr1, ~0u },
                { SKL_DPLL_CFGCR2(o->so_dpll), o->so_cfgcr2, ~0u },
                { SKL_TRANS_DDI_FUNC_CTL(p), o->so_func, ~0u },
                { SKL_TRANS_CONF(p), o->so_conf, ~0u },
                { SKL_TRANS_CLK_SEL(p), o->so_clksel, ~0u },
                { SKL_DDI_BUF_CTL(o->so_ddi), o->so_buf, ~SKL_DDI_BUF_IDLE },
                { SKL_PIPE_SRCSZ(p), o->so_srcsz, ~0u },
                { SKL_WM_LINETIME(p), o->so_linetime, ~0u },
                { SKL_BUF_CFG(p, 1), o->so_pbuf, ~0u },
        };
        size_t n = 11;

        for (unsigned int i = 0; i < 6; i++)
                regs[n++] = (struct reg){ SKL_TRANS_HTOTAL(p) + 4 * i,
                    o->so_t[i], ~0u };
        for (unsigned int l = 0; l < SKL_WM_LEVELS; l++)
                regs[n++] = (struct reg){ SKL_WM(p, 1, l),
                    o->so_pwm[l], ~0u };
        for (unsigned int s = 0; s < SKL_PS_N(p); s++)
                for (unsigned int i = 0; i < 3; i++)
                        regs[n++] = (struct reg){ SKL_PS_CTRL(p, s) -
                            (i == 0 ? 0 : i == 1 ? 0x10 : 0x0c),
                            o->so_ps[s][i], ~0u };
        for (size_t i = 0; o->so_saved && i < n; i++) {
                uint32_t v = rd(d, regs[i].off) & regs[i].mask;

                if (v != (regs[i].val & regs[i].mask)) {
                        *got = v;
                        *want = regs[i].val & regs[i].mask;
                        return regs[i].off;
                }
        }
        return 0;
}
