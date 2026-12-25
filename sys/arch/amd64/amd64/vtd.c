/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-29
 * SPDX-License-Identifier: MIT
 */

/*
 * Intel VT-d DMA remapping: each PCI function its own domain, reaching
 * only the pages its driver has given it.
 *
 * The ACPI DMAR table lists the remapping units (DRHD), each with the
 * devices it covers (its scope, or every device on its segment that no
 * other unit claims), and the reserved regions (RMRR) firmware needs a
 * device to keep reaching. At pci_md_iommu_init, after the bus scan and
 * before any driver attaches, every function under an enabled unit gets
 * a domain: a context entry naming a second-level page table that maps
 * nothing but its RMRRs. A unit whose scope is only display devices is
 * left off at boot, since the GPU scans the boot framebuffer out by DMA
 * and no kernel driver has it; it is started when a user claims one of
 * its functions (pci_md_iommu_claim), with the same domains and RMRRs
 * (the boot framebuffer's memory among them, so the scanout goes on),
 * then joins interrupt remapping, and stays on.
 *
 * Drivers then load what they give a device (pci_dma_load) and unload
 * it after (pci_dma_unload). A page is mapped at its own physical
 * address, so the address a driver gives its device is the page's
 * physical address, with an IOMMU or without; what the IOMMU adds is
 * that the device reaches only loaded pages. Each leaf entry counts its
 * loads in bits the hardware ignores (52 to 61), so two buffers in one
 * page are loaded and unloaded independently. Unloading the last
 * invalidates the IOTLB before the page can be used again. User claims
 * can also map scattered pages into a contiguous low IOVA range.
 *
 * Faults are polled, ten times a second, and reported (a few each
 * second): the device, the address, read or write, and the reason.
 *
 * Invalidation goes through the unit's queue where it has one (queued
 * invalidation), as interrupt remapping needs. Interrupt remapping uses
 * one table for every unit: entry v for message-signalled vector v,
 * which only the function that was given it may send (its requester ID
 * is checked), and entry 256 + n for the I/O APIC pin of GSI n. Once
 * the I/O APICs' pins are rewritten, old-format interrupts are blocked
 * (where the unit implements that). A function's DMA can also be
 * blocked outright (pci_dma_block), whatever its domain maps.
 *
 * Locking: each domain's spin lock covers its tables, and each unit's
 * its registers (invalidation, faults), taken after a domain's. Table
 * pages come from the page allocator and are flushed from the caches
 * when the unit's page walks are not coherent. An interrupt entry
 * belongs to one source, which alone writes it, so it needs no lock.
 *
 * "iommu=off" on the command line leaves every unit off.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/kthread.h>
#include <sys/param.h>
#include <sys/spinlock.h>
#include <sys/synch.h>
#include <sys/systm.h>
#include <sys/time.h>


#include <machine/bootinfo.h>
#include <machine/intr.h>
#include <machine/ioapic.h>
#include <machine/lapic.h>
#include <machine/param.h>
#include <machine/vmparam.h>

#include <vm/hat.h>
#include <vm/kva.h>
#include <vm/page.h>

#include "dev/acpi/acpivar.h"
#include "dev/pci/pcireg.h"
#include "dev/pci/pcivar.h"

/* Registers. */
#define VTD_VER         0x00
#define VTD_CAP         0x08
#define VTD_ECAP        0x10
#define VTD_GCMD        0x18
#define VTD_GSTS        0x1c
#define VTD_RTADDR      0x20
#define VTD_CCMD        0x28
#define VTD_FSTS        0x34
#define VTD_FECTL       0x38
#define VTD_IQH         0x80
#define VTD_IQT         0x88
#define VTD_IQA         0x90
#define VTD_IRTA        0xb8

#define CAP_ND(c)       ((unsigned int)((c) & 7))
#define CAP_RWBF        (UINT64_C(1) << 4)
#define CAP_CM          (UINT64_C(1) << 7)
#define CAP_SAGAW(c)    ((unsigned int)(((c) >> 8) & 0x1f))
#define CAP_FRO(c)      ((unsigned int)(((c) >> 24) & 0x3ff))
#define CAP_PSI         (UINT64_C(1) << 39)
#define CAP_NFR(c)      ((unsigned int)(((c) >> 40) & 0xff) + 1)
#define CAP_MAMV(c)     ((unsigned int)(((c) >> 48) & 0x3f))
#define ECAP_C          (UINT64_C(1) << 0)
#define ECAP_QI         (UINT64_C(1) << 1)
#define ECAP_IR         (UINT64_C(1) << 3)
#define ECAP_EIM        (UINT64_C(1) << 4)
#define ECAP_IRO(e)     ((unsigned int)(((e) >> 8) & 0x3ff))

#define GCMD_TE         (UINT32_C(1) << 31)
#define GCMD_SRTP       (UINT32_C(1) << 30)
#define GCMD_WBF        (UINT32_C(1) << 27)
#define GCMD_QIE        (UINT32_C(1) << 26)
#define GCMD_IRE        (UINT32_C(1) << 25)
#define GCMD_SIRTP      (UINT32_C(1) << 24)
#define GCMD_CFI        (UINT32_C(1) << 23)
#define GSTS_TES        (UINT32_C(1) << 31)
#define GSTS_RTPS       (UINT32_C(1) << 30)
#define GSTS_WBFS       (UINT32_C(1) << 27)
#define GSTS_QIES       (UINT32_C(1) << 26)
#define GSTS_IRES       (UINT32_C(1) << 25)
#define GSTS_IRTPS      (UINT32_C(1) << 24)
#define GSTS_CFIS       (UINT32_C(1) << 23)
#define GSTS_ONESHOT    UINT32_C(0x96ffffff)    /* the bits kept in GCMD */

#define CCMD_ICC        (UINT64_C(1) << 63)
#define CCMD_GLOBAL     (UINT64_C(1) << 61)
#define IOTLB_IVT       (UINT64_C(1) << 63)
#define IOTLB_GLOBAL    (UINT64_C(1) << 60)
#define IOTLB_DOMAIN    (UINT64_C(2) << 60)
#define IOTLB_PAGE      (UINT64_C(3) << 60)
#define IOTLB_DR        (UINT64_C(1) << 49)
#define IOTLB_DW        (UINT64_C(1) << 48)
#define IOTLB_DID(d)    ((uint64_t)(d) << 32)

/* Queued invalidation: 16-byte descriptors, one page of them. */
#define VTD_IQLEN       256
#define QI_CC           UINT64_C(0x1)   /* context cache */
#define QI_IOTLB        UINT64_C(0x2)
#define QI_IEC          UINT64_C(0x4)   /* interrupt entry cache */
#define QI_WAIT         UINT64_C(0x5)
#define QI_GRAN(g)      ((uint64_t)(g) << 4)    /* 1 global, 2 domain, 3 page */
#define QI_IOTLB_DR     (UINT64_C(1) << 7)
#define QI_IOTLB_DW     (UINT64_C(1) << 6)
#define QI_DID(d)       ((uint64_t)(d) << 16)
#define QI_IEC_INDEX    (UINT64_C(1) << 4)
#define QI_WAIT_SW      (UINT64_C(1) << 5)
#define QI_WAIT_FN      (UINT64_C(1) << 6)

/* Interrupt remapping: the table, and its 16-byte entries. */
#define VTD_IRT_LEN     512             /* vectors, then 256 + a GSI */
#define VTD_IRT_S       8               /* 2^(S+1) entries */
#define VTD_IRT_GSI     256
#define IRTE_P          UINT64_C(0x1)
#define IRTE_TM         (UINT64_C(1) << 4)      /* level-triggered */
#define IRTE_SVT_RID    (UINT64_C(1) << 18)     /* check the source ID */
#define IRTA_EIME       (UINT64_C(1) << 11)
#define MSI_REMAP_BASE  UINT64_C(0xfee00000)
#define MSI_REMAP_FMT   (UINT64_C(1) << 4)

#define FSTS_PPF        (UINT32_C(1) << 1)
#define FSTS_PFO        (UINT32_C(1) << 0)
#define FSTS_IQE        (UINT32_C(1) << 4)
#define FREC_F          (UINT64_C(1) << 63)
#define FREC_T          (UINT64_C(1) << 62)     /* a read */

