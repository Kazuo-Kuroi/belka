/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-30
 * SPDX-License-Identifier: MIT
 */

/*
 * PCI device handles: a PCI function claimed by a user process to
 * drive itself (<sys/pciio.h>, through devfs's /dev/pci).
 *
 * A claim is the open file that made it (an open for writing, by the
 * superuser, of a function no kernel driver has). It maps the BARs
 * (uncached; prefetchable ones write-combining) and the DMA memory it
 * allocates through device segments (<vm/seg_dev.h>), which record
 * every mapping so that they can all be taken back. DMA memory is
 * physically contiguous, below the limit the claimant gives, and loaded
 * into the function's IOMMU domain at its physical address; without an
 * IOMMU the function is never let master the bus. Its MSI counts
 * interrupts, which read() returns.
 *
 * The claim ends at its file's close, or the superuser's PCIIOC_REVOKE.
 * In order: bus mastering and decoding off (no DMA, no MSI, no register
 * access), its DMA blocked at the IOMMU whatever it has mapped (until a
 * new claim enables it), the interrupt let go (its remapping entry with
 * it), the BARs unmapped everywhere, the function reset (FLR, its
 * header saved and restored), the DMA memory unmapped everywhere, taken
 * from the IOMMU and freed. After a revoke the claim's file answers
 * EIO, and the function cannot be claimed again until that file is
 * closed.
 *
 * Locking: po_lock (a mutex) covers the claim and the DMA list;
 * po_irqlock (a spin lock) the interrupt count, which the handler takes.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/cred.h>
#include <sys/errno.h>
#include <sys/file.h>
#include <sys/intr.h>
#include <sys/kmem.h>
#include <sys/kthread.h>
#include <sys/mman.h>
#include <sys/param.h>
#include <sys/pciio.h>
#include <sys/spinlock.h>
#include <sys/synch.h>
#include <sys/systm.h>
#include <sys/uio.h>

#include <machine/param.h>

#include <vm/hat.h>
#include <vm/page.h>
#include <vm/seg_dev.h>

#include "dev/pci/pcireg.h"
#include "dev/pci/pcivar.h"

#define PCI_DMAMAX_ORDER 10             /* 4 MB at most, contiguous */

struct pci_dmaobj {
        struct pci_dmaobj *dmo_next;
        uint32_t        dmo_id;
        unsigned int    dmo_order;
        struct page     *dmo_page;
        size_t          dmo_size;
        struct devmap   *dmo_dm;
};

struct pciown {
        struct pci_dev  *po_pd;
        struct mutex    po_lock;
        int             po_claimed;
        int             po_revoked;
        struct devmap   *po_dm;         /* the BARs' mappings */
        struct pci_dmaobj *po_dma;
        uint32_t        po_nextid;
        void            *po_ih;
        struct spinlock po_irqlock;
        struct sv       po_irqsv;
        uint64_t        po_nirq;
};

static struct mutex pciu_lock;          /* making the pciowns */
static int pciu_ready;

void
pciu_init(void)
{
        mutex_init(&pciu_lock, "pciuser");
        pciu_ready = 1;
}

static struct pciown *
pciu_own(struct pci_dev *pd)
{
        struct pciown *po;

        mutex_lock(&pciu_lock);
        if ((po = pd->pd_user) == NULL) {
                po = kmem_zalloc(sizeof(*po), KM_SLEEP);
                po->po_pd = pd;
                mutex_init(&po->po_lock, "pciown");
                spinlock_init(&po->po_irqlock, "pciirq");
                sv_init(&po->po_irqsv, "pciirq");
                pd->pd_user = po;
        }
        mutex_unlock(&pciu_lock);
        return po;
}

static int
pciu_intr(void *arg)
{
        struct pciown *po = arg;
        int s = spin_lock(&po->po_irqlock);

        po->po_nirq++;
        sv_broadcast(&po->po_irqsv);
        spin_unlock(&po->po_irqlock, s);
        return 1;
}

/* --- Ending a claim. --- */

/* A function-level reset, if it has one, its header kept. */
static void
pciu_flr(struct pci_dev *pd)
{
        int cap = pci_find_cap(pd, PCI_CAP_PCIE, 0);
        uint32_t saved[16];

        if (cap == 0 || (pci_conf_read(pd, cap + 4, 4) & (1u << 28)) == 0)
                return;
        for (int i = 0; i < 16; i++)
                saved[i] = pci_conf_read(pd, i * 4, 4);
        pci_conf_write(pd, cap + 8, 2,
            pci_conf_read(pd, cap + 8, 2) | (1u << 15));
        delay(HZ / 10);                 /* 100 ms, as PCI Express asks */
        for (int i = 4; i < 10; i++)    /* the BARs */
                pci_conf_write(pd, i * 4, 4, saved[i]);
        pci_conf_write(pd, 0x3c, 4, saved[15]);
        pci_conf_write(pd, PCI_COMMAND_STATUS_REG, 2,
            saved[1] & ~(uint32_t)(PCI_COMMAND_MEM | PCI_COMMAND_IO |
            PCI_COMMAND_MASTER));
}

