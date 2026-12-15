/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-26
 * SPDX-License-Identifier: MIT
 */

#ifndef _SYS_FBCONS_H_
#define _SYS_FBCONS_H_

#include <stddef.h>
#include <stdint.h>

/*
 * A VT100 console mirror on a 32-bit RGB framebuffer: its pixels, width,
 * height, pitch in bytes, and the bit positions of red, green and blue;
 * and the physical address and length the pixels are mapped from.
 */
void fbcons_init(volatile uint32_t *, size_t, size_t, size_t, unsigned int,
    unsigned int, unsigned int, uint64_t, size_t);

/*
 * Whether the framebuffer the console draws on lies, in part, in the
 * physical range [base, base + size): a device that has it, being
 * claimed, takes the display (fbcons_release).
 */
int fbcons_within(uint64_t, uint64_t);

/*
 * The console lets the display go: it draws no more, and its mapping
 * goes. Messages go on on the other consoles and in the message buffer.
 * The display, reset or driven by another, is not taken back, unless
 * the device it is in is left running as the firmware set it up.
 */
void fbcons_release(void);

/*
 * The boot display, let go, taken back if it lies in [base, base +
 * size): the device that has it is left running as the firmware set it
 * up (its claimant said so, PCIIOC_KEEP). The console draws on it
 * again, from a clear screen. 1 if it did.
 */
int fbcons_restore(uint64_t, uint64_t);

/*
 * A driver lends the console its display: width by height pixels of
 * 32 bits, pitch bytes apart, red, green and blue at the shifts. The
 * console draws on it from now on, in place of the boot display, and
 * show (with arg), if not NULL, puts it on the screen when the system
 * panics. 0, or EBUSY (one is lent already) or EINVAL (too small).
 */
int fbcons_lend(volatile uint32_t *, size_t, size_t, size_t,
    const unsigned int *, void (*)(void *), void *);

/*
 * The lent display taken back: the console draws on it no more, and
 * goes back to the boot display if it still has that.
 */
void fbcons_reclaim(void);

/* The terminal's self-test, on a terminal of its own; its failures. */
int fbcons_selftest(void);

#endif /* _SYS_FBCONS_H_ */