/* Tables. */
#define SL_R            UINT64_C(0x1)
#define SL_W            UINT64_C(0x2)
#define SL_ADDR         UINT64_C(0x000ffffffffff000)
#define SL_CNT_SHIFT    52
#define SL_CNT_MASK     (UINT64_C(0x3ff) << SL_CNT_SHIFT)
#define SL_CNT_MAX      0x3ff
#define VTD_IOVA_END    UINT64_C(0xfee00000) /* below PCI interrupt writes */

#define DMAR_DRHD       0
#define DMAR_RMRR       1
#define DRHD_INCLUDE_ALL 0x01
#define SCOPE_ENDPOINT  1
#define SCOPE_BRIDGE    2
#define SCOPE_IOAPIC    3

#define VTD_MAXUNITS    8
#define VTD_MAXRMRR     16
#define VTD_WAIT_US     1000000
#define VTD_FAULTS_PER_SEC 8
#define VTD_CHARGE      16              /* faults charged per poll */

struct vtd_unit {
        volatile uint8_t *vu_regs;
        paddr_t         vu_base;
        uint64_t        vu_cap, vu_ecap;
        int             vu_include_all;
        int             vu_coherent;
        int             vu_levels;      /* 3 (39 bits) or 4 (48 bits) */
        int             vu_on;
        int             vu_deferred;    /* display only: on at a claim */
        int             vu_qi;          /* queued invalidation on */
        int             vu_ir;          /* interrupt remapping on */
        const uint8_t   *vu_scope;      /* its DMAR device scope */
        size_t          vu_scopelen;
        uint64_t        *vu_iq;         /* the invalidation queue */
        paddr_t         vu_iqpa;
        unsigned int    vu_iqtail;
        volatile uint32_t *vu_iqstat;   /* a wait descriptor's status */
        paddr_t         vu_iqstatpa;
        paddr_t         vu_root;        /* the root table */
        uint64_t        *vu_rootva;
        uint64_t        *vu_ctx[256];   /* each bus's context table */
        uint16_t        vu_nextdid;
        unsigned int    vu_ndid;
        struct spinlock vu_lock;
        unsigned int    vu_unit;
        uint64_t        vu_faults;
        uint64_t        vu_shown;       /* faults shown this second */
        uint64_t        vu_second;
};

struct vtd_domain {
        struct vtd_unit *vd_unit;
        uint16_t        vd_did;
        paddr_t         vd_root;
        uint64_t        *vd_ce;         /* its context entry */
        struct spinlock vd_lock;
        uint64_t        vd_pages;       /* pages mapped now */
};

struct vtd_rmrr {
        paddr_t         rm_base, rm_end;        /* [base, end) */
        const uint8_t   *rm_scope;
        size_t          rm_scopelen;
};

static struct vtd_unit vtd_units[VTD_MAXUNITS];
static unsigned int vtd_nunits;
static struct vtd_rmrr vtd_rmrrs[VTD_MAXRMRR];
static unsigned int vtd_nrmrr;
static int vtd_enabled;
static uint64_t *vtd_irt;               /* shared by every unit */
static paddr_t vtd_irtpa;
static int vtd_ir_on;
static int vtd_eime;                    /* 32-bit (x2APIC) destinations */
static int vtd_cfi_shown;                /* every unit latched CFI: old-format
                                           interrupts are blocked */
static int vtd_ticking;                 /* faults being polled */
static struct mutex vtd_late_lock;      /* starting a deferred unit */

/* --- Registers. --- */

static uint32_t
vr32(const struct vtd_unit *u, int reg)
{
        return *(volatile uint32_t *)(volatile void *)(u->vu_regs + reg);
}

static void
vw32(struct vtd_unit *u, int reg, uint32_t v)
{
        *(volatile uint32_t *)(volatile void *)(u->vu_regs + reg) = v;
}

static uint64_t
vr64(const struct vtd_unit *u, int reg)
{
        return *(volatile uint64_t *)(volatile void *)(u->vu_regs + reg);
}

static void
vw64(struct vtd_unit *u, int reg, uint64_t v)
{
        *(volatile uint64_t *)(volatile void *)(u->vu_regs + reg) = v;
}

/* Wait until (read(reg) & mask) == want: 0, or -1 after a second. */
static int
vtd_wait32(struct vtd_unit *u, int reg, uint32_t mask, uint32_t want)
{
        uint64_t end = gethrtime() + (uint64_t)VTD_WAIT_US * 1000;

        while ((vr32(u, reg) & mask) != want)
                if (gethrtime() > end)
                        return -1;
        return 0;
}

static int
vtd_wait64(struct vtd_unit *u, int reg, uint64_t mask)
{
        uint64_t end = gethrtime() + (uint64_t)VTD_WAIT_US * 1000;

        while ((vr64(u, reg) & mask) != 0)
                if (gethrtime() > end)
                        return -1;
        return 0;
}

/* A global command, with the persistent enables kept: 0, or -1. */
static int
vtd_gcmd(struct vtd_unit *u, uint32_t bit, uint32_t status, int set)
{
        uint32_t keep = vr32(u, VTD_GSTS) & GSTS_ONESHOT;

        vw32(u, VTD_GCMD, set ? keep | bit : keep & ~bit);
        return vtd_wait32(u, VTD_GSTS, status, set ? status : 0);
}

/* The hardware sees what was written to a table, if it does not snoop. */
static void
vtd_flush(const struct vtd_unit *u, const void *p, size_t len)
{
        if (u->vu_coherent)
                return;
        for (uintptr_t a = (uintptr_t)p & ~(uintptr_t)63;
            a < (uintptr_t)p + len; a += 64)
                __asm__ volatile("clflush (%0)" : : "r"(a) : "memory");
        __asm__ volatile("mfence" : : : "memory");
}

/* The write buffers flushed, where the unit needs it. u's lock held. */
static void
vtd_wbf(struct vtd_unit *u)
{
        uint32_t keep;

        if ((u->vu_cap & CAP_RWBF) == 0)
                return;
        /* WBF is a command: WBFS is set until the flush is done. */
        keep = vr32(u, VTD_GSTS) & GSTS_ONESHOT;
        vw32(u, VTD_GCMD, keep | GCMD_WBF);
        if (vtd_wait32(u, VTD_GSTS, GSTS_WBFS, 0) != 0)
                printf("iommu%u: write-buffer flush timed out\n", u->vu_unit);
}

/*
 * Queued invalidation: the descriptor, then a wait descriptor that
 * writes 1 to the status word, which this spins for. u's lock held;
 * each call waits for its own, so the queue never fills. 0, or -1.
 */
static int
vtd_qi(struct vtd_unit *u, uint64_t lo, uint64_t hi, const char *what)
{
        uint64_t end = gethrtime() + (uint64_t)VTD_WAIT_US * 1000;
        uint64_t *q = &u->vu_iq[2 * u->vu_iqtail];
        unsigned int tail = (u->vu_iqtail + 1) % VTD_IQLEN;

        q[0] = lo;
        q[1] = hi;
        vtd_flush(u, q, 16);
        *u->vu_iqstat = 0;
        vtd_flush(u, (const void *)(uintptr_t)u->vu_iqstat, sizeof(*u->vu_iqstat));
        q = &u->vu_iq[2 * tail];
        q[0] = QI_WAIT | QI_WAIT_SW | QI_WAIT_FN | ((uint64_t)1 << 32);
        q[1] = u->vu_iqstatpa;
        vtd_flush(u, q, 16);
        tail = (tail + 1) % VTD_IQLEN;
        u->vu_iqtail = tail;
        vw64(u, VTD_IQT, (uint64_t)tail << 4);
        for (;;) {
                vtd_flush(u, (const void *)(uintptr_t)u->vu_iqstat,
                    sizeof(*u->vu_iqstat));
                if (*u->vu_iqstat == 1)
                        return 0;
                if ((vr32(u, VTD_FSTS) & FSTS_IQE) != 0) {
                        printf("iommu%u: %s: invalidation queue error\n",
                            u->vu_unit, what);
                        vw32(u, VTD_FSTS, FSTS_IQE);
                        return -1;
                }
                if (gethrtime() > end) {
                        printf("iommu%u: %s timed out\n", u->vu_unit, what);
                        return -1;
                }
        }
}

/* The interrupt entry cache: everything (idx < 0), or one entry. */
static void
vtd_iec(struct vtd_unit *u, int idx)
{
        (void)vtd_qi(u, QI_IEC | (idx < 0 ? 0 : QI_IEC_INDEX |
            ((uint64_t)idx << 32)), 0, "interrupt entry invalidation");
}