static void
dmaobj_free(struct pci_dev *pd, struct pci_dmaobj *o)
{
        devmap_revoke(o->dmo_dm);
        pci_dma_unload(pd, page_to_pa(o->dmo_page), o->dmo_size);
        page_free(o->dmo_page, o->dmo_order);
        devmap_rele(o->dmo_dm);
        kmem_free(o, sizeof(*o));
}

/* The claim's end, as the comment at the top says. po_lock held. */
static void
pciu_teardown(struct pciown *po)
{
        struct pci_dev *pd = po->po_pd;
        uint32_t cmd = pci_conf_read(pd, PCI_COMMAND_STATUS_REG, 2);
        int s;

        pci_conf_write(pd, PCI_COMMAND_STATUS_REG, 2, cmd &
            ~(uint32_t)(PCI_COMMAND_MASTER | PCI_COMMAND_MEM |
            PCI_COMMAND_IO));
        pci_dma_block(pd, 1);           /* whatever it still has mapped */
        if (po->po_ih != NULL) {
                intr_disestablish(po->po_ih);
                po->po_ih = NULL;
        }
        if (po->po_dm != NULL) {
                devmap_revoke(po->po_dm);
                devmap_rele(po->po_dm);
                po->po_dm = NULL;
        }
        pciu_flr(pd);
        while (po->po_dma != NULL) {
                struct pci_dmaobj *o = po->po_dma;

                po->po_dma = o->dmo_next;
                dmaobj_free(pd, o);
        }
        po->po_revoked = 1;
        s = spin_lock(&po->po_irqlock);
        sv_broadcast(&po->po_irqsv);    /* readers: EIO */
        spin_unlock(&po->po_irqlock, s);
}

/* --- devfs's /dev/pci/B:DD.F (fs/devfs). --- */

int
pciu_open(struct pci_dev *pd, int fflag, struct cred *cr)
{
        struct pciown *po;
        int error = 0;

        if ((fflag & FWRITE) == 0)
                return 0;
        if (!CRED_ISROOT(cr))
                return EPERM;
        if (pd->pd_driver != NULL)
                return EBUSY;           /* the kernel drives it */
        po = pciu_own(pd);
        mutex_lock(&po->po_lock);
        if (po->po_claimed) {
                error = EBUSY;
        } else {
                po->po_claimed = 1;
                po->po_revoked = 0;
                po->po_dm = devmap_alloc();
                po->po_nirq = 0;
        }
        mutex_unlock(&po->po_lock);
        return error;
}

void
pciu_close(struct pci_dev *pd, int fflag)
{
        struct pciown *po = pd->pd_user;

        if ((fflag & FWRITE) == 0 || po == NULL)
                return;
        mutex_lock(&po->po_lock);
        if (po->po_claimed && !po->po_revoked)
                pciu_teardown(po);
        po->po_claimed = 0;
        mutex_unlock(&po->po_lock);
}

/* The claim's file, live: 0, or EBADF (not the claim) or EIO (revoked). */
static int
pciu_live(struct pciown *po, int fflag)
{
        if ((fflag & FWRITE) == 0 || po == NULL || !po->po_claimed)
                return EBADF;
        return po->po_revoked ? EIO : 0;
}

