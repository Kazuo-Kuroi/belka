/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-13
 * SPDX-License-Identifier: MIT
 */

/*
 * The display's state as it was found: the power wells, the CD clock
 * and DPLLs, the DDI ports and which DPLL drives each, the transcoders
 * and their timings, and each pipe's planes. It only reads. Field
 * meanings are from Intel's Skylake PRM, Volume 2c.
 */

#define _XOPEN_SOURCE 700

#include <stdarg.h>
#include <stdio.h>

#include "skl.h"

struct dump {
        FILE            *f;
        skl_rd_t        *rd;
        void            *arg;
        int             raw;
};

static uint32_t
rd(struct dump *d, uint32_t off)
{
        uint32_t v = d->rd(d->arg, off);

        if (d->raw)
                fprintf(d->f, "  [%05x] %08x\n", off, v);
        return v;
}

const char *
skl_ddi_name(unsigned int d)
{
        static const char *const n[] = { "A", "B", "C", "D", "E" };

        return d < 5 ? n[d] : "?";
}

const char *
skl_trans_name(unsigned int t)
{
        static const char *const n[] = { "A", "B", "C", "EDP" };

        return t < 4 ? n[t] : "?";
}

const char *
skl_format_name(unsigned int fmt)
{
        switch (fmt) {
        case 0x0: return "YUV 4:2:2";
        case 0x2: return "RGB 2:10:10:10";
        case 0x4: return "RGB 8:8:8:8";
        case 0x6: return "RGB 16:16:16:16 float";
        case 0x8: return "YUV 4:4:4";
        case 0xa: return "RGB XR_BIAS 10:10:10";
        case 0xc: return "indexed 8";
        case 0xe: return "RGB 5:6:5";
        default: return "another format";
        }
}

static const char *
tiling_name(unsigned int t)
{
        switch (t) {
        case 0: return "linear";
        case 1: return "X-tiled";
        case 4: return "Y-tiled";
        case 5: return "Yf-tiled";
        default: return "reserved tiling";
        }
}

/* Bytes in a stride unit: a 64-byte line, or a tile's width. */
unsigned int
skl_stride_unit(unsigned int tiling)
{
        switch (tiling) {
        case 0: return 64;
        case 1: return 512;
        default: return 128;
        }
}

static const char *
onoff(uint32_t v, uint32_t bit)
{
        return (v & bit) != 0 ? "on" : "off";
}

static void
power(struct dump *d)
{
        static const struct {
                const char      *name;
                uint32_t        req, state;
        } w[] = {
                { "PG1", SKL_PW1_REQ, SKL_PW1_STATE },
                { "PG2", SKL_PW2_REQ, SKL_PW2_STATE },
                { "misc IO", SKL_PW_MISC_IO_REQ, SKL_PW_MISC_IO_STATE },
                { "DDI A/E", SKL_PW_DDI_AE_REQ, SKL_PW_DDI_AE_STATE },
                { "DDI B", SKL_PW_DDI_B_REQ, SKL_PW_DDI_B_STATE },
                { "DDI C", SKL_PW_DDI_C_REQ, SKL_PW_DDI_C_STATE },
                { "DDI D", SKL_PW_DDI_D_REQ, SKL_PW_DDI_D_STATE },
        };
        uint32_t fw = rd(d, SKL_PWR_WELL_CTL1), drv = rd(d, SKL_PWR_WELL_CTL2);
        uint32_t fuse = rd(d, SKL_FUSE_STATUS), dc = rd(d, SKL_DC_STATE_EN);

        fprintf(d->f, "power: fuse status %#x, DC states %#x%s\n", fuse,
            dc & SKL_DC_STATE_MASK, (dc & SKL_DC_STATE_MASK) != 0 ?
            " (dynamic DC states on)" : "");
        for (size_t i = 0; i < sizeof(w) / sizeof(w[0]); i++)
                fprintf(d->f, "  %-8s %-3s (asked by%s%s%s)\n", w[i].name,
                    onoff(fw | drv, w[i].state),
                    (fw & w[i].req) != 0 ? " firmware" : "",
                    (drv & w[i].req) != 0 ? " driver" : "",
                    ((fw | drv) & w[i].req) == 0 ? " none" : "");
}

/*
 * An HDMI DPLL's symbol clock in kHz (the pixel clock at 8 bpc), from
 * Volume 12: the DCO, 24 MHz times CFGCR1's integer and fraction, over
 * the dividers P, Q and K, over 5. 0 if a divider is reserved.
 */