static void
vtd_ctx_global(struct vtd_unit *u)
{
        if (u->vu_qi) {
                (void)vtd_qi(u, QI_CC | QI_GRAN(1), 0,
                    "context invalidation");
                return;
        }
        vw64(u, VTD_CCMD, CCMD_ICC | CCMD_GLOBAL);
        if (vtd_wait64(u, VTD_CCMD, CCMD_ICC) != 0)
                printf("iommu%u: context invalidation timed out\n",
                    u->vu_unit);
}

/* Invalidate the IOTLB: everything (did < 0), a domain, or one page. */
static void
vtd_iotlb(struct vtd_unit *u, int did, paddr_t page)
{
        int iro = (int)ECAP_IRO(u->vu_ecap) * 16;
        uint64_t cmd = IOTLB_IVT | IOTLB_DR | IOTLB_DW;

        if (u->vu_qi) {
                uint64_t lo = QI_IOTLB | QI_IOTLB_DR | QI_IOTLB_DW, hi = 0;

                if (did < 0) {
                        lo |= QI_GRAN(1);
                } else if (page != (paddr_t)-1 &&
                    (u->vu_cap & CAP_PSI) != 0) {
                        lo |= QI_GRAN(3) | QI_DID(did);
                        hi = page & ~(paddr_t)PAGEOFFSET;       /* AM 0 */
                } else {
                        lo |= QI_GRAN(2) | QI_DID(did);
                }
                (void)vtd_qi(u, lo, hi, "IOTLB invalidation");
                return;
        }
        if (did < 0) {
                cmd |= IOTLB_GLOBAL;
        } else if (page != (paddr_t)-1 && (u->vu_cap & CAP_PSI) != 0) {
                vw64(u, iro, page & ~(paddr_t)PAGEOFFSET);      /* IVA, AM 0 */
                cmd |= IOTLB_PAGE | IOTLB_DID(did);
        } else {
                cmd |= IOTLB_DOMAIN | IOTLB_DID(did);
        }
        vw64(u, iro + 8, cmd);
        if (vtd_wait64(u, iro + 8, IOTLB_IVT) != 0)
                printf("iommu%u: IOTLB invalidation timed out\n", u->vu_unit);
}

/* --- Tables. --- */

static uint64_t *
vtd_table(paddr_t *pa)
{
        struct page *pp = page_alloc(0, PA_ZERO);

        if (pp == NULL)
                return NULL;
        *pa = page_to_pa(pp);
        return page_to_kva(pp);
}

/*
 * The leaf entry for addr in d, creating tables if create; NULL if
 * there is none (or no memory). d's lock held.
 */
static uint64_t *
vtd_pte(struct vtd_domain *d, paddr_t addr, int create)
{
        const struct vtd_unit *u = d->vd_unit;
        uint64_t *table = phys_to_kva(d->vd_root);

        for (int l = u->vu_levels; l > 1; l--) {
                uint64_t *e = &table[(addr >> (12 + 9 * (l - 1))) & 511];

                if ((*e & (SL_R | SL_W)) == 0) {
                        paddr_t next;

                        if (!create || vtd_table(&next) == NULL)
                                return NULL;
                        *e = next | SL_R | SL_W;
                        vtd_flush(u, e, sizeof(*e));
                }
                table = phys_to_kva(*e & SL_ADDR);
        }
        return &table[(addr >> 12) & 511];
}

/* --- The DMAR table. --- */

/*
 * Whether the scope (len bytes of entries from s) names bus:dev.fn,
 * an endpoint or something under a bridge, following each path's
 * bridges by their secondary bus numbers.
 */
static int
vtd_scope_has(const uint8_t *s, size_t len, int bus, int dev, int fn)
{
        for (size_t off = 0; off + 6 <= len && s[off + 1] >= 6;
            off += s[off + 1]) {
                const uint8_t *e = s + off;
                int type = e[0], b = e[5], n = (e[1] - 6) / 2;
                int d = -1, f = -1;

                if (type != SCOPE_ENDPOINT && type != SCOPE_BRIDGE)
                        continue;
                for (int i = 0; i < n; i++) {
                        d = e[6 + 2 * i];
                        f = e[7 + 2 * i];
                        if (i + 1 < n)
                                b = (int)pci_conf_read_bdf(b, d, f, 0x19, 1);
                }
                if (n == 0)
                        continue;
                if (b == bus && d == dev && f == fn)
                        return 1;
                if (type == SCOPE_BRIDGE) {
                        int sec = (int)pci_conf_read_bdf(b, d, f, 0x19, 1);
                        int sub = (int)pci_conf_read_bdf(b, d, f, 0x1a, 1);

                        if (bus >= sec && bus <= sub)
                                return 1;
                }
        }
        return 0;
}

/* The unit that remaps pd's DMA, or NULL. */
static struct vtd_unit *
vtd_unit_of(const struct pci_dev *pd, const uint8_t **scopes,
    const size_t *scopelens)
{
        struct vtd_unit *all = NULL;

        for (unsigned int i = 0; i < vtd_nunits; i++) {
                struct vtd_unit *u = &vtd_units[i];

                if (u->vu_include_all) {
                        all = u;
                        continue;
                }
                if (vtd_scope_has(scopes[i], scopelens[i], pd->pd_bus,
                    pd->pd_dev, pd->pd_fn))
                        return u;
        }
        return all;
}

/* Whether every device a scope names (on this bus scan) is a display. */
static int
vtd_display_only(const uint8_t *s, size_t len)
{
        int any = 0;

        for (unsigned int i = 0; i < pci_ndevices(); i++) {
                const struct pci_dev *pd = pci_device(i);

                if (!vtd_scope_has(s, len, pd->pd_bus, pd->pd_dev,
                    pd->pd_fn))
                        continue;
                if (pd->pd_class != 0x03)
                        return 0;
                any = 1;
        }
        return any;
}

/* --- Units. --- */

static void vtd_qi_start(struct vtd_unit *);

static int
vtd_unit_start(struct vtd_unit *u)
{
        unsigned int sagaw = CAP_SAGAW(u->vu_cap);
        int s;

        if ((sagaw & 0x4) != 0)
                u->vu_levels = 4;
        else if ((sagaw & 0x2) != 0)
                u->vu_levels = 3;
        else {
                printf("iommu%u: no 3- or 4-level tables (SAGAW %#x)\n",
                    u->vu_unit, sagaw);
                return -1;
        }
        u->vu_coherent = (u->vu_ecap & ECAP_C) != 0;
        u->vu_ndid = 1u << (4 + 2 * CAP_ND(u->vu_cap));
        u->vu_nextdid = 1;              /* 0 is reserved under CM */
        spinlock_init(&u->vu_lock, "vtd");
        if ((u->vu_rootva = vtd_table(&u->vu_root)) == NULL)
                return -1;
        vtd_flush(u, u->vu_rootva, PAGESIZE);

        s = spin_lock(&u->vu_lock);
        /* What the firmware left on goes off first, then ours. */
        if ((vr32(u, VTD_GSTS) & GSTS_IRES) != 0)
                (void)vtd_gcmd(u, GCMD_IRE, GSTS_IRES, 0);
        if ((vr32(u, VTD_GSTS) & GSTS_QIES) != 0)
                (void)vtd_gcmd(u, GCMD_QIE, GSTS_QIES, 0);
        if ((vr32(u, VTD_GSTS) & GSTS_TES) != 0)
                (void)vtd_gcmd(u, GCMD_TE, GSTS_TES, 0);
        vw64(u, VTD_RTADDR, u->vu_root);
        if (vtd_gcmd(u, GCMD_SRTP, GSTS_RTPS, 1) != 0) {
                spin_unlock(&u->vu_lock, s);
                printf("iommu%u: the root table is not taken\n", u->vu_unit);
                return -1;
        }
        vtd_wbf(u);
        vtd_ctx_global(u);
        vtd_iotlb(u, -1, 0);
        /* Faults are polled: their interrupt stays masked. */
        vw32(u, VTD_FECTL, UINT32_C(1) << 31);
        spin_unlock(&u->vu_lock, s);
        vtd_qi_start(u);
        return 0;
}

/*
 * Queued invalidation, where the unit has it: the only way to
 * invalidate interrupt entries, so interrupt remapping needs it. From
 * then on every invalidation goes through the queue.
 */
