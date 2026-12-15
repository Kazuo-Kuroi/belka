/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-15
 * SPDX-License-Identifier: MIT
 */

/*
 * The blitter's command streamer (BCS) in ring buffer mode, the way
 * Volume 6 (Command Stream Programming) and Volume 2c's ring buffer
 * registers describe it: with execlists off the copy engine has no
 * context, and the ring is four registers (start, control, head and
 * tail). Software writes commands at the tail, moves the tail register
 * past them, and the engine parses up to it, the head following.
 *
 * Commands go in the ring itself, never in a batch buffer, so the ring
 * is privileged and each address in a command is a graphics address in
 * the GGTT: skld's own buffers, and the status page a fence writes to.
 * A fence is an MI_FLUSH_DW whose post-sync operation writes a QWord,
 * the fence's number, there; the flush first waits for the blits
 * before it, and leaves memory coherent with the CPU (Volume 2a).
 *
 * The ring is 16 KB; a command never straddles its end, which is
 * padded with MI_NOOPs instead, and the tail always lands on a QWord.
 * Before writing, skld waits for the head to leave room, keeping a
 * QWord free so a full ring is never taken for an empty one.
 *
 * Waking: the GT may sleep (RC6) when nothing has asked it not to. The
 * Skylake manuals name MULTIFORCEWAKE (0xa188) for asking and GTSP1
 * (0x130044) for the answer, and no more; skld asks with bit 0, waits
 * briefly for the grant, and goes on either way, since the ring's
 * registers reading back what was written is the real test. On a
 * GPU whose firmware never enabled RC6, as here, the GT is awake.
 *
 * Interrupts: each fence ends with MI_USER_INTERRUPT. When the caller
 * can sleep on the GPU's MSI (b_irqwait), the engine's user interrupt
 * is unmasked in its own IMR, enabled in GT Interrupt 0 (bit 16, the
 * blitter's half) and let through MASTER_INT_CTL, all saved first and
 * put back at the stop. The NUC's blitter drops the CPU's writes to its
 * own IMR, so if the write does not read back, the engine loads it
 * with MI_LOAD_REGISTER_IMM (and puts it back the same way at the
 * stop); if that does not read back either, fences are polled. A
 * waiter checks its fence, sleeps, and on
 * waking turns the master enable off, clears GT Interrupt 0's bit and
 * turns it on again, so that anything still pending raises a new MSI.
 *
 * Hangs: commands left (the head short of the tail) and the active
 * head not moving for 100 ms. The reset is Volume 2c's: RESET_CTRL's
 * Request Reset, waited on for Ready for Reset, then GDRST's blitter
 * bit, which the hardware clears when done; the ring is set up again,
 * empty, and the fences not yet passed read as passed (their work is
 * lost; b_resets counts the resets), so that no waiter waits for
 * ever.
 *
 * Stopping: wait for the head to reach the tail, set MI_MODE's Stop
 * Rings and wait for Rings Idle, then put the four registers back as
 * found (the ring disabled), clear Stop Rings, and release the wake.
 */

#include <string.h>

#include "skl.h"

#define WAKE_US         50000           /* the GT's grant */
#define IDLE_US         100000          /* a ring of blits drained */
#define SPACE_US        1000000         /* room in the ring */
#define HANG_MS         100             /* the active head not moving */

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
head(const struct skl_disp *d)
{
        return rd(d, SKL_BCS_HEAD) & SKL_RING_HEAD_MASK;
}

/* Bytes free between the tail and the head, a QWord kept back. */
static uint32_t
room(const struct skl_disp *d, const struct skl_bcs *b)
{
        return (head(d) - b->b_tail - 8) & (b->b_size - 1);
}

static int
wait_room(struct skl_disp *d, struct skl_bcs *b, uint32_t bytes)
{
        uint64_t until = skl_now_us() + SPACE_US;

        while (room(d, b) < bytes)
                if (skl_now_us() >= until)
                        return -1;
        return 0;
}

static void
emit(struct skl_bcs *b, uint32_t v)
{
        b->b_ring[b->b_tail / 4] = v;
        b->b_tail = (b->b_tail + 4) & (b->b_size - 1);
}

/*
 * Room for n DWords that do not straddle the ring's end (padded with
 * MI_NOOPs when they would): 0, or -1 if the engine does not free it.
 */
