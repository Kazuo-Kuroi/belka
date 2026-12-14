/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-13
 * SPDX-License-Identifier: MIT
 */

/*
 * skld: drives a Skylake GPU's display from user mode.
 *
 *      skld [-dr] [/dev/pci/B:DD.F]
 *      skld -T
 *
 * It claims the GPU (the first Skylake it finds, if none is named),
 * maps its registers and sets the claim's watchdog, then says what the
 * GPU is and which pipes the firmware left running. With -d it prints
 * the display's whole state (skl_dump.c); -r adds every register read,
 * as offset and value. -T checks the dump against a made-up register
 * file, with no GPU. It only reads the display: modesetting is to come.
 *
 * Ending the claim resets the GPU (pci_user.c), and the kernel console
 * stops drawing on the firmware's framebuffer once the GPU is claimed,
 * so on a machine whose console is that framebuffer, run it over the
 * network or a serial line.
 */

#define _XOPEN_SOURCE 700

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "skl.h"

#define INTEL_VENDOR    0x8086
#define WATCHDOG_MS     5000

static const char *prog = "skld";

static void
die(const char *fmt, ...)
{
        va_list ap;
        int e = errno;

        fprintf(stderr, "%s: ", prog);
        va_start(ap, fmt);
        vfprintf(stderr, fmt, ap);
        va_end(ap);
        if (e != 0)
                fprintf(stderr, ": %s", strerror(e));
        fputc('\n', stderr);
        exit(1);
}

static void
usage(void)
{
        fprintf(stderr, "usage: %s [-dr] [/dev/pci/B:DD.F]\n"
            "       %s -T\n", prog, prog);
        exit(2);
}

/* Skylake's graphics device IDs (Volume 4, Configurations). */
static const uint16_t ids[] = {
        0x1902, 0x1906, 0x190b, 0x1912, 0x1916, 0x191b, 0x191d, 0x191e,
        0x1923, 0x1926, 0x1927, 0x192d, 0x193b, 0x193d,
};
#define NIDS    (sizeof(ids) / sizeof(ids[0]))

static int
is_skylake(const struct pci_ioinfo *pi)
{
        for (size_t i = 0; pi->pi_vendor == INTEL_VENDOR && i < NIDS; i++)
                if (pi->pi_device == ids[i])
                        return 1;
        return 0;
}

/* The first display controller that is a Skylake GPU, into path. */
static int
find(char *path, size_t len)
{
        for (size_t i = 0; i < NIDS; i++)
                if (gfx_find(INTEL_VENDOR, ids[i], 0x03, path, len) == 0)
                        return 0;
        errno = ENODEV;
        return -1;
}

static uint32_t
mmio_rd(void *arg, uint32_t off)
{
        return gfx_rd32(arg, off);
}

/* The pipes that run: their transcoders enabled, their frames counting. */
static void
summary(const struct gfx_bar *mmio)
{
        unsigned int running = 0;

        for (unsigned int t = 0; t < 4; t++) {
                uint32_t conf = gfx_rd32(mmio, SKL_TRANS_CONF(t));
                uint32_t ht, vt;

                if ((conf & SKL_TRANS_CONF_STATE) == 0)
                        continue;
                ht = gfx_rd32(mmio, SKL_TRANS_HTOTAL(t));
                vt = gfx_rd32(mmio, SKL_TRANS_VTOTAL(t));
                printf("%s: transcoder %s runs %ux%u\n", prog,
                    skl_trans_name(t), SKL_TIMING_LO(ht) + 1,
                    SKL_TIMING_LO(vt) + 1);
                running++;
        }
        if (running == 0)
                printf("%s: no transcoder runs\n", prog);
}

/* The test: a made-up register file, the dump's text checked. */

struct fake {
        uint32_t        off, val;
};

