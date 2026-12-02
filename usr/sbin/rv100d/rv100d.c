/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-01
 * SPDX-License-Identifier: MIT
 */

/*
 * rv100d: drives an RV100 (or R100) from user mode.
 *
 *      rv100d [-fgtv] [-m WxH[@Hz]] [-P pidfile] [/dev/pci/B:DD.F]
 *
 * It claims the chip (the first it finds, if none is named), reads the
 * display's EDID, sets a mode, and shows a test pattern, flipping
 * between two buffers at vertical blank and moving the hardware cursor,
 * until it is told to stop; then it puts the CRTC back as it was.
 * With -t it instead tests each part of itself against the chip and
 * says how many failed.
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

#include "rv100.h"

#define ATI_VENDOR      0x1002
#define WATCHDOG_MS     5000

static const struct {
        uint16_t        id;
        const char      *name;
} chips[] = {
        { 0x5159, "RV100 (Radeon 7000/VE)" },
        { 0x515a, "RV100 (Radeon 7000/VE)" },
        { 0x4c59, "RV100 (Mobility M6)" },
        { 0x4c5a, "RV100 (Mobility M6)" },
        { 0x5144, "R100 (Radeon 7200)" },
        { 0x5145, "R100 (Radeon 7200)" },
        { 0x5146, "R100 (Radeon 7200)" },
        { 0x5147, "R100 (Radeon 7200)" },
};
#define NCHIPS  (sizeof(chips) / sizeof(chips[0]))

static const char *prog = "rv100d";
static volatile sig_atomic_t stopping;
static int failures;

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

void
rv_udelay(unsigned int us)
{
        struct timespec a, b;

        clock_gettime(CLOCK_MONOTONIC, &a);
        do {
                clock_gettime(CLOCK_MONOTONIC, &b);
        } while ((b.tv_sec - a.tv_sec) * 1000000L +
            (b.tv_nsec - a.tv_nsec) / 1000 < (long)us);
}

static long
ms_since(const struct timespec *a)
{
        struct timespec b;

        clock_gettime(CLOCK_MONOTONIC, &b);
        return (b.tv_sec - a->tv_sec) * 1000L +
            (b.tv_nsec - a->tv_nsec) / 1000000L;
}

static void
on_signal(int sig)
{
        (void)sig;
        stopping = 1;
}

static void
usage(void)
{
        fprintf(stderr, "usage: %s [-fgtv] [-m WxH[@Hz]] [-P pidfile] "
            "[/dev/pci/B:DD.F]\n", prog);
        exit(2);
}

/* The chip: named, or the first of the table's found. */
static const char *
probe(const char *path, struct rv100 *r)
{
        static char found[64];
        const char *name = NULL;

        if (path == NULL) {
                for (size_t i = 0; i < NCHIPS && path == NULL; i++)
                        if (gfx_find(ATI_VENDOR, chips[i].id, 0xff, found,
                            sizeof(found)) == 0)
                                path = found;
                if (path == NULL) {
                        errno = ENODEV;
                        die("no RV100 or R100");
                }
        }
        if ((r->r_gd = gfx_open(path)) == NULL)
                die("%s", path);
        for (size_t i = 0; i < NCHIPS; i++)
                if (r->r_gd->gd_info.pi_vendor == ATI_VENDOR &&
                    r->r_gd->gd_info.pi_device == chips[i].id)
                        name = chips[i].name;
        if (name == NULL) {
                errno = 0;
                die("%s: not an RV100 or R100 (%04x:%04x)", path,
                    r->r_gd->gd_info.pi_vendor, r->r_gd->gd_info.pi_device);
        }
        r->r_chip = name;
        return path;
}

