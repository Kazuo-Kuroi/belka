/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-14
 * SPDX-License-Identifier: MIT
 */

/*
 * The display skld takes over: plane 1 of a pipe the firmware left
 * running, in the mode it set, shown from skld's own memory.
 *
 * skld's buffers are pages it allocated for DMA, mapped into the global
 * GTT at the top of the graphics memory aperture: SKL_NBUF framebuffers
 * of the pipe's size, 32 bits a pixel, linear, each in a 1 MB aligned
 * slot whose entries past the buffer point at a scratch page, then a
 * 64x64 ARGB cursor in a 64 KB slot of its own. Every entry in the range
 * is skld's, so the display can read nothing it should not, and the
 * entries found there are put back when it is done. Being in the
 * aperture, the buffers can be drawn on through BAR 2, as the kernel
 * console does when one is lent to it.
 *
 * The plane's registers are double buffered: written, then armed by
 * writing PLANE_SURF, and taken at the start of the next vertical
 * blank, when PLANE_SURFLIVE shows the new surface. The cursor's are
 * armed by writing CUR_BASE. Nothing here sleeps on an interrupt; the
 * frame counter and the live registers are polled.
 */

#define _XOPEN_SOURCE 700

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "skl.h"

#define PAGE            4096u
#define MB              0x100000u
#define POLL_NS         1000000L        /* 1 ms between polls */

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

static uint64_t
pte_rd(const struct skl_disp *d, uint32_t i)
{
        return (uint64_t)rd(d, SKL_GGTT_PTE(i) + 4) << 32 |
            rd(d, SKL_GGTT_PTE(i));
}

/* The high half first: the entry is present only once both are. */
static void
pte_wr(const struct skl_disp *d, uint32_t i, uint64_t v)
{
        wr(d, SKL_GGTT_PTE(i) + 4, (uint32_t)(v >> 32));
        wr(d, SKL_GGTT_PTE(i), (uint32_t)v);
}

static void
pause_ms(void)
{
        struct timespec ts = { 0, POLL_NS };

        (void)nanosleep(&ts, NULL);
}

static uint32_t
round_up(uint32_t v, uint32_t to)
{
        return (v + to - 1) / to * to;
}

/* A plane's surface in bytes, as its registers describe it. */
static uint64_t
surface_bytes(uint32_t ctl, uint32_t stride, uint32_t size)
{
        return (uint64_t)SKL_STRIDE(stride) *
            skl_stride_unit(SKL_PLANE_TILING(ctl)) * (SKL_PSIZE_H(size) + 1);
}

/* Whether blocks start to end of the display buffer are in no one's use. */
static int
ddb_free(const struct skl_disp *d, unsigned int start, unsigned int end)
{
        for (unsigned int p = 0; p < 3; p++) {
                for (unsigned int n = 0; n <= 3; n++) {
                        uint32_t on, b;

                        if (n == 0)
                                on = rd(d, SKL_CUR_CTL(p)) != 0;
                        else
                                on = (rd(d, SKL_PLANE_CTL(p, n)) &
                                    SKL_PLANE_ENABLE) != 0;
                        b = rd(d, SKL_BUF_CFG(p, n));
                        if (on && SKL_BUF_END(b) >= start &&
                            SKL_BUF_START(b) <= end)
                                return 0;
                }
        }
        return 1;
}

/*
 * The firmware may leave the cursor with no share of the display buffer
 * and its watermarks off, and a cursor shown so underruns the pipe. Its
 * own: SKL_CUR_BLOCKS free blocks next to plane 1's, and plane 1's level
 * 0 watermark. That depends only on the pixel rate, the pipe's for
 * both, and the bytes a pixel, 4 for both (Volume 12, Watermark
 * Calculations); the levels above, for low power states, stay off.
 * The cursor's, as found, are saved. 0, or -1 with *why set.
 */
