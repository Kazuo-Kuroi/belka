/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-13
 * SPDX-License-Identifier: MIT
 */

/*
 * skld: drives a Skylake or Kaby Lake GPU's display from user mode.
 *
 *      skld [-derstv] [/dev/pci/B:DD.F]
 *      skld -S [-m mode] [-p socket] [-g group] [/dev/pci/B:DD.F]
 *      skld -S -F [-p socket] [-g group]
 *      skld -T
 *
 * It claims the GPU (the first it finds, if none is named),
 * maps its registers and sets the claim's watchdog, then says what the
 * GPU is and which pipes the firmware left running. With -d it prints
 * the display's whole state (skl_dump.c); -r adds every register read,
 * as offset and value.
 *
 * With -e it reads each port's monitor's EDID, over GMBUS and over
 * DisplayPort AUX (skl_edid.c), and decodes it; -v adds its bytes.
 *
 * With -s it takes over the pipe the firmware set up, in the mode it
 * set (skl_disp.c): its own buffers in the GTT, a test scene flipped
 * between two of them each second, a cursor moving across, and the
 * third lent to the kernel console; until it is interrupted, when it
 * puts the display back as it was. With -v it says each second what
 * the pipe shows, and any underrun or GTT fault since. The blitter
 * draws the scene, through a ring skld gives it (skl_bcs.c), its
 * fences waited on by the GPU's MSI. With -t
 * it instead tests each of those parts, the blitter's among them,
 * against the GPU and says how many failed. -T tests the dump, the
 * display's register programming, the EDID reading (a made-up DDC
 * device and DisplayPort receiver) and the blitter's ring (a made-up
 * blitter that runs it) against a made-up register file, with no GPU.
 *
 * With -S it serves the display protocol (usr/lib/libdisplay) to a
 * display server, as a display manager starts it (skl_serve.c): the
 * display taken on a buffer lent to the console, then the client's
 * modes, buffers (GPU memory, passed by descriptor), presents and
 * cursor. -F serves a made-up GPU instead, for the protocol's test.
 *
 * The kernel console stops drawing on the firmware's framebuffer once
 * the GPU is claimed, so on a machine whose console is that
 * framebuffer, run it over the network or a serial line. Having put the
 * display back as it found it, skld asks that the GPU be left running
 * when the claim ends (gfx_keep), and the console takes the firmware's
 * framebuffer back; else ending the claim resets the GPU (pci_user.c).
 */

#define _XOPEN_SOURCE 700

#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

#include <fcntl.h>
#include <grp.h>

#include "skl.h"
#include "../../lib/libdisplay/display.h"

#define INTEL_VENDOR    0x8086
#define WATCHDOG_MS     5000
#define PAGE            4096u

static const char *prog = "skld";
static int failures, verbose;
static const char *modespec;    /* -m: "best", WxH or WxH@Hz */
static const struct skl_mode *modewant;  /* -S: the mode chosen, or NULL */
static struct skl_edid edid_found;      /* choose_mode's, if have_edid */
static int have_edid;
static volatile sig_atomic_t stopping;

/* The claim, and what skld has made of it. */
static struct skld {
        struct gfx_dev  *gd;
        struct gfx_bar  *mmio;
        volatile uint8_t *ap;           /* the aperture, write-combining */
        struct gfx_dma  *store;         /* the buffers' pages */
        struct skl_disp d;
        struct skl_bcs  bcs;
        int             taken, lent;
        int             restored;       /* the display as found */
} s = { .restored = 1 };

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
        if (s.bcs.b_on)
                (void)skl_bcs_stop(&s.d, &s.bcs);
        if (s.taken)
                (void)skl_disp_restore(&s.d);
        (void)skl_out_restore(&s.d);
        exit(1);
}

static void
usage(void)
{
        fprintf(stderr, "usage: %s [-delrstv] [-m mode] [/dev/pci/B:DD.F]\n"
            "       %s -S [-m mode] [-p socket] [-g group] "
            "[/dev/pci/B:DD.F]\n"
            "       %s -S -F [-p socket] [-g group]\n"
            "       %s -T\n"
            "mode: best, WxH or WxH@Hz\n", prog, prog, prog, prog);
        exit(2);
}

static void
on_signal(int sig)
{
        (void)sig;
        stopping = 1;
}

/*
 * The graphics device IDs of Skylake and of Kaby Lake (each one's
 * Volume 4, Configurations). Kaby Lake's GPU is Skylake's generation
 * (Gen9), its blitter commands the same; skld takes its display
 * registers to be Skylake's too (not yet run on one).
 */
static const struct {
        uint16_t        id;
        const char      *gen;
} ids[] = {
        { 0x1902, "Skylake" }, { 0x1906, "Skylake" }, { 0x190b, "Skylake" },
        { 0x1912, "Skylake" }, { 0x1916, "Skylake" }, { 0x191b, "Skylake" },
        { 0x191d, "Skylake" }, { 0x191e, "Skylake" }, { 0x1923, "Skylake" },
        { 0x1926, "Skylake" }, { 0x1927, "Skylake" }, { 0x192d, "Skylake" },
        { 0x193b, "Skylake" }, { 0x193d, "Skylake" },
        { 0x5902, "Kaby Lake" }, { 0x5906, "Kaby Lake" },
        { 0x5912, "Kaby Lake" }, { 0x5916, "Kaby Lake" },
        { 0x591a, "Kaby Lake" }, { 0x591b, "Kaby Lake" },
        { 0x591d, "Kaby Lake" }, { 0x591e, "Kaby Lake" },
        { 0x5926, "Kaby Lake" }, { 0x5927, "Kaby Lake" },
};
#define NIDS    (sizeof(ids) / sizeof(ids[0]))

/* "Skylake" or "Kaby Lake", or NULL if it is neither. */
static const char *
gen_name(const struct pci_ioinfo *pi)
{
        for (size_t i = 0; pi->pi_vendor == INTEL_VENDOR && i < NIDS; i++)
                if (pi->pi_device == ids[i].id)
                        return ids[i].gen;
        return NULL;
}

/* The first display controller that is one of them, into path. */
static int
find(char *path, size_t len)
{
        for (size_t i = 0; i < NIDS; i++)
                if (gfx_find(INTEL_VENDOR, ids[i].id, 0x03, path, len) == 0)
                        return 0;
        errno = ENODEV;
        return -1;
}

static uint32_t
mmio_rd(void *arg, uint32_t off)
{
        return gfx_rd32(arg, off);
}