static void
attach(struct rv100 *r, const char *path)
{
        uint32_t mem;

        if (gfx_enable(r->r_gd) != 0)
                die("%s: cannot enable it (is the IOMMU on?)", path);
        if (gfx_map(r->r_gd, RV_BAR_MMIO, GFX_MAP_UC) == NULL)
                die("%s: cannot map its registers", path);
        if (gfx_map(r->r_gd, RV_BAR_FB, 0) == NULL)
                die("%s: cannot map its VRAM", path);
        r->r_mmio = &r->r_gd->gd_bar[RV_BAR_MMIO];
        r->r_fb = &r->r_gd->gd_bar[RV_BAR_FB];
        if (gfx_watchdog(r->r_gd, WATCHDOG_MS) != 0)
                die("%s: cannot set its watchdog", path);

        /* VRAM: as much as the chip says it has, and the BAR shows. */
        mem = rv_rd(r, RV_CONFIG_MEMSIZE);
        r->r_vram = mem != 0 && mem <= r->r_fb->gb_size ? mem :
            r->r_fb->gb_size;
        r->r_fbbase = (rv_rd(r, RV_MC_FB_LOCATION) & 0xffff) << 16;
}

static int
parse_mode(const char *s, unsigned int *w, unsigned int *h, unsigned int *hz)
{
        char *e;

        *w = (unsigned int)strtoul(s, &e, 10);
        if (*e != 'x')
                return -1;
        *h = (unsigned int)strtoul(e + 1, &e, 10);
        *hz = 0;
        if (*e == '@')
                *hz = (unsigned int)strtoul(e + 1, &e, 10);
        return *e == '\0' && *w > 0 && *h > 0 ? 0 : -1;
}

static int
same_hz(const struct gfx_mode *m, unsigned int hz)
{
        uint32_t r = gfx_mode_refresh(m);

        return hz == 0 || (r + 1000 > hz * 1000 && r < hz * 1000 + 1000);
}

/*
 * The mode: the one asked for, from the display's list or the standard
 * modes; else the display's preferred; else the largest it lists that
 * fits; else a standard one that does.
 */
static int
choose_mode(const struct rv100 *r, const char *want, struct gfx_mode *m)
{
        static const unsigned int fallback[][2] = {
                { 1024, 768 }, { 800, 600 }, { 640, 480 },
        };
        const struct gfx_edid *e = &r->r_edid;
        const struct gfx_mode *d;

        if (want != NULL) {
                unsigned int w, h, hz;

                if (parse_mode(want, &w, &h, &hz) != 0)
                        return -1;
                for (unsigned int i = 0; r->r_has_edid && i < e->ge_nmodes;
                    i++)
                        if (e->ge_modes[i].gm_hdisplay == w &&
                            e->ge_modes[i].gm_vdisplay == h &&
                            same_hz(&e->ge_modes[i], hz) &&
                            rv_mode_fits(r, &e->ge_modes[i])) {
                                *m = e->ge_modes[i];
                                return 0;
                        }
                if ((d = gfx_dmt_find(w, h, hz == 0 ? 60 : hz)) != NULL &&
                    rv_mode_fits(r, d)) {
                        *m = *d;
                        return 0;
                }
                return -1;
        }
        if (r->r_has_edid) {
                const struct gfx_mode *best = NULL;

                if (e->ge_has_preferred && rv_mode_fits(r, &e->ge_preferred)) {
                        *m = e->ge_preferred;
                        return 0;
                }
                for (unsigned int i = 0; i < e->ge_nmodes; i++) {
                        const struct gfx_mode *c = &e->ge_modes[i];

                        if (rv_mode_fits(r, c) && (best == NULL ||
                            (uint32_t)c->gm_hdisplay * c->gm_vdisplay >
                            (uint32_t)best->gm_hdisplay * best->gm_vdisplay))
                                best = c;
                }
                if (best != NULL) {
                        *m = *best;
                        return 0;
                }
        }
        for (size_t i = 0; i < 3; i++)
                if ((d = gfx_dmt_find(fallback[i][0], fallback[i][1], 60)) !=
                    NULL && rv_mode_fits(r, d)) {
                        *m = *d;
                        return 0;
                }
        return -1;
}

/* A pattern no two nearby pixels share, to tell copies apart by. */
static uint32_t
pattern(unsigned int x, unsigned int y)
{
        return ((x * 2654435761u) ^ (y * 40503u) ^ (x << 12) ^ y) & 0xffffff;
}

static void
draw_pattern(struct rv100 *r, uint32_t buf, unsigned int x0, unsigned int y0,
    unsigned int w, unsigned int h)
{
        for (unsigned int y = 0; y < h; y++)
                for (unsigned int x = 0; x < w; x++)
                        *rv_pixel(r, buf, x0 + x, y0 + y) = pattern(x, y);
        gfx_wc_flush();
}