static int
begin(struct skl_disp *d, struct skl_bcs *b, unsigned int n)
{
        uint32_t bytes = (n + 1) * 4;   /* and a QWord's padding */

        if (b->b_tail + bytes > b->b_size) {
                if (wait_room(d, b, b->b_size - b->b_tail) != 0)
                        return -1;
                while (b->b_tail != 0)
                        emit(b, SKL_MI_NOOP);
        }
        return wait_room(d, b, bytes);
}

/* The commands written so far handed to the engine. */
static void
advance(struct skl_disp *d, struct skl_bcs *b)
{
        if ((b->b_tail & 7) != 0)
                emit(b, SKL_MI_NOOP);
        b->b_sync();
        wr(d, SKL_BCS_TAIL, b->b_tail);
}

/*
 * The engine's IMR loaded by the engine itself (MI_LOAD_REGISTER_IMM,
 * Volume 2a), and the ring drained so that it has been.
 */
static void
imr_lri(struct skl_disp *d, struct skl_bcs *b, uint32_t v)
{
        if (begin(d, b, 3) != 0)
                return;
        emit(b, SKL_MI_LOAD_REGISTER_IMM | 1u);
        emit(b, SKL_BCS_IMR);
        emit(b, v);
        advance(d, b);
        (void)wait_for(d, SKL_BCS_HEAD, SKL_RING_HEAD_MASK, b->b_tail,
            IDLE_US);
}

/*
 * The ring empty and enabled at b_gring, its engine's user interrupt
 * unmasked if interrupts are taken: 0, or -1 if the registers do not
 * read back.
 */
static void user_on(struct skl_disp *, struct skl_bcs *);

static int
ring_on(struct skl_disp *d, struct skl_bcs *b)
{
        uint32_t ctl = SKL_RING_PAGES(b->b_size / 4096) | SKL_RING_ENABLE;

        for (uint32_t i = 0; i < b->b_size / 4; i++)
                b->b_ring[i] = SKL_MI_NOOP;
        b->b_sync();
        wr(d, SKL_BCS_CTL, 0);
        wr(d, SKL_BCS_HEAD, 0);
        wr(d, SKL_BCS_TAIL, 0);
        wr(d, SKL_BCS_START, b->b_gring);
        wr(d, SKL_BCS_CTL, ctl);
        b->b_tail = 0;
        if (rd(d, SKL_BCS_START) != b->b_gring ||
            (rd(d, SKL_BCS_CTL) & (SKL_RING_PAGES(512) | SKL_RING_ENABLE)) !=
            ctl || head(d) != 0)
                return -1;
        if (b->b_irqwait != NULL)
                user_on(d, b);
        return 0;
}

/*
 * The engine's user interrupt unmasked in its own IMR. Volume 6 lists
 * that IMR among the engine's context registers, and the NUC's blitter
 * kept it all ones when the CPU wrote it; so if the CPU's write does not
 * read back, the engine loads it itself (MI_LOAD_REGISTER_IMM, Volume
 * 2a), and if that does not either, fences are polled. b_imr_by says
 * which.
 */
static void
user_on(struct skl_disp *d, struct skl_bcs *b)
{
        wr(d, SKL_BCS_IMR, ~SKL_BCS_USER);
        b->b_imr_read = rd(d, SKL_BCS_IMR);
        if ((b->b_imr_read & SKL_BCS_USER) == 0) {
                b->b_imr_by = SKL_IMR_BY_CPU;
                return;
        }
        imr_lri(d, b, ~SKL_BCS_USER);
        b->b_imr_read = rd(d, SKL_BCS_IMR);
        if ((b->b_imr_read & SKL_BCS_USER) == 0) {
                b->b_imr_by = SKL_IMR_BY_ENGINE;
                return;
        }
        b->b_imr_by = SKL_IMR_BY_NONE;
        b->b_irqwait = NULL;
}

/*
 * The blitter's user interrupt let through to the GPU's MSI (Volume 2c,
 * GT Interrupt 0 and MASTER_INT_CTL), the registers saved first.
 */