unsigned int
skl_hdmi_khz(uint32_t cf1, uint32_t cf2, unsigned int *dcokhz,
    unsigned int *div)
{
        static const unsigned int pdiv[] = { 1, 2, 3, 0, 7, 0, 0, 0 };
        static const unsigned int kdiv[] = { 5, 2, 3, 1 };
        uint64_t dco = (uint64_t)SKL_CFGCR1_INT(cf1) * 24000 +
            (uint64_t)SKL_CFGCR1_FRAC(cf1) * 24000 / 32768;
        unsigned int q = (cf2 & SKL_CFGCR2_QMODE) != 0 ?
            SKL_CFGCR2_QRATIO(cf2) : 1;
        unsigned int d = pdiv[SKL_CFGCR2_PDIV(cf2)] * q *
            kdiv[SKL_CFGCR2_KDIV(cf2)];

        *dcokhz = (unsigned int)dco;
        *div = d;
        return d == 0 ? 0 : (unsigned int)(dco / d / 5);
}

/* CD clock in kHz, from CDCLK_CTL's decimal field (MHz less 1, U10.1). */
static unsigned int
cdclk_khz(uint32_t v)
{
        return (SKL_CDCLK_DECIMAL(v) + 2) * 500;
}

static void
clocks(struct dump *d)
{
        static const unsigned int rate[] = { 2700, 1350, 810, 1620, 1080,
                2160, 0, 0 };
        static const uint32_t enable[] = { SKL_LCPLL1_CTL, SKL_LCPLL2_CTL,
                SKL_WRPLL_CTL1, SKL_WRPLL_CTL2 };
        uint32_t cd = rd(d, SKL_CDCLK_CTL), c1 = rd(d, SKL_DPLL_CTRL1);
        uint32_t st = rd(d, SKL_DPLL_STATUS);
        unsigned int khz = cdclk_khz(cd), r0 = SKL_DPLL_RATE(c1, 0);

        fprintf(d->f, "clocks: CD clock %u.%u MHz (select %u), DPLL 0 VCO "
            "%s MHz\n", khz / 1000, khz % 1000 / 100, SKL_CDCLK_FREQ_SEL(cd),
            r0 == 4 || r0 == 5 ? "8640" : "8100");
        for (unsigned int n = 0; n < 4; n++) {
                uint32_t en = rd(d, enable[n]), cf1 = 0, cf2 = 0;
                int hdmi = n > 0 && (c1 & SKL_DPLL_OVERRIDE(n)) != 0 &&
                    (c1 & SKL_DPLL_HDMI(n)) != 0;

                if (hdmi) {
                        cf1 = rd(d, SKL_DPLL_CFGCR1(n));
                        cf2 = rd(d, SKL_DPLL_CFGCR2(n));
                }

                fprintf(d->f, "  DPLL %u: %s, %s", n,
                    (en & SKL_PLL_ENABLE) != 0 ? "enabled" : "disabled",
                    (st & SKL_DPLL_LOCK(n)) != 0 ? "locked" : "unlocked");
                if ((c1 & SKL_DPLL_OVERRIDE(n)) == 0)
                        fprintf(d->f, ", not programmed here");
                else if (hdmi) {
                        unsigned int dco, div;
                        unsigned int khz = skl_hdmi_khz(cf1, cf2, &dco, &div);

                        if (khz == 0)
                                fprintf(d->f, ", HDMI, a reserved divider: "
                                    "CFGCR1 %#x CFGCR2 %#x", cf1, cf2);
                        else
                                fprintf(d->f, ", HDMI, DCO %u.%03u MHz / %u, "
                                    "symbol clock %u.%03u MHz", dco / 1000,
                                    dco % 1000, div, khz / 1000, khz % 1000);
                } else
                        fprintf(d->f, ", DP link %u MHz%s",
                            rate[SKL_DPLL_RATE(c1, n)],
                            (c1 & SKL_DPLL_SSC(n)) != 0 ? " SSC" : "");
                fputc('\n', d->f);
        }
}