/* Colour bars and a frame, the scene shown (buffer 0 or 1). */
static void
draw_scene(struct rv100 *r, int which)
{
        static const uint32_t bars[] = {
                0xc0c0c0, 0xc0c000, 0x00c0c0, 0x00c000,
                0xc000c0, 0xc00000, 0x0000c0, 0x101010,
        };
        unsigned int w = r->r_mode.gm_hdisplay, h = r->r_mode.gm_vdisplay;
        uint32_t buf = r->r_buf[which];

        for (unsigned int i = 0; i < 8; i++)
                (void)rv_2d_fill(r, buf, i * w / 8, 0, (i + 1) * w / 8 -
                    i * w / 8, h, which ? bars[7 - i] : bars[i]);
        (void)rv_2d_fill(r, buf, 0, 0, w, 4, 0xffffff);
        (void)rv_2d_fill(r, buf, 0, h - 4, w, 4, 0xffffff);
        (void)rv_2d_fill(r, buf, 0, 0, 4, h, 0xffffff);
        (void)rv_2d_fill(r, buf, w - 4, 0, 4, h, 0xffffff);
        (void)rv_2d_idle(r);
}

/* An arrow, 12 by 19: black, outlined in white. */
static void
load_cursor(struct rv100 *r)
{
        uint8_t and[64 * 8], xor[64 * 8];

        memset(and, 0xff, sizeof(and));
        memset(xor, 0, sizeof(xor));
        for (int y = 0; y < 19; y++) {
                int len = y < 12 ? y + 1 : 12 - (y - 12);

                for (int x = 0; x < len && x < 12; x++) {
                        int edge = x == 0 || x == len - 1 || y == 18;

                        and[y * 8 + x / 8] &= (uint8_t)~(0x80 >> (x % 8));
                        if (edge)
                                xor[y * 8 + x / 8] |= (uint8_t)(0x80 >> (x % 8));
                }
        }
        rv_cursor_image(r, and, xor);
        rv_cursor_colors(r, 0x000000, 0xffffff);
}

static void
say_mode(const struct rv100 *r, const char *how)
{
        const struct gfx_mode *m = &r->r_mode;
        uint32_t hz = gfx_mode_refresh(m);

        printf("%s: %ux%u at %u.%02u Hz (%u.%03u MHz)%s\n", prog,
            m->gm_hdisplay, m->gm_vdisplay, hz / 1000, hz % 1000 / 10,
            m->gm_clock / 1000, m->gm_clock % 1000, how);
}

/* The test: each part against the chip. */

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
}

static int
rect_is(struct rv100 *r, uint32_t buf, unsigned int x0, unsigned int y0,
    unsigned int w, unsigned int h, uint32_t c)
{
        for (unsigned int y = y0; y < y0 + h; y++)
                for (unsigned int x = x0; x < x0 + w; x++)
                        if ((*rv_pixel(r, buf, x, y) & 0xffffff) != c)
                                return 0;
        return 1;
}

static int
pattern_at(struct rv100 *r, uint32_t buf, unsigned int x0, unsigned int y0,
    unsigned int w, unsigned int h)
{
        for (unsigned int y = 0; y < h; y++)
                for (unsigned int x = 0; x < w; x++)
                        if ((*rv_pixel(r, buf, x0 + x, y0 + y) & 0xffffff) !=
                            pattern(x, y))
                                return 0;
        return 1;
}

