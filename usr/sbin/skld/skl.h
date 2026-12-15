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

#include <stddef.h>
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

/* An HDMI DPLL's symbol clock in kHz, and its DCO and divider; 0 if bad. */
unsigned int skl_hdmi_khz(uint32_t, uint32_t, unsigned int *, unsigned int *);

/* Bytes in a unit of PLANE_STRIDE, for a tiling (PLANE_CTL's field). */
unsigned int skl_stride_unit(unsigned int);

/* Names, for the dump and its test. */
const char *skl_ddi_name(unsigned int);         /* 0-4: "A".."E" */
const char *skl_trans_name(unsigned int);       /* 0-3: "A".."EDP" */
const char *skl_format_name(unsigned int);      /* PLANE_CTL's format */

/* --- The display skld takes over (skl_disp.c). --- */

/* A register write: v at offset off. */
typedef void skl_wr_t(void *, uint32_t, uint32_t);

struct skl_io {
        skl_rd_t        *rd;
        skl_wr_t        *wr;
        void            *arg;
};

#define SKL_NBUF        3       /* two to flip between, one for the console */
#define SKL_CONS_BUF    2
#define SKL_CUR_SIZE    64      /* the cursor: 64x64, 32 bits a pixel */
#define SKL_CUR_PAGES   4
#define SKL_CONS_NSHOW  8       /* the writes that show the console */

struct skl_disp {
        struct skl_io   sd_io;
        unsigned int    sd_pipe;
        unsigned int    sd_width, sd_height;
        uint32_t        sd_pitch;       /* bytes a line, a multiple of 64 */
        uint32_t        sd_fbpages;     /* pages a buffer */
        uint32_t        sd_base;        /* skld's range in the GTT: its */
        uint32_t        sd_npte;        /* graphics address, its entries */
        uint32_t        sd_buf[SKL_NBUF];       /* graphics addresses */
        uint32_t        sd_cursor;
        uint64_t        *sd_old;        /* the range's entries, as found */
        int             sd_mapped;
        uint32_t        sd_ctl;         /* PLANE_CTL, as skld sets it */
        unsigned int    sd_front;       /* the buffer shown */
        int             sd_curon;
        uint32_t        sd_curpos;
        /* The plane's and cursor's registers, as found. */
        uint32_t        sd_s_ctl, sd_s_stride, sd_s_pos, sd_s_size;
        uint32_t        sd_s_offset, sd_s_surf;
        uint32_t        sd_s_cctl, sd_s_cbase, sd_s_cpos;
        uint32_t        sd_s_imr;       /* the pipe's interrupt mask */
        uint32_t        sd_s_cbuf;      /* the cursor's display buffer, */
        uint32_t        sd_s_cwm[SKL_WM_LEVELS];        /* watermarks */
        uint32_t        sd_s_ctrans;    /* and transition watermark */
        uint32_t        sd_cbuf, sd_cwm0;       /* skld's for the cursor */
};

int skl_disp_find(struct skl_disp *, const struct skl_io *, const char **);
size_t skl_disp_npages(const struct skl_disp *);
int skl_disp_layout(struct skl_disp *, uint64_t, uint64_t, const char **);
int skl_ggtt_map(struct skl_disp *, const uint64_t *, size_t);
void skl_ggtt_unmap(struct skl_disp *);
void skl_disp_free(struct skl_disp *);
int skl_disp_take(struct skl_disp *);
int skl_frame_wait(const struct skl_disp *, unsigned int, unsigned int);
void skl_flip(struct skl_disp *, unsigned int);
int skl_flip_wait(const struct skl_disp *, unsigned int);
uint32_t skl_disp_events(const struct skl_disp *);
uint32_t skl_cursor_pos(int, int);
void skl_cursor_move(struct skl_disp *, int, int);
void skl_cursor_show(struct skl_disp *, int);
void skl_cons_show(const struct skl_disp *, unsigned int, struct pci_ioreg *);
int skl_disp_restore(struct skl_disp *);
uint32_t skl_disp_check(const struct skl_disp *, uint32_t *, uint32_t *);

#endif /* _SKL_H_ */