static void
irq_on(struct skl_disp *d, struct skl_bcs *b)
{
        b->b_s_master = rd(d, SKL_MASTER_INT_CTL) & SKL_MASTER_ENABLE;
        b->b_s_gtimr = rd(d, SKL_GT0_IMR);
        b->b_s_gtier = rd(d, SKL_GT0_IER);
        b->b_s_imr = rd(d, SKL_BCS_IMR);
        wr(d, SKL_GT0_IIR, SKL_GT0_BCS_USER);
        wr(d, SKL_GT0_IER, b->b_s_gtier | SKL_GT0_BCS_USER);
        wr(d, SKL_GT0_IMR, b->b_s_gtimr & ~SKL_GT0_BCS_USER);
        wr(d, SKL_MASTER_INT_CTL, SKL_MASTER_ENABLE);
}

static void
irq_off(struct skl_disp *d, struct skl_bcs *b)
{
        wr(d, SKL_MASTER_INT_CTL, b->b_s_master);
        wr(d, SKL_BCS_IMR, b->b_s_imr);
        wr(d, SKL_GT0_IMR, b->b_s_gtimr);
        wr(d, SKL_GT0_IER, b->b_s_gtier);
        wr(d, SKL_GT0_IIR, SKL_GT0_BCS_USER);
}

int
skl_bcs_start(struct skl_disp *d, struct skl_bcs *b, const char **why)
{
        b->b_on = 0;
        if ((rd(d, SKL_BCS_GFX_MODE) & SKL_GFX_MODE_EXECLIST) != 0) {
                *why = "the blitter is in execlist mode";
                return -1;
        }
        b->b_s_ctl = rd(d, SKL_BCS_CTL);
        b->b_s_start = rd(d, SKL_BCS_START);
        b->b_s_head = rd(d, SKL_BCS_HEAD);
        b->b_s_tail = rd(d, SKL_BCS_TAIL);
        if ((b->b_s_ctl & SKL_RING_ENABLE) != 0) {
                *why = "the blitter's ring is already in use";
                return -1;
        }
        wr(d, SKL_MULTIFORCEWAKE, SKL_MASKED(SKL_FORCEWAKE_KERNEL));
        b->b_woken = wait_for(d, SKL_GTSP1, SKL_FORCEWAKE_KERNEL,
            SKL_FORCEWAKE_KERNEL, WAKE_US) == 0;

        b->b_status[0] = 0;
        b->b_seq = 0;
        b->b_nirq = 0;
        b->b_resets = 0;
        b->b_on = 1;
        b->b_imr_by = 0;
        b->b_irqs_set = b->b_irqwait != NULL;
        if (b->b_irqs_set)
                irq_on(d, b);
        if (ring_on(d, b) != 0) {
                (void)skl_bcs_stop(d, b);
                *why = "the blitter's ring registers do not read back (is "
                    "the GT asleep?)";
                return -1;
        }
        return 0;
}

/*
 * A rectangle w by h at (x, y) of the 32-bit linear surface at graphics
 * address dst, pitch bytes a line, filled with argb: XY_COLOR_BLT. 0, or
 * -1 if the ring has no room.
 */
int
skl_bcs_fill(struct skl_disp *d, struct skl_bcs *b, uint32_t dst,
    uint32_t pitch, int x, int y, int w, int h, uint32_t argb)
{
        if (begin(d, b, 7) != 0)
                return -1;
        emit(b, SKL_XY_COLOR_BLT | SKL_BLT_WRITE_ARGB);
        emit(b, SKL_BR13_32BPP | SKL_BR13_ROP(SKL_ROP_PATCOPY) |
            (pitch & 0xffff));
        emit(b, (uint32_t)(y & 0xffff) << 16 | (uint32_t)(x & 0xffff));
        emit(b, (uint32_t)((y + h) & 0xffff) << 16 |
            (uint32_t)((x + w) & 0xffff));
        emit(b, dst);
        emit(b, 0);
        emit(b, argb);
        advance(d, b);
        return 0;
}

/*
 * The w by h rectangle at (sx, sy) of the surface at src copied to (dx,
 * dy) of the one at dst, both 32-bit and linear: XY_SRC_COPY_BLT, which
 * handles overlap itself. 0, or -1 if the ring has no room.
 */