static const struct fake fake_regs[] = {
        { SKL_PWR_WELL_CTL1, SKL_PW1_REQ | SKL_PW1_STATE | SKL_PW2_REQ |
            SKL_PW2_STATE | SKL_PW_MISC_IO_REQ | SKL_PW_MISC_IO_STATE |
            SKL_PW_DDI_B_REQ | SKL_PW_DDI_B_STATE },
        { SKL_CDCLK_CTL, 0x080002a1 },          /* the PRM's default */
        { SKL_LCPLL1_CTL, SKL_PLL_ENABLE | SKL_LCPLL1_LOCK },
        { SKL_LCPLL2_CTL, SKL_PLL_ENABLE },
        /* DPLL 0 at 810 MHz; DPLL 1 for HDMI. */
        { SKL_DPLL_CTRL1, SKL_DPLL_OVERRIDE(0) | (2u << 1) |
            SKL_DPLL_OVERRIDE(1) | SKL_DPLL_HDMI(1) },
        { SKL_DPLL_STATUS, SKL_DPLL_LOCK(0) | SKL_DPLL_LOCK(1) },
        { SKL_DPLL_CFGCR1(1), SKL_CFGCR1_ENABLE | 0x173 },
        { SKL_DPLL_CFGCR2(1), 0x1234 },
        /* DDI B on DPLL 1; A, C, D and E off. */
        { SKL_DPLL_CTRL2, SKL_DDI_SEL_OVERRIDE(1) | (1u << 4) |
            SKL_DDI_CLK_OFF(0) | SKL_DDI_CLK_OFF(2) | SKL_DDI_CLK_OFF(3) |
            SKL_DDI_CLK_OFF(4) },
        { SKL_SFUSE_STRAP, SKL_STRAP_PORT_B },
        { SKL_DDI_BUF_CTL(1), SKL_DDI_BUF_ENABLE | (3u << 1) },
        /* Transcoder B: 1920x1080 on DDI B, HDMI, 8 bpc. */
        { SKL_TRANS_CONF(1), SKL_TRANS_CONF_ENABLE | SKL_TRANS_CONF_STATE },
        { SKL_TRANS_DDI_FUNC_CTL(1), SKL_DDI_FUNC_ENABLE | (1u << 28) },
        { SKL_TRANS_HTOTAL(1), (2199u << 16) | 1919 },
        { SKL_TRANS_HSYNC(1), (2051u << 16) | 2007 },
        { SKL_TRANS_VTOTAL(1), (1124u << 16) | 1079 },
        { SKL_TRANS_VSYNC(1), (1088u << 16) | 1083 },
        /* Pipe B: plane 1, X-tiled 8:8:8:8, 15 tiles a line. */
        { SKL_PIPE_SRCSZ(1), (1919u << 16) | 1079 },
        { SKL_PIPE_FRMCNT(1), 1234 },
        { SKL_PLANE_CTL(1, 1), SKL_PLANE_ENABLE | (4u << 24) | (1u << 10) },
        { SKL_PLANE_SIZE(1, 1), (1079u << 16) | 1919 },
        { SKL_PLANE_STRIDE(1, 1), 15 },
        { SKL_PLANE_SURF(1, 1), 0x00100000 },
};

static uint32_t
fake_rd(void *arg, uint32_t off)
{
        (void)arg;
        for (size_t i = 0; i < sizeof(fake_regs) / sizeof(fake_regs[0]); i++)
                if (fake_regs[i].off == off)
                        return fake_regs[i].val;
        return 0;
}