static void
vtd_qi_start(struct vtd_unit *u)
{
        struct page *pp;
        int s;

        if ((u->vu_ecap & ECAP_QI) == 0)
                return;
        /* The queue's page, then a page for the wait status. */
        if ((pp = page_alloc(1, PA_ZERO)) == NULL)
                return;
        u->vu_iq = page_to_kva(pp);
        u->vu_iqpa = page_to_pa(pp);
        u->vu_iqstat = (volatile uint32_t *)(volatile void *)
            ((uint8_t *)u->vu_iq + PAGESIZE);
        u->vu_iqstatpa = u->vu_iqpa + PAGESIZE;
        u->vu_iqtail = 0;
        vtd_flush(u, u->vu_iq, PAGESIZE);
        s = spin_lock(&u->vu_lock);
        vw64(u, VTD_IQT, 0);
        vw64(u, VTD_IQA, u->vu_iqpa);   /* 256 entries of 128 bits */
        if (vtd_gcmd(u, GCMD_QIE, GSTS_QIES, 1) == 0)
                u->vu_qi = 1;
        spin_unlock(&u->vu_lock, s);
        if (!u->vu_qi) {
                printf("iommu%u: queued invalidation does not turn on\n",
                    u->vu_unit);
                page_free(pp, 1);
                u->vu_iq = NULL;
        }
}

static int
vtd_unit_enable(struct vtd_unit *u)
{
        int s = spin_lock(&u->vu_lock), error;

        vtd_wbf(u);
        vtd_ctx_global(u);
        vtd_iotlb(u, -1, 0);
        error = vtd_gcmd(u, GCMD_TE, GSTS_TES, 1);
        spin_unlock(&u->vu_lock, s);
        if (error != 0)
                printf("iommu%u: translation does not turn on\n", u->vu_unit);
        return error;
}

/* A domain for pd under u, its context entry made. NULL if none can be. */
static struct vtd_domain *
vtd_domain_new(struct vtd_unit *u, struct pci_dev *pd)
{
        struct vtd_domain *d;
        uint64_t *ctx, *ce;
        int s;

        if (u->vu_nextdid >= u->vu_ndid)
                return NULL;
        d = kmem_zalloc(sizeof(*d), KM_SLEEP);
        d->vd_unit = u;
        spinlock_init(&d->vd_lock, "vtddom");
        if (vtd_table(&d->vd_root) == NULL) {
                kmem_free(d, sizeof(*d));
                return NULL;
        }
        vtd_flush(u, phys_to_kva(d->vd_root), PAGESIZE);
        if ((ctx = u->vu_ctx[pd->pd_bus]) == NULL) {
                paddr_t pa;

                if ((ctx = vtd_table(&pa)) == NULL) {
                        page_free(pa_to_page(d->vd_root), 0);
                        kmem_free(d, sizeof(*d));
                        return NULL;
                }
                vtd_flush(u, ctx, PAGESIZE);
                u->vu_ctx[pd->pd_bus] = ctx;
                u->vu_rootva[2 * pd->pd_bus] = pa | 1;
                vtd_flush(u, &u->vu_rootva[2 * pd->pd_bus], 16);
        }
        d->vd_did = u->vu_nextdid++;
        ce = &ctx[2 * ((pd->pd_dev << 3) | pd->pd_fn)];
        ce[1] = (uint64_t)(u->vu_levels == 4 ? 2 : 1) |
            ((uint64_t)d->vd_did << 8);
        ce[0] = d->vd_root | 1;         /* present, translated */
        vtd_flush(u, ce, 16);
        d->vd_ce = ce;
        s = spin_lock(&u->vu_lock);
        vtd_wbf(u);
        vtd_ctx_global(u);
        vtd_iotlb(u, d->vd_did, (paddr_t)-1);
        spin_unlock(&u->vu_lock, s);
        return d;
}

/* --- Loading. --- */

/*
 * Give pd's device the pages of [pa, pa + len): it may read and write
 * them, at their physical addresses, until they are unloaded. 0, or
 * ENOMEM. Without an IOMMU (or for a device under none), nothing to do.
 */
/*
 * One page's load or unload in d, under vd_lock: 0, or ENOMEM (no
 * table) or EBUSY (another page there); unload says whether the page
 * went, its last load taken back.
 */
static int
vtd_load1(struct vtd_domain *d, paddr_t p)
{
        struct vtd_unit *u = d->vd_unit;
        uint64_t *e;

        p &= ~(paddr_t)PAGEOFFSET;
        if ((p >> (12 + 9 * u->vu_levels)) != 0 ||
            (e = vtd_pte(d, p, 1)) == NULL)
                return ENOMEM;
        if ((*e & (SL_R | SL_W)) != 0) {
                uint64_t n = (*e & SL_CNT_MASK) >> SL_CNT_SHIFT;

                if ((*e & SL_ADDR) != p)
                        return EBUSY;
                if (n == SL_CNT_MAX)
                        panic("iommu: page %#jx loaded too often",
                            (uintmax_t)p);
                *e = (*e & ~SL_CNT_MASK) | ((n + 1) << SL_CNT_SHIFT);
        } else {
                *e = p | SL_R | SL_W | (UINT64_C(1) << SL_CNT_SHIFT);
                d->vd_pages++;
        }
        vtd_flush(u, e, sizeof(*e));
        return 0;
}

static int
vtd_unload1(struct vtd_domain *d, paddr_t p)
{
        uint64_t *e, n;
        int gone = 0;

        p &= ~(paddr_t)PAGEOFFSET;
        e = vtd_pte(d, p, 0);
        if (e == NULL || (*e & (SL_R | SL_W)) == 0)
                panic("iommu: page %#jx unloaded but not loaded",
                    (uintmax_t)p);
        n = (*e & SL_CNT_MASK) >> SL_CNT_SHIFT;
        if (n > 1) {
                *e = (*e & ~SL_CNT_MASK) | ((n - 1) << SL_CNT_SHIFT);
        } else {
                *e = 0;
                d->vd_pages--;
                gone = 1;
        }
        vtd_flush(d->vd_unit, e, sizeof(*e));
        return gone;
}

/* The IOTLB invalidated for d: the one page, or (paddr_t)-1 all. */
static void
vtd_domain_inval(struct vtd_domain *d, paddr_t page)
{
        struct vtd_unit *u = d->vd_unit;
        int s = spin_lock(&u->vu_lock);

        vtd_wbf(u);
        vtd_iotlb(u, d->vd_did, page);
        spin_unlock(&u->vu_lock, s);
}

int
pci_dma_load(struct pci_dev *pd, paddr_t pa, size_t len)
{
        struct vtd_domain *d = pd->pd_iommu;
        paddr_t p, start, end;
        int s, error = 0;

        if (d == NULL || len == 0)
                return 0;
        start = pa & ~(paddr_t)PAGEOFFSET;
        end = (pa + len + PAGEOFFSET) & ~(paddr_t)PAGEOFFSET;
        s = spin_lock(&d->vd_lock);
        for (p = start; p < end; p += PAGESIZE)
                if ((error = vtd_load1(d, p)) != 0)
                        break;
        spin_unlock(&d->vd_lock, s);
        if (error != 0) {
                /* Back out what was loaded. */
                if (p > start)
                        pci_dma_unload(pd, start, (size_t)(p - start));
                return error;
        }
        /* Caching mode: even new entries must be invalidated. */
        if ((d->vd_unit->vu_cap & CAP_CM) != 0)
                vtd_domain_inval(d, end - PAGESIZE == start ? start :
                    (paddr_t)-1);
        return 0;
}

/*
 * The n pages at pages[] (each address's page) loaded for pd's device
 * at once: as pci_dma_load on each, under one lock and with at most
 * one invalidation. 0, or an error with none of them loaded.
 */
int
pci_dma_load_pages(struct pci_dev *pd, const paddr_t *pages, size_t n)
{
        struct vtd_domain *d = pd->pd_iommu;
        size_t i;
        int s, error = 0;

        if (d == NULL || n == 0)
                return 0;
        s = spin_lock(&d->vd_lock);
        for (i = 0; i < n; i++)
                if ((error = vtd_load1(d, pages[i])) != 0)
                        break;
        spin_unlock(&d->vd_lock, s);
        if (error != 0) {
                pci_dma_unload_pages(pd, pages, i);
                return error;
        }
        /* Caching mode: even new entries must be invalidated. */
        if ((d->vd_unit->vu_cap & CAP_CM) != 0)
                vtd_domain_inval(d, n == 1 ? pages[0] & ~(paddr_t)PAGEOFFSET :
                    (paddr_t)-1);
        return 0;
}