static void
test_2d(struct rv100 *r)
{
        uint32_t b0 = r->r_buf[0], b1 = r->r_buf[1];
        unsigned int w = r->r_mode.gm_hdisplay, h = r->r_mode.gm_vdisplay;
        int ok;

        rv_2d_init(r);

        /* Fills: the whole buffer, then a rectangle, edges exact. */
        ok = rv_2d_fill(r, b1, 0, 0, w, h, 0x000000) == 0 &&
            rv_2d_fill(r, b1, 10, 20, 100, 50, 0xff8040) == 0 &&
            rv_2d_idle(r) == 0;
        check(ok && rect_is(r, b1, 10, 20, 100, 50, 0xff8040) &&
            rect_is(r, b1, 9, 20, 1, 50, 0) &&
            rect_is(r, b1, 110, 20, 1, 50, 0) &&
            rect_is(r, b1, 10, 19, 100, 1, 0) &&
            rect_is(r, b1, 10, 70, 100, 1, 0) &&
            rect_is(r, b1, w - 1, h - 1, 1, 1, 0),
            "2D fill: a rectangle, and nothing beside it");

        /* Copies: to another buffer, then overlapping in one, each way. */
        draw_pattern(r, b1, 200, 100, 64, 64);
        ok = rv_2d_copy(r, b1, 200, 100, b0, 300, 200, 64, 64) == 0 &&
            rv_2d_idle(r) == 0;
        check(ok && pattern_at(r, b0, 300, 200, 64, 64),
            "2D copy: between buffers");
        ok = rv_2d_copy(r, b1, 200, 100, b1, 210, 105, 64, 64) == 0 &&
            rv_2d_idle(r) == 0;
        check(ok && pattern_at(r, b1, 210, 105, 64, 64),
            "2D copy: overlapping, down and right");
        ok = rv_2d_copy(r, b1, 210, 105, b1, 203, 98, 64, 64) == 0 &&
            rv_2d_idle(r) == 0;
        check(ok && pattern_at(r, b1, 203, 98, 64, 64),
            "2D copy: overlapping, up and left");

        /* Far more writes than the FIFO holds, waited for as it fills. */
        ok = 1;
        for (unsigned int i = 0; i < 2000 && ok; i++)
                ok = rv_2d_fill(r, b1, (i * 7) % (w - 8), (i * 13) % (h - 8),
                    8, 8, i) == 0;
        ok = ok && rv_2d_fill(r, b1, 0, 0, 16, 16, 0x123456) == 0 &&
            rv_2d_idle(r) == 0;
        check(ok && !r->r_hung && rect_is(r, b1, 0, 0, 16, 16, 0x123456),
            "2D: 2000 fills through the FIFO");
}

static void
test_cursor(struct rv100 *r)
{
        volatile uint8_t *img = r->r_fb->gb_va + r->r_cursor;
        uint32_t v;

        load_cursor(r);
        gfx_wc_flush();
        check(img[0] == 0x7f && img[8] == 0x80 && img[18 * 16] == 0x03 &&
            img[18 * 16 + 8] == 0xfc && img[63 * 16] == 0xff,
            "cursor: its image in VRAM");
        rv_cursor_move(r, 100, 50);
        rv_cursor_show(r, 1);
        v = rv_rd(r, RV_CUR_HORZ_VERT_POSN) & 0x0fff0fff;
        check(v == (100u << 16 | 50) &&
            (rv_rd(r, RV_CUR_OFFSET) & 0x07ffffff) == r->r_cursor &&
            (rv_rd(r, RV_CRTC_GEN_CNTL) & RV_CRTC_CUR_EN) != 0,
            "cursor: shown at (100, 50)");
        rv_cursor_move(r, -5, -7);
        check((rv_rd(r, RV_CUR_HORZ_VERT_OFF) & 0x003f003f) ==
            (5u << 16 | 7) &&
            (rv_rd(r, RV_CUR_HORZ_VERT_POSN) & 0x0fff0fff) == 0 &&
            (rv_rd(r, RV_CUR_OFFSET) & 0x07ffffff) == r->r_cursor + 7 * 16,
            "cursor: off the top left corner, clipped");
        check((rv_rd(r, RV_CUR_CLR0) & 0xffffff) == 0 &&
            (rv_rd(r, RV_CUR_CLR1) & 0xffffff) == 0xffffff,
            "cursor: its colours");
        rv_cursor_move(r, 100, 50);
}

