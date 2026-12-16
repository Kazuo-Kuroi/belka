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
 *     can be checked against a made-up register file;
 *   - the display it takes over (skl_disp.c);
 *   - a monitor's EDID (skl_edid.c), over GMBUS or a DisplayPort AUX
 *     channel, decoded;
 *   - the display service (skl_serve.c), the display protocol served
 *     over the display taken.
 */

#ifndef _SKL_H_
#define _SKL_H_

#include <stddef.h>
#include <stdint.h>
#include <signal.h>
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

/* --- Modes and EDIDs (skl_mode.c, skl_edid.c). --- */

#define SKL_EDID_ADDR   0x50            /* the EDID's I2C address */
#define SKL_EDID_BLOCK  128
#define SKL_EDID_BLOCKS 4               /* read at most: 512 bytes */
#define SKL_EDID_MODES  16
#define SKL_EDID_VICS   32
#define SKL_GMBUS_MAX   256

struct skl_mode {
        unsigned int    sm_khz;                 /* pixel clock */
        unsigned int    sm_hdisp, sm_hss, sm_hse, sm_htot;
        unsigned int    sm_vdisp, sm_vss, sm_vse, sm_vtot;
        int             sm_hpos, sm_vpos;       /* sync polarity: 1 = + */
        int             sm_interlaced;
        char            sm_src;         /* F firmware, P preferred, D, V */
        unsigned int    sm_vic;         /* its CTA-861 code, or 0 */
};

struct skl_edid {
        char            se_vendor[4];           /* the PNP ID */
        uint16_t        se_product;
        uint32_t        se_serial;
        unsigned int    se_week, se_year;
        unsigned int    se_version, se_revision;
        int             se_digital;
        unsigned int    se_hcm, se_vcm;         /* image size, cm */
        char            se_name[14], se_serialtext[14];
        int             se_range;               /* the range limits: */
        unsigned int    se_vmin, se_vmax;       /* Hz */
        unsigned int    se_hmin, se_hmax;       /* kHz */
        unsigned int    se_maxmhz;
        unsigned int    se_nexts, se_nread, se_badext;
        int             se_cta, se_hdmi;
        unsigned int    se_nvics;               /* CTA-861 video codes */
        unsigned int    se_vics[SKL_EDID_VICS];
        unsigned int    se_nbase;               /* modes from block 0 */
        unsigned int    se_nmodes;              /* detailed timings */
        struct skl_mode se_modes[SKL_EDID_MODES];
};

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
/*
 * The blitter's ring and its status page share the cursor's 64 KB slot,
 * past the cursor's guard entries.
 */
#define SKL_RING_AT     (SKL_CUR_PAGES + SKL_CUR_GUARD)
#define SKL_RING_NPAGES 4
#define SKL_STATUS_AT   (SKL_RING_AT + SKL_RING_NPAGES)
#define SKL_CONS_NSHOW  8       /* the writes that show the console */

/*
 * The output a pipe drives, as found and as skld sets it (skl_out.c):
 * an HDMI or DVI port, its transcoder, the DPLL that clocks it, and the
 * pipe's and planes' registers a mode changes.
 */
struct skl_out {
        int             so_saved, so_set;
        unsigned int    so_ddi, so_dpll;        /* DDI B-D (1-3), DPLL 1-3 */
        uint32_t        so_ctrl1, so_ctrl2;     /* DPLL_CTRL1, DPLL_CTRL2 */
        uint32_t        so_cfgcr1, so_cfgcr2, so_pllctl;
        uint32_t        so_t[6];        /* H total, blank, sync; V's */
        uint32_t        so_func, so_conf, so_clksel, so_buf;
        uint32_t        so_srcsz, so_linetime;
        uint32_t        so_pbuf, so_pwm[SKL_WM_LEVELS], so_ptrans;
        uint32_t        so_ps[2][3];    /* scalers: control, position, size */
        struct skl_mode so_fw;          /* the mode found */
        struct skl_mode so_mode;        /* the mode set */
        unsigned int    so_latency;     /* memory latency level 0, us */
        unsigned int    so_wm0;         /* blocks, for plane 1 and cursor */
};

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
        uint32_t        sd_ring, sd_status;     /* the blitter's */
        uint64_t        *sd_old;        /* the range's entries, as found */
        const uint64_t  *sd_pages;      /* skld's own pages, as mapped */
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
        struct skl_out  sd_out;
};

int skl_disp_find(struct skl_disp *, const struct skl_io *, const char **);
size_t skl_disp_npages(const struct skl_disp *);
int skl_disp_layout(struct skl_disp *, uint64_t, uint64_t, const char **);
int skl_ggtt_map(struct skl_disp *, const uint64_t *, size_t);
/*
 * Buffer slot i's entries pointed at pages (sd_fbpages of them), or with
 * NULL back at skld's own: 0, or -1 if they do not read back.
 */