/*
 * The n pages at pages[] taken back, as pci_dma_unload on each, with
 * one invalidation for those whose last load went.
 */
void
pci_dma_unload_pages(struct pci_dev *pd, const paddr_t *pages, size_t n)
{
        struct vtd_domain *d = pd->pd_iommu;
        paddr_t last = (paddr_t)-1;
        unsigned int gone = 0;
        size_t i;
        int s;

        if (d == NULL || n == 0)
                return;
        s = spin_lock(&d->vd_lock);
        for (i = 0; i < n; i++)
                if (vtd_unload1(d, pages[i])) {
                        gone++;
                        last = pages[i] & ~(paddr_t)PAGEOFFSET;
                }
        spin_unlock(&d->vd_lock, s);
        if (gone != 0)
                vtd_domain_inval(d, gone == 1 ? last : (paddr_t)-1);
}

/*
 * Map pinned pages into one contiguous 32-bit device range, keeping
 * page zero and the PCI interrupt window clear. Search downwards so
 * allocations with a larger limit leave room for narrower devices.
 */
int
pci_dma_iova(struct pci_dev *pd, const paddr_t *pas, size_t pages, uint64_t limit,
    paddr_t *iova)
{
        struct vtd_domain *d = pd->pd_iommu;
        struct vtd_unit *u;
        paddr_t p, top = VTD_IOVA_END;
        size_t free = 0, mapped = 0;
        int s;

        if (d == NULL)
                return ENOTSUP;
        if (limit != 0 && limit < top)
                top = (limit + 1) & ~(paddr_t)PAGEOFFSET;
        if (pages == 0 || top / PAGESIZE <= pages)
                return ENOMEM;
        u = d->vd_unit;
        s = spin_lock(&d->vd_lock);
        for (p = top - PAGESIZE; p != 0; p -= PAGESIZE) {
                uint64_t *e = vtd_pte(d, p, 0);

                if (e != NULL && (*e & (SL_R | SL_W)) != 0)
                        free = 0;
                else if (++free == pages)
                        break;
        }
        if (p == 0) {
                spin_unlock(&d->vd_lock, s);
                return ENOMEM;
        }
        for (; mapped < pages; mapped++) {
                uint64_t *e = vtd_pte(d, p + mapped * PAGESIZE, 1);

                if (e == NULL)
                        break;
                *e = pas[mapped] | SL_R | SL_W |
                    (UINT64_C(1) << SL_CNT_SHIFT);
                d->vd_pages++;
                vtd_flush(u, e, sizeof(*e));
        }
        spin_unlock(&d->vd_lock, s);
        if (mapped != pages) {
                pci_dma_unload(pd, p, mapped * PAGESIZE);
                return ENOMEM;
        }
        if ((u->vu_cap & CAP_CM) != 0) {
                s = spin_lock(&u->vu_lock);
                vtd_wbf(u);
                vtd_iotlb(u, d->vd_did, pages == 1 ? p : (paddr_t)-1);
                spin_unlock(&u->vu_lock, s);
        }
        *iova = p;
        return 0;
}

/*
 * Take back a device range: once a page's last load goes, the
 * device can no longer reach it, by the time this returns.
 */
void
pci_dma_unload(struct pci_dev *pd, paddr_t pa, size_t len)
{
        struct vtd_domain *d = pd->pd_iommu;
        paddr_t p, end, last = (paddr_t)-1;
        unsigned int gone = 0;
        int s;

        if (d == NULL || len == 0)
                return;
        end = (pa + len + PAGEOFFSET) & ~(paddr_t)PAGEOFFSET;
        s = spin_lock(&d->vd_lock);
        for (p = pa & ~(paddr_t)PAGEOFFSET; p < end; p += PAGESIZE)
                if (vtd_unload1(d, p)) {
                        gone++;
                        last = p;
                }
        spin_unlock(&d->vd_lock, s);
        if (gone != 0)
                vtd_domain_inval(d, gone == 1 ? last : (paddr_t)-1);
}

/* Whether pd's device may reach pa now (for the self-tests). */
int
pci_dma_loaded(struct pci_dev *pd, paddr_t pa)
{
        struct vtd_domain *d = pd->pd_iommu;
        uint64_t *e;
        int s, r;

        if (d == NULL)
                return 1;
        s = spin_lock(&d->vd_lock);
        e = vtd_pte(d, pa, 0);
        r = e != NULL && (*e & (SL_R | SL_W)) != 0 &&
            (*e & SL_ADDR) == (pa & ~(paddr_t)PAGEOFFSET);
        spin_unlock(&d->vd_lock, s);
        return r;
}

int
pci_dma_remapped(const struct pci_dev *pd)
{
        return pd->pd_iommu != NULL;
}

/*
 * Block all of pd's DMA (block), whatever its domain maps, or let it
 * through again: its context entry marked not present, or present.
 * Every access faults while it is blocked. Its loads are kept.
 */
void
pci_dma_block(struct pci_dev *pd, int block)
{
        struct vtd_domain *d = pd->pd_iommu;
        struct vtd_unit *u;
        int s;

        if (d == NULL)
                return;
        u = d->vd_unit;
        s = spin_lock(&u->vu_lock);
        if (block)
                d->vd_ce[0] &= ~UINT64_C(1);
        else
                d->vd_ce[0] |= 1;
        vtd_flush(u, d->vd_ce, 16);
        vtd_wbf(u);
        vtd_ctx_global(u);
        vtd_iotlb(u, d->vd_did, (paddr_t)-1);
        spin_unlock(&u->vu_lock, s);
}

/* --- Interrupt remapping. --- */

/* The shared table is written back for any unit that does not snoop. */
static void
vtd_irt_flush(const void *p, size_t len)
{
        for (uintptr_t a = (uintptr_t)p & ~(uintptr_t)63;
            a < (uintptr_t)p + len; a += 64)
                __asm__ volatile("clflush (%0)" : : "r"(a) : "memory");
        __asm__ volatile("mfence" : : : "memory");
}

/* Invalidate entry idx (or all, idx < 0) on every remapping unit. */
static void
vtd_irt_invalidate(int idx)
{
        for (unsigned int i = 0; i < vtd_nunits; i++) {
                struct vtd_unit *u = &vtd_units[i];
                int s;

                if (!u->vu_ir)
                        continue;
                s = spin_lock(&u->vu_lock);
                vtd_iec(u, idx);
                spin_unlock(&u->vu_lock, s);
        }
}

/*
 * Entry idx: vector on the local APIC dest, fixed delivery in physical
 * mode, accepted only from the requester sid (if sid >= 0). An entry
 * is owned by one source, so needs no lock.
 */
static void
vtd_irte_set(unsigned int idx, int vector, uint32_t dest, int level, int sid)
{
        uint64_t *e = &vtd_irt[2 * idx];
        uint64_t lo = IRTE_P | ((uint64_t)(vector & 0xff) << 16);

        if (level)
                lo |= IRTE_TM;
        lo |= vtd_eime ? (uint64_t)dest << 32 : (uint64_t)(dest & 0xff) << 40;
        if ((e[0] & IRTE_P) != 0) {
                e[0] = 0;
                vtd_irt_flush(e, 16);
                vtd_irt_invalidate((int)idx);
        }
        e[1] = sid >= 0 ? (uint64_t)sid | IRTE_SVT_RID : 0;
        e[0] = lo;
        vtd_irt_flush(e, 16);
        vtd_irt_invalidate((int)idx);
}

static void
vtd_irte_clear(unsigned int idx)
{
        uint64_t *e = &vtd_irt[2 * idx];

        if ((e[0] & IRTE_P) == 0)
                return;
        e[0] = 0;
        vtd_irt_flush(e, 16);
        vtd_irt_invalidate((int)idx);
        e[1] = 0;
}

/* A message naming entry idx, in the remappable format. */
static uint64_t
vtd_msi_addr(unsigned int idx)
{
        return MSI_REMAP_BASE | ((uint64_t)(idx & 0x7fff) << 5) |
            MSI_REMAP_FMT | ((uint64_t)((idx >> 15) & 1) << 2);
}

