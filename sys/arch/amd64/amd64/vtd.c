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
 * left off, since the GPU scans the boot framebuffer out by DMA and
 * Belka has no driver for it.
 *
 * Drivers then load what they give a device (pci_dma_load) and unload
 * it after (pci_dma_unload). A page is mapped at its own physical
 * address, so the address a driver gives its device is the page's
 * physical address, with an IOMMU or without; what the IOMMU adds is
 * that the device reaches only loaded pages. Each leaf entry counts its
 * loads in bits the hardware ignores (52 to 61), so two buffers in one
 * page are loaded and unloaded independently. Unloading the last
 * invalidates the IOTLB before the page can be used again.
 *
 * Faults are polled, ten times a second, and reported (a few each
 * second): the device, the address, read or write, and the reason.
 *
 * Locking: each domain's spin lock covers its tables, and each unit's
 * its registers (invalidation, faults), taken after a domain's. Table
 * pages come from the page allocator and are flushed from the caches
 * when the unit's page walks are not coherent.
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
#include <sys/systm.h>
#include <sys/time.h>


#include <machine/bootinfo.h>
#include <machine/param.h>
#include <machine/vmparam.h>

#include <vm/hat.h>
#include <vm/kva.h>
#include <vm/page.h>

#include "dev/acpi/acpivar.h"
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

#define CAP_ND(c)       ((unsigned int)((c) & 7))
#define CAP_RWBF        (UINT64_C(1) << 4)
#define CAP_CM          (UINT64_C(1) << 7)
#define CAP_SAGAW(c)    ((unsigned int)(((c) >> 8) & 0x1f))
#define CAP_FRO(c)      ((unsigned int)(((c) >> 24) & 0x3ff))
#define CAP_PSI         (UINT64_C(1) << 39)
#define CAP_NFR(c)      ((unsigned int)(((c) >> 40) & 0xff) + 1)
#define CAP_MAMV(c)     ((unsigned int)(((c) >> 48) & 0x3f))
#define ECAP_C          (UINT64_C(1) << 0)
#define ECAP_IRO(e)     ((unsigned int)(((e) >> 8) & 0x3ff))

#define GCMD_TE         (UINT32_C(1) << 31)
#define GCMD_SRTP       (UINT32_C(1) << 30)
#define GCMD_WBF        (UINT32_C(1) << 27)
#define GSTS_TES        (UINT32_C(1) << 31)
#define GSTS_RTPS       (UINT32_C(1) << 30)
#define GSTS_WBFS       (UINT32_C(1) << 27)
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

#define FSTS_PPF        (UINT32_C(1) << 1)
#define FSTS_PFO        (UINT32_C(1) << 0)
#define FREC_F          (UINT64_C(1) << 63)
#define FREC_T          (UINT64_C(1) << 62)     /* a read */

/* Tables. */
#define SL_R            UINT64_C(0x1)
#define SL_W            UINT64_C(0x2)
#define SL_ADDR         UINT64_C(0x000ffffffffff000)
#define SL_CNT_SHIFT    52
#define SL_CNT_MASK     (UINT64_C(0x3ff) << SL_CNT_SHIFT)
#define SL_CNT_MAX      0x3ff

#define DMAR_DRHD       0
#define DMAR_RMRR       1
#define DRHD_INCLUDE_ALL 0x01
#define SCOPE_ENDPOINT  1
#define SCOPE_BRIDGE    2

#define VTD_MAXUNITS    8
#define VTD_MAXRMRR     16
#define VTD_WAIT_US     1000000
#define VTD_FAULTS_PER_SEC 8