int skl_ggtt_slot(struct skl_disp *, unsigned int, const uint64_t *);
void skl_ggtt_unmap(struct skl_disp *);
uint32_t skl_live(const struct skl_disp *);     /* the surface shown */
uint32_t skl_frame(const struct skl_disp *);    /* the frame counter */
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

/* --- Modes (skl_mode.c) and setting one (skl_out.c). --- */

/* A CTA-861 video code's mode (progressive ones): 0, or -1 if unknown. */
int skl_vic_mode(unsigned int, struct skl_mode *);

/*
 * The modes to choose from: the one found (fw, if not NULL), and the
 * EDID's detailed timings and the CTA-861 codes it lists; no
 * duplicates, no interlaced. How many, at most max.
 */
unsigned int skl_mode_list(const struct skl_edid *, const struct skl_mode *,
    struct skl_mode *, unsigned int);

/*
 * The index of the mode w by h (at hz, if not 0), or with w 0 the best
 * one, its clock within maxkhz; or -1.
 */
int skl_mode_pick(const struct skl_mode *, unsigned int, unsigned int,
    unsigned int, unsigned int, unsigned int);

/* DPLL_CFGCR1 and CFGCR2 for an HDMI clock in kHz: 0, or -1 with *why. */
int skl_hdmi_dpll(unsigned int, uint32_t *, uint32_t *, const char **);

/* A linear plane's level 0 watermark: latency us, kHz, bytes a pixel. */
unsigned int skl_wm0_blocks(unsigned int, unsigned int, unsigned int);
unsigned int skl_linetime(const struct skl_mode *);     /* WM_LINETIME */

/* The memory latencies, levels 0-7 in us, from pcode: 0, or -1. */
int skl_pcode_latency(const struct skl_io *, unsigned int *);

/*
 * The output the found pipe drives, saved: 0, or -1 with *why if skld
 * cannot set its mode (not HDMI or DVI on DDI B-D with DPLL 1-3 its
 * own, or another pipe on). Its mode decoded in sd_out.so_fw.
 */
int skl_out_save(struct skl_disp *, const char **);

/* The highest pixel clock the saved output takes, in kHz. */
unsigned int skl_out_maxkhz(const struct skl_disp *);
int skl_out_fits(const struct skl_disp *, const struct skl_mode *,
    const char **);

/*
 * The output set to mode m, plane 1 and the cursor left off, and the
 * display's size and buffers sized to it: 0, or -1 with *why (the
 * found mode put back, if it can be).
 */
int skl_out_set(struct skl_disp *, const struct skl_mode *, const char **);

/*
 * The output as found, plane 1 showing what it showed: 0, or -1 if the
 * transcoder or the DPLL does not come back.
 */
int skl_out_restore(struct skl_disp *);

/* As skl_disp_check, for the output's registers. */
uint32_t skl_out_check(const struct skl_disp *, uint32_t *, uint32_t *);

/* --- A monitor's EDID, over GMBUS or AUX (skl_edid.c). --- */

/*
 * A read over GMBUS from I2C address addr, from index: len bytes (1 to
 * 256) into buf, on a pin pair (SKL_GMBUS_PIN_*). 0, or -1 with *why.
 */
int skl_gmbus_read(const struct skl_io *, unsigned int, uint8_t, uint8_t,
    uint8_t *, size_t, const char **);

/*
 * One AUX message on DDI port's channel (0-3): the request, 1 to 20
 * bytes; the reply and its length. 0, or -1 with *why (no reply, or a
 * bad one).
 */
int skl_aux_xfer(const struct skl_io *, unsigned int, const uint8_t *,
    size_t, uint8_t *, size_t *, const char **);

/* len bytes of the DPCD from addr, by native AUX reads. */
int skl_dpcd_read(const struct skl_io *, unsigned int, uint32_t, uint8_t *,
    size_t, const char **);

/*
 * EDID block (0 up) into buf (128 bytes): over AUX, I2C over AUX with
 * the segment pointer; over GMBUS, blocks 0 and 1 only.
 */
int skl_aux_edid_read(const struct skl_io *, unsigned int, unsigned int,
    uint8_t *, const char **);
int skl_gmbus_edid_read(const struct skl_io *, unsigned int, unsigned int,
    uint8_t *, const char **);

/* The monotonic clock, in microseconds. */
uint64_t skl_now_us(void);

/* Whether a 128-byte block's bytes sum to 0. */
int skl_edid_sum_ok(const uint8_t *);

/*
 * The EDID in b (len bytes: block 0 and any extensions read), decoded.
 * 0, or -1 with *why if block 0 is not an EDID.
 */
int skl_edid_parse(const uint8_t *, size_t, struct skl_edid *,
    const char **);
void skl_edid_print(FILE *, const struct skl_edid *);
unsigned int skl_mode_mhz(const struct skl_mode *);     /* refresh, mHz */
void skl_mode_print(FILE *, const struct skl_mode *);


