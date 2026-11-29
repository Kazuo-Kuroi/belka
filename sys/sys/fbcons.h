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
 * height, pitch in bytes, and the bit positions of red, green and blue.
 */
void fbcons_init(volatile uint32_t *, size_t, size_t, size_t, unsigned int,
    unsigned int, unsigned int);

/* The terminal's self-test, on a terminal of its own; its failures. */
int fbcons_selftest(void);

#endif /* _SYS_FBCONS_H_ */