static void
test_vblank(struct rv100 *r)
{
        struct timespec t0;
        uint64_t before;
        long ms;
        int n, got = 0, bad = 0;

        n = gfx_irq_open(r->r_gd, 1, GFX_IRQ_INTX);
        check(n == 1 && r->r_gd->gd_intx, "vblank: the interrupt line");
        if (n != 1)
                return;
        rv_vblank_enable(r, 1);

        /* A second's worth, at about the mode's rate. */
        before = r->r_vblanks;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        while ((ms = ms_since(&t0)) < 1000 && !bad)
                if (rv_vblank_wait(r, 200) < 0)
                        bad = 1;
        (void)gfx_pet(r->r_gd);
        got = (int)(r->r_vblanks - before);
        check(!bad && got >= 20 && got <= 200,
            "vblank: %d interrupts in %ld ms", got, ms);

        /* Flips: each buffer shown in turn, each flip done by a blank. */
        bad = 0;
        for (int i = 0; i < 10 && !bad; i++) {
                int to = (r->r_front + 1) % 2, k;

                rv_flip(r, to);
                for (k = 0; k < 10; k++)
                        if (rv_vblank_wait(r, 200) == 1)
                                break;
                if (k == 10 || rv_flip_pending(r) ||
                    (rv_rd(r, RV_CRTC_OFFSET) & 0x07ffffff) != r->r_buf[to])
                        bad = 1;
        }
        check(!bad, "flip: 10 flips, each at vertical blank");
        rv_flip(r, 0);
        (void)rv_vblank_wait(r, 200);
}

static void
test_restore(struct rv100 *r)
{
        uint32_t reg, got = 0, want = 0;

        rv_restore(r);
        reg = rv_restore_check(r, &got, &want);
        if (reg == 0)
                check(1, "restore: the CRTC as it was found");
        else
                check(0, "restore: register 0x%04x reads 0x%08x, was 0x%08x",
                    reg, got, want);
}

#define CONS_MARK       0x00ff00ffU     /* in no color the console uses */
#define CONS_BG         0x00101820U     /* its background, and text */
#define CONS_FG         0x00d8e5f0U

/* The console's buffer: every pixel the mark. */
static void
cons_mark(struct rv100 *r)
{
        for (uint32_t y = 0; y < r->r_mode.gm_vdisplay; y++)
                for (uint32_t x = 0; x < r->r_mode.gm_hdisplay; x++)
                        *rv_pixel(r, r->r_cons, x, y) = CONS_MARK;
        gfx_wc_flush();
}

/* Its pixels of the mark, the background and the text. */
static void
cons_count(struct rv100 *r, size_t *mark, size_t *bg, size_t *fg)
{
        *mark = *bg = *fg = 0;
        for (uint32_t y = 0; y < r->r_mode.gm_vdisplay; y++) {
                for (uint32_t x = 0; x < r->r_mode.gm_hdisplay; x++) {
                        uint32_t p = *rv_pixel(r, r->r_cons, x, y) & 0xffffff;

                        *mark += p == CONS_MARK;
                        *bg += p == CONS_BG;
                        *fg += p == CONS_FG;
                }
        }
}

static void
cons_say(const char *s)
{
        FILE *f = fopen("/dev/console", "w");

        if (f != NULL) {
                fputs(s, f);
                fclose(f);
        }
        nanosleep(&(struct timespec){ 0, 100000000 }, NULL);
}

static void
test_console(struct rv100 *r)
{
        size_t mark, bg, fg, all = (size_t)r->r_mode.gm_hdisplay *
            r->r_mode.gm_vdisplay;
        uint32_t gen;
        int lent;

        cons_mark(r);
        lent = rv_cons_lend(r, 1) == 0;
        gen = rv_rd(r, RV_CRTC_GEN_CNTL);
        check(lent && (rv_rd(r, RV_CRTC_OFFSET) & 0x07ffffff) == r->r_cons &&
            (gen & RV_CRTC_CUR_EN) == 0 &&
            (gen & RV_CRTC_EXT_DISP_EN) != 0 &&
            (rv_rd(r, RV_CRTC_EXT_CNTL) & RV_CRTC_DISPLAY_DIS) == 0,
            "console: lent the third buffer, and shown");
        cons_say("rv100d: this line is on the console's display\n");
        cons_count(r, &mark, &bg, &fg);
        check(lent && mark == 0 && fg > 0 && bg + fg > all / 2,
            "console: drawn on by the kernel (%zu text pixels)", fg);
        check(lent && rv_cons_lend(r, 0) == -1 && errno == EBUSY,
            "console: one lender at a time");
        check(rv_cons_reclaim(r) == 0 &&
            gfx_console_reclaim(r->r_gd) == -1 && errno == EINVAL,
            "console: taken back");
        cons_mark(r);
        cons_say("rv100d: this line is not\n");
        cons_count(r, &mark, &bg, &fg);
        check(mark == all, "console: not drawn on once taken back");
        rv_flip(r, r->r_front);
        rv_cursor_show(r, 1);
}