/* --- The blitter's ring (skl_bcs.c). --- */

typedef void skl_sync_t(void);
/* b_imr_by: the engine's user interrupt unmasked by MMIO, by LRI, or not. */
#define SKL_IMR_BY_CPU          1
#define SKL_IMR_BY_ENGINE       2
#define SKL_IMR_BY_NONE         3
/* Wait up to ms for the GPU's interrupt: >0 if one came, 0, or -1. */
typedef int skl_irqwait_t(unsigned int);

struct skl_bcs {
        volatile uint32_t *b_ring;      /* the ring, as the CPU writes it */
        volatile uint32_t *b_status;    /* the fences' page */
        skl_sync_t      *b_sync;        /* the CPU's writes sent on */
        uint32_t        b_gring, b_gstatus;     /* graphics addresses */
        uint32_t        b_size;         /* bytes */
        uint32_t        b_tail;         /* bytes, where the next goes */
        uint32_t        b_seq;          /* the last fence asked for */
        skl_irqwait_t   *b_irqwait;     /* NULL: fences are polled */
        unsigned int    b_nirq;         /* user interrupts taken */
        unsigned int    b_resets;       /* engine resets */
        int             b_irqs_set;     /* GT interrupt registers changed */
        int             b_imr_by;       /* who unmasked the user interrupt */
        uint32_t        b_imr_read;     /* the engine's IMR then */
        int             b_on, b_woken;  /* running; the GT granted waking */
        /* The interrupt registers as found. */
        uint32_t        b_s_master, b_s_gtimr, b_s_gtier, b_s_imr;
        /* The ring's registers as found. */
        uint32_t        b_s_ctl, b_s_start, b_s_head, b_s_tail;
};

int skl_bcs_start(struct skl_disp *, struct skl_bcs *, const char **);
int skl_bcs_fill(struct skl_disp *, struct skl_bcs *, uint32_t, uint32_t,
    int, int, int, int, uint32_t);
int skl_bcs_copy(struct skl_disp *, struct skl_bcs *, uint32_t, uint32_t,
    int, int, uint32_t, uint32_t, int, int, int, int);
int skl_bcs_fence(struct skl_disp *, struct skl_bcs *, uint32_t *);
int skl_bcs_wait(struct skl_disp *, struct skl_bcs *, uint32_t, unsigned int);
uint32_t skl_bcs_done(const struct skl_bcs *);
int skl_bcs_hold(struct skl_disp *, struct skl_bcs *, uint32_t, uint32_t);
int skl_bcs_hung(struct skl_disp *, struct skl_bcs *);
int skl_bcs_reset(struct skl_disp *, struct skl_bcs *, const char **);
int skl_bcs_stop(struct skl_disp *, struct skl_bcs *);
uint32_t skl_bcs_check(const struct skl_disp *, const struct skl_bcs *,
    uint32_t *, uint32_t *);

/* --- The display service (skl_serve.c). --- */

/* A client's buffer: the memory behind a buffer slot. */
struct skl_sbuf {
        uint32_t        sb_id;          /* 0: the slot is free */
        int             sb_fd;          /* to send; -1 once sent */
        volatile uint8_t *sb_va;        /* skld's mapping, cached */
        size_t          sb_size;
        void            *sb_priv;       /* the host's */
};

#define SKL_MAXMODES    (SKL_EDID_MODES + SKL_EDID_VICS + 1)

/*
 * What the service needs of the program, which has the display taken
 * (the console's buffer shown, and lent) before skl_serve(): the real
 * GPU's (skld.c), or the made-up one's, for the protocol's test.
 */
struct skl_host {
        struct skl_disp *h_d;
        struct skl_mode h_modes[SKL_MAXMODES];
        unsigned int    h_nmodes;
        int             h_cur, h_pref;  /* indices, or -1 */
        char            h_name[32];
        unsigned int    h_mmw, h_mmh;
        void            (*h_pet)(struct skl_host *);
        /* Memory for buffer slot i: mapped, exported, in the GTT. */
        int             (*h_buf_new)(struct skl_host *, unsigned int,
                            struct skl_sbuf *);
        /* And freed, the slot's entries back on skld's own pages. */
        void            (*h_buf_free)(struct skl_host *, unsigned int,
                            struct skl_sbuf *);
        /*
         * Mode i set, the display taken again on the console's buffer
         * (h_d's size changed): 0, or -1 with *why, the display as it
         * was if it can be.
         */
        int             (*h_setmode)(struct skl_host *, unsigned int,
                            const char **);
        volatile uint32_t *(*h_cursor)(struct skl_host *);  /* its pixels */
        void            (*h_cursor_sync)(struct skl_host *);
};

/*
 * Serve display clients on the listening socket s (display.h) until
 * *stop: 0, or -1 if the display could not be kept.
 */
int skl_serve(struct skl_host *, int, volatile const sig_atomic_t *);

#endif /* _SKL_H_ */