static int
cursor_buffer(struct skl_disp *d, const char **why)
{
        unsigned int p = d->sd_pipe, at;
        uint32_t b = rd(d, SKL_BUF_CFG(p, 1));
        uint32_t wm0 = rd(d, SKL_WM(p, 1, 0));

        d->sd_s_cbuf = rd(d, SKL_BUF_CFG(p, 0));
        for (unsigned int l = 0; l < SKL_WM_LEVELS; l++)
                d->sd_s_cwm[l] = rd(d, SKL_WM(p, 0, l));
        d->sd_s_ctrans = rd(d, SKL_WM_TRANS(p, 0));
        if ((wm0 & SKL_WM_ENABLE) == 0 ||
            SKL_WM_BLOCKS(wm0) >= SKL_CUR_BLOCKS) {
                *why = "plane 1's level 0 watermark is off, or too high "
                    "for the cursor";
                return -1;
        }
        at = SKL_BUF_END(b) + 1;
        if (at + SKL_CUR_BLOCKS - 1 > SKL_DDB_LAST ||
            !ddb_free(d, at, at + SKL_CUR_BLOCKS - 1)) {
                at = SKL_BUF_START(b);
                if (at < SKL_CUR_BLOCKS ||
                    !ddb_free(d, at - SKL_CUR_BLOCKS, at - 1)) {
                        *why = "no room in the display buffer for the "
                            "cursor";
                        return -1;
                }
                at -= SKL_CUR_BLOCKS;
        }
        d->sd_cbuf = (at + SKL_CUR_BLOCKS - 1) << 16 | at;
        d->sd_cwm0 = wm0;
        return 0;
}

/* The cursor's display buffer and watermarks: skld's, or as found. */
static void
cursor_wm(struct skl_disp *d, int ours)
{
        unsigned int p = d->sd_pipe;

        wr(d, SKL_BUF_CFG(p, 0), ours ? d->sd_cbuf : d->sd_s_cbuf);
        for (unsigned int l = 0; l < SKL_WM_LEVELS; l++)
                wr(d, SKL_WM(p, 0, l), ours ? (l == 0 ? d->sd_cwm0 : 0) :
                    d->sd_s_cwm[l]);
        wr(d, SKL_WM_TRANS(p, 0), ours ? 0 : d->sd_s_ctrans);
}

/*
 * The first pipe whose plane 1 is on and whose frames are counting,
 * and its registers, saved. 0, or -1 with *why set.
 */
int
skl_disp_find(struct skl_disp *d, const struct skl_io *io, const char **why)
{
        memset(d, 0, sizeof(*d));
        d->sd_io = *io;
        *why = "no pipe shows plane 1";
        for (unsigned int p = 0; p < 3; p++) {
                uint32_t src = rd(d, SKL_PIPE_SRCSZ(p)), f0;
                int counting = 0;

                if ((rd(d, SKL_PLANE_CTL(p, 1)) & SKL_PLANE_ENABLE) == 0 ||
                    src == 0)
                        continue;
                f0 = rd(d, SKL_PIPE_FRMCNT(p));
                for (unsigned int i = 0; i < 100 && !counting; i++) {
                        pause_ms();
                        counting = rd(d, SKL_PIPE_FRMCNT(p)) != f0;
                }
                if (!counting) {
                        *why = "plane 1 is on, but no frames are counted";
                        continue;
                }
                d->sd_pipe = p;
                d->sd_width = SKL_SRCSZ_W(src) + 1;
                d->sd_height = SKL_SRCSZ_H(src) + 1;
                d->sd_pitch = round_up(d->sd_width * 4, 64);
                if (d->sd_pitch / 64 > 0x3ff) {
                        *why = "the pipe is too wide for a linear plane";
                        return -1;
                }
                d->sd_fbpages = round_up(d->sd_pitch * d->sd_height, PAGE) /
                    PAGE;
                d->sd_s_ctl = rd(d, SKL_PLANE_CTL(p, 1));
                d->sd_s_stride = rd(d, SKL_PLANE_STRIDE(p, 1));
                d->sd_s_pos = rd(d, SKL_PLANE_POS(p, 1));
                d->sd_s_size = rd(d, SKL_PLANE_SIZE(p, 1));
                d->sd_s_offset = rd(d, SKL_PLANE_OFFSET(p, 1));
                d->sd_s_surf = rd(d, SKL_PLANE_SURF(p, 1));
                d->sd_s_cctl = rd(d, SKL_CUR_CTL(p));
                d->sd_s_cbase = rd(d, SKL_CUR_BASE(p));
                d->sd_s_cpos = rd(d, SKL_CUR_POS(p));
                d->sd_s_imr = rd(d, SKL_DE_PIPE_IMR(p));
                d->sd_ctl = (d->sd_s_ctl & ~(SKL_PLANE_FORMAT_MASK |
                    SKL_PLANE_RGBX | SKL_PLANE_TILING_MASK |
                    SKL_PLANE_ALPHA_MASK | SKL_PLANE_ROT_MASK)) |
                    SKL_PLANE_ENABLE | SKL_PLANE_XRGB8888;
                return cursor_buffer(d, why);
        }
        return -1;
}