static void
mmio_wr(void *arg, uint32_t off, uint32_t v)
{
        gfx_wr32(arg, off, v);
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

typedef int edid_rd_t(const struct skl_io *, unsigned int, unsigned int,
    uint8_t *, const char **);

/* The claim's watchdog petted, if there is a claim (not under -T). */
static void
pet(void)
{
        if (s.gd != NULL)
                (void)gfx_pet(s.gd);
}

/*
 * The EDID on one port, read block by block (at most max of them) and
 * decoded, to f; with hex, each block's bytes too. 1 if one was read.
 */
static int
edid_one(FILE *f, const struct skl_io *io, const char *what, edid_rd_t *rdb,
    unsigned int unit, unsigned int max, int hex)
{
        uint8_t b[SKL_EDID_BLOCKS * SKL_EDID_BLOCK];
        struct skl_edid e;
        const char *why = "";
        unsigned int n = 1;

        pet();
        if (rdb(io, unit, 0, b, &why) != 0 ||
            skl_edid_parse(b, SKL_EDID_BLOCK, &e, &why) != 0) {
                fprintf(f, "%s: %s\n", what, why);
                return 0;
        }
        while (n <= e.se_nexts && n < max) {
                pet();
                if (rdb(io, unit, n, b + n * SKL_EDID_BLOCK, &why) != 0)
                        break;
                n++;
        }
        if (n <= e.se_nexts && n < max)
                fprintf(f, "%s: extension %u: %s\n", what, n, why);
        (void)skl_edid_parse(b, (size_t)n * SKL_EDID_BLOCK, &e, &why);
        fprintf(f, "%s: EDID\n", what);
        skl_edid_print(f, &e);
        for (unsigned int i = 0; hex && i < n * SKL_EDID_BLOCK; i++)
                fprintf(f, "%s%02x%s", i % 16 == 0 ? "      " : "", b[i],
                    i % 16 == 15 ? "\n" : " ");
        return 1;
}

/*
 * Each port's monitor: over GMBUS, the DDC pins of the ports the straps
 * say are there (B, C and D); over AUX, the DisplayPort receivers on
 * those ports and on DDI A if its buffer detected one, if their power
 * wells are on (A's in power well 1, with no DC state that may turn it
 * off; the others' in power well 2). How many EDIDs were read.
 */
static int
edids(FILE *f, const struct skl_io *io, int hex)
{
        static const struct {
                unsigned int    port, pin;
                uint32_t        strap;
        } ports[] = {
                { 1, SKL_GMBUS_PIN_DDIB, SKL_STRAP_PORT_B },
                { 2, SKL_GMBUS_PIN_DDIC, SKL_STRAP_PORT_C },
                { 3, SKL_GMBUS_PIN_DDID, SKL_STRAP_PORT_D },
        };
        uint32_t strap = io->rd(io->arg, SKL_SFUSE_STRAP);
        uint32_t pw = io->rd(io->arg, SKL_PWR_WELL_CTL1) |
            io->rd(io->arg, SKL_PWR_WELL_CTL2);
        char what[48];
        int found = 0;

        for (size_t i = 0; i < sizeof(ports) / sizeof(ports[0]); i++) {
                if ((strap & ports[i].strap) == 0)
                        continue;
                snprintf(what, sizeof(what), "DDI %s over GMBUS",
                    skl_ddi_name(ports[i].port));
                found += edid_one(f, io, what, skl_gmbus_edid_read,
                    ports[i].pin, 2, hex);
        }
        for (unsigned int port = 0; port < 4; port++) {
                uint8_t dpcd[16];
                const char *why = "";
                int on;

                if (port == 0)
                        on = (io->rd(io->arg, SKL_DDI_BUF_CTL(0)) &
                            SKL_DDI_INIT_DETECTED) != 0;
                else
                        on = (strap & ports[port - 1].strap) != 0;
                if (!on)
                        continue;
                snprintf(what, sizeof(what), "DDI %s over AUX",
                    skl_ddi_name(port));
                if (port == 0 ? (pw & SKL_PW1_STATE) == 0 ||
                    (io->rd(io->arg, SKL_DC_STATE_EN) & SKL_DC_STATE_MASK) !=
                    0 : (pw & SKL_PW2_STATE) == 0) {
                        fprintf(f, "%s: its power well is off, or may go "
                            "off\n", what);
                        continue;
                }
                pet();
                if (skl_dpcd_read(io, port, 0, dpcd, sizeof(dpcd), &why) !=
                    0) {
                        fprintf(f, "%s: %s\n", what, why);
                        continue;
                }
                fprintf(f, "%s: DPCD %u.%u, %u.%02u Gb/s a lane, %u "
                    "lane(s)\n", what, dpcd[0] >> 4, dpcd[0] & 0xf,
                    dpcd[1] * 27 / 100, dpcd[1] * 27 % 100, dpcd[2] & 0x1f);
                found += edid_one(f, io, what, skl_aux_edid_read, port,
                    SKL_EDID_BLOCKS, hex);
        }
        return found;
}

/* IOMMU faults by the GPU during the claim. */
static uint32_t
faults(void)
{
        struct pci_ioinfo pi;

        if (ioctl(s.gd->gd_fd, PCIIOC_INFO, &pi) != 0)
                return UINT32_MAX;
        return pi.pi_faults;
}

/*
 * Lines of memory the CPU may hold in its caches written back and
 * dropped, so that it reads what the GPU, or the aperture, wrote.
 */
static void
uncache(volatile const uint8_t *p, size_t len)
{
#if defined(__x86_64__) || defined(__i386__)
        __asm__ __volatile__("mfence" ::: "memory");
        for (size_t o = 0; o < len; o += 64)
                __asm__ __volatile__("clflush %0" ::
                    "m"(*(volatile const char *)(p + o)));
        __asm__ __volatile__("mfence" ::: "memory");
#else
        (void)p;
        (void)len;
        __sync_synchronize();
#endif
}

/*
 * Writes through the aperture sent on and done: a read through it
 * comes back only after them.
 */
static void
ap_sync(void)
{
        gfx_wc_flush();
        (void)*(volatile const uint32_t *)(s.ap + s.d.sd_buf[0]);
}

/* Pixel (x, y) of buffer b: through the aperture, and in memory. */
static volatile uint32_t *
ap_pixel(unsigned int b, unsigned int x, unsigned int y)
{
        return (volatile uint32_t *)(s.ap + s.d.sd_buf[b] +
            (size_t)y * s.d.sd_pitch + (size_t)x * 4);
}

static volatile const uint8_t *
mem_buf(unsigned int b)
{
        return s.store->gdm_va + (size_t)b * s.d.sd_fbpages * PAGE;
}

static uint32_t
mem_pixel(unsigned int b, unsigned int x, unsigned int y)
{
        return *(volatile const uint32_t *)(mem_buf(b) +
            (size_t)y * s.d.sd_pitch + (size_t)x * 4);
}

static void
fill(unsigned int b, unsigned int x0, unsigned int y0, unsigned int w,
    unsigned int h, uint32_t c)
{
        for (unsigned int y = y0; y < y0 + h; y++)
                for (unsigned int x = x0; x < x0 + w; x++)
                        *ap_pixel(b, x, y) = c;
}

/* Colour bars and a white frame, the scene shown (buffer 0 or 1). */
static void
draw_scene(unsigned int b)
{
        static const uint32_t bars[] = {
                0xc0c0c0, 0xc0c000, 0x00c0c0, 0x00c000,
                0xc000c0, 0xc00000, 0x0000c0, 0x101010,
        };
        unsigned int w = s.d.sd_width, h = s.d.sd_height;

        for (unsigned int i = 0; i < 8; i++)
                fill(b, i * w / 8, 0, (i + 1) * w / 8 - i * w / 8, h,
                    b != 0 ? bars[7 - i] : bars[i]);
        fill(b, 0, 0, w, 4, 0xffffff);
        fill(b, 0, h - 4, w, 4, 0xffffff);
        fill(b, 0, 0, 4, h, 0xffffff);
        fill(b, w - 4, 0, 4, h, 0xffffff);
        ap_sync();
}

/* An arrow, 12 by 19: black, outlined in white, the rest clear. */
static uint32_t
arrow(unsigned int x, unsigned int y)
{
        unsigned int len = y < 12 ? y + 1 : 12 - (y - 12);

        if (y >= 19 || x >= len || x >= 12)
                return 0;
        return x == 0 || x == len - 1 || y == 18 ? 0xffffffffu : 0xff000000u;
}

static void
load_cursor(void)
{
        volatile uint32_t *c = (volatile uint32_t *)(s.ap + s.d.sd_cursor);

        for (unsigned int y = 0; y < SKL_CUR_SIZE; y++)
                for (unsigned int x = 0; x < SKL_CUR_SIZE; x++)
                        c[y * SKL_CUR_SIZE + x] = arrow(x, y);
        ap_sync();
}

/* The claim, the registers mapped, the watchdog set. */
static void
attach(const char *path)
{
        if ((s.gd = gfx_open(path)) == NULL)
                die("%s", path);
        if (gen_name(&s.gd->gd_info) == NULL) {
                errno = 0;
                die("%s: not a Skylake or Kaby Lake GPU (%04x:%04x)", path,
                    s.gd->gd_info.pi_vendor, s.gd->gd_info.pi_device);
        }

        /*
         * Reading needs only memory decoding, which the firmware left
         * on for its framebuffer; bus mastering waits for the IOMMU.
         */
        if ((gfx_cfg_read(s.gd, 0x04, 2) & 0x2) == 0 && gfx_enable(s.gd) != 0)
                die("%s: memory decoding is off, and it cannot be enabled",
                    path);
        if (gfx_map(s.gd, SKL_BAR_MMIO, GFX_MAP_UC) == NULL)
                die("%s: cannot map its registers", path);
        s.mmio = &s.gd->gd_bar[SKL_BAR_MMIO];
        if (s.mmio->gb_size < 2 * SKL_GGTT) {
                errno = 0;
                die("%s: BAR 0 is %zu bytes, too small", path,
                    s.mmio->gb_size);
        }
        if (gfx_watchdog(s.gd, WATCHDOG_MS) != 0)
                die("%s: cannot set its watchdog", path);
        printf("%s: %s %04x rev %u at %s, registers %zu MB, aperture "
            "%zu MB\n", prog, gen_name(&s.gd->gd_info),
            s.gd->gd_info.pi_device,
            (unsigned int)gfx_cfg_read(s.gd, 0x08, 1), path,
            s.mmio->gb_size >> 20,
            (size_t)(s.gd->gd_info.pi_bar[SKL_BAR_APERTURE].pb_size >> 20));
}

/* --- Modes (-l, -m). --- */

/* "best", WxH or WxH@Hz: 0 and *w 0 for best; or -1. */
static int
parse_mode(const char *spec, unsigned int *w, unsigned int *h,
    unsigned int *hz)
{
        char tail;

        *w = *h = *hz = 0;
        if (strcmp(spec, "best") == 0)
                return 0;
        if (sscanf(spec, "%ux%u@%u%c", w, h, hz, &tail) == 3 ||
            (sscanf(spec, "%ux%u%c", w, h, &tail) == 2 &&
            strchr(spec, '@') == NULL))
                return *w != 0 && *h != 0 ? 0 : -1;
        return -1;
}

static const unsigned int ddi_pin[4] = { 0, SKL_GMBUS_PIN_DDIB,
    SKL_GMBUS_PIN_DDIC, SKL_GMBUS_PIN_DDID };

/*
 * The output's modes into list (n of them), from the mode found and the
 * EDID on its port; the index of the one spec asks for, or -1 with *why.
 */
static int
choose_mode(struct skl_disp *d, const char *spec, struct skl_mode *list,
    unsigned int *n, const char **why)
{
        uint8_t b[2 * SKL_EDID_BLOCK];
        struct skl_edid e;
        const struct skl_io *io = &d->sd_io;
        unsigned int w, h, hz, nb = 1;
        int got, i;

        if (skl_out_save(d, why) != 0)
                return -1;
        pet();
        got = skl_gmbus_edid_read(io, ddi_pin[d->sd_out.so_ddi], 0, b,
            why) == 0 && skl_edid_parse(b, SKL_EDID_BLOCK, &e, why) == 0;
        if (got && e.se_nexts > 0) {
                pet();
                if (skl_gmbus_edid_read(io, ddi_pin[d->sd_out.so_ddi], 1,
                    b + SKL_EDID_BLOCK, why) == 0)
                        nb = 2;
                (void)skl_edid_parse(b, (size_t)nb * SKL_EDID_BLOCK, &e, why);
        }
        if (!got)
                fprintf(stderr, "%s: DDI %s: no EDID (%s); the mode found "
                    "only\n", prog, skl_ddi_name(d->sd_out.so_ddi), *why);
        if ((have_edid = got) != 0)
                edid_found = e;
        *n = skl_mode_list(got ? &e : NULL, &d->sd_out.so_fw, list,
            SKL_EDID_MODES + SKL_EDID_VICS + 1);
        if (parse_mode(spec, &w, &h, &hz) != 0) {
                *why = "the mode is not best, WxH or WxH@Hz";
                return -1;
        }
        if ((i = skl_mode_pick(list, *n, w, h, hz, skl_out_maxkhz(d))) < 0)
                *why = "no such mode within the port's clock";
        return i;
}

static void
list_modes(const char *path)
{
        struct skl_io io = { mmio_rd, mmio_wr, s.mmio };
        struct skl_mode list[SKL_EDID_MODES + SKL_EDID_VICS + 1];
        const char *why = "";
        unsigned int n = 0;
        int pick;

        if (skl_disp_find(&s.d, &io, &why) != 0) {
                errno = 0;
                die("%s: %s", path, why);
        }
        pick = choose_mode(&s.d, modespec != NULL ? modespec : "best", list,
            &n, &why);
        if (n == 0) {
                errno = 0;
                die("%s: %s", path, why);
        }
        printf("%s: DDI %s on DPLL %u, clocks to %u.%03u MHz; F found, "
            "P preferred, D detailed, V CTA-861 code\n", prog,
            skl_ddi_name(s.d.sd_out.so_ddi), s.d.sd_out.so_dpll,
            skl_out_maxkhz(&s.d) / 1000, skl_out_maxkhz(&s.d) % 1000);
        for (unsigned int i = 0; i < n; i++) {
                printf("%s %c ", (int)i == pick ? "*" : " ", list[i].sm_src);
                skl_mode_print(stdout, &list[i]);
        }
        if (pick < 0)
                printf("%s: %s\n", prog, why);
}

/* The mode -m asks for, set: 0, or -1 with *why. */
static int
set_mode(const char **why)
{
        struct skl_mode list[SKL_EDID_MODES + SKL_EDID_VICS + 1];
        const struct skl_out *o = &s.d.sd_out;
        unsigned int n = 0;
        int i = choose_mode(&s.d, modespec != NULL ? modespec : "best", list,
            &n, why);

        if (modewant != NULL) {
                list[0] = *modewant;
                i = 0;
        }
        if (i < 0)
                return -1;
        printf("%s: setting ", prog);
        skl_mode_print(stdout, &list[i]);
        pet();
        if (skl_out_set(&s.d, &list[i], why) != 0) {
                s.restored = skl_out_check(&s.d, &(uint32_t){ 0 },
                    &(uint32_t){ 0 }) == 0;
                return -1;
        }
        printf("%s: DDI %s, DPLL %u: CFGCR1 %#x CFGCR2 %#x; memory latency "
            "%u us, level 0 watermark %u blocks\n", prog,
            skl_ddi_name(o->so_ddi), o->so_dpll,
            s.d.sd_io.rd(s.d.sd_io.arg, SKL_DPLL_CFGCR1(o->so_dpll)),
            s.d.sd_io.rd(s.d.sd_io.arg, SKL_DPLL_CFGCR2(o->so_dpll)),
            o->so_latency, o->so_wm0);
        return 0;
}

/*
 * The mode as found again, after skl_disp_restore: 0, or -1 (and the
 * GPU reset at the claim's end) if it does not read back as it was.
 */
static int
restore_mode(void)
{
        uint32_t got = 0, want = 0, off;

        if (!s.d.sd_out.so_set)
                return 0;
        (void)skl_out_restore(&s.d);
        if ((off = skl_out_check(&s.d, &got, &want)) != 0) {
                s.restored = 0;
                fprintf(stderr, "%s: the mode found did not come back: %#x "
                    "reads %#x, was %#x\n", prog, off, got, want);
                return -1;
        }
        return 0;
}

/*
 * The display found (and with -m, its mode set), skld's pages allocated
 * and mapped into the GTT, the aperture mapped: 0, or -1 with *why set.
 */
static int
prepare_display(const char **why)
{
        struct skl_io io = { mmio_rd, mmio_wr, s.mmio };
        uint64_t aperture = s.gd->gd_info.pi_bar[SKL_BAR_APERTURE].pb_size;
        unsigned int ggms = SKL_GGC_GGMS(gfx_cfg_read(s.gd, SKL_GGC, 2));
        uint64_t gmsize = ggms == 0 ? 0 : (uint64_t)1 << (29 + ggms);

        if (skl_disp_find(&s.d, &io, why) != 0 ||
            ((modespec != NULL || modewant != NULL) && set_mode(why) != 0) ||
            skl_disp_layout(&s.d, aperture, gmsize, why) != 0) {
                errno = 0;      /* not a system error */
                return -1;
        }
        *why = "bus mastering cannot be enabled (is DMA remapped?)";
        if (gfx_enable(s.gd) != 0)
                return -1;
        *why = "no DMA memory for its buffers";
        if ((s.store = gfx_dma_alloc(s.gd, skl_disp_npages(&s.d) * PAGE,
            SKL_PTE_ADDR | 0xfff, GFX_DMA_SG)) == NULL)
                return -1;
        *why = "the aperture cannot be mapped";
        if ((s.ap = gfx_map(s.gd, SKL_BAR_APERTURE, 0)) == NULL)
                return -1;
        *why = "the GTT's entries do not read back";
        if (skl_ggtt_map(&s.d, s.store->gdm_pages, s.store->gdm_npages) != 0) {
                skl_ggtt_unmap(&s.d);
                return -1;
        }
        return 0;
}

static int
prepare(const char **why)
{
        if (prepare_display(why) == 0)
                return 0;
        (void)restore_mode();
        return -1;
}

static void
say_display(void)
{
        printf("%s: pipe %c, %ux%u; buffers at %#x, %#x and %#x, cursor at "
            "%#x\n", prog, 'A' + s.d.sd_pipe, s.d.sd_width, s.d.sd_height,
            s.d.sd_buf[0], s.d.sd_buf[1], s.d.sd_buf[2], s.d.sd_cursor);
}

static int
cons_lend(int show)
{
        struct pci_iocons pc;

        memset(&pc, 0, sizeof(pc));
        pc.pc_bar = SKL_BAR_APERTURE;
        pc.pc_flags = show ? PCI_CONS_SHOW : 0;
        pc.pc_offset = s.d.sd_buf[SKL_CONS_BUF];
        pc.pc_width = s.d.sd_width;
        pc.pc_height = s.d.sd_height;
        pc.pc_pitch = s.d.sd_pitch;
        pc.pc_shift[0] = 16;
        pc.pc_shift[1] = 8;
        pc.pc_shift[2] = 0;
        skl_cons_show(&s.d, SKL_CONS_BUF, pc.pc_show);
        pc.pc_nshow = SKL_CONS_NSHOW;
        ap_sync();
        if (gfx_console_lend(s.gd, &pc) != 0)
                return -1;
        s.lent = 1;
        return 0;
}

static int
cons_reclaim(void)
{
        if (!s.lent)
                return 0;
        s.lent = 0;
        return gfx_console_reclaim(s.gd);
}

/* --- The test against the GPU (-t). --- */

static void
check(int ok, const char *fmt, ...)
{
        va_list ap;

        printf("%s: %s: ", prog, ok ? "ok" : "FAIL");
        va_start(ap, fmt);
        vprintf(fmt, ap);
        va_end(ap);
        putchar('\n');
        if (!ok)
                failures++;
        (void)gfx_pet(s.gd);
}

static uint32_t
reg(uint32_t off)
{
        return gfx_rd32(s.mmio, off);
}

/* SKL_DE_* events, in words, into buf. */
static const char *
events_text(uint32_t ev, char *buf, size_t len)
{
        snprintf(buf, len, "%s%s%s%s", ev == 0 ? "no underrun or GTT fault" :
            "", (ev & SKL_DE_UNDERRUN) != 0 ? "an underrun " : "",
            (ev & SKL_DE_PLANE1_FAULT) != 0 ? "a plane GTT fault " : "",
            (ev & SKL_DE_CUR_FAULT) != 0 ? "a cursor GTT fault " : "");
        if (ev != 0 && strlen(buf) > 0)
                buf[strlen(buf) - 1] = '\0';
        return buf;
}

static uint64_t
pte(uint32_t gaddr)
{
        uint32_t i = gaddr / PAGE;

        return (uint64_t)reg(SKL_GGTT_PTE(i) + 4) << 32 |
            reg(SKL_GGTT_PTE(i));
}

/* Each page in its place in the GTT, and the scratch page past each. */
static void
test_ggtt(void)
{
        size_t nfb = (size_t)SKL_NBUF * s.d.sd_fbpages;
        const uint64_t *pg = s.store->gdm_pages;
        uint64_t scratch = pg[s.store->gdm_npages - 1] | SKL_PTE_PRESENT;
        int ok = 1;

        for (size_t k = 0; k < nfb && ok; k++)
                ok = pte(s.d.sd_buf[k / s.d.sd_fbpages] +
                    (uint32_t)(k % s.d.sd_fbpages) * PAGE) ==
                    (pg[k] | SKL_PTE_PRESENT);
        for (uint32_t k = 0; k < SKL_CUR_PAGES && ok; k++)
                ok = pte(s.d.sd_cursor + k * PAGE) ==
                    (pg[nfb + k] | SKL_PTE_PRESENT);
        for (unsigned int b = 0; b < SKL_NBUF && ok; b++)
                ok = pte(s.d.sd_buf[b] + s.d.sd_fbpages * PAGE) == scratch &&
                    pte(s.d.sd_buf[b] + (s.d.sd_fbpages + SKL_SURF_GUARD - 1) *
                    PAGE) == scratch;
        ok = ok && pte(s.d.sd_cursor + SKL_CUR_PAGES * PAGE) == scratch;
        for (uint32_t k = 0; k <= SKL_RING_NPAGES && ok; k++)
                ok = pte(s.d.sd_ring + k * PAGE) ==
                    (pg[nfb + SKL_CUR_PAGES + k] | SKL_PTE_PRESENT);
        ok = ok && pte(s.d.sd_status + PAGE) == scratch;
        check(ok, "GTT: %u entries from %#x, each page where it belongs",
            s.d.sd_npte, s.d.sd_base);
}

/* Each page of the buffers, written through the aperture, in memory. */
static void
test_aperture(void)
{
        size_t pages = (size_t)SKL_NBUF * s.d.sd_fbpages, bad = 0;

        for (size_t k = 0; k < pages; k++) {
                unsigned int b = (unsigned int)(k / s.d.sd_fbpages);
                size_t in = k % s.d.sd_fbpages * PAGE;

                *(volatile uint32_t *)(s.ap + s.d.sd_buf[b] + in) =
                    0x5a000000u | (uint32_t)k;
        }
        ap_sync();
        uncache(s.store->gdm_va, pages * PAGE);
        for (size_t k = 0; k < pages; k++)
                bad += *(volatile const uint32_t *)(s.store->gdm_va +
                    k * PAGE) != (0x5a000000u | (uint32_t)k);
        check(bad == 0, "aperture: each of %zu pages written through it is "
            "its page in memory (%zu not)", pages, bad);
}

static void
test_flips(void)
{
        int bad = 0;

        for (unsigned int i = 0; i < 10 && !bad; i++) {
                uint32_t f0 = reg(SKL_PIPE_FRMCNT(s.d.sd_pipe));

                skl_flip(&s.d, (s.d.sd_front + 1) % 2);
                bad = skl_flip_wait(&s.d, 100) != 0 ||
                    reg(SKL_PIPE_FRMCNT(s.d.sd_pipe)) == f0;
        }
        check(!bad, "flip: 10 flips, each taken at a new frame");

        /* Each buffer shown for a second, with nothing going wrong. */
        for (unsigned int b = 0; b < 2; b++) {
                uint32_t f0 = faults(), ev;
                char text[80];

                skl_flip(&s.d, b);
                bad = skl_flip_wait(&s.d, 100) != 0;
                (void)skl_disp_events(&s.d);
                bad |= skl_frame_wait(&s.d, 60, 2000) != 0;
                ev = skl_disp_events(&s.d);
                check(!bad && ev == 0 && faults() == f0 &&
                    SKL_SURF_ADDR(reg(SKL_PLANE_SURFLIVE(s.d.sd_pipe, 1))) ==
                    s.d.sd_buf[b], "flip: buffer %u shown for a second (%s, "
                    "%u IOMMU faults)", b, events_text(ev, text,
                    sizeof(text)), faults() - f0);
        }
        skl_flip(&s.d, 0);
        (void)skl_flip_wait(&s.d, 100);
}

static void
test_cursor(void)
{
        unsigned int p = s.d.sd_pipe;
        size_t at = (size_t)SKL_NBUF * s.d.sd_fbpages * PAGE;
        volatile const uint32_t *img =
            (volatile const uint32_t *)(s.store->gdm_va + at);
        uint32_t f0, ev;
        char text[80];
        int bad;

        load_cursor();
        uncache(s.store->gdm_va + at, SKL_CUR_PAGES * PAGE);
        check(img[0] == 0xffffffffu && img[18 * SKL_CUR_SIZE + 5] ==
            0xffffffffu && img[5 * SKL_CUR_SIZE + 2] == 0xff000000u &&
            img[63 * SKL_CUR_SIZE + 63] == 0, "cursor: its image in memory");
        skl_cursor_move(&s.d, 100, 50);
        skl_cursor_show(&s.d, 1);
        (void)skl_frame_wait(&s.d, 2, 200);
        check(reg(SKL_CUR_CTL(p)) == SKL_CUR_MODE_ARGB64 &&
            reg(SKL_CUR_POS(p)) == (50u << 16 | 100) &&
            SKL_SURF_ADDR(reg(SKL_CUR_SURFLIVE(p))) == s.d.sd_cursor,
            "cursor: shown at (100, 50)");
        (void)skl_disp_events(&s.d);
        f0 = faults();
        bad = skl_frame_wait(&s.d, 60, 2000) != 0;
        ev = skl_disp_events(&s.d);
        check(!bad && ev == 0 && faults() == f0, "cursor: shown for a "
            "second (%s, %u IOMMU faults)", events_text(ev, text,
            sizeof(text)), faults() - f0);
        skl_cursor_move(&s.d, -5, -7);
        check(reg(SKL_CUR_POS(p)) == (SKL_CUR_Y_NEG | 7u << 16 |
            SKL_CUR_X_NEG | 5), "cursor: off the top left corner");
        skl_cursor_move(&s.d, -1000, 100000);
        check(reg(SKL_CUR_POS(p)) == skl_cursor_pos(1 - SKL_CUR_SIZE,
            (int)s.d.sd_height - 1), "cursor: kept a pixel on the pipe");
        skl_cursor_move(&s.d, 100, 50);
}

#define CONS_MARK       0x00ff00ffU     /* in no color the console uses */
#define CONS_BG         0x00101820U     /* its background, and text */
#define CONS_FG         0x00d8e5f0U

static void
cons_mark(void)
{
        fill(SKL_CONS_BUF, 0, 0, s.d.sd_width, s.d.sd_height, CONS_MARK);
        ap_sync();
}

/* The console buffer's pixels of the mark, the background and the text. */
static void
cons_count(size_t *mark, size_t *bg, size_t *fg)
{
        ap_sync();
        uncache(mem_buf(SKL_CONS_BUF), (size_t)s.d.sd_fbpages * PAGE);
        *mark = *bg = *fg = 0;
        for (unsigned int y = 0; y < s.d.sd_height; y++) {
                for (unsigned int x = 0; x < s.d.sd_width; x++) {
                        uint32_t p = mem_pixel(SKL_CONS_BUF, x, y) & 0xffffff;

                        *mark += p == CONS_MARK;
                        *bg += p == CONS_BG;
                        *fg += p == CONS_FG;
                }
        }
}

static void
cons_say(const char *str)
{
        FILE *f = fopen("/dev/console", "w");

        if (f != NULL) {
                fputs(str, f);
                fclose(f);
        }
        nanosleep(&(struct timespec){ 0, 100000000 }, NULL);
}

static void
test_console(void)
{
        size_t mark, bg, fg, all = (size_t)s.d.sd_width * s.d.sd_height;
        unsigned int p = s.d.sd_pipe;
        int lent;

        cons_mark();
        lent = cons_lend(1) == 0;
        (void)skl_frame_wait(&s.d, 2, 200);
        check(lent && SKL_SURF_ADDR(reg(SKL_PLANE_SURFLIVE(p, 1))) ==
            s.d.sd_buf[SKL_CONS_BUF] && reg(SKL_CUR_CTL(p)) == 0,
            "console: lent the third buffer, and shown");
        cons_say("skld: this line is on the console's display\n");
        cons_count(&mark, &bg, &fg);
        check(lent && mark == 0 && fg > 0 && bg + fg > all / 2,
            "console: drawn on by the kernel (%zu text pixels)", fg);
        check(lent && cons_lend(0) == -1 && errno == EBUSY,
            "console: one lender at a time");
        check(cons_reclaim() == 0 && gfx_console_reclaim(s.gd) == -1 &&
            errno == EINVAL, "console: taken back");
        cons_mark();
        cons_say("skld: this line is not\n");
        cons_count(&mark, &bg, &fg);
        check(mark == all, "console: not drawn on once taken back");
        skl_flip(&s.d, 0);
        (void)skl_flip_wait(&s.d, 100);
        skl_cursor_show(&s.d, 1);
}

/* The GPU's interrupt, for the blitter's fences: >0, 0 on a timeout, -1. */
static int
irq_wait(unsigned int ms)
{
        uint64_t count;
        int n = gfx_irq_wait(s.gd, (int)ms, &count, 1);

        if (n > 0 && s.gd->gd_intx && gfx_irq_unmask(s.gd) != 0)
                return -1;
        return n;
}

/*
 * The blitter's ring and status page, as skld's aperture shows them;
 * its fences waited on by the GPU's MSI if it has one, else polled.
 */
static int
bcs_start(const char **why)
{
        static int irq = -1;

        if (irq < 0)
                irq = gfx_irq_open(s.gd, 1, 0) == 1 && !s.gd->gd_intx;
        s.bcs.b_irqwait = irq ? irq_wait : NULL;
        s.bcs.b_ring = (volatile uint32_t *)(s.ap + s.d.sd_ring);
        s.bcs.b_status = (volatile uint32_t *)(s.ap + s.d.sd_status);
        s.bcs.b_sync = ap_sync;
        s.bcs.b_gring = s.d.sd_ring;
        s.bcs.b_gstatus = s.d.sd_status;
        s.bcs.b_size = SKL_RING_NPAGES * PAGE;
        return skl_bcs_start(&s.d, &s.bcs, why);
}

static int
bcs_sync(void)
{
        uint32_t seq;

        return skl_bcs_fence(&s.d, &s.bcs, &seq) == 0 &&
            skl_bcs_wait(&s.d, &s.bcs, seq, 200) == 0 ? 0 : -1;
}

/* The red pixels of buffer b, as memory holds them. */
static size_t
count_red(unsigned int b)
{
        size_t n = 0;

        uncache(mem_buf(b), (size_t)s.d.sd_fbpages * PAGE);
        for (unsigned int y = 0; y < s.d.sd_height; y++)
                for (unsigned int x = 0; x < s.d.sd_width; x++)
                        n += (mem_pixel(b, x, y) & 0xffffff) == 0xc00000;
        return n;
}

#define RED     0xffc00000u

/*
 * The interrupt's path, a link at a time: a fence waited on by polling,
 * so that nothing acknowledges it; then whether MI_USER_INTERRUPT set
 * GT Interrupt 0's bit, and whether the GPU's MSI came. Acknowledged
 * after, as skl_bcs_wait does.
 */
static void
test_irq_path(void)
{
        uint64_t count = 0;
        uint32_t seq = 0, iir;
        int ok, n;

        (void)gfx_irq_wait(s.gd, 0, &count, 1);         /* counts emptied */
        s.bcs.b_irqwait = NULL;
        ok = skl_bcs_fence(&s.d, &s.bcs, &seq) == 0 &&
            skl_bcs_wait(&s.d, &s.bcs, seq, 200) == 0;
        s.bcs.b_irqwait = irq_wait;
        iir = reg(SKL_GT0_IIR);
        count = 0;
        n = gfx_irq_wait(s.gd, 100, &count, 1);
        check(ok && (iir & SKL_GT0_BCS_USER) != 0, "blitter: "
            "MI_USER_INTERRUPT sets GT Interrupt 0's bit 16 (ISR %#x, IIR "
            "%#x, IER %#x, IMR %#x; the engine's IMR %#x; master %#x)",
            reg(SKL_GT0_ISR), iir, reg(SKL_GT0_IER), reg(SKL_GT0_IMR),
            reg(SKL_BCS_IMR), reg(SKL_MASTER_INT_CTL));
        check(n > 0, "blitter: the GPU's MSI came (%d, count %llu)", n,
            (unsigned long long)count);
        mmio_wr(s.mmio, SKL_MASTER_INT_CTL, 0);
        mmio_wr(s.mmio, SKL_GT0_IIR, iir & SKL_GT0_BCS_USER);
        mmio_wr(s.mmio, SKL_MASTER_INT_CTL, SKL_MASTER_ENABLE);
}

/*
 * The blitter, on the console's buffer (not shown yet): a fence, a fill
 * to the pixel, a copy, an overlapping copy, and the ring round several
 * times; then drained and stopped as found.
 */
static void
test_blitter(void)
{
        const char *why = "";
        unsigned int b = SKL_CONS_BUF, w = s.d.sd_width, row;
        uint32_t dst = s.d.sd_buf[b], pitch = s.d.sd_pitch, seq = 0;
        uint32_t got = 0, want = 0, off;
        volatile uint32_t *word;
        unsigned int irqs;
        int held;
        size_t n, bad = 0;
        int ok;

        ok = bcs_start(&why) == 0;
        if (!ok) {
                check(0, "blitter: %s", why);
                return;
        }
        check(1, "blitter: a %u KB ring at %#x; the GT %s; fences %s",
            s.bcs.b_size / 1024, s.bcs.b_gring, s.bcs.b_woken ?
            "granted the wake" : "did not answer the wake, the ring runs "
            "all the same", s.bcs.b_irqwait != NULL ? "by MSI" : "polled");
        if (s.bcs.b_imr_by != 0)
                check(1, "blitter: its user "
                    "interrupt unmasked %s (its IMR reads %#x)",
                    s.bcs.b_imr_by == SKL_IMR_BY_CPU ? "by the CPU" :
                    s.bcs.b_imr_by == SKL_IMR_BY_ENGINE ? "by the engine's "
                    "own MI_LOAD_REGISTER_IMM, the CPU's write dropped" :
                    "by neither the CPU nor the engine, so fences are "
                    "polled (as on the NUC)",
                    s.bcs.b_imr_read);
        ok = skl_bcs_fence(&s.d, &s.bcs, &seq) == 0 &&
            skl_bcs_wait(&s.d, &s.bcs, seq, 200) == 0;
        check(ok, "blitter: fence %u written back (head %#x, tail %#x, "
            "active %#x)", seq, reg(SKL_BCS_HEAD), reg(SKL_BCS_TAIL),
            reg(SKL_BCS_ACTHD));
        if (!ok) {
                (void)skl_bcs_stop(&s.d, &s.bcs);
                return;
        }
        if (s.bcs.b_irqwait != NULL)
                test_irq_path();

        ok = skl_bcs_fill(&s.d, &s.bcs, dst, pitch, 0, 0, (int)w,
            (int)s.d.sd_height, 0xff000000u) == 0 &&
            skl_bcs_fill(&s.d, &s.bcs, dst, pitch, 100, 50, 200, 100,
            RED) == 0 && bcs_sync() == 0;
        n = count_red(b);
        check(ok && n == 20000 && (mem_pixel(b, 100, 50) & 0xffffff) ==
            0xc00000 && (mem_pixel(b, 299, 149) & 0xffffff) == 0xc00000 &&
            (mem_pixel(b, 99, 50) & 0xffffff) == 0 &&
            (mem_pixel(b, 300, 149) & 0xffffff) == 0 &&
            (mem_pixel(b, 299, 150) & 0xffffff) == 0 &&
            (mem_pixel(b, 100, 49) & 0xffffff) == 0,
            "blitter: a 200x100 fill, each pixel and none past it (%zu red)",
            n);

        ok = skl_bcs_copy(&s.d, &s.bcs, dst, pitch, 400, 300, dst, pitch,
            100, 50, 200, 100) == 0 && bcs_sync() == 0;
        n = count_red(b);
        check(ok && n == 40000 && (mem_pixel(b, 400, 300) & 0xffffff) ==
            0xc00000 && (mem_pixel(b, 599, 399) & 0xffffff) == 0xc00000 &&
            (mem_pixel(b, 600, 399) & 0xffffff) == 0 &&
            (mem_pixel(b, 599, 400) & 0xffffff) == 0,
            "blitter: a 200x100 copy (%zu red)", n);

        /* Down and right by (10, 5) onto itself: copied from the end. */
        ok = skl_bcs_copy(&s.d, &s.bcs, dst, pitch, 410, 305, dst, pitch,
            400, 300, 200, 100) == 0 && bcs_sync() == 0;
        n = count_red(b);
        check(ok && n == 20000 + 21950 &&
            (mem_pixel(b, 609, 404) & 0xffffff) == 0xc00000 &&
            (mem_pixel(b, 610, 404) & 0xffffff) == 0 &&
            (mem_pixel(b, 609, 405) & 0xffffff) == 0 &&
            (mem_pixel(b, 400, 300) & 0xffffff) == 0xc00000,
            "blitter: a copy onto itself, overlapping (%zu red)", n);

        /* A pixel a fill along a row: 32 bytes each, round the ring. */
        row = s.d.sd_height - 2;
        ok = 1;
        for (unsigned int x = 0; x < w && ok; x++)
                ok = skl_bcs_fill(&s.d, &s.bcs, dst, pitch, (int)x,
                    (int)row, 1, 1, 0xff000000u | (x + 1)) == 0;
        ok = ok && bcs_sync() == 0;
        uncache(mem_buf(b), (size_t)s.d.sd_fbpages * PAGE);
        for (unsigned int x = 0; x < w; x++)
                bad += (mem_pixel(b, x, row) & 0xffffff) != x + 1;
        check(ok && bad == 0, "blitter: %u fills, the ring round %u times, "
            "each pixel its own (%zu not)", w, w * 32 / s.bcs.b_size, bad);

        /* Held on a word of the status page, then let go by the CPU. */
        word = s.bcs.b_status + 16;
        *word = 0;
        ap_sync();
        irqs = s.bcs.b_nirq;
        ok = skl_bcs_hold(&s.d, &s.bcs, s.d.sd_status + 64, 1) == 0 &&
            skl_bcs_fence(&s.d, &s.bcs, &seq) == 0 &&
            skl_bcs_wait(&s.d, &s.bcs, seq, 50) == -1;
        *word = 1;
        ap_sync();
        held = ok;
        ok = ok && skl_bcs_wait(&s.d, &s.bcs, seq, 500) == 0;
        if (s.bcs.b_irqwait != NULL)
                check(ok && s.bcs.b_nirq > irqs, "blitter: held 50 ms by "
                    "MI_SEMAPHORE_WAIT (%s), let go by the CPU (%s), and "
                    "skld woken by its interrupt (%u in all)", held ? "yes" :
                    "no", ok ? "yes" : "no", s.bcs.b_nirq);
        else
                check(ok, "blitter: held 50 ms by MI_SEMAPHORE_WAIT, let go "
                    "by the CPU (fences polled)");

        /* Held for good: found hung, and reset. */
        ok = skl_bcs_hold(&s.d, &s.bcs, s.d.sd_status + 64, 2) == 0 &&
            skl_bcs_fence(&s.d, &s.bcs, &seq) == 0 &&
            skl_bcs_wait(&s.d, &s.bcs, seq, 50) == -1 &&
            skl_bcs_hung(&s.d, &s.bcs);
        check(ok, "blitter: a hang found (head %#x, active %#x, tail %#x)",
            reg(SKL_BCS_HEAD), reg(SKL_BCS_ACTHD), reg(SKL_BCS_TAIL));
        if (ok) {
                ok = skl_bcs_reset(&s.d, &s.bcs, &why) == 0;
                check(ok, "blitter: %s", ok ? "reset by GDRST, its ring set "
                    "up again" : why);
        }
        if (ok) {
                ok = skl_bcs_fill(&s.d, &s.bcs, dst, pitch, 50, 600, 10, 10,
                    0xff00c000u) == 0 && bcs_sync() == 0;
                uncache(mem_buf(b), (size_t)s.d.sd_fbpages * PAGE);
                check(ok && (mem_pixel(b, 50, 600) & 0xffffff) == 0xc000 &&
                    (mem_pixel(b, 59, 609) & 0xffffff) == 0xc000 &&
                    (mem_pixel(b, 60, 609) & 0xffffff) == 0,
                    "blitter: a fill after the reset");
        }
        check(faults() == 0, "IOMMU: no faults from the blitter");

        ok = skl_bcs_stop(&s.d, &s.bcs) == 0;
        off = skl_bcs_check(&s.d, &s.bcs, &got, &want);
        if (off == 0)
                check(ok, "blitter: drained and stopped, its ring as found");
        else
                check(0, "blitter: %#x reads %#x, was %#x", off, got, want);
}

static int
hw_test(void)
{
        const char *why = "";
        uint32_t got = 0, want = 0, off;
        int ok = prepare(&why) == 0;

        check(ok, "display: %s", ok ? "found, its buffers in the GTT" : why);
        if (!ok)
                return failures;
        say_display();
        test_ggtt();
        test_aperture();
        draw_scene(0);
        draw_scene(1);
        s.taken = 1;
        ok = skl_disp_take(&s.d) == 0;
        check(ok && reg(SKL_PLANE_CTL(s.d.sd_pipe, 1)) == s.d.sd_ctl &&
            reg(SKL_PLANE_STRIDE(s.d.sd_pipe, 1)) == s.d.sd_pitch / 64,
            "plane: buffer 0 shown, linear 8:8:8:8");
        test_flips();
        test_cursor();
        test_blitter();
        (void)skl_frame_wait(&s.d, 30, 1000);
        check(faults() == 0, "IOMMU: no faults, 30 frames on");
        test_console();
        check(skl_disp_restore(&s.d) == 0, "restore: the firmware's surface "
            "shown again");
        s.taken = 0;
        if (s.d.sd_out.so_set)
                check(restore_mode() == 0, "restore: the mode as found");
        s.restored = 0;
        off = skl_disp_check(&s.d, &got, &want);
        if (off == 0) {
                s.restored = 1;
                check(1, "restore: the plane, the cursor and the GTT as found");
        }
        else
                check(0, "restore: %#x reads %#x, was %#x", off, got, want);
        check(faults() == 0, "IOMMU: no faults");
        skl_disp_free(&s.d);
        return failures;
}

/* --- Showing the scene (-s). --- */

/*
 * What the pipe shows, and what went wrong since the last time: for
 * -v, each second.
 */
static void
say_status(unsigned int frames)
{
        unsigned int p = s.d.sd_pipe;
        char ev[80];

        printf("%s: frame %u: buffer %u, live %#x, plane control %#x, "
            "transcoder %s; %s; IOMMU faults %u\n", prog, frames,
            s.d.sd_front, SKL_SURF_ADDR(reg(SKL_PLANE_SURFLIVE(p, 1))),
            reg(SKL_PLANE_CTL(p, 1)),
            (reg(SKL_TRANS_CONF(p)) & SKL_TRANS_CONF_STATE) != 0 ?
            "running" : "stopped",
            events_text(skl_disp_events(&s.d), ev, sizeof(ev)), faults());
}

/* draw_scene(), by the blitter: 0, or -1 if a fill or the fence fails. */
static int
draw_scene_blt(unsigned int b)
{
        static const uint32_t bars[] = {
                0xc0c0c0, 0xc0c000, 0x00c0c0, 0x00c000,
                0xc000c0, 0xc00000, 0x0000c0, 0x101010,
        };
        int w = (int)s.d.sd_width, h = (int)s.d.sd_height, bad = 0;
        uint32_t dst = s.d.sd_buf[b], pitch = s.d.sd_pitch;

        for (int i = 0; i < 8; i++)
                bad |= skl_bcs_fill(&s.d, &s.bcs, dst, pitch, i * w / 8, 0,
                    (i + 1) * w / 8 - i * w / 8, h, 0xff000000u |
                    (b != 0 ? bars[7 - i] : bars[i]));
        bad |= skl_bcs_fill(&s.d, &s.bcs, dst, pitch, 0, 0, w, 4, ~0u);
        bad |= skl_bcs_fill(&s.d, &s.bcs, dst, pitch, 0, h - 4, w, 4, ~0u);
        bad |= skl_bcs_fill(&s.d, &s.bcs, dst, pitch, 0, 0, 4, h, ~0u);
        bad |= skl_bcs_fill(&s.d, &s.bcs, dst, pitch, w - 4, 0, 4, h, ~0u);
        return bad != 0 ? -1 : bcs_sync();
}

static void
show(const char *path)
{
        struct sigaction sa;
        const char *why = "";
        unsigned int frames = 0;
        int x = 0, dx = 3;

        if (prepare(&why) != 0)
                die("%s: %s", path, why);
        say_display();
        if (bcs_start(&why) != 0)
                printf("%s: the CPU draws: %s\n", prog, why);
        else if (draw_scene_blt(0) != 0 || draw_scene_blt(1) != 0) {
                printf("%s: the CPU draws: the blitter did not finish\n",
                    prog);
                (void)skl_bcs_stop(&s.d, &s.bcs);
        } else
                printf("%s: the blitter draws, fence %u\n", prog,
                    skl_bcs_done(&s.bcs));
        if (!s.bcs.b_on) {
                draw_scene(0);
                draw_scene(1);
        }
        load_cursor();
        fill(SKL_CONS_BUF, 0, 0, s.d.sd_width, s.d.sd_height, 0);
        ap_sync();
        s.taken = 1;
        if (skl_disp_take(&s.d) != 0) {
                errno = 0;
                die("%s: the display did not take skld's buffer", path);
        }
        skl_cursor_move(&s.d, 0, (int)s.d.sd_height / 2);
        skl_cursor_show(&s.d, 1);
        if (cons_lend(0) != 0)
                fprintf(stderr, "%s: the console keeps its display: %s\n",
                    prog, strerror(errno));

        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = on_signal;
        sigemptyset(&sa.sa_mask);
        (void)sigaction(SIGTERM, &sa, NULL);
        (void)sigaction(SIGINT, &sa, NULL);
        printf("%s: showing a scene; interrupt to stop\n", prog);

        /* The cursor across, a flip each second, till told to stop. */
        while (!stopping) {
                if (gfx_pet(s.gd) != 0)
                        die("%s: the claim is gone", path);
                if (skl_frame_wait(&s.d, 1, 100) != 0)
                        continue;
                x += dx;
                if (x < 0 || x > (int)s.d.sd_width - 12) {
                        dx = -dx;
                        x += 2 * dx;
                }
                skl_cursor_move(&s.d, x, (int)s.d.sd_height / 2);
                if (++frames % 60 != 0)
                        continue;
                if (verbose)
                        say_status(frames);
                skl_flip(&s.d, (s.d.sd_front + 1) % 2);
        }
        (void)cons_reclaim();
        if (s.bcs.b_on && skl_bcs_stop(&s.d, &s.bcs) != 0)
                fprintf(stderr, "%s: the blitter did not drain\n", prog);
        if (skl_disp_restore(&s.d) != 0) {
                s.restored = 0;
                fprintf(stderr, "%s: the display did not take the "
                    "firmware's surface back\n", prog);
        }
        s.taken = 0;
        (void)restore_mode();
        skl_disp_free(&s.d);
        printf("%s: %u frames; IOMMU faults %u\n", prog, frames, faults());
}

/* --- The test with no GPU (-T): a made-up register file. --- */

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
        /* DPLL 0 at 810 MHz; DPLL 1 for HDMI at 108 MHz, as on the NUC. */
        { SKL_DPLL_CTRL1, SKL_DPLL_OVERRIDE(0) | (2u << 1) |
            SKL_DPLL_OVERRIDE(1) | SKL_DPLL_HDMI(1) },
        { SKL_DPLL_STATUS, SKL_DPLL_LOCK(0) | SKL_DPLL_LOCK(1) },
        { SKL_DPLL_CFGCR1(1), SKL_CFGCR1_ENABLE | 0x168 },
        { SKL_DPLL_CFGCR2(1), 0x4a5 },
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
        /* Its share of the display buffer at the top, as level 0 asks. */
        { SKL_BUF_CFG(1, 1), (891u << 16) | 446 },
        { SKL_WM(1, 1, 0), SKL_WM_ENABLE | (1u << 14) | 5 },
        { SKL_CUR_BASE(1), 0x00a00000 },
        { SKL_CUR_POS(1), (300u << 16) | 200 },
};