static int
vtd_sid(const struct pci_dev *pd)
{
        return (int)((pd->pd_bus << 8) | (pd->pd_dev << 3) | pd->pd_fn);
}

int
pci_intr_remapped(const struct pci_dev *pd)
{
        const struct vtd_domain *d = pd->pd_iommu;

        return vtd_ir_on && d != NULL && d->vd_unit->vu_ir;
}

/*
 * The message pd is to send for the vector and destination in *addrp
 * and *datap (intr_establish_msi's): rewritten to name the vector's
 * entry, which only pd may use. Unchanged if pd's interrupts are not
 * remapped.
 */
void
pci_md_msi_remap(struct pci_dev *pd, uint64_t *addrp, uint32_t *datap)
{
        int vector = (int)(*datap & 0xff);
        uint32_t dest = (uint32_t)(*addrp >> 12) & 0xff;

        if (!pci_intr_remapped(pd))
                return;
        vtd_irte_set((unsigned int)vector, vector, dest, 0, vtd_sid(pd));
        *addrp = vtd_msi_addr((unsigned int)vector);
        *datap = 0;
}

/* A message-signalled vector let go: its entry goes with it. */
void
vtd_msi_release(int vector)
{
        if (vtd_ir_on && vector >= 0 && vector < VTD_IRT_GSI)
                vtd_irte_clear((unsigned int)vector);
}

/*
 * The requester ID of the I/O APIC with this APIC ID, from a unit's
 * scope, and the unit: NULL if none remaps it.
 */
static struct vtd_unit *
vtd_ioapic_unit(uint32_t apicid, int *sidp)
{
        struct vtd_unit *all = NULL;

        *sidp = -1;
        for (unsigned int i = 0; i < vtd_nunits; i++) {
                struct vtd_unit *u = &vtd_units[i];
                const uint8_t *s = u->vu_scope;

                if (u->vu_include_all)
                        all = u;
                for (size_t off = 0; off + 8 <= u->vu_scopelen &&
                    s[off + 1] >= 8; off += s[off + 1]) {
                        const uint8_t *e = s + off;
                        int b = e[5], n = (e[1] - 6) / 2, d = 0, f = 0;

                        if (e[0] != SCOPE_IOAPIC || e[4] != apicid)
                                continue;
                        for (int k = 0; k < n; k++) {
                                d = e[6 + 2 * k];
                                f = e[7 + 2 * k];
                                if (k + 1 < n)
                                        b = (int)pci_conf_read_bdf(b, d, f,
                                            0x19, 1);
                        }
                        *sidp = (b << 8) | (d << 3) | f;
                        return u;
                }
        }
        return all;
}

/*
 * An I/O APIC pin's entry: 0 and its index in *idxp, or -1 if the
 * pin's interrupts are not remapped (and its entry is the old kind).
 */
int
vtd_ioapic_remap(uint32_t apicid, uint32_t gsi, int vector, int level,
    uint32_t dest, unsigned int *idxp)
{
        struct vtd_unit *u;
        int sid;

        if (!vtd_ir_on || gsi >= VTD_IRT_LEN - VTD_IRT_GSI)
                return -1;
        if ((u = vtd_ioapic_unit(apicid, &sid)) == NULL || !u->vu_ir)
                return -1;
        *idxp = VTD_IRT_GSI + gsi;
        vtd_irte_set(*idxp, vector, dest, level, sid);
        return 0;
}

/*
 * The self-tests' forgeries: pd's MSI capability rewritten to send a
 * message it should not be able to (how 0: the old format, at its own
 * vector; 1: another source's entry). 0, or -1 if there is no such
 * message to send.
 */
int
pci_md_selftest_msi_forge(struct pci_dev *pd, int how)
{
        int cap = pci_find_cap(pd, PCI_CAP_MSI, 0);
        uint32_t ctl, data;
        uint64_t addr;
        int own = -1, other = -1, sid = vtd_sid(pd);

        if (cap == 0 || !pci_intr_remapped(pd))
                return -1;
        ctl = pci_conf_read(pd, cap + PCI_MSI_CTL, 2);
        addr = pci_conf_read(pd, cap + PCI_MSI_ADDR_LO, 4);
        for (unsigned int i = 0; i < VTD_IRT_LEN; i++) {
                const uint64_t *e = &vtd_irt[2 * i];

                if ((e[0] & IRTE_P) == 0)
                        continue;
                if ((int)(e[1] & 0xffff) == sid)
                        own = (int)i;
                else if ((e[1] & IRTE_SVT_RID) != 0 && other < 0)
                        other = (int)i;
        }
        if (how == 0 && !vtd_cfi_shown)
                return -1;              /* not known to be blocked */
        if (how == 0 && own >= 0) {
                const uint64_t *e = &vtd_irt[2 * own];
                uint32_t dest = vtd_eime ? (uint32_t)(e[0] >> 32) :
                    (uint32_t)(e[0] >> 40) & 0xff;

                addr = MSI_REMAP_BASE | ((uint64_t)dest << 12);
                data = (uint32_t)(e[0] >> 16) & 0xff;
        } else if (how == 1 && other >= 0) {
                addr = vtd_msi_addr((unsigned int)other);
                data = 0;
        } else {
                return -1;
        }
        pci_conf_write(pd, cap + PCI_MSI_ADDR_LO, 4, (uint32_t)addr);
        if ((ctl & PCI_MSI_CTL_64BIT) != 0) {
                pci_conf_write(pd, cap + PCI_MSI_ADDR_HI, 4, 0);
                pci_conf_write(pd, cap + PCI_MSI_DATA_64, 2, data);
        } else {
                pci_conf_write(pd, cap + PCI_MSI_DATA_32, 2, data);
        }
        return 0;
}

/* Whether unit u can remap interrupts, as the others do. */
static int
vtd_unit_can_ir(const struct vtd_unit *u, int x2)
{
        return u->vu_qi && (u->vu_ecap & ECAP_IR) != 0 &&
            (!x2 || (u->vu_ecap & ECAP_EIM) != 0);
}

/*
 * Unit u remapping interrupts through the shared table: 0, or -1.
 * Old-format interrupts pass while cfi (they are blocked later).
 */
static int
vtd_unit_ir(struct vtd_unit *u, int cfi, int *cfi_missing)
{
        int s, error;

        s = spin_lock(&u->vu_lock);
        vw64(u, VTD_IRTA, vtd_irtpa | (vtd_eime ? IRTA_EIME : 0) |
            VTD_IRT_S);
        error = vtd_gcmd(u, GCMD_SIRTP, GSTS_IRTPS, 1);
        if (error == 0) {
                vtd_iec(u, -1);
                /* Best effort: not every unit (QEMU's) has it. */
                if (cfi && vtd_gcmd(u, GCMD_CFI, GSTS_CFIS, 1) != 0)
                        *cfi_missing = 1;
        }
        if (error == 0)
                error = vtd_gcmd(u, GCMD_IRE, GSTS_IRES, 1);
        spin_unlock(&u->vu_lock, s);
        if (error != 0) {
                printf("iommu%u: interrupt remapping does not turn on\n",
                    u->vu_unit);
                return -1;
        }
        u->vu_ir = 1;
        return 0;
}

/*
 * Interrupt remapping on, on every unit that is on and can: one table
 * for all. Compatibility-format interrupts are let through only while
 * the I/O APICs' pins are rewritten (ioapic_reroute), then blocked.
 */
