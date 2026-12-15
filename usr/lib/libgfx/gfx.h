/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-01
 * SPDX-License-Identifier: MIT
 */

/*
 * libgfx: what every user-mode graphics driver needs, over a PCI handle
 * (<sys/pciio.h>), apart from its own device:
 *
 *   - the device: found by its IDs or class, claimed (taken from a
 *     kernel driver, and from the console, if they had it), its
 *     configuration space read, enabled for DMA, its BARs mapped, its
 *     watchdog set and petted, the kernel console lent a display
 *     (gfx_dev.c);
 *   - DMA memory: contiguous or scattered, each page's device address,
 *     a descriptor for it to pass on, and the pinned-memory cap
 *     (gfx_dma.c);
 *   - interrupts: MSI, MSI-X or the line, each vector's count waited
 *     for with a timeout, the line unmasked (gfx_irq.c);
 *   - the display's identity and timings: an EDID block parsed
 *     (gfx_edid.c), and the standard (DMT) modes to fall back on
 *     (gfx_mode.c);
 *   - DDC: I2C driven by bit-banging the driver's two lines, and an EDID
 *     read through it (gfx_i2c.c).
 *
 * Functions that can fail return 0, or -1 with errno set, unless they
 * say otherwise. A driver links libgfx.a; the RV100 driver is the first
 * (usr/sbin/rv100d), as a reference for those to come.
 */

#ifndef _GFX_H_
#define _GFX_H_

#include <stddef.h>
#include <stdint.h>

#include "../../../sys/sys/pciio.h"

/* --- The device. --- */

struct gfx_bar {
        volatile uint8_t *gb_va;        /* NULL if not mapped */
        size_t          gb_size;
};

struct gfx_dev {
        int             gd_fd;          /* the claim */
        char            gd_path[64];    /* /dev/pci/B:DD.F */
        struct pci_ioinfo gd_info;
        struct gfx_bar  gd_bar[PCI_NBARS_IO];
        int             gd_nvec;        /* interrupt vectors taken */
        int             gd_intx;        /* the line, not messages */
};

/*
 * The first function with these IDs (vendor and device; 0xffff for
 * any), or of this class (0xff for any), into path: 0, or -1.
 */
int gfx_find(unsigned int, unsigned int, unsigned int, char *, size_t);

/* Claim the function at path: the device, or NULL. */
struct gfx_dev *gfx_open(const char *);

/* Let it go: everything the claim had is taken back. */
void gfx_close(struct gfx_dev *);

/* Configuration space: width 1, 2 or 4; the value, or -1 on error. */
int64_t gfx_cfg_read(struct gfx_dev *, unsigned int, unsigned int);

/* Memory decoding and bus mastering (needs the IOMMU). */
int gfx_enable(struct gfx_dev *);

/*
 * The device put back as it was found, its DMA done: left running when
 * the claim ends (PCIIOC_KEEP), not reset. Needs the IOMMU.
 */
int gfx_keep(struct gfx_dev *);

/* BAR n mapped (uncached if uc, else as the kernel chooses): its va. */
#define GFX_MAP_UC      1
volatile uint8_t *gfx_map(struct gfx_dev *, int, int);

/* Registers, at a byte offset into a mapped BAR. */
static inline uint32_t
gfx_rd32(const struct gfx_bar *b, size_t off)
{
        return *(volatile uint32_t *)(volatile void *)(b->gb_va + off);
}

static inline void
gfx_wr32(const struct gfx_bar *b, size_t off, uint32_t v)
{
        *(volatile uint32_t *)(volatile void *)(b->gb_va + off) = v;
}

static inline uint16_t
gfx_rd16(const struct gfx_bar *b, size_t off)
{
        return *(volatile uint16_t *)(volatile void *)(b->gb_va + off);
}

static inline void
gfx_wr16(const struct gfx_bar *b, size_t off, uint16_t v)
{
        *(volatile uint16_t *)(volatile void *)(b->gb_va + off) = v;
}

static inline uint8_t
gfx_rd8(const struct gfx_bar *b, size_t off)
{
        return b->gb_va[off];
}

static inline void
gfx_wr8(const struct gfx_bar *b, size_t off, uint8_t v)
{
        b->gb_va[off] = v;
}

/*
 * Writes through a write-combining mapping (a prefetchable BAR's) may
 * sit in the CPU's buffers; this sends them on, before the device is
 * told to read what they wrote.
 */
static inline void
gfx_wc_flush(void)
{
#if defined(__x86_64__) || defined(__i386__)
        __asm__ __volatile__("sfence" ::: "memory");
#else
        __sync_synchronize();
#endif
}

/* The claimant's watchdog: ms (0: off), and a pet within each period. */
int gfx_watchdog(struct gfx_dev *, unsigned int);
int gfx_pet(struct gfx_dev *);

/*
 * The kernel console lent a display in the device's memory, and the
 * register writes that show it when the system panics (PCIIOC_CONSOLE
 * in <sys/pciio.h>); and taken back, as closing the claim does too.
 */