#define FAKE_MAX        256
#define FAKE_GGTT_WORDS (2u << 20)      /* 8 MB of entries: 4 GB */

/*
 * Registers as written; the frame counter counting at each read, and
 * the live surfaces showing what was last armed, as if each read were
 * a frame later.
 */
static struct {
        struct fake     r[FAKE_MAX];
        size_t          n;
        uint32_t        *ggtt;
} fk;

static uint32_t *
fake_reg(uint32_t off, int make)
{
        for (size_t i = 0; i < fk.n; i++)
                if (fk.r[i].off == off)
                        return &fk.r[i].val;
        if (!make || fk.n == FAKE_MAX)
                return NULL;
        fk.r[fk.n].off = off;
        fk.r[fk.n].val = 0;
        return &fk.r[fk.n++].val;
}

/*
 * A monitor on DDI B's DDC pins (GMBUS pin pair 5) and a DisplayPort
 * receiver on DDI C's AUX channel, both with the made-up EDID of
 * fake_edid_make: two blocks, the base and a CTA-861 extension. The
 * receiver defers the first I2C read, once.
 */
static struct {
        uint8_t         edid[2 * SKL_EDID_BLOCK];
        unsigned int    gm_pin, gm_pos, gm_left;
        int             gm_on, gm_nak, gm_inuse, gm_hang;
        unsigned int    aux_seg, aux_off;
        int             aux_deferred;
} fd;