/*
 * The pages the buffers, the cursor, the blitter's ring and status
 * page, and the scratch page take, in that order.
 */
size_t
skl_disp_npages(const struct skl_disp *d)
{
        return (size_t)SKL_NBUF * d->sd_fbpages + SKL_CUR_PAGES +
            SKL_RING_NPAGES + 1 + 1;
}

/*
 * Where in the GTT: the top of the aperture (aperture bytes of it, of
 * gmsize bytes of graphics memory), clear of the firmware's surface.
 */
int
skl_disp_layout(struct skl_disp *d, uint64_t aperture, uint64_t gmsize,
    const char **why)
{
        uint64_t top = aperture < gmsize ? aperture : gmsize;
        uint64_t fw = SKL_SURF_ADDR(d->sd_s_surf) + surface_bytes(d->sd_s_ctl,
            d->sd_s_stride, d->sd_s_size);
        uint32_t slot = round_up((d->sd_fbpages + SKL_SURF_GUARD) * PAGE, MB);
        uint32_t curslot = round_up((SKL_STATUS_AT + 1) * PAGE,
            SKL_CUR_ALIGN);
        uint64_t total = (uint64_t)SKL_NBUF * slot + curslot;

        top &= ~(uint64_t)(MB - 1);
        if (top > UINT32_MAX + (uint64_t)1)
                top = UINT32_MAX + (uint64_t)1;
        if (total > top || top - total < fw) {
                *why = "the aperture has no room beside the firmware's "
                    "surface";
                return -1;
        }
        d->sd_base = (uint32_t)((top - total) & ~(uint64_t)(MB - 1));
        d->sd_npte = (uint32_t)(total / PAGE);
        for (unsigned int i = 0; i < SKL_NBUF; i++)
                d->sd_buf[i] = d->sd_base + i * slot;
        d->sd_cursor = d->sd_base + SKL_NBUF * slot;
        d->sd_ring = d->sd_cursor + SKL_RING_AT * PAGE;
        d->sd_status = d->sd_cursor + SKL_STATUS_AT * PAGE;
        return 0;
}

/*
 * The range's entries: the ones found saved, then each pointed at its
 * page of pages (skl_disp_npages() of them, as the device sees them),
 * and read back. 0, or -1 if one reads otherwise.
 */
int
skl_ggtt_map(struct skl_disp *d, const uint64_t *pages, size_t npages)
{
        uint32_t first = d->sd_base / PAGE, curfirst = d->sd_cursor / PAGE;
        uint32_t slotpages = (d->sd_buf[1] - d->sd_buf[0]) / PAGE;
        uint64_t scratch;
        int bad = 0;

        if (npages != skl_disp_npages(d) ||
            (d->sd_old = calloc(d->sd_npte, sizeof(uint64_t))) == NULL) {
                errno = EINVAL;
                return -1;
        }
        scratch = pages[npages - 1];
        d->sd_pages = pages;
        for (uint32_t i = 0; i < d->sd_npte; i++)
                d->sd_old[i] = pte_rd(d, first + i);
        d->sd_mapped = 1;
        for (uint32_t i = 0; i < d->sd_npte; i++) {
                uint32_t idx = first + i, k;
                uint64_t a = scratch;

                if (idx >= curfirst) {
                        size_t at = (size_t)SKL_NBUF * d->sd_fbpages;

                        if ((k = idx - curfirst) < SKL_CUR_PAGES)
                                a = pages[at + k];
                        else if (k >= SKL_RING_AT && k <= SKL_STATUS_AT)
                                a = pages[at + SKL_CUR_PAGES + k -
                                    SKL_RING_AT];
                } else if ((k = i % slotpages) < d->sd_fbpages) {
                        a = pages[(size_t)(i / slotpages) * d->sd_fbpages + k];
                }
                pte_wr(d, idx, (a & SKL_PTE_ADDR) | SKL_PTE_PRESENT);
        }
        for (uint32_t i = 0; i < d->sd_npte && !bad; i++)
                bad = (pte_rd(d, first + i) & SKL_PTE_PRESENT) == 0;
        return bad ? -1 : 0;
}

