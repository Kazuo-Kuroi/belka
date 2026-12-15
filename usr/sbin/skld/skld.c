/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-13
 * SPDX-License-Identifier: MIT
 */

/*
 * skld: drives a Skylake GPU's display from user mode.
 *
 *      skld [-drstv] [/dev/pci/B:DD.F]
 *      skld -T
 *
 * It claims the GPU (the first Skylake it finds, if none is named),
 * maps its registers and sets the claim's watchdog, then says what the
 * GPU is and which pipes the firmware left running. With -d it prints
 * the display's whole state (skl_dump.c); -r adds every register read,
 * as offset and value.
 *
 * With -s it takes over the pipe the firmware set up, in the mode it
 * set (skl_disp.c): its own buffers in the GTT, a test scene flipped
 * between two of them each second, a cursor moving across, and the
 * third lent to the kernel console; until it is interrupted, when it
 * puts the display back as it was. With -v it says each second what
 * the pipe shows, and any underrun or GTT fault since. With -t it instead tests each of
 * those parts against the GPU and says how many failed. -T tests the
 * dump and the display's register programming against a made-up
 * register file, with no GPU.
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

#include "skl.h"

#define INTEL_VENDOR    0x8086
#define WATCHDOG_MS     5000
#define PAGE            4096u

static const char *prog = "skld";
static int failures, verbose;
static volatile sig_atomic_t stopping;

/* The claim, and what skld has made of it. */
static struct skld {
        struct gfx_dev  *gd;
        struct gfx_bar  *mmio;
        volatile uint8_t *ap;           /* the aperture, write-combining */
        struct gfx_dma  *store;         /* the buffers' pages */
        struct skl_disp d;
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
        if (s.taken)
                (void)skl_disp_restore(&s.d);
        exit(1);
}

static void
usage(void)
{
        fprintf(stderr, "usage: %s [-drstv] [/dev/pci/B:DD.F]\n"
            "       %s -T\n", prog, prog);
        exit(2);
}

static void
on_signal(int sig)
{
        (void)sig;
        stopping = 1;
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
        if (!is_skylake(&s.gd->gd_info)) {
                errno = 0;
                die("%s: not a Skylake GPU (%04x:%04x)", path,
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
        printf("%s: Skylake %04x rev %u at %s, registers %zu MB, aperture "
            "%zu MB\n", prog, s.gd->gd_info.pi_device,
            (unsigned int)gfx_cfg_read(s.gd, 0x08, 1), path,
            s.mmio->gb_size >> 20,
            (size_t)(s.gd->gd_info.pi_bar[SKL_BAR_APERTURE].pb_size >> 20));
}

/*
 * The display found, skld's pages allocated and mapped into the GTT,
 * the aperture mapped: 0, or -1 with *why set.
 */
static int
prepare(const char **why)
{
        struct skl_io io = { mmio_rd, mmio_wr, s.mmio };
        uint64_t aperture = s.gd->gd_info.pi_bar[SKL_BAR_APERTURE].pb_size;
        unsigned int ggms = SKL_GGC_GGMS(gfx_cfg_read(s.gd, SKL_GGC, 2));
        uint64_t gmsize = ggms == 0 ? 0 : (uint64_t)1 << (29 + ggms);

        if (skl_disp_find(&s.d, &io, why) != 0 ||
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
        (void)skl_frame_wait(&s.d, 30, 1000);
        check(faults() == 0, "IOMMU: no faults, 30 frames on");
        test_console();
        check(skl_disp_restore(&s.d) == 0, "restore: the firmware's surface "
            "shown again");
        s.taken = 0;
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
        draw_scene(0);
        draw_scene(1);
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
        if (skl_disp_restore(&s.d) != 0) {
                s.restored = 0;
                fprintf(stderr, "%s: the display did not take the "
                    "firmware's surface back\n", prog);
        }
        s.taken = 0;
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

#define FAKE_MAX        128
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

static uint32_t
fake_rd(void *arg, uint32_t off)
{
        uint32_t *v;

        (void)arg;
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

static void
fake_wr(void *arg, uint32_t off, uint32_t val)
{
        uint32_t *v;

        (void)arg;
        if (off >= SKL_GGTT && off < SKL_GGTT + 4 * FAKE_GGTT_WORDS)
                fk.ggtt[(off - SKL_GGTT) / 4] = val;
        else if ((v = fake_reg(off, 1)) != NULL)
                *v = val;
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

static int
self_test(void)
{
        if ((fk.ggtt = calloc(FAKE_GGTT_WORDS, sizeof(uint32_t))) == NULL)
                die("no memory");
        fake_reset();
        test_dump();
        test_display();
        free(fk.ggtt);
        printf("%s: test: %d failures\n", prog, failures);
        return failures;
}

int
main(int argc, char **argv)
{
        static char found[64];
        const char *path;
        int c, dump = 0, raw = 0, scene = 0, test = 0, selftest = 0;

        while ((c = getopt(argc, argv, "drstvT")) != -1) {
                switch (c) {
                case 'd':
                        dump = 1;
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
        if (argc - optind > 1 || scene + test + selftest > 1 ||
            (selftest && (dump || argc > optind)))
                usage();
        setvbuf(stdout, NULL, _IOLBF, 0);
        if (selftest)
                return self_test() == 0 ? 0 : 1;

        if (optind < argc)
                path = argv[optind];
        else if (find(found, sizeof(found)) == 0)
                path = found;
        else
                die("no Skylake GPU");
        attach(path);
        summary(s.mmio);
        if (dump)
                skl_dump(stdout, mmio_rd, s.mmio, raw);
        if (test) {
                (void)hw_test();
                printf("%s: test: %d failures\n", prog, failures);
        } else if (scene) {
                show(path);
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