static const uint8_t fake_dpcd[16] = { 0x12, 0x14, 0x84 };

static void
fake_sum(uint8_t *b)
{
        uint8_t sum = 0;

        for (unsigned int i = 0; i < SKL_EDID_BLOCK - 1; i++)
                sum = (uint8_t)(sum + b[i]);
        b[SKL_EDID_BLOCK - 1] = (uint8_t)(0x100 - sum);
}

/* A detailed timing descriptor, in E-EDID's packing. */
static void
fake_dtd(uint8_t *t, unsigned int khz, unsigned int ha, unsigned int hb,
    unsigned int hso, unsigned int hsw, unsigned int va, unsigned int vb,
    unsigned int vso, unsigned int vsw)
{
        t[0] = (uint8_t)(khz / 10);
        t[1] = (uint8_t)(khz / 10 >> 8);
        t[2] = (uint8_t)ha;
        t[3] = (uint8_t)hb;
        t[4] = (uint8_t)((ha >> 8) << 4 | hb >> 8);
        t[5] = (uint8_t)va;
        t[6] = (uint8_t)vb;
        t[7] = (uint8_t)((va >> 8) << 4 | vb >> 8);
        t[8] = (uint8_t)hso;
        t[9] = (uint8_t)hsw;
        t[10] = (uint8_t)((vso & 0xf) << 4 | (vsw & 0xf));
        t[11] = (uint8_t)((hso >> 8) << 6 | (hsw >> 8) << 4 |
            (vso >> 4) << 2 | vsw >> 4);
        t[17] = 0x1e;           /* digital, separate syncs, both + */
}

/*
 * "SSL" product 0x1234, serial 42, week 10 of 2026, EDID 1.4, named
 * "BELKA TEST": 1280x1024 at 60 Hz preferred, range limits; and an
 * extension with HDMI's vendor block, CTA-861 codes 16 and 4 (1080p60
 * and 720p60, marked native), and 1920x1080 at 60 Hz.
 */
static void
fake_edid_make(void)
{
        static const uint8_t head[8] = { 0, 0xff, 0xff, 0xff, 0xff, 0xff,
            0xff, 0 };
        uint8_t *b = fd.edid, *x = fd.edid + SKL_EDID_BLOCK, *t;
        uint16_t id = ('S' - 'A' + 1) << 10 | ('S' - 'A' + 1) << 5 |
            ('L' - 'A' + 1);

        memset(fd.edid, 0, sizeof(fd.edid));
        memcpy(b, head, 8);
        b[8] = (uint8_t)(id >> 8);
        b[9] = (uint8_t)id;
        b[10] = 0x34;
        b[11] = 0x12;
        b[12] = 42;
        b[16] = 10;
        b[17] = 2026 - 1990;
        b[18] = 1;
        b[19] = 4;
        b[20] = 0xa5;
        b[21] = 34;
        b[22] = 27;
        fake_dtd(b + 54, 108000, 1280, 408, 48, 112, 1024, 42, 1, 3);
        t = b + 72;
        t[3] = 0xfc;
        memcpy(t + 5, "BELKA TEST\n  ", 13);
        t = b + 90;
        t[3] = 0xfd;
        t[5] = 50;
        t[6] = 75;
        t[7] = 30;
        t[8] = 82;
        t[9] = 14;
        t = b + 108;
        t[3] = 0x10;            /* a dummy descriptor */
        b[126] = 1;
        fake_sum(b);
        x[0] = 0x02;
        x[1] = 3;
        x[2] = 13;
        x[4] = 3 << 5 | 5;
        x[5] = 0x03;
        x[6] = 0x0c;
        x[7] = 0x00;
        x[8] = 0x10;
        x[10] = 2 << 5 | 2;    /* video: 1080p60, and 720p60 native */
        x[11] = 16;
        x[12] = 0x80 | 4;
        fake_dtd(x + 13, 148500, 1920, 280, 88, 44, 1080, 45, 4, 5);
        fake_sum(x);
}

static uint32_t
fake_gmbus_rd(uint32_t off)
{
        uint32_t v = 0;

        if (off == SKL_GMBUS2) {
                v = fd.gm_inuse ? SKL_GMBUS_INUSE : 0;
                fd.gm_inuse = 1;
                if (fd.gm_nak)
                        return v | SKL_GMBUS_NAK;
                if (fd.gm_hang)
                        return v | SKL_GMBUS_ACTIVE;
                return v | SKL_GMBUS_HW_RDY | (fd.gm_left > 0 ?
                    SKL_GMBUS_ACTIVE : 0);
        }
        for (unsigned int k = 0; k < 4 && fd.gm_left > 0; k++) {
                v |= (uint32_t)fd.edid[fd.gm_pos++ % sizeof(fd.edid)] << 8 * k;
                fd.gm_left--;
        }
        return v;
}

static void
fake_gmbus_wr(uint32_t off, uint32_t val)
{
        if (off == SKL_GMBUS0)
                fd.gm_pin = val & 0x7;
        else if (off == SKL_GMBUS2 && (val & SKL_GMBUS_INUSE) != 0)
                fd.gm_inuse = 0;
        else if (off == SKL_GMBUS1 && (val & SKL_GMBUS_SW_CLR_INT) != 0)
                fd.gm_nak = 0, fd.gm_left = 0;
        else if (off == SKL_GMBUS1 && (val & SKL_GMBUS_SW_RDY) != 0) {
                fd.gm_pos = val >> 8 & 0xff;
                fd.gm_left = val >> 16 & 0x1ff;
                fd.gm_nak = fd.gm_pin != SKL_GMBUS_PIN_DDIB ||
                    (val & 0xff) != SKL_GMBUS_READ(SKL_EDID_ADDR);
        }
}

/* The reply to an AUX request on port, in rep: its length. */
static size_t
fake_aux_reply(unsigned int port, const uint8_t *req, size_t n, uint8_t *rep)
{
        unsigned int cmd = req[0] >> 4, addr = (unsigned int)req[1] << 8 |
            req[2], len = n > 3 ? req[3] + 1u : 0;

        rep[0] = 0;                                     /* ACK */
        if (port != 2)
                return 0;                               /* no receiver */
        if (cmd == 0x9) {                               /* native read */
                for (unsigned int i = 0; i < len; i++)
                        rep[1 + i] = addr + i < 16 ? fake_dpcd[addr + i] : 0;
                return 1 + len;
        }
        if ((cmd & 0x8) != 0 || (req[2] != SKL_EDID_ADDR && req[2] != 0x30)) {
                rep[0] = 0x40;                          /* I2C NACK */
                return 1;
        }
        if ((cmd & 0x3) == 0 && len == 1) {             /* write */
                if (req[2] == 0x30)
                        fd.aux_seg = req[4];
                else
                        fd.aux_off = req[4];
                return 1;
        }
        if ((cmd & 0x3) == 1 && len > 0) {              /* read */
                if (!fd.aux_deferred) {
                        fd.aux_deferred = 1;
                        rep[0] = 0x80;                  /* I2C DEFER */
                        return 1;
                }
                if (fd.aux_seg != 0) {
                        rep[0] = 0x40;
                        return 1;
                }
                for (unsigned int i = 0; i < len; i++)
                        rep[1 + i] = fd.edid[fd.aux_off++ % sizeof(fd.edid)];
                return 1 + len;
        }
        return 1;                       /* the address only: a STOP */
}