static void
test_gart(struct rv100 *r)
{
        struct rv_gart *g = &r->r_gart;
        const size_t pages = RV_GART_SIZE / RV_GART_PAGE;
        uint64_t pinned, limit;
        int valid = rv_gart_prepare(r) == 0;

        if (valid) {
                valid = g->rg_table->gdm_npages == 1 &&
                    g->rg_store->gdm_npages == pages &&
                    g->rg_store->gdm_dva + RV_GART_SIZE - 1 <= UINT32_MAX;
                for (size_t i = 0; valid && i < pages; i++) {
                        volatile const uint8_t *e = g->rg_table->gdm_va + i * 4;
                        uint32_t pte = (uint32_t)e[0] | (uint32_t)e[1] << 8 |
                            (uint32_t)e[2] << 16 | (uint32_t)e[3] << 24;

                        valid = pte == g->rg_store->gdm_dva + i * RV_GART_PAGE;
                }
        }
        check(valid, "GART: page table contains the pinned buffer's IOVAs");
        check(rv_gart_fini(r) == 0 &&
            gfx_dma_usage(r->r_gd, &pinned, &limit) == 0 && pinned == 0,
            "GART: released the aperture and its DMA");
}

static int
self_test(struct rv100 *r, const char *want)
{
        uint32_t fb, code;
        struct gfx_mode m;
        uint8_t edid[GFX_EDID_LEN];
        int n;

        check(r->r_vram >= 4u << 20, "chip: %s, %zu MB of VRAM", r->r_chip,
            r->r_vram >> 20);

        test_gart(r);
        n = rv_ddc_read(r, edid);
        check(n == 0, "DDC: the display's EDID (%s %s)",
            r->r_has_edid ? r->r_edid.ge_vendor : "-",
            r->r_has_edid ? r->r_edid.ge_name : "-");

        /* 65 MHz: oscillator 130 MHz, post divider 2 (code 1), feedback 58. */
        check(rv_pll_calc(65000, 27000, 12, &fb, &code) == 0 && fb == 58 &&
            code == 1 && rv_pll_calc(1000, 27000, 12, &fb, &code) != 0,
            "PLL: dividers for 65 MHz, and none for 1 MHz");

        if (choose_mode(r, want, &m) != 0) {
                check(0, "mode: none fits");
                return failures;
        }
        check(rv_mode_set(r, &m) == 0 && rv_mode_check(r) == 0,
            "mode: %ux%u set, the CRTC's registers read back",
            m.gm_hdisplay, m.gm_vdisplay);
        test_2d(r);
        test_cursor(r);
        test_vblank(r);
        test_console(r);
        (void)gfx_pet(r->r_gd);
        test_restore(r);
        check(r->r_gd->gd_info.pi_faults == 0, "IOMMU: no faults");
        printf("%s: test: %d failures\n", prog, failures);
        return failures;
}