int
skl_ggtt_slot(struct skl_disp *d, unsigned int i, const uint64_t *pages)
{
        uint32_t first = d->sd_buf[i] / PAGE;
        int bad = 0;

        if (i >= SKL_NBUF || !d->sd_mapped || d->sd_pages == NULL) {
                errno = EINVAL;
                return -1;
        }
        if (pages == NULL)
                pages = d->sd_pages + (size_t)i * d->sd_fbpages;
        for (uint32_t k = 0; k < d->sd_fbpages; k++)
                pte_wr(d, first + k, (pages[k] & SKL_PTE_ADDR) |
                    SKL_PTE_PRESENT);
        for (uint32_t k = 0; k < d->sd_fbpages && !bad; k++)
                bad = (pte_rd(d, first + k) & SKL_PTE_ADDR) !=
                    (pages[k] & SKL_PTE_ADDR);
        return bad ? -1 : 0;
}

uint32_t
skl_live(const struct skl_disp *d)
{
        return SKL_SURF_ADDR(rd(d, SKL_PLANE_SURFLIVE(d->sd_pipe, 1)));
}

uint32_t
skl_frame(const struct skl_disp *d)
{
        return rd(d, SKL_PIPE_FRMCNT(d->sd_pipe));
}

/* The entries found put back. */
void
skl_ggtt_unmap(struct skl_disp *d)
{
        if (!d->sd_mapped)
                return;
        for (uint32_t i = 0; i < d->sd_npte; i++)
                pte_wr(d, d->sd_base / PAGE + i, d->sd_old[i]);
        (void)rd(d, SKL_GGTT_PTE(d->sd_base / PAGE));   /* posted */
        d->sd_mapped = 0;
}

void
skl_disp_free(struct skl_disp *d)
{
        free(d->sd_old);
        d->sd_old = NULL;
}

/* Until the frame counter has moved n frames: 0, or -1 after ms. */
int
skl_frame_wait(const struct skl_disp *d, unsigned int n, unsigned int ms)
{
        uint32_t f0 = rd(d, SKL_PIPE_FRMCNT(d->sd_pipe));

        for (unsigned int i = 0; i <= ms; i++) {
                if (rd(d, SKL_PIPE_FRMCNT(d->sd_pipe)) - f0 >= n)
                        return 0;
                pause_ms();
        }
        return -1;
}

/* Buffer i shown from the next vertical blank. */
void
skl_flip(struct skl_disp *d, unsigned int i)
{
        d->sd_front = i;
        wr(d, SKL_PLANE_SURF(d->sd_pipe, 1), d->sd_buf[i]);
}

/* Until the flip is taken: 0, or -1 after ms. */
int
skl_flip_wait(const struct skl_disp *d, unsigned int ms)
{
        uint32_t want = d->sd_buf[d->sd_front];

        for (unsigned int i = 0; i <= ms; i++) {
                if (SKL_SURF_ADDR(rd(d, SKL_PLANE_SURFLIVE(d->sd_pipe, 1))) ==
                    want)
                        return 0;
                pause_ms();
        }
        return -1;
}

/*
 * The plane on buffer 0, linear X:R:G:B, the whole pipe, the cursor
 * off, the pipe's underruns and GTT faults latched (skl_disp_events):
 * 0 once shown, or -1 if the flip is not taken.
 */
int
skl_disp_take(struct skl_disp *d)
{
        unsigned int p = d->sd_pipe;

        wr(d, SKL_PLANE_CTL(p, 1), d->sd_ctl);
        wr(d, SKL_PLANE_STRIDE(p, 1), d->sd_pitch / 64);
        wr(d, SKL_PLANE_POS(p, 1), 0);
        wr(d, SKL_PLANE_SIZE(p, 1), (d->sd_height - 1) << 16 |
            (d->sd_width - 1));
        wr(d, SKL_PLANE_OFFSET(p, 1), 0);
        d->sd_curon = 0;
        d->sd_curpos = 0;
        wr(d, SKL_CUR_CTL(p), 0);
        cursor_wm(d, 1);
        wr(d, SKL_CUR_POS(p), 0);
        wr(d, SKL_CUR_BASE(p), d->sd_cursor);
        wr(d, SKL_DE_PIPE_IMR(p), d->sd_s_imr & ~SKL_DE_WATCH);
        wr(d, SKL_DE_PIPE_IIR(p), SKL_DE_WATCH);
        skl_flip(d, 0);
        return skl_flip_wait(d, 200);
}