static void
fake_aux_wr(unsigned int port, uint32_t val)
{
        uint8_t req[SKL_AUX_MAX] = { 0 }, rep[SKL_AUX_MAX];
        size_t n = SKL_AUX_SIZE(val), m;
        uint32_t *v;

        for (size_t k = 0; k < n; k++) {
                v = fake_reg(SKL_AUX_DATA(port, k / 4), 1);
                req[k] = (uint8_t)(*v >> (24 - 8 * (k % 4)));
        }
        m = fake_aux_reply(port, req, n, rep);
        for (unsigned int i = 0; i < SKL_AUX_MAX / 4; i++) {
                uint32_t w = 0;

                for (unsigned int k = 0; k < 4; k++)
                        if (4 * i + k < m)
                                w |= (uint32_t)rep[4 * i + k] << (24 - 8 * k);
                *fake_reg(SKL_AUX_DATA(port, i), 1) = w;
        }
        *fake_reg(SKL_AUX_CTL(port), 1) = SKL_AUX_DONE | (m == 0 ?
            SKL_AUX_TIMEOUT : SKL_AUX_SET_SIZE(m));
}

/*
 * What the hardware does at a write: transcoders, DPLLs and port buffers
 * follow their enables; pcode answers the memory latency command with
 * levels 0-7 of 2, 4, 10, 15, 20, 30, 45 and 60 us (levels 0-3 from
 * fake_lat0, which a test sets to give level 0 as 0 us).
 */
static uint32_t fake_lat0 = 0x0f0a0402;

static void
fake_hw(uint32_t off, uint32_t val)
{
        static const uint32_t pll[3] = { SKL_LCPLL2_CTL, SKL_WRPLL_CTL1,
            SKL_WRPLL_CTL2 };
        uint32_t *st;

        for (unsigned int t = 0; t < 3; t++) {
                if (off == SKL_TRANS_CONF(t) && (st = fake_reg(off, 1)) !=
                    NULL)
                        *st = (val & SKL_TRANS_CONF_ENABLE) != 0 ?
                            val | SKL_TRANS_CONF_STATE :
                            val & ~SKL_TRANS_CONF_STATE;
        }
        for (unsigned int n = 1; n <= 3; n++) {
                if (off == pll[n - 1] && (st = fake_reg(SKL_DPLL_STATUS,
                    1)) != NULL)
                        *st = (val & SKL_PLL_ENABLE) != 0 ?
                            *st | SKL_DPLL_LOCK(n) : *st & ~SKL_DPLL_LOCK(n);
        }
        for (unsigned int d = 0; d < 5; d++) {
                if (off == SKL_DDI_BUF_CTL(d) && (st = fake_reg(off, 1)) !=
                    NULL)
                        *st = (val & SKL_DDI_BUF_ENABLE) != 0 ?
                            val & ~SKL_DDI_BUF_IDLE : val | SKL_DDI_BUF_IDLE;
        }
        if (off == SKL_MBOX && (val & SKL_MBOX_BUSY) != 0 &&
            (val & 0xff) == SKL_MBOX_READ_MEM_LATENCY) {
                uint32_t *d0 = fake_reg(SKL_MBOX_DATA0, 1);

                if (d0 != NULL)
                        *d0 = *d0 == 0 ? fake_lat0 : 0x3c2d1e14;
                *fake_reg(SKL_MBOX, 1) = 0;
        }
}

static uint32_t
fake_rd(void *arg, uint32_t off)
{
        uint32_t *v;

        (void)arg;
        if (off == SKL_GMBUS2 || off == SKL_GMBUS3)
                return fake_gmbus_rd(off);
        if (off >= SKL_GGTT && off < SKL_GGTT + 4 * FAKE_GGTT_WORDS)
                return fk.ggtt[(off - SKL_GGTT) / 4];
        for (unsigned int p = 0; p < 3; p++) {
                if (off == SKL_PIPE_FRMCNT(p) && (v = fake_reg(off, 1)) != NULL)
                        return (*v)++;
                if (off == SKL_PLANE_SURFLIVE(p, 1))
                        off = SKL_PLANE_SURF(p, 1);
                if (off == SKL_CUR_SURFLIVE(p))
                        off = SKL_CUR_BASE(p);
        }
        return (v = fake_reg(off, 0)) != NULL ? *v : 0;
}

/*
 * The blitter: its ring and status page as the made-up GPU sees them,
 * and what it has run. It runs the ring to the tail at each write of
 * the tail register.
 */
static struct {
        uint32_t        ring[SKL_RING_NPAGES * PAGE / 4];
        uint32_t        status[PAGE / 4];
        uint32_t        gring, gstatus;
        unsigned int    fills, copies, fences, users;
        int             straddled, bad, held, irq;
        int             imr_cpu_ro;     /* CPU writes to its IMR dropped */
        int             lri_ro;         /* and the engine's LRI too */
        uint32_t        last[10];       /* the last blit's DWords */
} fb;

static uint32_t frd(uint32_t);

static void
fake_bcs_run(uint32_t tail)
{
        uint32_t *h = fake_reg(SKL_BCS_HEAD, 1), *ctl = fake_reg(SKL_BCS_CTL,
            1), *start = fake_reg(SKL_BCS_START, 1);
        uint32_t size = sizeof(fb.ring), head;

        if (h == NULL || ctl == NULL || start == NULL ||
            (*ctl & SKL_RING_ENABLE) == 0 || *start != fb.gring)
                return;
        head = *h & SKL_RING_HEAD_MASK;
        while (head != tail && !fb.bad) {
                uint32_t hdr = fb.ring[head / 4], n = 1;

                if (hdr == (SKL_MI_LOAD_REGISTER_IMM | 1u)) {
                        uint32_t reg = fb.ring[(head / 4 + 1) % (size / 4)];
                        uint32_t *r = fake_reg(reg, 1);

                        n = 3;
                        if (r != NULL && !fb.lri_ro)
                                *r = fb.ring[(head / 4 + 2) % (size / 4)];
                } else if (hdr == SKL_MI_USER_INTERRUPT) {
                        uint32_t *iir = fake_reg(SKL_GT0_IIR, 1);

                        fb.users++;
                        if ((frd(SKL_BCS_IMR) & SKL_BCS_USER) == 0 &&
                            iir != NULL)
                                *iir |= SKL_GT0_BCS_USER;
                        if (iir != NULL && (*iir & frd(SKL_GT0_IER) &
                            ~frd(SKL_GT0_IMR) & SKL_GT0_BCS_USER) != 0 &&
                            (frd(SKL_MASTER_INT_CTL) & SKL_MASTER_ENABLE) !=
                            0)
                                fb.irq = 1;
                } else if ((hdr & ~0xffffu) == (SKL_MI_SEMAPHORE_WAIT |
                    SKL_SEM_GGTT)) {
                        uint32_t at = fb.ring[(head / 4 + 2) % (size / 4)];

                        n = (hdr & 0xff) + 2;
                        if (at < fb.gstatus || at >= fb.gstatus + PAGE ||
                            fb.status[(at - fb.gstatus) / 4] !=
                            fb.ring[(head / 4 + 1) % (size / 4)]) {
                                fb.held = 1;    /* parsing stops here */
                                break;
                        }
                } else if (hdr >> 29 == 0 && hdr != SKL_MI_NOOP) {
                        n = (hdr & 0x3f) + 2;
                        if ((hdr >> 23 & 0x3f) != 0x26)
                                fb.bad = 1;
                        else if ((hdr >> 14 & 3) == 1 && head / 4 + 3 <
                            size / 4 && fb.ring[head / 4 + 1] == fb.gstatus) {
                                fb.status[0] = fb.ring[head / 4 + 3];
                                fb.fences++;
                        }
                } else if (hdr >> 29 == 2) {
                        n = (hdr & 0xff) + 2;
                        if ((hdr >> 22 & 0x7f) == 0x50)
                                fb.fills++;
                        else if ((hdr >> 22 & 0x7f) == 0x53)
                                fb.copies++;
                        else
                                fb.bad = 1;
                        for (uint32_t i = 0; i < n && i < 10 &&
                            head / 4 + i < size / 4; i++)
                                fb.last[i] = fb.ring[head / 4 + i];
                } else if (hdr != SKL_MI_NOOP) {
                        fb.bad = 1;
                }
                if (head + n * 4 > size)
                        fb.straddled = 1;
                head = (head + n * 4) % size;
        }
        *h = (*h & ~SKL_RING_HEAD_MASK) | head;
}

static void
fake_sync(void)
{
}

/* The MSI, as the made-up blitter raises it: taken at once, or none. */
static int
fake_irqwait(unsigned int ms)
{
        (void)ms;
        fake_bcs_run(frd(SKL_BCS_TAIL));        /* it runs while we sleep */
        if (!fb.irq)
                return 0;
        fb.irq = 0;
        return 1;
}

static void
fake_wr(void *arg, uint32_t off, uint32_t val)
{
        uint32_t *v;

        (void)arg;
        if (off == SKL_BCS_MI_MODE || off == SKL_BCS_GFX_MODE ||
            off == SKL_MULTIFORCEWAKE) {
                uint32_t m = val >> 16;

                if ((v = fake_reg(off, 1)) == NULL)
                        return;
                *v = (*v & ~m) | (val & m);
                if (off == SKL_BCS_MI_MODE)
                        *v |= SKL_MI_MODE_IDLE;
                if (off == SKL_MULTIFORCEWAKE) {
                        uint32_t fw = *v & 0xffff;

                        if ((v = fake_reg(SKL_GTSP1, 1)) != NULL)
                                *v = fw;        /* granted at once */
                }
                return;
        }
        if (off == SKL_BCS_TAIL) {
                if ((v = fake_reg(off, 1)) != NULL)
                        *v = val;
                fake_bcs_run(val);
                return;
        }
        if (off == SKL_BCS_IMR && fb.imr_cpu_ro)
                return;
        if (off == SKL_GT0_IIR) {               /* a 1 clears */
                if ((v = fake_reg(off, 1)) != NULL)
                        *v &= ~val;
                return;
        }
        if (off == SKL_BCS_RESET_CTRL) {        /* ready when asked */
                uint32_t m = val >> 16;

                if ((v = fake_reg(off, 1)) != NULL) {
                        *v = (*v & ~m) | (val & m);
                        *v = (*v & SKL_RESET_REQUEST) != 0 ?
                            *v | SKL_RESET_READY : *v & ~SKL_RESET_READY;
                }
                return;
        }
        if (off == SKL_GDRST) {                 /* done at once */
                if ((val & SKL_GDRST_BLITTER) != 0) {
                        static const uint32_t gone[] = { SKL_BCS_CTL,
                            SKL_BCS_START, SKL_BCS_HEAD, SKL_BCS_TAIL,
                            SKL_BCS_RESET_CTRL, SKL_BCS_ACTHD };

                        for (size_t i = 0; i < sizeof(gone) /
                            sizeof(gone[0]); i++)
                                if ((v = fake_reg(gone[i], 0)) != NULL)
                                        *v = 0;
                        if ((v = fake_reg(SKL_BCS_IMR, 1)) != NULL)
                                *v = ~0u;
                        fb.held = 0;
                }
                return;
        }
        if (off >= SKL_GMBUS0 && off <= SKL_GMBUS3) {
                fake_gmbus_wr(off, val);
                return;
        }
        for (unsigned int port = 0; port < 4; port++) {
                if (off == SKL_AUX_CTL(port) && (val & SKL_AUX_BUSY) != 0) {
                        fake_aux_wr(port, val);
                        return;
                }
        }
        if (off >= SKL_GGTT && off < SKL_GGTT + 4 * FAKE_GGTT_WORDS)
                fk.ggtt[(off - SKL_GGTT) / 4] = val;
        else if ((v = fake_reg(off, 1)) != NULL)
                *v = val;
        fake_hw(off, val);
}

static void
fake_reset(void)
{
        fk.n = sizeof(fake_regs) / sizeof(fake_regs[0]);
        memcpy(fk.r, fake_regs, sizeof(fake_regs));
        for (uint32_t i = 0; i < FAKE_GGTT_WORDS / 2; i++) {
                fk.ggtt[2 * i] = i << 12 | SKL_PTE_PRESENT;     /* stolen */
                fk.ggtt[2 * i + 1] = 0;
        }
}

static void
tcheck(int ok, const char *what)
{
        printf("%s: %s: %s\n", prog, ok ? "ok" : "FAIL", what);
        failures += !ok;
}

static uint64_t
fake_pte(uint32_t gaddr)
{
        uint32_t i = gaddr / PAGE;

        return (uint64_t)fk.ggtt[2 * i + 1] << 32 | fk.ggtt[2 * i];
}

static void
test_dump(void)
{
        static const char *const want[] = {
                "  PG1      on  (asked by firmware)",
                "  DDI C    off (asked by none)",
                "CD clock 337.5 MHz (select 2), DPLL 0 VCO 8100 MHz",
                "  DPLL 0: enabled, locked, DP link 810 MHz",
                "  DPLL 1: enabled, locked, HDMI, DCO 8640.000 MHz / 16, "
                    "symbol clock 108.000 MHz",
                "  DPLL 2: disabled, unlocked, not programmed here",
                "straps B present, C absent, D absent",
                "  DDI A: buffer disabled, 1 lane(s), clock off",
                "  DDI B: buffer enabled, 4 lane(s), clock DPLL 1",
                "  A: disabled\n",
                "  B: enabled, running; DDI function on, DDI B, HDMI, 8 bpc",
                "    1920x1080, total 2200x1125, hsync 2008-2052, "
                    "vsync 1084-1089",
                "pipe A: source not set, frame 0, cursor off",
                "pipe B: source 1920x1080, frame 1234, cursor off",
                "  plane 1: 1920x1080 at 0,0, RGB 8:8:8:8, X-tiled, "
                    "stride 7680 bytes",
                "    surface 0x100000, offset 0,0",
                "  [71180] 84000400",
        };
        char *text = NULL;
        size_t len = 0;
        FILE *f = open_memstream(&text, &len);
        int before = failures;

        if (f == NULL)
                die("cannot make a memory stream");
        skl_dump(f, fake_rd, NULL, 1);
        fclose(f);
        for (size_t i = 0; i < sizeof(want) / sizeof(want[0]); i++)
                tcheck(strstr(text, want[i]) != NULL, want[i]);
        if (failures != before)
                fputs(text, stdout);
        free(text);
}