struct vtd_unit {
        volatile uint8_t *vu_regs;
        paddr_t         vu_base;
        uint64_t        vu_cap, vu_ecap;
        int             vu_include_all;
        int             vu_coherent;
        int             vu_levels;      /* 3 (39 bits) or 4 (48 bits) */
        int             vu_on;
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

static void
vtd_ctx_global(struct vtd_unit *u)
{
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
        if ((vr32(u, VTD_GSTS) & GSTS_TES) != 0) {
                /* The firmware left it on: off first, then ours. */
                (void)vtd_gcmd(u, GCMD_TE, GSTS_TES, 0);
        }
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
        return 0;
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
int
pci_dma_load(struct pci_dev *pd, paddr_t pa, size_t len)
{
        struct vtd_domain *d = pd->pd_iommu;
        struct vtd_unit *u;
        paddr_t p, end;
        int s, error = 0, cm;

        if (d == NULL || len == 0)
                return 0;
        u = d->vd_unit;
        cm = (u->vu_cap & CAP_CM) != 0;
        end = (pa + len + PAGEOFFSET) & ~(paddr_t)PAGEOFFSET;
        s = spin_lock(&d->vd_lock);
        for (p = pa & ~(paddr_t)PAGEOFFSET; p < end; p += PAGESIZE) {
                uint64_t *e;

                if ((p >> (12 + 9 * u->vu_levels)) != 0 ||
                    (e = vtd_pte(d, p, 1)) == NULL) {
                        error = ENOMEM;
                        break;
                }
                if ((*e & (SL_R | SL_W)) != 0) {
                        uint64_t n = (*e & SL_CNT_MASK) >> SL_CNT_SHIFT;

                        if (n == SL_CNT_MAX)
                                panic("iommu: page %#jx loaded too often",
                                    (uintmax_t)p);
                        *e = (*e & ~SL_CNT_MASK) | ((n + 1) << SL_CNT_SHIFT);
                } else {
                        *e = p | SL_R | SL_W | (UINT64_C(1) << SL_CNT_SHIFT);
                        d->vd_pages++;
                }
                vtd_flush(u, e, sizeof(*e));
        }
        spin_unlock(&d->vd_lock, s);
        if (error != 0) {
                /* Back out what was loaded. */
                if (p > (pa & ~(paddr_t)PAGEOFFSET))
                        pci_dma_unload(pd, pa & ~(paddr_t)PAGEOFFSET,
                            (size_t)(p - (pa & ~(paddr_t)PAGEOFFSET)));
                return error;
        }
        if (cm) {
                /* Caching mode: even new entries must be invalidated. */
                s = spin_lock(&u->vu_lock);
                vtd_wbf(u);
                vtd_iotlb(u, d->vd_did, end - PAGESIZE == (pa &
                    ~(paddr_t)PAGEOFFSET) ? pa : (paddr_t)-1);
                spin_unlock(&u->vu_lock, s);
        }
        return 0;
}

/*
 * Take back what pci_dma_load gave: once a page's last load goes, the
 * device can no longer reach it, by the time this returns.
 */
void
pci_dma_unload(struct pci_dev *pd, paddr_t pa, size_t len)
{
        struct vtd_domain *d = pd->pd_iommu;
        struct vtd_unit *u;
        paddr_t p, end, last = (paddr_t)-1;
        unsigned int gone = 0;
        int s;

        if (d == NULL || len == 0)
                return;
        u = d->vd_unit;
        end = (pa + len + PAGEOFFSET) & ~(paddr_t)PAGEOFFSET;
        s = spin_lock(&d->vd_lock);
        for (p = pa & ~(paddr_t)PAGEOFFSET; p < end; p += PAGESIZE) {
                uint64_t *e = vtd_pte(d, p, 0);
                uint64_t n;

                if (e == NULL || (*e & (SL_R | SL_W)) == 0)
                        panic("iommu: page %#jx unloaded but not loaded",
                            (uintmax_t)p);
                n = (*e & SL_CNT_MASK) >> SL_CNT_SHIFT;
                if (n > 1) {
                        *e = (*e & ~SL_CNT_MASK) | ((n - 1) << SL_CNT_SHIFT);
                } else {
                        *e = 0;
                        d->vd_pages--;
                        gone++;
                        last = p;
                }
                vtd_flush(u, e, sizeof(*e));
        }
        spin_unlock(&d->vd_lock, s);
        if (gone == 0)
                return;
        s = spin_lock(&u->vu_lock);
        vtd_wbf(u);
        vtd_iotlb(u, d->vd_did, gone == 1 ? last : (paddr_t)-1);
        spin_unlock(&u->vu_lock, s);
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
                if (u->vu_shown++ < VTD_FAULTS_PER_SEC) {
                        unsigned int sid = (unsigned int)(hi & 0xffff);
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
                        printf("iommu%u: DMA fault: %u:%02u.%u %s %#jx: %s (%s)\n",
                            u->vu_unit, sid >> 8, (sid >> 3) & 31, sid & 7,
                            (hi & FREC_T) != 0 ? "reading" : "writing",
                            (uintmax_t)(lo & ~(uint64_t)PAGEOFFSET),
                            vtd_reason((unsigned int)(hi >> 32) & 0xff), when);
                }
                vw64(u, r + 8, FREC_F);         /* cleared by writing 1 */
        }
        vw32(u, VTD_FSTS, FSTS_PFO);
        spin_unlock(&u->vu_lock, s);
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

        if ((t = acpi_find_table("DMAR", 0, &len)) == NULL || len < 48)
                return;
        if (boot_option_value("iommu", opt, sizeof(opt)) == 0 &&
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
                        printf("iommu%u: only the display: left off\n", i);
                        continue;
                }
                if (vtd_unit_start(u) == 0)
                        u->vu_on = 1;
        }

        for (unsigned int i = 0; i < pci_ndevices(); i++) {
                struct pci_dev *pd = pci_device(i);
                struct vtd_unit *u = vtd_unit_of(pd, scopes, scopelens);
                struct vtd_domain *d;

                if (u == NULL || !u->vu_on)
                        continue;
                if ((d = vtd_domain_new(u, pd)) == NULL) {
                        printf("iommu%u: no domain for %u:%02u.%u\n",
                            u->vu_unit, pd->pd_bus, pd->pd_dev, pd->pd_fn);
                        continue;
                }
                pd->pd_iommu = d;
                domains++;
                for (unsigned int k = 0; k < vtd_nrmrr; k++) {
                        const struct vtd_rmrr *r = &vtd_rmrrs[k];

                        if (vtd_scope_has(r->rm_scope, r->rm_scopelen,
                            pd->pd_bus, pd->pd_dev, pd->pd_fn) &&
                            pci_dma_load(pd, r->rm_base,
                            (size_t)(r->rm_end - r->rm_base)) == 0)
                                printf("iommu%u: %u:%02u.%u keeps %#jx-%#jx "
                                    "(RMRR)\n", u->vu_unit, pd->pd_bus,
                                    pd->pd_dev, pd->pd_fn,
                                    (uintmax_t)r->rm_base,
                                    (uintmax_t)r->rm_end - 1);
                }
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
                (void)timeout(vtd_tick, NULL, HZ / 10);
        }
}