/*
 * The pipe's underruns and its plane's and cursor's GTT faults since
 * the last call (or the take): SKL_DE_* bits, cleared as they are read.
 */
uint32_t
skl_disp_events(const struct skl_disp *d)
{
        uint32_t v = rd(d, SKL_DE_PIPE_IIR(d->sd_pipe)) & SKL_DE_WATCH;

        if (v != 0)
                wr(d, SKL_DE_PIPE_IIR(d->sd_pipe), v);
        return v;
}

/* CUR_POS for a top left corner at (x, y): sign and magnitude. */
uint32_t
skl_cursor_pos(int x, int y)
{
        uint32_t v = 0;

        if (y < 0)
                v |= SKL_CUR_Y_NEG | (uint32_t)(-y & 0xfff) << 16;
        else
                v |= (uint32_t)(y & 0xfff) << 16;
        if (x < 0)
                v |= SKL_CUR_X_NEG | (uint32_t)(-x & 0x1fff);
        else
                v |= (uint32_t)(x & 0x1fff);
        return v;
}

/*
 * The cursor's top left at (x, y), kept so that a pixel of it is on
 * the pipe, as it must be; taken at the next vertical blank.
 */
void
skl_cursor_move(struct skl_disp *d, int x, int y)
{
        int w = (int)d->sd_width, h = (int)d->sd_height;

        if (x < 1 - SKL_CUR_SIZE)
                x = 1 - SKL_CUR_SIZE;
        if (x > w - 1)
                x = w - 1;
        if (y < 1 - SKL_CUR_SIZE)
                y = 1 - SKL_CUR_SIZE;
        if (y > h - 1)
                y = h - 1;
        d->sd_curpos = skl_cursor_pos(x, y);
        wr(d, SKL_CUR_POS(d->sd_pipe), d->sd_curpos);
        wr(d, SKL_CUR_BASE(d->sd_pipe), d->sd_cursor);
}

void
skl_cursor_show(struct skl_disp *d, int on)
{
        d->sd_curon = on;
        wr(d, SKL_CUR_CTL(d->sd_pipe), on ? SKL_CUR_MODE_ARGB64 : 0);
        wr(d, SKL_CUR_BASE(d->sd_pipe), d->sd_cursor);
}

/*
 * The writes that show buffer i for the console, at a panic: the
 * plane as skld sets it, the cursor off, and the surface last, which
 * arms them. Into show (SKL_CONS_NSHOW of them).
 */
void
skl_cons_show(const struct skl_disp *d, unsigned int i,
    struct pci_ioreg *show)
{
        unsigned int p = d->sd_pipe, n = 0;
        const uint32_t all = 0xffffffffU;

        show[n++] = (struct pci_ioreg){ SKL_BAR_MMIO, SKL_PLANE_CTL(p, 1),
            d->sd_ctl, all };
        show[n++] = (struct pci_ioreg){ SKL_BAR_MMIO, SKL_PLANE_STRIDE(p, 1),
            d->sd_pitch / 64, all };
        show[n++] = (struct pci_ioreg){ SKL_BAR_MMIO, SKL_PLANE_POS(p, 1),
            0, all };
        show[n++] = (struct pci_ioreg){ SKL_BAR_MMIO, SKL_PLANE_SIZE(p, 1),
            (d->sd_height - 1) << 16 | (d->sd_width - 1), all };
        show[n++] = (struct pci_ioreg){ SKL_BAR_MMIO, SKL_PLANE_OFFSET(p, 1),
            0, all };
        show[n++] = (struct pci_ioreg){ SKL_BAR_MMIO, SKL_CUR_CTL(p), 0, all };
        show[n++] = (struct pci_ioreg){ SKL_BAR_MMIO, SKL_CUR_BASE(p),
            d->sd_cursor, all };
        show[n++] = (struct pci_ioreg){ SKL_BAR_MMIO, SKL_PLANE_SURF(p, 1),
            d->sd_buf[i], all };
}