static void
test_display(void)
{
        struct skl_io io = { fake_rd, fake_wr, NULL };
        struct skl_disp d;
        struct pci_ioreg show[SKL_CONS_NSHOW];
        const char *why = "";
        uint64_t *pages;
        size_t np;
        uint32_t got, want;
        unsigned int dco, div;
        int ok;

        tcheck(skl_hdmi_khz(0x80000168, 0x4a5, &dco, &div) == 108000 &&
            dco == 8640000 && div == 16, "HDMI DPLL: 108 MHz from the NUC's "
            "CFGCR1 and CFGCR2");

        fake_reset();
        ok = skl_disp_find(&d, &io, &why) == 0;
        tcheck(ok && d.sd_pipe == 1 && d.sd_width == 1920 &&
            d.sd_height == 1080 && d.sd_pitch == 7680 &&
            d.sd_fbpages == 2025, "display: pipe B found, 1920x1080");
        if (!ok)
                return;
        tcheck(d.sd_cbuf == ((445u << 16) | 414) && d.sd_cwm0 ==
            (SKL_WM_ENABLE | (1u << 14) | 5), "cursor: the 32 blocks below "
            "plane 1's, and its level 0 watermark");
        fake_wr(NULL, SKL_BUF_CFG(1, 1), 445u << 16);
        tcheck(skl_disp_find(&d, &io, &why) == 0 &&
            d.sd_cbuf == ((477u << 16) | 446), "cursor: or the 32 above");
        fake_wr(NULL, SKL_PLANE_CTL(0, 2), SKL_PLANE_ENABLE);
        fake_wr(NULL, SKL_BUF_CFG(0, 2), (460u << 16) | 450);
        tcheck(skl_disp_find(&d, &io, &why) == -1,
            "cursor: no room, plane 1 at the bottom and the blocks above "
            "in use");
        fake_reset();
        if (skl_disp_find(&d, &io, &why) != 0)
                return;
        tcheck(skl_disp_layout(&d, 16u << 20, 4ull << 30, &why) == -1,
            "layout: no room in a 16 MB aperture");
        ok = skl_disp_layout(&d, 256u << 20, 4ull << 30, &why) == 0;
        tcheck(ok && d.sd_base == 0xe400000 && d.sd_buf[1] == 0xed00000 &&
            d.sd_buf[2] == 0xf600000 && d.sd_cursor == 0xff00000 &&
            d.sd_npte == 6928, "layout: three 9 MB slots and a cursor at "
            "the aperture's top");
        if (!ok)
                return;

        np = skl_disp_npages(&d);
        if ((pages = calloc(np, sizeof(uint64_t))) == NULL)
                die("no memory");
        for (size_t k = 0; k < np; k++)
                pages[k] = 0x100000000ull + k * PAGE;
        ok = skl_ggtt_map(&d, pages, np) == 0;
        tcheck(ok && fake_pte(d.sd_buf[0]) == (pages[0] | 1) &&
            fake_pte(d.sd_buf[1] + 7 * PAGE) == (pages[2025 + 7] | 1) &&
            fake_pte(d.sd_buf[0] + 2025 * PAGE) == (pages[np - 1] | 1) &&
            fake_pte(d.sd_buf[2] + 2024 * PAGE) == (pages[3 * 2025 - 1] |
            1) && fake_pte(d.sd_cursor + 3 * PAGE) == (pages[3 * 2025 + 3] |
            1) && fake_pte(d.sd_cursor + 4 * PAGE) == (pages[np - 1] | 1),
            "GTT: buffers, cursor, and the scratch page past each");
        tcheck(ok && d.sd_ring == 0xff06000 && d.sd_status == 0xff0a000 &&
            fake_pte(d.sd_ring) == (pages[3 * 2025 + 4] | 1) &&
            fake_pte(d.sd_ring + 3 * PAGE) == (pages[3 * 2025 + 7] | 1) &&
            fake_pte(d.sd_status) == (pages[3 * 2025 + 8] | 1) &&
            fake_pte(d.sd_status + PAGE) == (pages[np - 1] | 1) &&
            np == 3 * 2025 + 10, "GTT: the blitter's ring and status page "
            "in the cursor's slot");

        ok = skl_disp_take(&d) == 0;
        tcheck(ok && fake_rd(NULL, SKL_PLANE_CTL(1, 1)) == (SKL_PLANE_ENABLE |
            SKL_PLANE_XRGB8888) && fake_rd(NULL, SKL_PLANE_STRIDE(1, 1)) ==
            120 && fake_rd(NULL, SKL_PLANE_SIZE(1, 1)) == ((1079u << 16) |
            1919) && fake_rd(NULL, SKL_PLANE_SURF(1, 1)) == d.sd_buf[0] &&
            fake_rd(NULL, SKL_CUR_CTL(1)) == 0 && fake_rd(NULL,
            SKL_BUF_CFG(1, 0)) == d.sd_cbuf && fake_rd(NULL, SKL_WM(1, 0,
            0)) == d.sd_cwm0 && fake_rd(NULL, SKL_WM(1, 0, 1)) == 0,
            "take: linear 8:8:8:8 on buffer 0, the cursor off, with its "
            "display buffer and watermark");
        skl_flip(&d, 1);
        tcheck(skl_flip_wait(&d, 10) == 0 &&
            fake_rd(NULL, SKL_PLANE_SURF(1, 1)) == 0xed00000,
            "flip: to buffer 1");
        skl_cursor_show(&d, 1);
        skl_cursor_move(&d, -5, -7);
        tcheck(fake_rd(NULL, SKL_CUR_POS(1)) == 0x80078005 &&
            fake_rd(NULL, SKL_CUR_CTL(1)) == SKL_CUR_MODE_ARGB64 &&
            fake_rd(NULL, SKL_CUR_BASE(1)) == d.sd_cursor,
            "cursor: on, at (-5, -7)");
        skl_cursor_move(&d, -100, 5000);
        tcheck(fake_rd(NULL, SKL_CUR_POS(1)) == 0x0437803f,
            "cursor: kept a pixel on the pipe");
        skl_cons_show(&d, SKL_CONS_BUF, show);
        tcheck(show[0].pr_offset == SKL_PLANE_CTL(1, 1) &&
            show[0].pr_value == d.sd_ctl && show[5].pr_offset ==
            SKL_CUR_CTL(1) && show[5].pr_value == 0 &&
            show[7].pr_offset == SKL_PLANE_SURF(1, 1) &&
            show[7].pr_value == 0xf600000 && show[7].pr_mask == 0xffffffffU,
            "console: shown by the plane's writes, the surface last");
        tcheck(skl_disp_restore(&d) == 0 &&
            skl_disp_check(&d, &got, &want) == 0,
            "restore: the plane, the cursor and the GTT as found");
        skl_disp_free(&d);
        free(pages);
}

/* Whether mode m has these timings: h and v as display, sync, total. */
static int
mode_is(const struct skl_mode *m, unsigned int khz, const unsigned int h[4],
    const unsigned int v[4])
{
        return m->sm_khz == khz && m->sm_hdisp == h[0] && m->sm_hss == h[1] &&
            m->sm_hse == h[2] && m->sm_htot == h[3] && m->sm_vdisp == v[0] &&
            m->sm_vss == v[1] && m->sm_vse == v[2] && m->sm_vtot == v[3] &&
            m->sm_hpos && m->sm_vpos && !m->sm_interlaced;
}

static void
test_edid(void)
{
        static const unsigned int h0[4] = { 1280, 1328, 1440, 1688 };
        static const unsigned int v0[4] = { 1024, 1025, 1028, 1066 };
        static const unsigned int h1[4] = { 1920, 2008, 2052, 2200 };
        static const unsigned int v1[4] = { 1080, 1084, 1089, 1125 };
        struct skl_io io = { fake_rd, fake_wr, NULL };
        uint8_t b[2 * SKL_EDID_BLOCK], dpcd[16];
        struct skl_edid e;
        const char *why = "";
        time_t t0;
        FILE *f;
        int ok;

        fake_reset();
        memset(&fd, 0, sizeof(fd));
        fake_edid_make();
        fake_wr(NULL, SKL_SFUSE_STRAP, SKL_STRAP_PORT_B | SKL_STRAP_PORT_C);

        ok = skl_gmbus_edid_read(&io, SKL_GMBUS_PIN_DDIB, 0, b, &why) == 0 &&
            skl_gmbus_edid_read(&io, SKL_GMBUS_PIN_DDIB, 1,
            b + SKL_EDID_BLOCK, &why) == 0;
        tcheck(ok && memcmp(b, fd.edid, sizeof(b)) == 0 && !fd.gm_inuse &&
            fd.gm_pin == 0, "GMBUS: both blocks from DDI B's pins, the bus "
            "given back");
        why = "";
        tcheck(skl_gmbus_edid_read(&io, SKL_GMBUS_PIN_DDIC, 0, b, &why) ==
            -1 && strstr(why, "acknowledge") != NULL && !fd.gm_inuse &&
            !fd.gm_nak, "GMBUS: no acknowledge on DDI C's, the bus reset and "
            "given back");
        tcheck(skl_gmbus_edid_read(&io, SKL_GMBUS_PIN_DDIB, 2, b, &why) ==
            -1, "GMBUS: no block 2, with no segment pointer");
        fd.gm_inuse = 1;
        tcheck(skl_gmbus_edid_read(&io, SKL_GMBUS_PIN_DDIB, 0, b, &why) ==
            -1 && strstr(why, "in use") != NULL, "GMBUS: left alone while "
            "in use");
        fd.gm_inuse = 0;
        fd.gm_hang = 1;
        t0 = time(NULL);
        tcheck(skl_gmbus_edid_read(&io, SKL_GMBUS_PIN_DDIB, 0, b, &why) ==
            -1 && strstr(why, "timed out") != NULL && strstr(why, "GMBUS2") !=
            NULL && time(NULL) - t0 <= 2 && !fd.gm_inuse,
            "GMBUS: never ready, given up within its time, the bus given back");
        fd.gm_hang = 0;

        ok = skl_dpcd_read(&io, 2, 0, dpcd, sizeof(dpcd), &why) == 0;
        tcheck(ok && dpcd[0] == 0x12 && dpcd[1] == 0x14 && dpcd[2] == 0x84,
            "AUX: DDI C's DPCD");
        tcheck(skl_dpcd_read(&io, 1, 0, dpcd, 1, &why) == -1 &&
            strstr(why, "no reply") != NULL, "AUX: no receiver on DDI B");
        memset(b, 0, sizeof(b));
        ok = skl_aux_edid_read(&io, 2, 0, b, &why) == 0 &&
            skl_aux_edid_read(&io, 2, 1, b + SKL_EDID_BLOCK, &why) == 0;
        tcheck(ok && memcmp(b, fd.edid, sizeof(b)) == 0 && fd.aux_deferred,
            "AUX: both blocks by I2C over AUX, after a DEFER");
        tcheck(skl_aux_edid_read(&io, 2, 2, b, &why) == -1 &&
            fd.aux_seg == 1, "AUX: block 2 asked of segment 1");
        fd.aux_seg = 0;

        ok = skl_edid_parse(fd.edid, sizeof(fd.edid), &e, &why) == 0;
        tcheck(ok && strcmp(e.se_vendor, "SSL") == 0 && e.se_product ==
            0x1234 && e.se_serial == 42 && e.se_week == 10 && e.se_year ==
            2026 && e.se_version == 1 && e.se_revision == 4 && e.se_digital &&
            e.se_hcm == 34 && strcmp(e.se_name, "BELKA TEST") == 0,
            "EDID: vendor, product, serial, date, size and name");
        tcheck(ok && e.se_range && e.se_vmin == 50 && e.se_vmax == 75 &&
            e.se_hmin == 30 && e.se_hmax == 82 && e.se_maxmhz == 140 &&
            e.se_nexts == 1 && e.se_nread == 1 && e.se_cta && e.se_hdmi,
            "EDID: range limits, and a CTA-861 extension with HDMI's block");
        tcheck(ok && e.se_nmodes == 2 && e.se_nbase == 1 &&
            mode_is(&e.se_modes[0], 108000, h0, v0) &&
            skl_mode_mhz(&e.se_modes[0]) == 60020,
            "EDID: 1280x1024 at 60.020 Hz preferred, the NUC's timings");
        tcheck(ok && e.se_nmodes == 2 &&
            mode_is(&e.se_modes[1], 148500, h1, v1) &&
            skl_mode_mhz(&e.se_modes[1]) == 60000,
            "EDID: 1920x1080 at 60 Hz from the extension");

        memcpy(b, fd.edid, sizeof(b));
        b[SKL_EDID_BLOCK + 20] ^= 1;
        tcheck(skl_edid_parse(b, sizeof(b), &e, &why) == 0 &&
            e.se_badext == 1 && !e.se_cta && e.se_nmodes == 1,
            "EDID: an extension with a bad checksum skipped");
        b[20] ^= 1;
        tcheck(skl_edid_parse(b, sizeof(b), &e, &why) == -1 &&
            strstr(why, "checksum") != NULL, "EDID: a bad base checksum");
        b[0] = 1;
        tcheck(skl_edid_parse(b, sizeof(b), &e, &why) == -1 &&
            strstr(why, "header") != NULL, "EDID: no header");

        fd.aux_deferred = 0;
        f = fopen("/dev/null", "w");
        tcheck(f != NULL && edids(f, &io, 1) == 2, "-e: DDI B's EDID over "
            "GMBUS and DDI C's over AUX");
        if (f != NULL)
                fclose(f);
}

static uint32_t
frd(uint32_t off)
{
        return fake_rd(NULL, off);
}