static void
vtd_ir_start(void)
{
        struct page *pp;
        unsigned int n = 0;
        int x2 = lapic_is_x2apic(), cfi_missing = 0;

        for (unsigned int i = 0; i < vtd_nunits; i++) {
                const struct vtd_unit *u = &vtd_units[i];

                if (!u->vu_on)
                        continue;
                if (!vtd_unit_can_ir(u, x2)) {
                        printf("iommu%u: interrupts not remapped (%s)\n", i,
                            !u->vu_qi ? "no queued invalidation" :
                            (u->vu_ecap & ECAP_IR) == 0 ? "not supported" :
                            "no x2APIC destinations");
                        continue;
                }
                n++;
        }
        if (n == 0 || (pp = page_alloc(1, PA_ZERO)) == NULL)
                return;
        vtd_irt = page_to_kva(pp);
        vtd_irtpa = page_to_pa(pp);
        vtd_eime = x2;
        vtd_irt_flush(vtd_irt, 2 * PAGESIZE);
        for (unsigned int i = 0; i < vtd_nunits; i++) {
                struct vtd_unit *u = &vtd_units[i];

                if (!u->vu_on || !vtd_unit_can_ir(u, x2))
                        continue;
                if (vtd_unit_ir(u, 1, &cfi_missing) == 0)
                        vtd_ir_on = 1;
        }
        if (!vtd_ir_on)
                return;
        ioapic_reroute();
        for (unsigned int i = 0; i < vtd_nunits; i++) {
                struct vtd_unit *u = &vtd_units[i];
                int s;

                if (!u->vu_ir)
                        continue;
                s = spin_lock(&u->vu_lock);
                if ((vr32(u, VTD_GSTS) & GSTS_CFIS) != 0 &&
                    vtd_gcmd(u, GCMD_CFI, GSTS_CFIS, 0) != 0)
                        printf("iommu%u: old-format interrupts are not "
                            "blocked\n", i);
                spin_unlock(&u->vu_lock, s);
        }
        vtd_cfi_shown = !cfi_missing;
        printf("iommu: interrupt remapping on, %s destinations%s\n",
            x2 ? "x2APIC" : "xAPIC", cfi_missing ? "; old-format "
            "interrupts may pass (the unit shows no CFI)" : "");
}

/* --- Faults. --- */

static const char *
vtd_reason(unsigned int r)
{
        switch (r) {
        case 0x1:
                return "no root entry";
        case 0x2:
                return "no context entry";
        case 0x5:
                return "not mapped for writing";
        case 0x6:
                return "not mapped for reading";
        case 0x4:
        case 0x7:
                return "address not mapped";
        case 0x20:
        case 0x24:
                return "a malformed request or entry";
        case 0x21:
                return "beyond the table";
        case 0x22:
                return "no such entry";
        case 0x25:
                return "the old format, blocked";
        case 0x26:
                return "not its entry";
        default:
                return "other";
        }
}

static void
vtd_faults(struct vtd_unit *u)
{
        int fro = (int)CAP_FRO(u->vu_cap) * 16;
        unsigned int nfr = CAP_NFR(u->vu_cap);
        uint64_t second = gethrtime() / 1000000000;
        unsigned int rids[VTD_CHARGE], nrid = 0;
        uint32_t fsts;
        int s = spin_lock(&u->vu_lock);

        fsts = vr32(u, VTD_FSTS);
        if ((fsts & (FSTS_PPF | FSTS_PFO)) == 0) {
                spin_unlock(&u->vu_lock, s);
                return;
        }
        if (second != u->vu_second) {
                u->vu_second = second;
                u->vu_shown = 0;
        }
        for (unsigned int i = 0; i < nfr; i++) {
                int r = fro + (int)i * 16;
                uint64_t hi = vr64(u, r + 8), lo;

                if ((hi & FREC_F) == 0)
                        continue;
                lo = vr64(u, r);
                u->vu_faults++;
                if (nrid < VTD_CHARGE)
                        rids[nrid++] = (unsigned int)(hi & 0xffff);
                if (u->vu_shown++ < VTD_FAULTS_PER_SEC) {
                        unsigned int sid = (unsigned int)(hi & 0xffff);
                        unsigned int reason = (unsigned int)(hi >> 32) & 0xff;
                        const struct pci_dev *at = pci_attaching;
                        char when[48];

                        /* When it came: in whose attach, or before or after. */
                        if (at != NULL)
                                snprintf(when, sizeof(when), "while %u:%02u.%u "
                                    "attached", at->pd_bus, at->pd_dev,
                                    at->pd_fn);
                        else
                                snprintf(when, sizeof(when), "%s the drivers",
                                    pci_attach_done ? "after" : "before");
                        /* Interrupt remapping's reasons are 0x20 on. */
                        if (reason >= 0x20 && reason < 0x30)
                                printf("iommu%u: interrupt refused: "
                                    "%u:%02u.%u entry %ju: %s (%s)\n",
                                    u->vu_unit, sid >> 8, (sid >> 3) & 31,
                                    sid & 7, (uintmax_t)(lo >> 48),
                                    vtd_reason(reason), when);
                        else
                                printf("iommu%u: DMA fault: %u:%02u.%u %s "
                                    "%#jx: %s (%s)\n", u->vu_unit, sid >> 8,
                                    (sid >> 3) & 31, sid & 7,
                                    (hi & FREC_T) != 0 ? "reading" :
                                    "writing",
                                    (uintmax_t)(lo & ~(uint64_t)PAGEOFFSET),
                                    vtd_reason(reason), when);
                }
                vw64(u, r + 8, FREC_F);         /* cleared by writing 1 */
        }
        vw32(u, VTD_FSTS, FSTS_PFO);
        spin_unlock(&u->vu_lock, s);
        /* Each charged to its function, in case a user claim has it. */
        for (unsigned int i = 0; i < nrid; i++)
                pciu_fault(rids[i]);
}

static void
vtd_tick(void *arg __unused)
{
        for (unsigned int i = 0; i < vtd_nunits; i++)
                if (vtd_units[i].vu_on)
                        vtd_faults(&vtd_units[i]);
        (void)timeout(vtd_tick, NULL, HZ / 10);
}

/* Faults recorded since boot, on every unit (for the self-tests). */
uint64_t
pci_dma_faults(void)
{
        uint64_t n = 0;

        for (unsigned int i = 0; i < vtd_nunits; i++) {
                if (vtd_units[i].vu_on)
                        vtd_faults(&vtd_units[i]);
                n += vtd_units[i].vu_faults;
        }
        return n;
}

/* --- Start-up. --- */

/*
 * An RMRR loaded for pd: 2 MB at a time, so that the domain's spin lock
 * (and interrupts) are not held across a large one (a GPU's stolen
 * memory can be a gigabyte). 0, or an error with none of it loaded.
 */
#define VTD_RMRR_CHUNK  (2u << 20)

static struct vtd_unit *vtd_unit_for(const struct pci_dev *);

static int
vtd_load_rmrr(struct pci_dev *pd, const struct vtd_rmrr *r)
{
        for (paddr_t p = r->rm_base; p < r->rm_end; p += VTD_RMRR_CHUNK) {
                size_t n = r->rm_end - p < VTD_RMRR_CHUNK ?
                    (size_t)(r->rm_end - p) : VTD_RMRR_CHUNK;
                int error = pci_dma_load(pd, p, n);

                if (error != 0) {
                        if (p > r->rm_base)
                                pci_dma_unload(pd, r->rm_base,
                                    (size_t)(p - r->rm_base));
                        return error;
                }
        }
        return 0;
}

/*
 * Whether an RMRR of a function under u lies, in part, in memory the
 * page allocator manages: then the firmware's device would keep reaching
 * pages the kernel gives to others, and the unit is better left off.
 */
static int
vtd_rmrr_managed(struct vtd_unit *u, paddr_t *where)
{
        for (unsigned int k = 0; k < vtd_nrmrr; k++) {
                const struct vtd_rmrr *r = &vtd_rmrrs[k];
                int under = 0;

                for (unsigned int i = 0; i < pci_ndevices() && !under; i++) {
                        const struct pci_dev *p = pci_device(i);

                        under = vtd_unit_for(p) == u &&
                            vtd_scope_has(r->rm_scope, r->rm_scopelen,
                            p->pd_bus, p->pd_dev, p->pd_fn);
                }
                if (!under)
                        continue;
                for (paddr_t p = r->rm_base; p < r->rm_end; p += PAGESIZE) {
                        if (pa_to_page(p) != NULL) {
                                *where = p;
                                return 1;
                        }
                }
        }
        return 0;
}

/* pd under unit u: its domain, and its RMRRs mapped. 0, or -1. */
static int
vtd_device_start(struct vtd_unit *u, struct pci_dev *pd)
{
        struct vtd_domain *d;

        if ((d = vtd_domain_new(u, pd)) == NULL) {
                printf("iommu%u: no domain for %u:%02u.%u\n", u->vu_unit,
                    pd->pd_bus, pd->pd_dev, pd->pd_fn);
                return -1;
        }
        pd->pd_iommu = d;
        for (unsigned int k = 0; k < vtd_nrmrr; k++) {
                const struct vtd_rmrr *r = &vtd_rmrrs[k];

                if (vtd_scope_has(r->rm_scope, r->rm_scopelen, pd->pd_bus,
                    pd->pd_dev, pd->pd_fn) &&
                    vtd_load_rmrr(pd, r) == 0)
                        printf("iommu%u: %u:%02u.%u keeps %#jx-%#jx (RMRR)\n",
                            u->vu_unit, pd->pd_bus, pd->pd_dev, pd->pd_fn,
                            (uintmax_t)r->rm_base, (uintmax_t)r->rm_end - 1);
        }
        return 0;
}