static void
pciu_info(struct pci_dev *pd, struct pci_ioinfo *pi)
{
        const struct pciown *po = pd->pd_user;

        memset(pi, 0, sizeof(*pi));
        pi->pi_vendor = pd->pd_vendor;
        pi->pi_device = pd->pd_device;
        pi->pi_subvendor = pd->pd_subvendor;
        pi->pi_subdevice = pd->pd_subdevice;
        pi->pi_bus = pd->pd_bus;
        pi->pi_dev = pd->pd_dev;
        pi->pi_fn = pd->pd_fn;
        pi->pi_class = pd->pd_class;
        pi->pi_subclass = pd->pd_subclass;
        pi->pi_progif = pd->pd_progif;
        pi->pi_revision = pd->pd_revision;
        if (po != NULL && po->po_claimed)
                pi->pi_flags |= PCI_INFO_CLAIMED;
        if (pci_dma_remapped(pd))
                pi->pi_flags |= PCI_INFO_REMAPPED;
        if (pci_find_cap(pd, PCI_CAP_MSI, 0) != 0)
                pi->pi_flags |= PCI_INFO_MSI;
        pi->pi_msix = (uint32_t)pci_msix_count(pd);
        for (int i = 0; i < PCI_NBARS && i < PCI_NBARS_IO; i++) {
                pi->pi_bar[i].pb_addr = pd->pd_bar[i].pb_addr;
                pi->pi_bar[i].pb_size = pd->pd_bar[i].pb_size;
                pi->pi_bar[i].pb_flags = (pd->pd_bar[i].pb_io ? PCI_IOBAR_IO :
                    0) | (pd->pd_bar[i].pb_64 ? PCI_IOBAR_64 : 0) |
                    (pd->pd_bar[i].pb_prefetch ? PCI_IOBAR_PREFETCH : 0);
        }
        if (pd->pd_driver != NULL)
                snprintf(pi->pi_driver, sizeof(pi->pi_driver), "%s",
                    pd->pd_driver);
}

static int
pciu_dmaalloc(struct pciown *po, struct pci_iodma *io)
{
        struct pci_dev *pd = po->po_pd;
        size_t pages = (size_t)((io->pd_size + PAGESIZE - 1) / PAGESIZE);
        unsigned int order = 0;
        struct pci_dmaobj *o;
        struct page *pg;

        if (pages == 0)
                return EINVAL;
        while (((size_t)1 << order) < pages)
                order++;
        if (order > PCI_DMAMAX_ORDER)
                return EINVAL;
        pg = io->pd_limit != 0 ? page_alloc_below(order, PA_ZERO,
            (paddr_t)io->pd_limit) : page_alloc(order, PA_ZERO);
        if (pg == NULL)
                return ENOMEM;
        if (pci_dma_load(pd, page_to_pa(pg), (size_t)PAGESIZE << order) != 0) {
                page_free(pg, order);
                return ENOMEM;
        }
        o = kmem_zalloc(sizeof(*o), KM_SLEEP);
        o->dmo_id = po->po_nextid++;
        o->dmo_order = order;
        o->dmo_page = pg;
        o->dmo_size = (size_t)PAGESIZE << order;
        o->dmo_dm = devmap_alloc();
        o->dmo_next = po->po_dma;
        po->po_dma = o;
        io->pd_dva = page_to_pa(pg);    /* the IOMMU maps it in place */
        io->pd_id = o->dmo_id;
        io->pd_size = o->dmo_size;
        return 0;
}

int
pciu_ioctl(struct pci_dev *pd, unsigned long cmd, uint64_t arg, int fflag,
    struct cred *cr)
{
        void *uarg = (void *)(uintptr_t)arg;
        struct pciown *po = pd->pd_user;
        struct pci_ioinfo pi;
        struct pci_iocfg pc;
        struct pci_iodma io;
        uint32_t id;
        int error;

        switch (cmd) {
        case PCIIOC_INFO:
                pciu_info(pd, &pi);
                return copyout(&pi, uarg, sizeof(pi));
        case PCIIOC_CFGREAD:
                if ((error = copyin(uarg, &pc, sizeof(pc))) != 0)
                        return error;
                if ((pc.pc_width != 1 && pc.pc_width != 2 &&
                    pc.pc_width != 4) || pc.pc_reg > 4096 - pc.pc_width ||
                    pc.pc_reg % pc.pc_width != 0)
                        return EINVAL;
                pc.pc_value = pci_conf_read(pd, (int)pc.pc_reg,
                    (int)pc.pc_width);
                return copyout(&pc, uarg, sizeof(pc));
        case PCIIOC_REVOKE:
                if (!CRED_ISROOT(cr))
                        return EPERM;
                if (po == NULL)
                        return EINVAL;
                mutex_lock(&po->po_lock);
                error = po->po_claimed && !po->po_revoked ? 0 : EINVAL;
                if (error == 0)
                        pciu_teardown(po);
                mutex_unlock(&po->po_lock);
                return error;
        default:
                break;
        }