static void
test_mode(void)
{
        static const unsigned int clocks[] = { 25175, 27000, 65000, 74250,
            108000, 148500, 206000, 241500, 297000 };
        struct skl_io io = { fake_rd, fake_wr, NULL };
        struct skl_mode list[SKL_EDID_MODES + SKL_EDID_VICS + 1], m;
        struct skl_disp d;
        const char *why = "";
        uint32_t c1, c2, got, want, fwplane;
        unsigned int n = 0, dco, div, lat[8];
        int i, ok = 1;

        tcheck(skl_hdmi_dpll(108000, &c1, &c2, &why) == 0 &&
            c1 == 0x80000168 && c2 == 0x4a5, "HDMI DPLL: 108 MHz set as "
            "the NUC's firmware set it");
        tcheck(skl_hdmi_dpll(206000, &c1, &c2, &why) == 0 &&
            SKL_CFGCR1_INT(c1) == 343 && c2 == 0x2a7,
            "HDMI DPLL: 206 MHz from 8240 MHz near 8400, divided by 8");
        for (size_t k = 0; k < sizeof(clocks) / sizeof(clocks[0]); k++) {
                unsigned int khz;

                if (skl_hdmi_dpll(clocks[k], &c1, &c2, &why) != 0) {
                        ok = 0;
                        continue;
                }
                khz = skl_hdmi_khz(c1, c2, &dco, &div);
                ok &= khz + 1 >= clocks[k] && khz <= clocks[k] + 1;
                ok &= ((c2 & SKL_CFGCR2_QMODE) == 0 ||
                    SKL_CFGCR2_KDIV(c2) == 1);  /* Q only with K 2 */
        }
        tcheck(ok, "HDMI DPLL: 25.175 to 297 MHz, each read back within "
            "1 kHz");
        tcheck(skl_vic_mode(16, &m) == 0 && m.sm_htot == 2200 &&
            m.sm_vtot == 1125 && skl_mode_mhz(&m) == 60000 &&
            skl_vic_mode(200, &m) == -1, "CTA-861: code 16 is 1080p60");
        tcheck(skl_wm0_blocks(2, 108000, 4) == 2 &&
            skl_wm0_blocks(10, 206000, 4) == 17, "watermark: level 0 by "
            "method 1");

        fake_reset();
        memset(&fd, 0, sizeof(fd));
        fake_edid_make();
        fwplane = frd(SKL_PLANE_CTL(1, 1));
        if (skl_disp_find(&d, &io, &why) != 0) {
                tcheck(0, why);
                return;
        }
        fake_lat0 = 0x0f0a0400;
        tcheck(skl_pcode_latency(&io, lat) == 0 && lat[0] == 2 &&
            lat[1] == 6 && lat[3] == 17 && lat[7] == 62,
            "latency: level 0 of 0 us gets 2 us added to each level");
        fake_lat0 = 0x0f0a0402;
        /* The firmware's mode through a 1:1 pipe scaler, as GOP may. */
        *fake_reg(SKL_PS_CTRL(1, 0), 1) = SKL_PS_ENABLE;
        *fake_reg(SKL_PS_WIN_SZ(1, 0), 1) = 1920u << 16 | 1080;
        i = choose_mode(&d, "best", list, &n, &why);
        tcheck(i >= 0 && list[i].sm_src == 'P' && list[i].sm_hdisp == 1280 &&
            list[i].sm_vdisp == 1024, "modes: the preferred, 1280x1024, "
            "the best");
        tcheck(n == 4 && list[0].sm_src == 'F' && list[0].sm_hdisp == 1920 &&
            list[3].sm_src == 'V' && list[3].sm_vic == 4,
            "modes: the one found, two detailed, and code 4 (16 a "
            "duplicate)");
        i = skl_mode_pick(list, n, 1920, 1080, 0, 300000);
        tcheck(i == 2 && list[i].sm_khz == 148500, "modes: 1920x1080, "
            "the faster of two");
        tcheck(skl_mode_pick(list, n, 1280, 720, 60, 300000) == 3 &&
            skl_mode_pick(list, n, 800, 600, 0, 300000) == -1 &&
            skl_mode_pick(list, n, 0, 0, 0, 100000) == 3,
            "modes: 1280x720@60; no 800x600; best under 100 MHz");
        {
                struct skl_mode big;
                const char *no = "";

                ok = skl_vic_mode(97, &big) == 0 && big.sm_khz == 594000;
                tcheck(ok && skl_out_fits(&d, &list[2], &no) &&
                    !skl_out_fits(&d, &big, &no) && strstr(no, "clock") !=
                    NULL, "modes: 1080p60 can be set, 2160p60's clock is "
                    "beyond HDMI's");
        }

        m = list[1];
        ok = skl_out_set(&d, &m, &why) == 0;
        tcheck(ok, ok ? "modeset: 1280x1024 on DDI B, DPLL 1" : why);
        tcheck(frd(SKL_PS_CTRL(1, 0)) == 0 && frd(SKL_PS_WIN_SZ(1, 0)) == 0,
            "modeset: the firmware's pipe scaler off");
        tcheck(frd(SKL_TRANS_HTOTAL(1)) == (1687u << 16 | 1279) &&
            frd(SKL_TRANS_HSYNC(1)) == (1439u << 16 | 1327) &&
            frd(SKL_TRANS_VTOTAL(1)) == (1065u << 16 | 1023) &&
            frd(SKL_TRANS_VSYNC(1)) == (1027u << 16 | 1024) &&
            frd(SKL_PIPE_SRCSZ(1)) == (1279u << 16 | 1023) &&
            d.sd_width == 1280 && d.sd_height == 1024 &&
            d.sd_pitch == 5120, "modeset: timings and source size");
        tcheck(frd(SKL_DPLL_CFGCR1(1)) == 0x80000168 &&
            frd(SKL_DPLL_CFGCR2(1)) == 0x4a5 &&
            (frd(SKL_DPLL_STATUS) & SKL_DPLL_LOCK(1)) != 0 &&
            SKL_DDI_CLK_SEL(frd(SKL_DPLL_CTRL2), 1) == 1 &&
            (frd(SKL_DPLL_CTRL2) & SKL_DDI_CLK_OFF(1)) == 0,
            "modeset: DPLL 1 locked, DDI B clocked from it");
        tcheck((frd(SKL_TRANS_CONF(1)) & SKL_TRANS_CONF_STATE) != 0 &&
            (frd(SKL_TRANS_DDI_FUNC_CTL(1)) & (SKL_DDI_FUNC_ENABLE |
            SKL_DDI_FUNC_HS_HIGH | SKL_DDI_FUNC_VS_HIGH)) ==
            (SKL_DDI_FUNC_ENABLE | SKL_DDI_FUNC_HS_HIGH |
            SKL_DDI_FUNC_VS_HIGH) && SKL_DDI_FUNC_PORT(
            frd(SKL_TRANS_DDI_FUNC_CTL(1))) == 1 &&
            (frd(SKL_DDI_BUF_CTL(1)) & SKL_DDI_BUF_ENABLE) != 0 &&
            (frd(SKL_PLANE_CTL(1, 1)) & SKL_PLANE_ENABLE) == 0,
            "modeset: transcoder B running, +syncs, DDI B on, plane off");
        tcheck(frd(SKL_BUF_CFG(1, 1)) == 859u << 16 &&
            d.sd_cbuf == (891u << 16 | 860) &&
            frd(SKL_WM(1, 1, 0)) == (SKL_WM_ENABLE | 1u << 14 | 5) &&
            d.sd_cwm0 == frd(SKL_WM(1, 1, 0)) &&
            frd(SKL_WM(1, 1, 1)) == 0 &&
            frd(SKL_WM_LINETIME(1)) == 126 && d.sd_out.so_latency == 2,
            "modeset: buffer 0-859 and 860-891, watermark 5 (the "
            "firmware's), line time 126");
        tcheck(skl_out_restore(&d) == 0 &&
            skl_out_check(&d, &got, &want) == 0 &&
            frd(SKL_PLANE_CTL(1, 1)) == fwplane &&
            frd(SKL_BUF_CFG(1, 1)) == (891u << 16 | 446) &&
            frd(SKL_PS_CTRL(1, 0)) == SKL_PS_ENABLE &&
            frd(SKL_PS_WIN_SZ(1, 0)) == (1920u << 16 | 1080),
            "modeset: the mode found back, plane 1 and the scaler as "
            "they were");

        m.sm_khz = 400000;
        if (skl_out_save(&d, &why) == 0) {
                ok = skl_out_set(&d, &m, &why) == -1 &&
                    strstr(why, "beyond") != NULL;
                tcheck(ok, "modeset: a clock past the port's refused");
        }
        fake_wr(NULL, SKL_DPLL_CTRL2, (frd(SKL_DPLL_CTRL2) &
            ~SKL_DDI_SEL_MASK(2)) | SKL_DDI_SEL_OVERRIDE(2) |
            SKL_DDI_SEL(2, 1));
        tcheck(skl_out_save(&d, &why) == -1 && strstr(why, "shares") !=
            NULL, "modeset: refused, DDI C on the same DPLL");
        fake_reset();
        fake_wr(NULL, SKL_TRANS_CONF(0), SKL_TRANS_CONF_ENABLE);
        tcheck(skl_out_save(&d, &why) == -1 && strstr(why, "another "
            "transcoder") != NULL, "modeset: refused, another pipe on");
        fake_reset();
}

/*
 * The blitter's ring on the made-up GPU: started, a fill, a fence and a
 * copy as Volume 2a lays them out, the ring round several times with no
 * command across its end, stopped as found; and two refusals.
 */
static void
test_bcs(void)
{
        static const uint32_t fill[7] = { 0x54300005, 0x03f01400, 0x00320064,
            0x0096012c, 0x200000, 0, 0xffc00000 };
        static const uint32_t copy[10] = { 0x54f00008, 0x03cc1400,
            0x012c0190, 0x01900258, 0x200000, 0, 0x0014000a, 0x2000,
            0x300000, 0 };
        struct skl_io io = { fake_rd, fake_wr, NULL };
        struct skl_disp d;
        struct skl_bcs b;
        const char *why = "";
        uint32_t seq = 0, got, want;
        int ok;

        fake_reset();
        memset(&fb, 0, sizeof(fb));
        memset(&d, 0, sizeof(d));
        memset(&b, 0, sizeof(b));
        d.sd_io = io;
        fb.gring = 0xff06000;
        fb.gstatus = 0xff0a000;
        *fake_reg(SKL_BCS_START, 1) = 0x5000;   /* as found: off */
        *fake_reg(SKL_BCS_HEAD, 1) = 0x40;
        *fake_reg(SKL_BCS_TAIL, 1) = 0x40;
        b.b_ring = fb.ring;
        b.b_status = fb.status;
        b.b_sync = fake_sync;
        b.b_gring = fb.gring;
        b.b_gstatus = fb.gstatus;
        b.b_size = sizeof(fb.ring);
        fb.status[0] = 77;

        ok = skl_bcs_start(&d, &b, &why) == 0;
        tcheck(ok && frd(SKL_BCS_CTL) == (3u << 12 | SKL_RING_ENABLE) &&
            frd(SKL_BCS_START) == fb.gring && frd(SKL_BCS_HEAD) == 0 &&
            b.b_woken && (frd(SKL_GTSP1) & 1) != 0 && fb.status[0] == 0,
            ok ? "blitter: the ring started, 4 pages, the GT woken" : why);
        if (!ok)
                return;
        tcheck(skl_bcs_fill(&d, &b, 0x200000, 5120, 100, 50, 200, 100,
            0xffc00000u) == 0 && fb.fills == 1 &&
            memcmp(fb.last, fill, sizeof(fill)) == 0,
            "blitter: XY_COLOR_BLT as Volume 2a lays it out");
        tcheck(skl_bcs_fence(&d, &b, &seq) == 0 && seq == 1 &&
            skl_bcs_wait(&d, &b, seq, 10) == 0 && fb.status[0] == 1 &&
            fb.fences == 1 && (frd(SKL_BCS_TAIL) & 7) == 0,
            "blitter: a fence, MI_FLUSH_DW writing 1, the tail on a QWord");
        tcheck(skl_bcs_copy(&d, &b, 0x200000, 5120, 400, 300, 0x300000,
            8192, 10, 20, 200, 100) == 0 && fb.copies == 1 &&
            memcmp(fb.last, copy, sizeof(copy)) == 0,
            "blitter: XY_SRC_COPY_BLT as Volume 2a lays it out");
        ok = 1;
        for (int i = 0; i < 2000 && ok; i++)
                ok = skl_bcs_fill(&d, &b, 0x200000, 5120, i % 1280, 1000, 1,
                    1, (uint32_t)i) == 0;
        tcheck(ok && skl_bcs_fence(&d, &b, &seq) == 0 && seq == 2 &&
            skl_bcs_wait(&d, &b, seq, 10) == 0 && fb.fills == 2001 &&
            !fb.straddled && !fb.bad && frd(SKL_BCS_HEAD) == b.b_tail,
            "blitter: 2000 fills, the ring round 3 times, none across "
            "its end");
        tcheck(skl_bcs_stop(&d, &b) == 0 && !b.b_on &&
            skl_bcs_check(&d, &b, &got, &want) == 0 &&
            (frd(SKL_BCS_MI_MODE) & SKL_MI_MODE_STOP) == 0 &&
            (frd(SKL_GTSP1) & 1) == 0,
            "blitter: stopped, its ring as found, the wake released");

        /* Again, by interrupt: a fence, a hold let go, a hang reset. */
        *fake_reg(SKL_GT0_IMR, 1) = ~0u;
        *fake_reg(SKL_BCS_IMR, 1) = ~0u;
        b.b_irqwait = fake_irqwait;
        ok = skl_bcs_start(&d, &b, &why) == 0;
        tcheck(ok && (frd(SKL_MASTER_INT_CTL) & SKL_MASTER_ENABLE) != 0 &&
            (frd(SKL_GT0_IER) & SKL_GT0_BCS_USER) != 0 &&
            (frd(SKL_GT0_IMR) & SKL_GT0_BCS_USER) == 0 &&
            frd(SKL_BCS_IMR) == ~SKL_BCS_USER, ok ? "blitter: its user "
            "interrupt let through to the MSI" : why);
        if (!ok)
                return;
        fb.users = 0;
        tcheck(skl_bcs_fence(&d, &b, &seq) == 0 && fb.users == 1 &&
            skl_bcs_wait(&d, &b, seq, 50) == 0,
            "blitter: a fence, and MI_USER_INTERRUPT after it");
        *fake_reg(SKL_GT0_IIR, 1) = 0;
        b.b_nirq = 0;
        fb.status[16] = 0;
        ok = skl_bcs_hold(&d, &b, fb.gstatus + 64, 1) == 0 &&
            skl_bcs_fence(&d, &b, &seq) == 0 && fb.held &&
            skl_bcs_wait(&d, &b, seq, 5) == -1 && b.b_nirq == 0;
        fb.status[16] = 1;              /* the engine finds it at its poll */
        fb.held = 0;
        tcheck(ok && skl_bcs_wait(&d, &b, seq, 50) == 0 && b.b_nirq == 1 &&
            (frd(SKL_GT0_IIR) & SKL_GT0_BCS_USER) == 0,
            "blitter: held by MI_SEMAPHORE_WAIT till the word is 1, then "
            "woken by its interrupt, acknowledged");
        ok = skl_bcs_hold(&d, &b, fb.gstatus + 64, 2) == 0 &&
            skl_bcs_fence(&d, &b, &seq) == 0 &&
            skl_bcs_wait(&d, &b, seq, 5) == -1 && skl_bcs_hung(&d, &b);
        tcheck(ok && skl_bcs_reset(&d, &b, &why) == 0 && b.b_resets == 1 &&
            skl_bcs_done(&b) == seq && frd(SKL_BCS_START) == fb.gring &&
            (frd(SKL_BCS_CTL) & SKL_RING_ENABLE) != 0 &&
            frd(SKL_BCS_IMR) == ~SKL_BCS_USER && !fb.held,
            "blitter: a hang found, the engine reset by GDRST, the ring "
            "set up again");
        tcheck(skl_bcs_fence(&d, &b, &seq) == 0 &&
            skl_bcs_wait(&d, &b, seq, 50) == 0 && !skl_bcs_hung(&d, &b),
            "blitter: a fence passed after the reset");
        tcheck(skl_bcs_stop(&d, &b) == 0 &&
            skl_bcs_check(&d, &b, &got, &want) == 0 &&
            (frd(SKL_MASTER_INT_CTL) & SKL_MASTER_ENABLE) == 0 &&
            frd(SKL_BCS_IMR) == ~0u, "blitter: stopped, the interrupt "
            "registers as found");
        b.b_irqwait = NULL;

        /* As the NUC: the CPU's write to the engine's IMR dropped. */
        fb.imr_cpu_ro = 1;
        b.b_irqwait = fake_irqwait;
        fb.users = 0;
        *fake_reg(SKL_GT0_IIR, 1) = 0;
        ok = skl_bcs_start(&d, &b, &why) == 0;
        tcheck(ok && b.b_imr_by == SKL_IMR_BY_ENGINE &&
            b.b_irqwait != NULL && frd(SKL_BCS_IMR) == ~SKL_BCS_USER &&
            skl_bcs_fence(&d, &b, &seq) == 0 &&
            skl_bcs_wait(&d, &b, seq, 50) == 0 &&
            (frd(SKL_GT0_IIR) & SKL_GT0_BCS_USER) != 0,
            "blitter: its IMR set by MI_LOAD_REGISTER_IMM when the CPU's "
            "write is dropped, and the interrupt raised");
        tcheck(skl_bcs_stop(&d, &b) == 0 &&
            skl_bcs_check(&d, &b, &got, &want) == 0,
            "blitter: stopped, its IMR put back by MI_LOAD_REGISTER_IMM");
        fb.lri_ro = 1;
        b.b_irqwait = fake_irqwait;
        ok = skl_bcs_start(&d, &b, &why) == 0;
        tcheck(ok && b.b_imr_by == SKL_IMR_BY_NONE && b.b_irqwait == NULL &&
            skl_bcs_fence(&d, &b, &seq) == 0 &&
            skl_bcs_wait(&d, &b, seq, 50) == 0,
            "blitter: its IMR set by neither, fences polled");
        tcheck(skl_bcs_stop(&d, &b) == 0 &&
            skl_bcs_check(&d, &b, &got, &want) == 0 &&
            (frd(SKL_MASTER_INT_CTL) & SKL_MASTER_ENABLE) == 0,
            "blitter: stopped, the GT's interrupt registers as found");
        fb.imr_cpu_ro = fb.lri_ro = 0;
        b.b_irqwait = NULL;

        *fake_reg(SKL_BCS_GFX_MODE, 1) = SKL_GFX_MODE_EXECLIST;
        tcheck(skl_bcs_start(&d, &b, &why) == -1 && strstr(why, "execlist")
            != NULL, "blitter: refused in execlist mode");
        *fake_reg(SKL_BCS_GFX_MODE, 1) = 0;
        *fake_reg(SKL_BCS_CTL, 1) = SKL_RING_ENABLE;
        tcheck(skl_bcs_start(&d, &b, &why) == -1 && strstr(why, "in use")
            != NULL, "blitter: refused with its ring found enabled");
}

static int
self_test(void)
{
        if ((fk.ggtt = calloc(FAKE_GGTT_WORDS, sizeof(uint32_t))) == NULL)
                die("no memory");
        fake_reset();
        test_dump();
        test_display();
        test_edid();
        test_mode();
        test_bcs();
        free(fk.ggtt);
        printf("%s: test: %d failures\n", prog, failures);
        return failures;
}