static int
self_test(void)
{
        static const char *const want[] = {
                "  PG1      on  (asked by firmware)",
                "  DDI C    off (asked by none)",
                "CD clock 337.5 MHz (select 2), DPLL 0 VCO 8100 MHz",
                "  DPLL 0: enabled, locked, DP link 810 MHz",
                "  DPLL 1: enabled, locked, HDMI: CFGCR1 0x80000173 "
                    "CFGCR2 0x1234",
                "  DPLL 2: disabled, unlocked, not programmed here",
                "straps B present, C absent, D absent",
                "  DDI A: buffer disabled, 1 lane(s), clock off",
                "  DDI B: buffer enabled, 4 lane(s), clock DPLL 1",
                "  A: disabled\n",
                "  B: enabled, running; DDI function on, DDI B, HDMI, 8 bpc",
                "    1920x1080, total 2200x1125, hsync 2008-2052, "
                    "vsync 1084-1089",
                "pipe B: source 1920x1080, frame 1234, cursor off",
                "  plane 1: 1920x1080 at 0,0, RGB 8:8:8:8, X-tiled, "
                    "stride 7680 bytes",
                "    surface 0x100000, offset 0,0",
                "  [71180] 84000400",
        };
        char *text = NULL;
        size_t len = 0;
        FILE *f = open_memstream(&text, &len);
        int failures = 0;

        if (f == NULL)
                die("cannot make a memory stream");
        skl_dump(f, fake_rd, NULL, 1);
        fclose(f);
        for (size_t i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
                int ok = strstr(text, want[i]) != NULL;

                printf("%s: %s: %s\n", prog, ok ? "ok" : "FAIL", want[i]);
                failures += !ok;
        }
        if (failures != 0)
                fputs(text, stdout);
        free(text);
        printf("%s: test: %d failures\n", prog, failures);
        return failures;
}

int
main(int argc, char **argv)
{
        static char found[64];
        const char *path;
        struct gfx_dev *gd;
        struct gfx_bar *mmio;
        int c, dump = 0, raw = 0, test = 0;

        while ((c = getopt(argc, argv, "drT")) != -1) {
                switch (c) {
                case 'd':
                        dump = 1;
                        break;
                case 'r':
                        dump = raw = 1;
                        break;
                case 'T':
                        test = 1;
                        break;
                default:
                        usage();
                }
        }
        if (argc - optind > 1 || (test && (dump || argc > optind)))
                usage();
        setvbuf(stdout, NULL, _IOLBF, 0);
        if (test)
                return self_test() == 0 ? 0 : 1;

        if (optind < argc)
                path = argv[optind];
        else if (find(found, sizeof(found)) == 0)
                path = found;
        else
                die("no Skylake GPU");
        if ((gd = gfx_open(path)) == NULL)
                die("%s", path);
        if (!is_skylake(&gd->gd_info)) {
                errno = 0;
                die("%s: not a Skylake GPU (%04x:%04x)", path,
                    gd->gd_info.pi_vendor, gd->gd_info.pi_device);
        }

        /*
         * Reading needs only memory decoding, which the firmware left
         * on for its framebuffer; bus mastering waits for the IOMMU.
         */
        if ((gfx_cfg_read(gd, 0x04, 2) & 0x2) == 0 && gfx_enable(gd) != 0)
                die("%s: memory decoding is off, and it cannot be enabled",
                    path);
        if (gfx_map(gd, SKL_BAR_MMIO, GFX_MAP_UC) == NULL)
                die("%s: cannot map its registers", path);
        mmio = &gd->gd_bar[SKL_BAR_MMIO];
        if (mmio->gb_size < SKL_MMIO_SIZE) {
                errno = 0;
                die("%s: BAR 0 is %zu bytes, too small", path,
                    mmio->gb_size);
        }
        if (gfx_watchdog(gd, WATCHDOG_MS) != 0)
                die("%s: cannot set its watchdog", path);

        printf("%s: Skylake %04x rev %u at %s, registers %zu MB, aperture "
            "%zu MB\n", prog, gd->gd_info.pi_device,
            (unsigned int)gfx_cfg_read(gd, 0x08, 1), path,
            mmio->gb_size >> 20,
            (size_t)(gd->gd_info.pi_bar[SKL_BAR_APERTURE].pb_size >> 20));
        summary(mmio);
        if (dump)
                skl_dump(stdout, mmio_rd, mmio, raw);
        gfx_close(gd);
        return 0;
}