int
skl_bcs_copy(struct skl_disp *d, struct skl_bcs *b, uint32_t dst,
    uint32_t dpitch, int dx, int dy, uint32_t src, uint32_t spitch, int sx,
    int sy, int w, int h)
{
        if (begin(d, b, 10) != 0)
                return -1;
        emit(b, SKL_XY_SRC_COPY_BLT | SKL_BLT_WRITE_ARGB);
        emit(b, SKL_BR13_32BPP | SKL_BR13_ROP(SKL_ROP_SRCCOPY) |
            (dpitch & 0xffff));
        emit(b, (uint32_t)(dy & 0xffff) << 16 | (uint32_t)(dx & 0xffff));
        emit(b, (uint32_t)((dy + h) & 0xffff) << 16 |
            (uint32_t)((dx + w) & 0xffff));
        emit(b, dst);
        emit(b, 0);
        emit(b, (uint32_t)(sy & 0xffff) << 16 | (uint32_t)(sx & 0xffff));
        emit(b, spitch & 0xffff);
        emit(b, src);
        emit(b, 0);
        advance(d, b);
        return 0;
}

/*
 * A fence after the commands so far: MI_FLUSH_DW writing its number to
 * the status page once they are done. Its number in *seq; 0, or -1 if
 * the ring has no room.
 */
int
skl_bcs_fence(struct skl_disp *d, struct skl_bcs *b, uint32_t *seq)
{
        if (begin(d, b, 6) != 0)
                return -1;
        b->b_seq++;
        emit(b, SKL_MI_FLUSH_DW | SKL_FLUSH_POST_QWORD | SKL_FLUSH_LEN_QWORD);
        emit(b, b->b_gstatus);
        emit(b, 0);
        emit(b, b->b_seq);
        emit(b, 0);
        emit(b, SKL_MI_USER_INTERRUPT);
        advance(d, b);
        *seq = b->b_seq;
        return 0;
}

/* The number of the last fence the engine has passed. */
uint32_t
skl_bcs_done(const struct skl_bcs *b)
{
        return b->b_status[0];
}

/*
 * Wait up to ms for fence seq: 0, or -1 if the engine has not passed it.
 * With interrupts, sleep till the blitter's user interrupt (each fence
 * ends with one), then acknowledge it: the master enable off, GT
 * Interrupt 0's blitter bits cleared, and the enable back, so that one
 * still pending makes a fresh edge for the MSI. Else, poll.
 */
int
skl_bcs_wait(struct skl_disp *d, struct skl_bcs *b, uint32_t seq,
    unsigned int ms)
{
        uint64_t now, until = skl_now_us() + (uint64_t)ms * 1000;

        for (;;) {
                uint32_t iir;
                int n;

                if ((int32_t)(skl_bcs_done(b) - seq) >= 0)
                        return 0;
                if ((now = skl_now_us()) >= until)
                        return -1;
                if (b->b_irqwait == NULL)
                        continue;
                n = b->b_irqwait((unsigned int)((until - now + 999) / 1000));
                if (n < 0)
                        return -1;
                if (n == 0)
                        continue;
                wr(d, SKL_MASTER_INT_CTL, 0);
                iir = rd(d, SKL_GT0_IIR) & SKL_GT0_BCS_USER;
                if (iir != 0) {
                        wr(d, SKL_GT0_IIR, iir);
                        b->b_nirq++;
                }
                wr(d, SKL_MASTER_INT_CTL, SKL_MASTER_ENABLE);
        }
}

/*
 * The engine held till the 32-bit word at graphics address at equals
 * val: MI_SEMAPHORE_WAIT, polling, on a GGTT address. 0, or -1 if the
 * ring has no room.
 */
int
skl_bcs_hold(struct skl_disp *d, struct skl_bcs *b, uint32_t at, uint32_t val)
{
        if (begin(d, b, 4) != 0)
                return -1;
        emit(b, SKL_MI_SEMAPHORE_WAIT | SKL_SEM_GGTT | SKL_SEM_POLL |
            SKL_SEM_EQUAL | 2u);
        emit(b, val);
        emit(b, at);
        emit(b, 0);
        advance(d, b);
        return 0;
}

/*
 * Hung: commands left to parse, and the active head not moving in
 * HANG_MS. 1 if so, else 0.
 */
int
skl_bcs_hung(struct skl_disp *d, struct skl_bcs *b)
{
        uint32_t a = rd(d, SKL_BCS_ACTHD);
        uint64_t until = skl_now_us() + HANG_MS * 1000;

        while (skl_now_us() < until)
                if (head(d) == b->b_tail || rd(d, SKL_BCS_ACTHD) != a)
                        return 0;
        return head(d) != b->b_tail;
}