static void
ports(struct dump *d)
{
        uint32_t c2 = rd(d, SKL_DPLL_CTRL2), strap = rd(d, SKL_SFUSE_STRAP);

        fprintf(d->f, "ports: straps B %s, C %s, D %s\n",
            (strap & SKL_STRAP_PORT_B) != 0 ? "present" : "absent",
            (strap & SKL_STRAP_PORT_C) != 0 ? "present" : "absent",
            (strap & SKL_STRAP_PORT_D) != 0 ? "present" : "absent");
        for (unsigned int p = 0; p < 5; p++) {
                uint32_t b = rd(d, SKL_DDI_BUF_CTL(p));

                fprintf(d->f, "  DDI %s: buffer %s%s, %u lane(s)%s, clock ",
                    skl_ddi_name(p),
                    (b & SKL_DDI_BUF_ENABLE) != 0 ? "enabled" : "disabled",
                    (b & SKL_DDI_BUF_IDLE) != 0 ? " (idle)" : "",
                    SKL_DDI_BUF_WIDTH(b) + 1,
                    p == 0 && (b & SKL_DDI_INIT_DETECTED) != 0 ?
                    ", display detected at boot" : "");
                if ((c2 & SKL_DDI_CLK_OFF(p)) != 0)
                        fprintf(d->f, "off\n");
                else if ((c2 & SKL_DDI_SEL_OVERRIDE(p)) != 0)
                        fprintf(d->f, "DPLL %u\n", SKL_DDI_CLK_SEL(c2, p));
                else
                        fprintf(d->f, "on, not selected here\n");
        }
}

static void
transcoders(struct dump *d)
{
        static const char *const mode[] = { "HDMI", "DVI", "DP SST",
                "DP MST", "?", "?", "?", "?" };
        static const char *const bpc[] = { "8", "10", "6", "12", "?", "?",
                "?", "?" };

        fprintf(d->f, "transcoders:\n");
        for (unsigned int t = 0; t < 4; t++) {
                uint32_t conf = rd(d, SKL_TRANS_CONF(t));
                uint32_t fn = rd(d, SKL_TRANS_DDI_FUNC_CTL(t));
                uint32_t ht, vt, hs, vs;
                unsigned int port;

                fprintf(d->f, "  %s: %s", skl_trans_name(t),
                    (conf & SKL_TRANS_CONF_ENABLE) == 0 ? "disabled" :
                    (conf & SKL_TRANS_CONF_STATE) != 0 ? "enabled, running" :
                    "enabled, not running");
                if ((conf & SKL_TRANS_CONF_ENABLE) == 0 &&
                    (fn & SKL_DDI_FUNC_ENABLE) == 0) {
                        fputc('\n', d->f);
                        continue;
                }
                port = t == SKL_TRANS_EDP ? 0 : SKL_DDI_FUNC_PORT(fn);
                fprintf(d->f, "; DDI function %s",
                    (fn & SKL_DDI_FUNC_ENABLE) != 0 ? "on" : "off");
                if (t != SKL_TRANS_EDP && port == 0)
                        fprintf(d->f, ", no port");
                else
                        fprintf(d->f, ", DDI %s", port < 5 ?
                            skl_ddi_name(port) : "?");
                fprintf(d->f, ", %s, %s bpc\n", mode[SKL_DDI_FUNC_MODE(fn)],
                    bpc[SKL_DDI_FUNC_BPC(fn)]);
                ht = rd(d, SKL_TRANS_HTOTAL(t));
                hs = rd(d, SKL_TRANS_HSYNC(t));
                vt = rd(d, SKL_TRANS_VTOTAL(t));
                vs = rd(d, SKL_TRANS_VSYNC(t));
                fprintf(d->f, "    %ux%u, total %ux%u, hsync %u-%u, "
                    "vsync %u-%u\n", SKL_TIMING_LO(ht) + 1,
                    SKL_TIMING_LO(vt) + 1, SKL_TIMING_HI(ht) + 1,
                    SKL_TIMING_HI(vt) + 1, SKL_TIMING_LO(hs) + 1,
                    SKL_TIMING_HI(hs) + 1, SKL_TIMING_LO(vs) + 1,
                    SKL_TIMING_HI(vs) + 1);
        }
}

/*
 * Plane n's (or, n = 0, the cursor's) share of the display buffer, in
 * blocks, and its watermarks: each level's blocks and lines, or off.
 */
static void
buffer_wm(struct dump *d, unsigned int p, unsigned int n)
{
        uint32_t b = rd(d, SKL_BUF_CFG(p, n)), t;

        fprintf(d->f, "    buffer %u-%u; watermarks", SKL_BUF_START(b),
            SKL_BUF_END(b));
        for (unsigned int l = 0; l < SKL_WM_LEVELS; l++) {
                uint32_t w = rd(d, SKL_WM(p, n, l));

                if ((w & SKL_WM_ENABLE) == 0)
                        fprintf(d->f, " %u:off", l);
                else
                        fprintf(d->f, " %u:%u/%u", l, SKL_WM_BLOCKS(w),
                            SKL_WM_LINES(w));
        }
        t = rd(d, SKL_WM_TRANS(p, n));
        if ((t & SKL_WM_ENABLE) == 0)
                fprintf(d->f, ", transition off\n");
        else
                fprintf(d->f, ", transition %u\n", SKL_WM_BLOCKS(t));
}