/* The unit that remaps pd, from the units' own scopes; or NULL. */
static struct vtd_unit *
vtd_unit_for(const struct pci_dev *pd)
{
        const uint8_t *scopes[VTD_MAXUNITS];
        size_t scopelens[VTD_MAXUNITS];

        for (unsigned int i = 0; i < vtd_nunits; i++) {
                scopes[i] = vtd_units[i].vu_scope;
                scopelens[i] = vtd_units[i].vu_scopelen;
        }
        return vtd_unit_of(pd, scopes, scopelens);
}

/*
 * pd is being claimed: if its unit was left off at boot (it remaps only
 * displays), start it now. Each function under it gets its domain, with
 * its RMRRs mapped before translation is on, so a scanout from them goes
 * on undisturbed; then the unit remaps interrupts with the others. Its
 * functions have no kernel driver, so none was doing DMA it does not
 * know of. 0 if pd's DMA is remapped now (or never could be), or -1.
 */
int
pci_md_iommu_claim(struct pci_dev *pd)
{
        struct vtd_unit *u;
        paddr_t where;
        unsigned int n = 0;
        int cfi_missing = 0, error = 0;

        if (pd->pd_iommu != NULL || (u = vtd_unit_for(pd)) == NULL ||
            !u->vu_deferred)
                return 0;
        mutex_lock(&vtd_late_lock);
        if (!u->vu_deferred || u->vu_on)
                goto out;               /* another claim started it */
        if (vtd_rmrr_managed(u, &where)) {
                printf("iommu%u: an RMRR is in managed memory (%#jx): "
                    "left off\n", u->vu_unit, (uintmax_t)where);
                error = -1;
                goto out;
        }
        u->vu_deferred = 0;
        if (vtd_unit_start(u) != 0) {
                error = -1;
                goto out;
        }
        for (unsigned int i = 0; i < pci_ndevices(); i++) {
                struct pci_dev *p = pci_device(i);

                if (vtd_unit_for(p) == u && vtd_device_start(u, p) == 0)
                        n++;
        }
        if (vtd_unit_enable(u) != 0) {
                for (unsigned int i = 0; i < pci_ndevices(); i++) {
                        struct pci_dev *p = pci_device(i);

                        if (p->pd_iommu != NULL &&
                            ((struct vtd_domain *)p->pd_iommu)->vd_unit == u)
                                p->pd_iommu = NULL;
                }
                error = -1;
                goto out;
        }
        u->vu_on = 1;
        vtd_enabled = 1;
        /* Its functions are displays: no I/O APIC sends through it. */
        if (vtd_ir_on && vtd_unit_can_ir(u, vtd_eime))
                (void)vtd_unit_ir(u, 0, &cfi_missing);
        printf("iommu%u: on, for the claim of %u:%02u.%u: %u devices in "
            "domains of their own, interrupts %sremapped\n", u->vu_unit,
            pd->pd_bus, pd->pd_dev, pd->pd_fn, n, u->vu_ir ? "" : "not ");
        if (!vtd_ticking) {
                vtd_ticking = 1;
                (void)timeout(vtd_tick, NULL, HZ / 10);
        }
out:
        mutex_unlock(&vtd_late_lock);
        return error;
}

/*
 * After the bus scan, before the drivers: the units on, each function
 * under one with its domain, and its RMRRs mapped.
 */
void
pci_md_iommu_init(void)
{
        const uint8_t *scopes[VTD_MAXUNITS];
        size_t scopelens[VTD_MAXUNITS];
        const uint8_t *t;
        char opt[8];
        size_t len;
        unsigned int domains = 0;

        mutex_init(&vtd_late_lock, "vtdlate");
        if ((t = acpi_find_table("DMAR", 0, &len)) == NULL || len < 48)
                return;
        if (boot_option_value("iommu", opt, sizeof(opt)) &&
            strcmp(opt, "off") == 0) {
                printf("iommu: DMAR present; off (iommu=off)\n");
                return;
        }
        for (size_t off = 48; off + 4 <= len;) {
                unsigned int type = acpi_le16(t + off);
                unsigned int slen = acpi_le16(t + off + 2);

                if (slen < 4 || off + slen > len)
                        break;
                if (type == DMAR_DRHD && slen >= 16 &&
                    acpi_le16(t + off + 6) == 0 &&
                    vtd_nunits < VTD_MAXUNITS) {
                        struct vtd_unit *u = &vtd_units[vtd_nunits];

                        u->vu_unit = vtd_nunits;
                        u->vu_base = acpi_le64(t + off + 8);
                        u->vu_include_all = (t[off + 4] &
                            DRHD_INCLUDE_ALL) != 0;
                        scopes[vtd_nunits] = t + off + 16;
                        scopelens[vtd_nunits] = slen - 16;
                        u->vu_scope = scopes[vtd_nunits];
                        u->vu_scopelen = scopelens[vtd_nunits];
                        vtd_nunits++;
                } else if (type == DMAR_RMRR && slen >= 24 &&
                    vtd_nrmrr < VTD_MAXRMRR) {
                        struct vtd_rmrr *r = &vtd_rmrrs[vtd_nrmrr++];

                        r->rm_base = acpi_le64(t + off + 8) &
                            ~(paddr_t)PAGEOFFSET;
                        r->rm_end = (acpi_le64(t + off + 16) + PAGESIZE) &
                            ~(paddr_t)PAGEOFFSET;
                        r->rm_scope = t + off + 24;
                        r->rm_scopelen = slen - 24;
                }
                off += slen;
        }

        for (unsigned int i = 0; i < vtd_nunits; i++) {
                struct vtd_unit *u = &vtd_units[i];

                u->vu_regs = kva_map_phys(u->vu_base, PAGESIZE,
                    HAT_WRITE | HAT_NOCACHE);
                u->vu_cap = vr64(u, VTD_CAP);
                u->vu_ecap = vr64(u, VTD_ECAP);
                printf("iommu%u: VT-d %u.%u at %#jx, cap %#jx ecap %#jx%s\n",
                    i, (vr32(u, VTD_VER) >> 4) & 0xf, vr32(u, VTD_VER) & 0xf,
                    (uintmax_t)u->vu_base, (uintmax_t)u->vu_cap,
                    (uintmax_t)u->vu_ecap,
                    u->vu_include_all ? ", every other device" : "");
                if (!u->vu_include_all &&
                    vtd_display_only(scopes[i], scopelens[i])) {
                        printf("iommu%u: only the display: off until it is "
                            "claimed\n", i);
                        u->vu_deferred = 1;
                        continue;
                }
                if (vtd_unit_start(u) == 0)
                        u->vu_on = 1;
        }

        for (unsigned int i = 0; i < pci_ndevices(); i++) {
                struct pci_dev *pd = pci_device(i);
                struct vtd_unit *u = vtd_unit_of(pd, scopes, scopelens);

                if (u != NULL && u->vu_on && vtd_device_start(u, pd) == 0)
                        domains++;
        }

        for (unsigned int i = 0; i < vtd_nunits; i++) {
                struct vtd_unit *u = &vtd_units[i];

                if (u->vu_on && vtd_unit_enable(u) != 0) {
                        /* Its devices go untranslated, as without one. */
                        u->vu_on = 0;
                        for (unsigned int k = 0; k < pci_ndevices(); k++) {
                                struct pci_dev *pd = pci_device(k);
                                struct vtd_domain *d = pd->pd_iommu;

                                if (d != NULL && d->vd_unit == u) {
                                        pd->pd_iommu = NULL;
                                        domains--;
                                }
                        }
                }
                if (u->vu_on)
                        vtd_enabled = 1;
        }
        if (vtd_enabled) {
                printf("iommu: DMA remapping on, %u devices in domains of "
                    "their own\n", domains);
                vtd_ir_start();
                vtd_ticking = 1;
                (void)timeout(vtd_tick, NULL, HZ / 10);
        }
}