/*
 * The blitter reset by itself (Volume 2c, RESET_CTRL and GDRST): the
 * engine asked to get ready, its soft reset begun and waited on, then
 * the ring set up again, empty. Fences not yet passed never will be:
 * the last asked for becomes the last passed. 0, or -1 (why says).
 */
int
skl_bcs_reset(struct skl_disp *d, struct skl_bcs *b, const char **why)
{
        wr(d, SKL_BCS_RESET_CTRL, SKL_MASKED(SKL_RESET_REQUEST));
        if (wait_for(d, SKL_BCS_RESET_CTRL, SKL_RESET_READY, SKL_RESET_READY,
            IDLE_US) != 0) {
                wr(d, SKL_BCS_RESET_CTRL, SKL_UNMASKED(SKL_RESET_REQUEST));
                *why = "the blitter did not get ready for its reset";
                return -1;
        }
        wr(d, SKL_GDRST, SKL_GDRST_BLITTER);
        if (wait_for(d, SKL_GDRST, SKL_GDRST_BLITTER, 0, IDLE_US) != 0) {
                *why = "the blitter's reset did not finish";
                return -1;
        }
        b->b_resets++;
        b->b_status[0] = b->b_seq;
        if (ring_on(d, b) != 0) {
                *why = "the blitter's ring registers do not read back after "
                    "its reset";
                return -1;
        }
        return 0;
}

/*
 * The ring drained and stopped, its registers put back as found and the
 * wake released: 0, or -1 if the engine did not drain or idle (it is
 * stopped all the same).
 */
int
skl_bcs_stop(struct skl_disp *d, struct skl_bcs *b)
{
        int bad = 0;

        if (!b->b_on)
                return 0;
        if (b->b_imr_by == SKL_IMR_BY_ENGINE)   /* the CPU cannot */
                imr_lri(d, b, b->b_s_imr);
        if (wait_for(d, SKL_BCS_HEAD, SKL_RING_HEAD_MASK, b->b_tail,
            IDLE_US) != 0)
                bad = 1;
        wr(d, SKL_BCS_MI_MODE, SKL_MASKED(SKL_MI_MODE_STOP));
        if (wait_for(d, SKL_BCS_MI_MODE, SKL_MI_MODE_IDLE, SKL_MI_MODE_IDLE,
            IDLE_US) != 0)
                bad = 1;
        wr(d, SKL_BCS_CTL, b->b_s_ctl);
        wr(d, SKL_BCS_HEAD, b->b_s_head);
        wr(d, SKL_BCS_TAIL, b->b_s_tail);
        wr(d, SKL_BCS_START, b->b_s_start);
        wr(d, SKL_BCS_MI_MODE, SKL_UNMASKED(SKL_MI_MODE_STOP));
        if (b->b_irqs_set)
                irq_off(d, b);
        wr(d, SKL_MULTIFORCEWAKE, SKL_UNMASKED(SKL_FORCEWAKE_KERNEL));
        b->b_on = 0;
        return bad ? -1 : 0;
}

/*
 * The ring's registers against those found: 0, or the first that differs
 * (its value in *got, the one found in *want).
 */
uint32_t
skl_bcs_check(const struct skl_disp *d, const struct skl_bcs *b,
    uint32_t *got, uint32_t *want)
{
        const struct { uint32_t off, val, mask; } regs[] = {
                { SKL_BCS_CTL, b->b_s_ctl, ~0u },
                { SKL_BCS_START, b->b_s_start, ~0u },
                { SKL_BCS_HEAD, b->b_s_head, SKL_RING_HEAD_MASK },
                { SKL_BCS_TAIL, b->b_s_tail, SKL_RING_TAIL_MASK },
                { SKL_MASTER_INT_CTL, b->b_s_master, SKL_MASTER_ENABLE },
                { SKL_BCS_IMR, b->b_s_imr, ~0u },
                { SKL_GT0_IMR, b->b_s_gtimr, ~0u },
                { SKL_GT0_IER, b->b_s_gtier, ~0u },
        };
        size_t n = b->b_irqs_set ? 8 : 4;

        for (size_t i = 0; i < n; i++) {
                uint32_t v = rd(d, regs[i].off) & regs[i].mask;

                if (v != (regs[i].val & regs[i].mask)) {
                        *got = v;
                        *want = regs[i].val & regs[i].mask;
                        return regs[i].off;
                }
        }
        return 0;
}