static void
pipes(struct dump *d)
{
        uint32_t dbuf = rd(d, SKL_DBUF_CTL);

        fprintf(d->f, "display buffer: power %s, %s (in blocks; watermarks "
            "as level:blocks/lines)\n", (dbuf & SKL_DBUF_REQ) != 0 ?
            "asked" : "not asked", (dbuf & SKL_DBUF_STATE) != 0 ? "on" :
            "off");
        for (unsigned int p = 0; p < 3; p++) {
                uint32_t src = rd(d, SKL_PIPE_SRCSZ(p));
                uint32_t frm = rd(d, SKL_PIPE_FRMCNT(p));
                uint32_t cur = rd(d, SKL_CUR_CTL(p));

                if (src == 0)
                        fprintf(d->f, "pipe %c: source not set", 'A' + p);
                else
                        fprintf(d->f, "pipe %c: source %ux%u", 'A' + p,
                            SKL_SRCSZ_W(src) + 1, SKL_SRCSZ_H(src) + 1);
                fprintf(d->f, ", frame %u, cursor %s\n", frm,
                    cur != 0 ? "on" : "off");
                for (unsigned int s = 0; s < SKL_PS_N(p); s++) {
                        uint32_t c = rd(d, SKL_PS_CTRL(p, s));
                        uint32_t wp = rd(d, SKL_PS_WIN_POS(p, s));
                        uint32_t ws = rd(d, SKL_PS_WIN_SZ(p, s));

                        if ((c & SKL_PS_ENABLE) == 0)
                                continue;
                        fprintf(d->f, "  scaler %u: on, ", s + 1);
                        if (SKL_PS_BIND(c) == 0)
                                fprintf(d->f, "the pipe");
                        else
                                fprintf(d->f, "plane %u", SKL_PS_BIND(c));
                        fprintf(d->f, " into %ux%u at %u,%u, control %#x\n",
                            SKL_PS_HI(ws), SKL_PS_LO(ws), SKL_PS_HI(wp),
                            SKL_PS_LO(wp), c);
                }
                if (cur != 0)
                        fprintf(d->f, "  cursor control %#x, base %#x, "
                            "position %#x\n", cur, rd(d, SKL_CUR_BASE(p)),
                            rd(d, SKL_CUR_POS(p)));
                if (src != 0) {
                        fprintf(d->f, "  cursor:\n");
                        buffer_wm(d, p, 0);
                }
                for (unsigned int n = 1; n <= 3; n++) {
                        uint32_t ctl = rd(d, SKL_PLANE_CTL(p, n));
                        uint32_t sz, st, pos, surf, off;
                        unsigned int til;

                        if ((ctl & SKL_PLANE_ENABLE) == 0)
                                continue;
                        sz = rd(d, SKL_PLANE_SIZE(p, n));
                        st = rd(d, SKL_PLANE_STRIDE(p, n));
                        pos = rd(d, SKL_PLANE_POS(p, n));
                        surf = rd(d, SKL_PLANE_SURF(p, n));
                        off = rd(d, SKL_PLANE_OFFSET(p, n));
                        til = SKL_PLANE_TILING(ctl);
                        fprintf(d->f, "  plane %u: %ux%u at %u,%u, %s, %s, "
                            "stride %u bytes\n", n, SKL_PSIZE_W(sz) + 1,
                            SKL_PSIZE_H(sz) + 1, pos & 0x1fff,
                            (pos >> 16) & 0x1fff,
                            skl_format_name(SKL_PLANE_FORMAT(ctl)),
                            tiling_name(til), SKL_STRIDE(st) *
                            skl_stride_unit(til));
                        fprintf(d->f, "    surface %#x, offset %u,%u, "
                            "control %#x\n", SKL_SURF_ADDR(surf),
                            off & 0x1fff, (off >> 16) & 0x1fff, ctl);
                        buffer_wm(d, p, n);
                }
        }
}

void
skl_dump(FILE *f, skl_rd_t *rdf, void *arg, int raw)
{
        struct dump d = { f, rdf, arg, raw };

        power(&d);
        clocks(&d);
        ports(&d);
        transcoders(&d);
        pipes(&d);
        fprintf(f, "GMBUS0 %#x\n", rd(&d, SKL_GMBUS0));
}
