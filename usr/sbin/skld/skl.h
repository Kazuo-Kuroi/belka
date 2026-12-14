/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-13
 * SPDX-License-Identifier: MIT
 */

/*
 * skld: a Skylake display driver in user mode, on libgfx. Its parts:
 *   - the program (skld.c): the GPU found and claimed, its registers
 *     mapped, the watchdog, -d and -T;
 *   - the state dump (skl_dump.c): the display as the firmware or a
 *     previous driver left it, read through a register callback so it
 *     can be checked against a made-up register file.
 */

#ifndef _SKL_H_
#define _SKL_H_

#include <stdint.h>
#include <stdio.h>

#include "../../lib/libgfx/gfx.h"
#include "sklreg.h"

/* A register read: its value at offset off. */
typedef uint32_t skl_rd_t(void *, uint32_t);

/*
 * The display's state, decoded, to f: power wells, clocks, ports,
 * transcoders, pipes and planes. With raw, every register read is also
 * printed, as offset and value.
 */
void skl_dump(FILE *f, skl_rd_t *rd, void *arg, int raw);

/* Names, for the dump and its test. */
const char *skl_ddi_name(unsigned int);         /* 0-4: "A".."E" */
const char *skl_trans_name(unsigned int);       /* 0-3: "A".."EDP" */
const char *skl_format_name(unsigned int);      /* PLANE_CTL's format */

#endif /* _SKL_H_ */
