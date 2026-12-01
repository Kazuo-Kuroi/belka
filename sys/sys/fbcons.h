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
 * The console lets the display go, for good: it draws no more, and its
 * mapping goes. Messages go on on the other consoles and in the message
 * buffer; the display, reset or driven by another, is not taken back.
 */
void fbcons_release(void);

/* The terminal's self-test, on a terminal of its own; its failures. */
int fbcons_selftest(void);

#endif /* _SYS_FBCONS_H_ */