/*
 * The plane and cursor as they were found, the firmware's surface
 * shown again, then, two frames on, the GTT's entries put back. 0, or
 * -1 if the display did not take the old surface (the entries are put
 * back all the same).
 */
int
skl_disp_restore(struct skl_disp *d)
{
        unsigned int p = d->sd_pipe;
        int bad;

        wr(d, SKL_CUR_CTL(p), d->sd_s_cctl);
        wr(d, SKL_CUR_POS(p), d->sd_s_cpos);
        wr(d, SKL_CUR_BASE(p), d->sd_s_cbase);
        wr(d, SKL_PLANE_CTL(p, 1), d->sd_s_ctl);
        wr(d, SKL_PLANE_STRIDE(p, 1), d->sd_s_stride);
        wr(d, SKL_PLANE_POS(p, 1), d->sd_s_pos);
        wr(d, SKL_PLANE_SIZE(p, 1), d->sd_s_size);
        wr(d, SKL_PLANE_OFFSET(p, 1), d->sd_s_offset);
        wr(d, SKL_PLANE_SURF(p, 1), d->sd_s_surf);
        bad = 1;
        for (unsigned int i = 0; i <= 200 && bad; i++) {
                bad = SKL_SURF_ADDR(rd(d, SKL_PLANE_SURFLIVE(p, 1))) !=
                    SKL_SURF_ADDR(d->sd_s_surf);
                if (bad)
                        pause_ms();
        }
        (void)skl_frame_wait(d, 2, 200);
        cursor_wm(d, 0);
        wr(d, SKL_DE_PIPE_IMR(p), d->sd_s_imr);
        wr(d, SKL_DE_PIPE_IIR(p), SKL_DE_WATCH);
        skl_ggtt_unmap(d);
        return bad ? -1 : 0;
}

/*
 * Whether all is as found: 0, or the offset of the first register (or
 * GTT entry) that is not, what it reads and what it read.
 */
uint32_t
skl_disp_check(const struct skl_disp *d, uint32_t *got, uint32_t *want)
{
        unsigned int p = d->sd_pipe;
        const struct {
                uint32_t        off, val;
        } regs[] = {
                { SKL_PLANE_CTL(p, 1), d->sd_s_ctl },
                { SKL_PLANE_STRIDE(p, 1), d->sd_s_stride },
                { SKL_PLANE_POS(p, 1), d->sd_s_pos },
                { SKL_PLANE_SIZE(p, 1), d->sd_s_size },
                { SKL_PLANE_OFFSET(p, 1), d->sd_s_offset },
                { SKL_PLANE_SURF(p, 1), d->sd_s_surf },
                { SKL_CUR_CTL(p), d->sd_s_cctl },
                { SKL_CUR_BASE(p), d->sd_s_cbase },
                { SKL_CUR_POS(p), d->sd_s_cpos },
                { SKL_DE_PIPE_IMR(p), d->sd_s_imr },
                { SKL_BUF_CFG(p, 0), d->sd_s_cbuf },
                { SKL_WM(p, 0, 0), d->sd_s_cwm[0] },
                { SKL_WM(p, 0, 1), d->sd_s_cwm[1] },
                { SKL_WM(p, 0, 2), d->sd_s_cwm[2] },
                { SKL_WM(p, 0, 3), d->sd_s_cwm[3] },
                { SKL_WM(p, 0, 4), d->sd_s_cwm[4] },
                { SKL_WM(p, 0, 5), d->sd_s_cwm[5] },
                { SKL_WM(p, 0, 6), d->sd_s_cwm[6] },
                { SKL_WM(p, 0, 7), d->sd_s_cwm[7] },
                { SKL_WM_TRANS(p, 0), d->sd_s_ctrans },
        };

        for (size_t i = 0; i < sizeof(regs) / sizeof(regs[0]); i++) {
                if ((*got = rd(d, regs[i].off)) != regs[i].val) {
                        *want = regs[i].val;
                        return regs[i].off;
                }
        }
        for (uint32_t i = 0; d->sd_old != NULL && i < d->sd_npte; i++) {
                uint32_t idx = d->sd_base / PAGE + i;
                uint64_t v = pte_rd(d, idx);

                if (v != d->sd_old[i]) {
                        *got = (uint32_t)v;
                        *want = (uint32_t)d->sd_old[i];
                        return SKL_GGTT_PTE(idx);
                }
        }
        return 0;
}