int gfx_console_lend(struct gfx_dev *, const struct pci_iocons *);
int gfx_console_reclaim(struct gfx_dev *);

/* --- DMA memory. --- */

struct gfx_dma {
        uint32_t        gdm_id;
        size_t          gdm_size;
        volatile uint8_t *gdm_va;       /* the claimant's mapping */
        uint64_t        gdm_dva;        /* the device's: of the first page */
        size_t          gdm_npages;
        uint64_t        *gdm_pages;     /* each page's device address */
};

#define GFX_DMA_SG      PCI_DMA_SG
#define GFX_DMA_IOVA    PCI_DMA_IOVA     /* with SG: contiguous device range */

/*
 * size bytes for the device, below limit (0 for any), mapped: the
 * allocation, or NULL. Contiguous ones are 4 MB at most.
 */
struct gfx_dma *gfx_dma_alloc(struct gfx_dev *, size_t, uint64_t, int);
void gfx_dma_free(struct gfx_dev *, struct gfx_dma *);

/* A descriptor of its own, to pass to another process: it, or -1. */
int gfx_dma_export(struct gfx_dev *, const struct gfx_dma *);

/* What the claim has pinned, and may: 0, or -1. */
int gfx_dma_usage(struct gfx_dev *, uint64_t *, uint64_t *);

/* --- Interrupts. --- */

#define GFX_IRQ_INTX    1               /* the line, though it has MSI */

/* Up to want vectors (the line: one): how many, or -1. */
int gfx_irq_open(struct gfx_dev *, unsigned int, int);

/*
 * Wait up to ms (-1: for ever) for interrupts: each vector's count
 * since the last wait into counts (room for n), and the number of
 * vectors that had any; 0 on a timeout, -1 on an error (EIO: the claim
 * was revoked).
 */
int gfx_irq_wait(struct gfx_dev *, int, uint64_t *, unsigned int);

/* The line, its cause cleared: it may interrupt again. */
int gfx_irq_unmask(struct gfx_dev *);

/* --- Display timings. --- */

struct gfx_mode {
        uint32_t        gm_clock;       /* kHz */
        uint16_t        gm_hdisplay, gm_hsync_start, gm_hsync_end, gm_htotal;
        uint16_t        gm_vdisplay, gm_vsync_start, gm_vsync_end, gm_vtotal;
        uint16_t        gm_flags;       /* GFX_MODE_* */
};

#define GFX_MODE_PHSYNC         0x01    /* sync pulses positive */
#define GFX_MODE_PVSYNC         0x02
#define GFX_MODE_INTERLACE      0x04

/* Refresh, in thousandths of a hertz. */
uint32_t gfx_mode_refresh(const struct gfx_mode *);

/*
 * The standard (VESA DMT) mode of this size and refresh (in hertz; 0
 * for the lowest): it, or NULL.
 */
const struct gfx_mode *gfx_dmt_find(unsigned int, unsigned int,
    unsigned int);

/* --- EDID. --- */

#define GFX_EDID_LEN    128
#define GFX_EDID_MAXMODES 32

struct gfx_edid {
        char            ge_vendor[4];   /* three letters, as "QEM" */
        uint16_t        ge_product;
        uint32_t        ge_serial;
        uint8_t         ge_version, ge_revision;
        uint16_t        ge_width_cm, ge_height_cm;
        char            ge_name[14];    /* the monitor name, or "" */
        int             ge_has_preferred;
        struct gfx_mode ge_preferred;   /* the first detailed timing */
        unsigned int    ge_nmodes;      /* every mode it lists */
        struct gfx_mode ge_modes[GFX_EDID_MAXMODES];
};

/*
 * A 128-byte base block parsed (header and checksum checked): 0, or -1
 * with errno EINVAL.
 */
int gfx_edid_parse(const uint8_t *, size_t, struct gfx_edid *);

/* --- I2C by bit-banging, and DDC. --- */

/*
 * The driver's two open-drain lines: set drives it low (0) or lets it
 * go high (1); get reads it. delay waits about a quarter of a clock
 * period. arg is the driver's.
 */
struct gfx_i2c {
        void            (*gi_set_scl)(void *, int);
        void            (*gi_set_sda)(void *, int);
        int             (*gi_get_scl)(void *);
        int             (*gi_get_sda)(void *);
        void            (*gi_delay)(void *);
        void            *gi_arg;
};

/*
 * A write of wlen bytes to the 7-bit address, then a read of rlen
 * (either may be 0), with a repeated start between: 0, or -1 (EIO: no
 * acknowledgment).
 */
int gfx_i2c_xfer(const struct gfx_i2c *, unsigned int, const uint8_t *,
    size_t, uint8_t *, size_t);

/* The display's EDID base block, over DDC (address 0x50): 0, or -1. */
int gfx_ddc_read_edid(const struct gfx_i2c *, uint8_t *);

#endif /* _GFX_H_ */