/* --- The display service (-S; with -F on the made-up GPU). --- */

static const char *sockpath = DSP_SOCKET;
static const char *sockgroup;
static struct skl_host host;

/* The output's name and size, from its port and monitor. */
static void
host_name(struct skl_host *h)
{
        snprintf(h->h_name, sizeof(h->h_name), "DDI-%s%s%s",
            skl_ddi_name(h->h_d->sd_out.so_ddi), have_edid &&
            edid_found.se_name[0] != '\0' ? ": " : "",
            have_edid ? edid_found.se_name : "");
        h->h_mmw = have_edid ? edid_found.se_hcm * 10 : 0;
        h->h_mmh = have_edid ? edid_found.se_vcm * 10 : 0;
}

/*
 * The modes to offer: those of the list -m chooses from that the
 * output can be set to (skl_out_fits), the mode found always among
 * them. The current one is the mode found, or -m's; the preferred one
 * is the monitor's if it can be set, else the one "best" picks.
 */
static int
host_modes(struct skl_host *h, const char **why)
{
        int i = choose_mode(h->h_d, modespec != NULL ? modespec : "best",
            h->h_modes, &h->h_nmodes, why);
        unsigned int n = 0;
        const char *no;

        if (modespec != NULL && i < 0)
                return -1;
        h->h_cur = -1;
        for (unsigned int k = 0; k < h->h_nmodes; k++) {
                const struct skl_mode m = h->h_modes[k];

                if (m.sm_src != 'F' && !skl_out_fits(h->h_d, &m, &no))
                        continue;
                if ((modespec != NULL ? (int)k == i : m.sm_src == 'F') &&
                    h->h_cur < 0)
                        h->h_cur = (int)n;
                h->h_modes[n++] = m;
        }
        h->h_nmodes = n;
        h->h_pref = skl_mode_pick(h->h_modes, n, 0, 0, 0,
            skl_out_maxkhz(h->h_d));
        if (h->h_pref < 0)
                h->h_pref = h->h_cur;
        host_name(h);
        if (h->h_cur < 0) {
                *why = "the mode found is not among the output's";
                return -1;
        }
        return 0;
}

/* The real GPU's: */

static void
real_pet(struct skl_host *h)
{
        (void)h;
        pet();
}

/*
 * The display taken on the console's buffer, lent to the console: in
 * the mode modewant names (NULL: as found, or -m's). 0, or -1 with *why.
 */
static int
display_up(const char **why)
{
        if (prepare(why) != 0)
                return -1;
        for (unsigned int b = 0; b < SKL_NBUF; b++)
                fill(b, 0, 0, s.d.sd_width, s.d.sd_height, 0);
        memset((void *)(uintptr_t)(s.ap + s.d.sd_cursor), 0,
            (size_t)SKL_CUR_PAGES * PAGE);
        ap_sync();
        s.taken = 1;
        if (skl_disp_take(&s.d) != 0) {
                *why = "the display did not take skld's buffer";
                return -1;
        }
        skl_flip(&s.d, SKL_CONS_BUF);
        if (skl_flip_wait(&s.d, 200) != 0) {
                *why = "the display did not take the console's buffer";
                return -1;
        }
        if (cons_lend(0) != 0)
                fprintf(stderr, "%s: the console keeps its display: %s\n",
                    prog, strerror(errno));
        say_display();
        return 0;
}

/* The display as found, skld's pages freed. */
static void
display_down(void)
{
        (void)cons_reclaim();
        if (s.taken && skl_disp_restore(&s.d) != 0) {
                s.restored = 0;
                fprintf(stderr, "%s: the display did not take the "
                    "firmware's surface back\n", prog);
        }
        s.taken = 0;
        (void)restore_mode();
        skl_ggtt_unmap(&s.d);
        skl_disp_free(&s.d);
        if (s.store != NULL)
                gfx_dma_free(s.gd, s.store);
        s.store = NULL;
}

static int
real_setmode(struct skl_host *h, unsigned int i, const char **why)
{
        const struct skl_mode *old = modewant;
        const char *oldspec = modespec;

        display_down();
        /* The mode found is set by leaving it. */
        modewant = h->h_modes[i].sm_src == 'F' ? NULL : &h->h_modes[i];
        if (modewant == NULL)
                modespec = NULL;
        if (display_up(why) == 0)
                return 0;
        display_down();
        modewant = old;
        modespec = oldspec;
        if (display_up(&(const char *){ "" }) != 0)
                die("the display could not be taken again");
        return -1;
}

static int
real_buf_new(struct skl_host *h, unsigned int i, struct skl_sbuf *b)
{
        struct gfx_dma *dm;
        int fd;

        (void)h;
        if ((dm = gfx_dma_alloc(s.gd, (size_t)s.d.sd_fbpages * PAGE,
            SKL_PTE_ADDR | 0xfff, GFX_DMA_SG)) == NULL)
                return -1;
        if (skl_ggtt_slot(&s.d, i, dm->gdm_pages) != 0) {
                (void)skl_ggtt_slot(&s.d, i, NULL);
                gfx_dma_free(s.gd, dm);
                errno = EIO;
                return -1;
        }
        if ((fd = gfx_dma_export(s.gd, dm)) < 0) {
                int e = errno;

                (void)skl_ggtt_slot(&s.d, i, NULL);
                gfx_dma_free(s.gd, dm);
                errno = e;
                return -1;
        }
        b->sb_fd = fd;
        b->sb_va = dm->gdm_va;
        b->sb_size = dm->gdm_size;
        b->sb_priv = dm;
        return 0;
}

static void
real_buf_free(struct skl_host *h, unsigned int i, struct skl_sbuf *b)
{
        (void)h;
        (void)skl_ggtt_slot(&s.d, i, NULL);
        gfx_dma_free(s.gd, b->sb_priv);
}

static volatile uint32_t *
real_cursor(struct skl_host *h)
{
        (void)h;
        return (volatile uint32_t *)(s.ap + s.d.sd_cursor);
}

static void
real_cursor_sync(struct skl_host *h)
{
        (void)h;
        ap_sync();
}

/* The made-up GPU's: memory from /dev/shm, made-up device addresses. */

static uint64_t *fake_store;
static uint32_t fake_cur[SKL_CUR_SIZE * SKL_CUR_SIZE];
static unsigned int fake_nbufs;

struct fake_buf {
        uint64_t        *pages;
        void            *va;
        size_t          size;
};

static void
fake_pet(struct skl_host *h)
{
        (void)h;
}

static int
fake_setmode(struct skl_host *h, unsigned int i, const char **why)
{
        (void)h;
        (void)i;
        *why = "the made-up GPU keeps the mode it has";
        return -1;
}

static int
fake_buf_new(struct skl_host *h, unsigned int i, struct skl_sbuf *b)
{
        struct fake_buf *fb_ = calloc(1, sizeof(*fb_));
        char name[64];
        int fd, e;

        (void)h;
        if (fb_ == NULL)
                return -1;
        fb_->size = (size_t)s.d.sd_fbpages * PAGE;
        snprintf(name, sizeof(name), "/skld-fake-%d-%u", (int)getpid(),
            fake_nbufs++);
        if ((fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600)) < 0)
                goto fail;
        (void)shm_unlink(name);
        if (ftruncate(fd, (off_t)fb_->size) != 0 ||
            (fb_->va = mmap(NULL, fb_->size, PROT_READ | PROT_WRITE,
            MAP_SHARED, fd, 0)) == MAP_FAILED ||
            (fb_->pages = calloc(s.d.sd_fbpages, sizeof(uint64_t))) == NULL)
                goto fail;
        for (uint32_t k = 0; k < s.d.sd_fbpages; k++)
                fb_->pages[k] = 0x4000000000ull + ((uint64_t)i << 30) +
                    (uint64_t)k * PAGE;
        if (skl_ggtt_slot(&s.d, i, fb_->pages) != 0) {
                errno = EIO;
                goto fail;
        }
        b->sb_fd = fd;
        b->sb_va = fb_->va;
        b->sb_size = fb_->size;
        b->sb_priv = fb_;
        return 0;
fail:
        e = errno;
        if (fb_->va != NULL && fb_->va != MAP_FAILED)
                (void)munmap(fb_->va, fb_->size);
        if (fd >= 0)
                close(fd);
        free(fb_->pages);
        free(fb_);
        errno = e;
        return -1;
}

static void
fake_buf_free(struct skl_host *h, unsigned int i, struct skl_sbuf *b)
{
        struct fake_buf *fb_ = b->sb_priv;

        (void)h;
        (void)skl_ggtt_slot(&s.d, i, NULL);
        (void)munmap(fb_->va, fb_->size);
        free(fb_->pages);
        free(fb_);
}

static volatile uint32_t *
fake_cursor(struct skl_host *h)
{
        (void)h;
        return fake_cur;
}

static void
fake_cursor_sync(struct skl_host *h)
{
        (void)h;
}

/* The made-up GPU's display taken, as display_up takes the real one. */
static void
fake_up(void)
{
        struct skl_io io = { fake_rd, fake_wr, NULL };
        const char *why = "";
        size_t n;

        if ((fk.ggtt = calloc(FAKE_GGTT_WORDS, sizeof(uint32_t))) == NULL)
                die("no memory");
        fake_reset();
        memset(&fd, 0, sizeof(fd));
        fake_edid_make();               /* the monitor on DDI B */
        if (skl_disp_find(&s.d, &io, &why) != 0 ||
            host_modes(&host, &why) != 0 ||
            skl_disp_find(&s.d, &io, &why) != 0 ||
            skl_disp_layout(&s.d, 256u << 20, 4ull << 30, &why) != 0) {
                errno = 0;
                die("the made-up GPU: %s", why);
        }
        n = skl_disp_npages(&s.d);
        if ((fake_store = calloc(n, sizeof(uint64_t))) == NULL)
                die("no memory");
        for (size_t k = 0; k < n; k++)
                fake_store[k] = 0x2000000000ull + (uint64_t)k * PAGE;
        if (skl_ggtt_map(&s.d, fake_store, n) != 0 ||
            skl_disp_take(&s.d) != 0) {
                errno = 0;
                die("the made-up GPU: the display cannot be taken");
        }
        skl_flip(&s.d, SKL_CONS_BUF);
        (void)skl_flip_wait(&s.d, 200);
}

/* The listening socket at path, for the owner (and -g's group). */
static int
listen_on(const char *path)
{
        struct sockaddr_un sun = { .sun_family = AF_UNIX };
        struct stat st;
        mode_t mode = 0600;
        gid_t gid = (gid_t)-1;
        int ls;

        if (strlen(path) >= sizeof(sun.sun_path)) {
                errno = ENAMETOOLONG;
                die("%s", path);
        }
        if (sockgroup != NULL) {
                struct group *g = getgrnam(sockgroup);

                if (g == NULL) {
                        errno = 0;
                        die("no group %s", sockgroup);
                }
                gid = g->gr_gid;
                mode = 0660;
        }
        strcpy(sun.sun_path, path);
        if (lstat(path, &st) == 0 && S_ISSOCK(st.st_mode))
                (void)unlink(path);     /* a previous skld's */
        if ((ls = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)) < 0 ||
            bind(ls, (struct sockaddr *)&sun, sizeof(sun)) != 0 ||
            chmod(path, mode) != 0 ||
            (gid != (gid_t)-1 && chown(path, (uid_t)-1, gid) != 0) ||
            listen(ls, 4) != 0)
                die("%s", path);
        return ls;
}

static void
serve(const char *path, int fake)
{
        struct sigaction sa;
        const char *why = "";
        int ls;

        memset(&host, 0, sizeof(host));
        host.h_d = &s.d;
        if (fake) {
                host.h_pet = fake_pet;
                host.h_buf_new = fake_buf_new;
                host.h_buf_free = fake_buf_free;
                host.h_setmode = fake_setmode;
                host.h_cursor = fake_cursor;
                host.h_cursor_sync = fake_cursor_sync;
                fake_up();
        } else {
                struct skl_io io = { mmio_rd, mmio_wr, s.mmio };

                host.h_pet = real_pet;
                host.h_buf_new = real_buf_new;
                host.h_buf_free = real_buf_free;
                host.h_setmode = real_setmode;
                host.h_cursor = real_cursor;
                host.h_cursor_sync = real_cursor_sync;
                if (skl_disp_find(&s.d, &io, &why) != 0 ||
                    host_modes(&host, &why) != 0) {
                        errno = 0;
                        die("%s: %s", path, why);
                }
                if (display_up(&why) != 0) {
                        display_down();
                        errno = 0;
                        die("%s: %s", path, why);
                }
        }
        ls = listen_on(sockpath);
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = on_signal;
        sigemptyset(&sa.sa_mask);
        (void)sigaction(SIGTERM, &sa, NULL);
        (void)sigaction(SIGINT, &sa, NULL);
        (void)signal(SIGPIPE, SIG_IGN);
        printf("%s: serving %s, %s %ux%u\n", prog, sockpath, host.h_name,
            s.d.sd_width, s.d.sd_height);
        (void)skl_serve(&host, ls, &stopping);
        close(ls);
        (void)unlink(sockpath);
        if (!fake)
                display_down();
        printf("%s: stopped\n", prog);
}

int
main(int argc, char **argv)
{
        static char found[64];
        const char *path;
        int c, dump = 0, raw = 0, scene = 0, test = 0, selftest = 0;
        int edid = 0, list = 0, service = 0, fake = 0, sockset = 0;

        while ((c = getopt(argc, argv, "deFg:lm:p:rSstvT")) != -1) {
                switch (c) {
                case 'F':
                        fake = 1;
                        break;
                case 'g':
                        sockgroup = optarg;
                        break;
                case 'p':
                        sockpath = optarg;
                        sockset = 1;
                        break;
                case 'S':
                        service = 1;
                        break;
                case 'd':
                        dump = 1;
                        break;
                case 'e':
                        edid = 1;
                        break;
                case 'l':
                        list = 1;
                        break;
                case 'm':
                        modespec = optarg;
                        break;
                case 'r':
                        dump = raw = 1;
                        break;
                case 's':
                        scene = 1;
                        break;
                case 't':
                        test = 1;
                        break;
                case 'v':
                        verbose = 1;
                        break;
                case 'T':
                        selftest = 1;
                        break;
                default:
                        usage();
                }
        }
        if (argc - optind > 1 || scene + test + selftest + service > 1 ||
            (selftest && (dump || edid || list || modespec != NULL ||
            argc > optind)) ||
            (modespec != NULL && !list && !scene && !test && !service) ||
            (fake && (!service || dump || edid || list || modespec != NULL ||
            argc > optind)) ||
            ((sockgroup != NULL || sockset) &&
            !service))
                usage();
        setvbuf(stdout, NULL, _IOLBF, 0);
        if (selftest)
                return self_test() == 0 ? 0 : 1;
        if (fake) {
                serve("the made-up GPU", 1);
                return 0;
        }

        if (optind < argc)
                path = argv[optind];
        else if (find(found, sizeof(found)) == 0)
                path = found;
        else
                die("no Skylake or Kaby Lake GPU");
        attach(path);
        summary(s.mmio);
        if (dump)
                skl_dump(stdout, mmio_rd, s.mmio, raw);
        if (edid) {
                struct skl_io io = { mmio_rd, mmio_wr, s.mmio };

                if (edids(stdout, &io, verbose) == 0)
                        printf("%s: no EDID read\n", prog);
        }
        if (list)
                list_modes(path);
        if (test) {
                (void)hw_test();
                printf("%s: test: %d failures\n", prog, failures);
        } else if (scene) {
                show(path);
        } else if (service) {
                serve(path, 0);
        }
        /*
         * The display as the firmware left it: running still once the
         * claim ends, not reset, the console drawing on it again.
         */
        if (s.restored && gfx_keep(s.gd) != 0)
                fprintf(stderr, "%s: the GPU will be reset at the claim's "
                    "end: %s\n", prog, strerror(errno));
        gfx_close(s.gd);
        return test && failures != 0 ? 1 : 0;
}