int
main(int argc, char **argv)
{
        struct rv100 r;
        struct sigaction sa;
        const char *want = NULL, *pidfile = NULL, *path;
        uint8_t edid[GFX_EDID_LEN];
        struct gfx_mode m;
        char ready = 'r';
        int foreground = 0, gart = 0, test = 0, readyfd = -1;
        int c, x = 0, dx = 3;

        memset(&r, 0, sizeof(r));
        while ((c = getopt(argc, argv, "fgm:tvP:")) != -1) {
                switch (c) {
                case 'f':
                        foreground = 1;
                        break;
                case 'g':
                        gart = 1;
                        break;
                case 'm':
                        want = optarg;
                        break;
                case 't':
                        test = 1;
                        break;
                case 'v':
                        r.r_verbose = 1;
                        break;
                case 'P':
                        pidfile = optarg;
                        break;
                default:
                        usage();
                }
        }
        if (argc - optind > 1)
                usage();
        setvbuf(stdout, NULL, _IOLBF, 0);

        if (test) {
                path = probe(optind < argc ? argv[optind] : NULL, &r);
                attach(&r, path);
                rv_save(&r);
                if (gart && rv_gart_enable(&r) != 0)
                        die("%s: cannot enable PCI GART", path);
                c = self_test(&r, want);
                gfx_close(r.r_gd);
                return c == 0 ? 0 : 1;
        }

        /* Detached, the parent waits until the display is up, or not. */
        if (!foreground) {
                int fds[2];
                pid_t pid = -1;

                if (pipe(fds) != 0 || (pid = fork()) < 0)
                        die("cannot detach");
                if (pid > 0) {
                        close(fds[1]);
                        exit(read(fds[0], &ready, 1) == 1 ? 0 : 1);
                }
                close(fds[0]);
                readyfd = fds[1];
                (void)setsid();
        }

        path = probe(optind < argc ? argv[optind] : NULL, &r);
        attach(&r, path);
        rv_save(&r);
        if (rv_ddc_read(&r, edid) != 0 && r.r_verbose)
                fprintf(stderr, "%s: no EDID; standard modes only\n", prog);
        errno = 0;
        if (choose_mode(&r, want, &m) != 0 || rv_mode_set(&r, &m) != 0) {
                rv_restore(&r);
                die("no mode fits%s%s", want != NULL ? ": " : "",
                    want != NULL ? want : "");
        }
        if (gart && rv_gart_enable(&r) != 0) {
                rv_restore(&r);
                die("%s: cannot enable PCI GART", path);
        }
        rv_2d_init(&r);
        draw_scene(&r, 0);
        draw_scene(&r, 1);
        load_cursor(&r);
        rv_cursor_move(&r, 0, 0);
        rv_cursor_show(&r, 1);
        if (gfx_irq_open(r.r_gd, 1, GFX_IRQ_INTX) != 1) {
                rv_restore(&r);
                die("%s: no interrupt", path);
        }
        rv_vblank_enable(&r, 1);
        if (rv_cons_lend(&r, 0) != 0 && r.r_verbose)
                fprintf(stderr, "%s: the console keeps its display: %s\n",
                    prog, strerror(errno));
        if (r.r_verbose) {
                printf("%s: %s, %zu MB of VRAM, at %s\n", prog, r.r_chip,
                    r.r_vram >> 20, path);
                say_mode(&r, r.r_has_edid ? " for the display's EDID" : "");
        }

        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = on_signal;
        sigemptyset(&sa.sa_mask);
        (void)sigaction(SIGTERM, &sa, NULL);
        (void)sigaction(SIGINT, &sa, NULL);
        if (pidfile != NULL) {
                FILE *f = fopen(pidfile, "w");

                if (f != NULL) {
                        fprintf(f, "%ld\n", (long)getpid());
                        fclose(f);
                }
        }
        if (readyfd >= 0) {
                (void)write(readyfd, &ready, 1);
                close(readyfd);
                (void)freopen("/dev/null", "w", stdout);
        }

        /* The cursor across, a flip each second, till told to stop. */
        while (!stopping) {
                int k = rv_vblank_wait(&r, 100);

                if (k < 0)
                        die("%s: the claim is gone", path);
                (void)gfx_pet(r.r_gd);
                if (k == 0)
                        continue;
                x += dx;
                if (x < 0 || x > r.r_mode.gm_hdisplay - 12) {
                        dx = -dx;
                        x += 2 * dx;
                }
                rv_cursor_move(&r, x, r.r_mode.gm_vdisplay / 2);
                if (r.r_vblanks % 60 == 0)
                        rv_flip(&r, !r.r_front);
        }
        (void)rv_cons_reclaim(&r);
        int gart_error = rv_gart_fini(&r) != 0;

        rv_restore(&r);
        gfx_close(r.r_gd);
        if (pidfile != NULL)
                (void)unlink(pidfile);
        return gart_error ? 1 : 0;
}