        if (po == NULL)
                return EBADF;
        mutex_lock(&po->po_lock);
        if ((error = pciu_live(po, fflag)) != 0) {
                mutex_unlock(&po->po_lock);
                return error;
        }
        switch (cmd) {
        case PCIIOC_ENABLE:
                /* Bus mastering only where the IOMMU keeps its DMA in. */
                error = EPERM;
                if (!pci_dma_remapped(pd))
                        break;
                error = 0;
                pci_dma_block(pd, 0);
                pci_enable(pd, 0);
                break;
        case PCIIOC_DMAALLOC:
                mutex_unlock(&po->po_lock);
                if ((error = copyin(uarg, &io, sizeof(io))) != 0)
                        return error;
                mutex_lock(&po->po_lock);
                if ((error = pciu_live(po, fflag)) == 0 &&
                    (error = pciu_dmaalloc(po, &io)) == 0) {
                        mutex_unlock(&po->po_lock);
                        return copyout(&io, uarg, sizeof(io));
                }
                break;
        case PCIIOC_DMAFREE:
                mutex_unlock(&po->po_lock);
                if ((error = copyin(uarg, &id, sizeof(id))) != 0)
                        return error;
                mutex_lock(&po->po_lock);
                if ((error = pciu_live(po, fflag)) != 0)
                        break;
                error = ENOENT;
                for (struct pci_dmaobj **op = &po->po_dma; *op != NULL;
                    op = &(*op)->dmo_next) {
                        if ((*op)->dmo_id == id) {
                                struct pci_dmaobj *o = *op;

                                *op = o->dmo_next;
                                dmaobj_free(pd, o);
                                error = 0;
                                break;
                        }
                }
                break;
        case PCIIOC_IRQ:
                if (po->po_ih != NULL)
                        break;
                if ((po->po_ih = pci_msi_establish(pd, 0, pciu_intr, po,
                    "pciuser")) == NULL)
                        error = ENXIO;
                break;
        default:
                error = EINVAL;
                break;
        }
        mutex_unlock(&po->po_lock);
        return error;
}

/* read: the interrupts since the last read, waiting for one. */
int
pciu_read(struct pci_dev *pd, struct uio *uio, int fflag)
{
        struct pciown *po = pd->pd_user;
        uint64_t n;
        int error, s;

        if ((error = pciu_live(po, fflag)) != 0)
                return error;
        if (uio->uio_resid < (ssize_t)sizeof(n))
                return EINVAL;
        s = spin_lock(&po->po_irqlock);
        while (po->po_nirq == 0 && !po->po_revoked) {
                if (sv_wait_sig(&po->po_irqsv, &po->po_irqlock, s) != 0)
                        return EINTR;
                s = spin_lock(&po->po_irqlock);
        }
        n = po->po_nirq;
        po->po_nirq = 0;
        spin_unlock(&po->po_irqlock, s);
        if (n == 0)
                return EIO;             /* revoked while it waited */
        return uiomove(&n, sizeof(n), UIO_READ, uio);
}

/* mmap: a BAR, or a DMA allocation (<sys/pciio.h>'s offsets). */
int
pciu_map(struct pci_dev *pd, off_t off, size_t len, unsigned int prot,
    int fflag, struct segdev_crargs *a)
{
        struct pciown *po = pd->pd_user;
        uint64_t region = (uint64_t)off >> PCI_MAP_SHIFT;
        uint64_t within = (uint64_t)off & (((uint64_t)1 << PCI_MAP_SHIFT) - 1);
        int error;

        if (po == NULL)
                return EBADF;
        mutex_lock(&po->po_lock);
        if ((error = pciu_live(po, fflag)) != 0) {
                mutex_unlock(&po->po_lock);
                return error;
        }
        error = EINVAL;
        if (region < PCI_NBARS && region < PCI_NBARS_IO) {
                const struct pci_bar *b = &pd->pd_bar[region];
                uint64_t size = (b->pb_size + PAGESIZE - 1) &
                    ~(uint64_t)PAGEOFFSET;

                if (b->pb_addr != 0 && !b->pb_io && within < size &&
                    len <= size - within) {
                        a->dm = po->po_dm;
                        a->pa = b->pb_addr + within;
                        a->attr = b->pb_prefetch ? HAT_WCOMBINE : HAT_NOCACHE;
                        error = 0;
                }
        } else if (region >= 8) {
                for (struct pci_dmaobj *o = po->po_dma; o != NULL;
                    o = o->dmo_next) {
                        if (o->dmo_id != region - 8)
                                continue;
                        if (within < o->dmo_size &&
                            len <= o->dmo_size - within) {
                                a->dm = o->dmo_dm;
                                a->pa = page_to_pa(o->dmo_page) + within;
                                a->attr = 0;
                                error = 0;
                        }
                        break;
                }
        }
        if (error == 0) {
                a->prot = prot;
                devmap_hold(a->dm);     /* the caller's, until it maps */
        }
        mutex_unlock(&po->po_lock);
        return error;
}
