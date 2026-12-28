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
 * superuser). A function its kernel driver has is detached from it for
 * the claim, if the driver can let it go (pci_detach), and given back
 * when the claim ends (pci_reattach). It maps the BARs (uncached;
 * prefetchable ones write-combining) and the DMA memory it allocates
 * through device segments (<vm/seg_dev.h>), which record every mapping
 * so that they can all be taken back. DMA memory is physically
 * contiguous, below the limit the claimant gives, and loaded
 * into the function's IOMMU domain at its physical address; without an
 * IOMMU the function is never let master the bus. Its MSI counts
 * interrupts, which read() returns.
 *
 * A claim may lend the console a framebuffer in its BARs
 * (PCIIOC_CONSOLE): mapped into the kernel write-combining, with the
 * few registers that show it mapped uncached, for fbcons to draw on and
 * for a panic to write (cnpanic). One claim has it at a time.
 *
 * The claim ends at its file's close, or the superuser's PCIIOC_REVOKE.
 * In order: the console's display taken back, if it lent one, bus
 * mastering and decoding off (no DMA, no MSI, no register
 * access), its DMA blocked at the IOMMU whatever it has mapped (until a
 * new claim enables it), the interrupt let go (its remapping entry with
 * it), the BARs unmapped everywhere, the function reset (FLR, its
 * header saved and restored), the DMA memory unmapped everywhere, taken
 * from the IOMMU and freed. After a revoke the claim's file answers
 * EIO, and the function cannot be claimed again until that file is
 * closed.
 * A close after the claimant's PCIIOC_KEEP leaves out the steps that
 * stop the function (decoding and mastering go back to how the open
 * found them, its DMA is not blocked and it is not reset) and gives the
 * console back its boot display if that is in the function's BARs.
 *
 * Locking: po_lock (a mutex) covers the claim, the DMA list and the
 * vectors' setting up and letting go; po_irqlock (a spin lock) the
 * interrupt counts, storm masks (masking and unmasking happen under it,
 * the configuration lock inside), the number of live vectors, the
 * fault count and the revoked mark, which the handler and the fault
 * poller take.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/cred.h>
#include <sys/errno.h>
#include <sys/fbcons.h>
#include <sys/file.h>
#include <sys/intr.h>
#include <sys/kmem.h>
#include <sys/kthread.h>
#include <sys/mman.h>
#include <sys/param.h>
#include <sys/pciio.h>
#include <sys/poll.h>
#include <sys/proc.h>
#include <sys/specvn.h>
#include <sys/spinlock.h>
#include <sys/synch.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/vnode.h>

#include <machine/atomic.h>
#include <machine/param.h>

#include <vm/hat.h>
#include <vm/kva.h>
#include <vm/page.h>
#include <vm/seg_dev.h>

#include "dev/pci/pcireg.h"
#include "dev/pci/pcivar.h"

#define PCI_DMAMAX_ORDER 10             /* 4 MB at most, contiguous */
#define PCI_DMASG_MAXPAGES 65536        /* 256 MB at most, scattered */

/*
 * A DMA allocation: one contiguous block (dmo_page, of dmo_order), or
 * scattered pages (dmo_pages, their addresses in dmo_pas, which the
 * device map has too). dmo_base is what a mapping's offset is added
 * to: the block's address, or 0 (an offset into the pages).
 */
struct pci_dmaobj {
        struct pci_dmaobj *dmo_next;
        uint32_t        dmo_id;
        unsigned int    dmo_order;
        struct page     *dmo_page;
        size_t          dmo_size;
        struct devmap   *dmo_dm;
        size_t          dmo_npages;     /* scattered: their number */
        struct page     **dmo_pages;
        paddr_t         *dmo_pas;
        paddr_t         dmo_base;
        paddr_t         dmo_iova;       /* contiguous device alias, or zero */
};

/* One of the claim's interrupt vectors. */
struct pciu_vec {
        struct pciown   *pv_po;
        unsigned int    pv_index;       /* its MSI-X entry, or 0 for MSI */
        void            *pv_ih;
        uint64_t        pv_count;       /* since the last read */
        int             pv_masked;      /* for a storm, until read */
};

struct pciown {
        struct pci_dev  *po_pd;
        struct mutex    po_lock;
        int             po_claimed;
        int             po_revoked;
        struct devmap   *po_dm;         /* the BARs' mappings */
        struct pci_dmaobj *po_dma;
        uint32_t        po_nextid;
        struct pciu_vec po_vec[PCI_IRQ_MAXVEC];
        unsigned int    po_nvec;
        int             po_msix;
        int             po_intx;        /* the line (else messages) */
        int             po_intx_masked; /* by its handler, until unmasked */
        struct spinlock po_irqlock;     /* the counts, masks, faults */
        struct sv       po_irqsv;
        struct pollhead po_ph;
        uint32_t        po_storms;
        uint32_t        po_faults;
        int             po_doomed;      /* for the watcher to revoke */
        int             po_lastreset;   /* PCI_RESET_* at the last end */
        uint64_t        po_wdticks;     /* the watchdog's period, or 0 */
        uint64_t        po_lastpet;     /* lbolt at the last pet */
        uint64_t        po_pinned;      /* bytes of DMA memory, pinned */
        uint64_t        po_pinlimit;    /* the claim's cap (0: the system's) */
        uint32_t        po_cmd0;        /* the command register at the open */
        int             po_keep;        /* left running at the close */
};

static struct mutex pciu_lock;          /* making the pciowns */
static struct sema pciu_watchsema;      /* a claim doomed */
static volatile uint32_t pciu_nwd;      /* claims with a watchdog */
static volatile uint64_t pciu_pinned;   /* bytes pinned, every claim */

/*
 * DMA memory every claim together may pin: a quarter of the memory the
 * page allocator has, so that a device's driver cannot take it all.
 */
#define PCIU_PIN_FRACTION       4

static uint64_t
pciu_syslimit(void)
{
        return (uint64_t)page_managed() * PAGESIZE / PCIU_PIN_FRACTION;
}

/* The claim's own cap: its PCIIOC_PINLIMIT, or the system's. */
static uint64_t
pciu_pinlimit(const struct pciown *po)
{
        uint64_t sys = pciu_syslimit();

        return po->po_pinlimit != 0 && po->po_pinlimit < sys ?
            po->po_pinlimit : sys;
}

#define PCIU_DOOM_FAULTS        1
#define PCIU_DOOM_WATCHDOG      2
static int pciu_ready;

static void pciu_teardown(struct pciown *, int);
static void pciu_watch(void *);
static void pciu_wdtick(void *);
static int pciu_dmaexport(struct pciown *, struct pci_ioexport *);

void
pciu_init(void)
{
        mutex_init(&pciu_lock, "pciuser");
        sema_init(&pciu_watchsema, 0, "pciwatch");
        (void)kthread_create(pciu_watch, NULL, PRI_KERNEL, "pciwatch");
        (void)timeout(pciu_wdtick, NULL, HZ / 10);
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
                pollhead_init(&po->po_ph);
                membar_producer();
                pd->pd_user = po;
        }
        mutex_unlock(&pciu_lock);
        return po;
}

/* --- Interrupts. --- */

/*
 * The function's command register: the set bits on, the clear ones off.
 * po_irqlock held, as the INTx handler changes it too.
 */
static void
pciu_cmd_locked(struct pciown *po, uint32_t set, uint32_t clear)
{
        struct pci_dev *pd = po->po_pd;
        uint32_t cmd = pci_conf_read(pd, PCI_COMMAND_STATUS_REG, 2);

        pci_conf_write(pd, PCI_COMMAND_STATUS_REG, 2, (cmd | set) & ~clear);
}

static void
pciu_cmd(struct pciown *po, uint32_t set, uint32_t clear)
{
        int s = spin_lock(&po->po_irqlock);

        pciu_cmd_locked(po, set, clear);
        spin_unlock(&po->po_irqlock, s);
}

/*
 * Mask vector i (masked) or unmask it: its MSI-X entry, MSI itself, or
 * the line at the function (its interrupt-disable bit). po_irqlock held.
 */
static void
pciu_vec_mask(struct pciown *po, unsigned int i, int masked)
{
        struct pci_dev *pd = po->po_pd;
        int cap;

        if (po->po_intx) {
                pciu_cmd_locked(po, masked ? PCI_COMMAND_INTX_DISABLE : 0,
                    masked ? 0 : PCI_COMMAND_INTX_DISABLE);
        } else if (po->po_msix) {
                volatile uint32_t *e = pd->pd_msix_table +
                    po->po_vec[i].pv_index * (PCI_MSIX_ENTRY_SIZE / 4);

                if (masked)
                        e[PCI_MSIX_ENTRY_VCTL / 4] |= PCI_MSIX_VCTL_MASK;
                else
                        e[PCI_MSIX_ENTRY_VCTL / 4] &=
                            ~(uint32_t)PCI_MSIX_VCTL_MASK;
        } else if ((cap = pci_find_cap(pd, PCI_CAP_MSI, 0)) != 0) {
                /* Off and on: its message is kept, INTx stays off. */
                uint32_t ctl = pci_conf_read(pd, cap + PCI_MSI_CTL, 2);

                pci_conf_write(pd, cap + PCI_MSI_CTL, 2, masked ?
                    ctl & ~(uint32_t)PCI_MSI_CTL_ENABLE :
                    ctl | PCI_MSI_CTL_ENABLE);
        }
}

/*
 * A vector's interrupt: counted for read(). One with PCI_IRQ_STORM
 * unread is masked until the next read, so a device cannot keep a CPU
 * busy for a claimant that is not listening.
 */
static int
pciu_intr(void *arg)
{
        struct pciu_vec *pv = arg;
        struct pciown *po = pv->pv_po;
        int s = spin_lock(&po->po_irqlock);

        pv->pv_count++;
        if (pv->pv_count >= PCI_IRQ_STORM && !pv->pv_masked) {
                pv->pv_masked = 1;
                po->po_storms++;
                pciu_vec_mask(po, (unsigned int)(pv - po->po_vec), 1);
        }
        sv_broadcast(&po->po_irqsv);
        spin_unlock(&po->po_irqlock, s);
        pollwakeup(&po->po_ph);
        return 1;
}

/*
 * The line's interrupt (INTx): the function's, if its interrupt status
 * says so (the line may be shared). It is masked at the function until
 * the claimant, having cleared the cause, unmasks it (PCIIOC_IRQUNMASK):
 * a level-triggered line would otherwise interrupt again at once.
 */
static int
pciu_intx(void *arg)
{
        struct pciu_vec *pv = arg;
        struct pciown *po = pv->pv_po;
        int s;

        if ((pci_conf_read(po->po_pd, PCI_COMMAND_STATUS_REG, 4) &
            PCI_STATUS_INTR) == 0)
                return 0;               /* another's, on a shared line */
        s = spin_lock(&po->po_irqlock);
        pciu_cmd_locked(po, PCI_COMMAND_INTX_DISABLE, 0);
        po->po_intx_masked = 1;
        pv->pv_count++;
        sv_broadcast(&po->po_irqsv);
        spin_unlock(&po->po_irqlock, s);
        pollwakeup(&po->po_ph);
        return 1;
}

/*
 * The claim's vectors let go: MSI and MSI-X turned off, the line masked
 * at the function. po_lock held.
 */
static void
pciu_irq_free(struct pciown *po)
{
        struct pci_dev *pd = po->po_pd;
        unsigned int nvec;
        int cap, s;

        /* No read unmasks one from here on. */
        s = spin_lock(&po->po_irqlock);
        nvec = po->po_nvec;
        po->po_nvec = 0;
        spin_unlock(&po->po_irqlock, s);
        for (unsigned int i = 0; i < nvec; i++) {
                intr_disestablish(po->po_vec[i].pv_ih);
                po->po_vec[i].pv_ih = NULL;
        }
        if ((cap = pci_find_cap(pd, PCI_CAP_MSI, 0)) != 0)
                pci_conf_write(pd, cap + PCI_MSI_CTL, 2,
                    pci_conf_read(pd, cap + PCI_MSI_CTL, 2) &
                    ~(uint32_t)PCI_MSI_CTL_ENABLE);
        if ((cap = pci_find_cap(pd, PCI_CAP_MSIX, 0)) != 0)
                pci_conf_write(pd, cap + PCI_MSIX_CTL, 2,
                    pci_conf_read(pd, cap + PCI_MSIX_CTL, 2) &
                    ~(uint32_t)PCI_MSIX_CTL_ENABLE);
        pciu_cmd(po, PCI_COMMAND_INTX_DISABLE, 0);
        po->po_intx = po->po_intx_masked = 0;
}

/*
 * The function's line (INTx), for a claim that asks for it or has no
 * messages. Masked at the function while its handler is set up.
 * po_lock held.
 */
static int
pciu_irq_intx(struct pciown *po, struct pci_ioirq *pq)
{
        struct pci_dev *pd = po->po_pd;
        struct pciu_vec *pv = &po->po_vec[0];

        if (pd->pd_intpin == 0)
                return ENXIO;
        pv->pv_po = po;
        pv->pv_index = 0;
        pv->pv_count = 0;
        pv->pv_masked = 0;
        po->po_msix = 0;
        po->po_intx = 1;
        po->po_intx_masked = 0;
        pciu_cmd(po, PCI_COMMAND_INTX_DISABLE, 0);
        if ((pv->pv_ih = pci_intx_establish(pd, 0, pciu_intx, pv,
            "pciuser")) == NULL) {
                po->po_intx = 0;
                return ENXIO;
        }
        po->po_nvec = 1;
        pciu_cmd(po, 0, PCI_COMMAND_INTX_DISABLE);
        pq->pq_got = 1;
        pq->pq_flags = PCI_IRQ_INTX;
        return 0;
}

/*
 * Up to pq_want vectors: MSI-X where the function has it, else its one
 * MSI, else (or if PCI_IRQ_INTX asks for it) its line. po_lock held.
 */
static int
pciu_irq(struct pciown *po, struct pci_ioirq *pq)
{
        struct pci_dev *pd = po->po_pd;
        unsigned int want = pq->pq_want, n;

        if (po->po_nvec != 0)
                return EBUSY;
        if (want == 0)
                return EINVAL;
        if (want > PCI_IRQ_MAXVEC)
                want = PCI_IRQ_MAXVEC;
        if ((pq->pq_flags & PCI_IRQ_INTX) != 0 ||
            (pci_msix_count(pd) == 0 && pci_find_cap(pd, PCI_CAP_MSI, 0) == 0))
                return pciu_irq_intx(po, pq);
        po->po_msix = (n = (unsigned int)pci_msix_count(pd)) != 0;
        if (!po->po_msix)
                n = pci_find_cap(pd, PCI_CAP_MSI, 0) != 0 ? 1 : 0;
        if (n == 0)
                return ENXIO;
        if (want < n)
                n = want;
        for (unsigned int i = 0; i < n; i++) {
                struct pciu_vec *pv = &po->po_vec[i];

                pv->pv_po = po;
                pv->pv_index = i;
                pv->pv_count = 0;
                pv->pv_masked = 0;
                pv->pv_ih = po->po_msix ? pci_msix_establish(pd, (int)i, 0,
                    pciu_intr, pv, "pciuser") : pci_msi_establish(pd, 0,
                    pciu_intr, pv, "pciuser");
                if (pv->pv_ih == NULL) {
                        pciu_irq_free(po);
                        return ENXIO;
                }
                po->po_nvec = i + 1;
        }
        pq->pq_got = n;
        pq->pq_flags = po->po_msix ? PCI_IRQ_MSIX : 0;
        return 0;
}

/* --- IOMMU faults. --- */

/*
 * The IOMMU reported a fault by the function with this requester ID
 * (from the fault poller, in the clock interrupt). A claim's function
 * with PCI_FAULT_LIMIT of them is revoked by the watcher thread.
 */
void
pciu_fault(unsigned int rid)
{
        if (!pciu_ready)
                return;
        for (unsigned int i = 0; i < pci_ndevices(); i++) {
                struct pci_dev *pd = pci_device(i);
                struct pciown *po = pd->pd_user;
                int s, doom = 0;

                if (((unsigned int)pd->pd_bus << 8 | pd->pd_dev << 3 |
                    pd->pd_fn) != rid || po == NULL)
                        continue;
                s = spin_lock(&po->po_irqlock);
                if (po->po_claimed && !po->po_revoked) {
                        po->po_faults++;
                        if (po->po_faults >= PCI_FAULT_LIMIT &&
                            !po->po_doomed)
                                doom = po->po_doomed = PCIU_DOOM_FAULTS;
                }
                spin_unlock(&po->po_irqlock, s);
                if (doom)
                        vsema(&pciu_watchsema);
                return;
        }
}

/*
 * Arm the claim's watchdog for ms milliseconds (0: disarm), counting from
 * now. po_lock held.
 */
static void
pciu_wd_set(struct pciown *po, uint32_t ms)
{
        uint64_t ticks = ms == 0 ? 0 : ((uint64_t)ms * HZ + 999) / 1000;
        int s = spin_lock(&po->po_irqlock);

        if (po->po_wdticks == 0 && ticks != 0)
                atomic_add_32(&pciu_nwd, 1);
        else if (po->po_wdticks != 0 && ticks == 0)
                atomic_add_32(&pciu_nwd, -1);
        po->po_wdticks = ticks;
        po->po_lastpet = lbolt;
        spin_unlock(&po->po_irqlock, s);
}

/*
 * The claimant's watchdog, ten times a second: a claim whose claimant
 * has not petted it (PCIIOC_PET) within its period is doomed.
 */
static void
pciu_wdtick(void *arg __unused)
{
        for (unsigned int i = 0; pciu_nwd != 0 && i < pci_ndevices(); i++) {
                struct pciown *po = pci_device(i)->pd_user;
                int s, doom = 0;

                if (po == NULL || po->po_wdticks == 0)
                        continue;
                s = spin_lock(&po->po_irqlock);
                if (po->po_wdticks != 0 && po->po_claimed &&
                    !po->po_revoked && !po->po_doomed &&
                    lbolt - po->po_lastpet > po->po_wdticks)
                        doom = po->po_doomed = PCIU_DOOM_WATCHDOG;
                spin_unlock(&po->po_irqlock, s);
                if (doom)
                        vsema(&pciu_watchsema);
        }
        (void)timeout(pciu_wdtick, NULL, HZ / 10);
}

/*
 * The watcher: claims doomed by their faults or their watchdog, revoked
 * in thread context.
 */
static void
pciu_watch(void *arg __unused)
{
        for (;;) {
                psema(&pciu_watchsema);
                for (unsigned int i = 0; i < pci_ndevices(); i++) {
                        struct pci_dev *pd = pci_device(i);
                        struct pciown *po = pd->pd_user;

                        if (po == NULL || !po->po_doomed)
                                continue;
                        mutex_lock(&po->po_lock);
                        if (po->po_doomed && po->po_claimed &&
                            !po->po_revoked) {
                                if (po->po_doomed == PCIU_DOOM_WATCHDOG)
                                        printf("pci %u:%02u.%u: its "
                                            "claimant's watchdog expired: "
                                            "its claim is revoked\n",
                                            pd->pd_bus, pd->pd_dev,
                                            pd->pd_fn);
                                else
                                        printf("pci %u:%02u.%u: %u IOMMU "
                                            "faults: its claim is revoked\n",
                                            pd->pd_bus, pd->pd_dev,
                                            pd->pd_fn, po->po_faults);
                                pciu_teardown(po, 0);
                        }
                        po->po_doomed = 0;
                        mutex_unlock(&po->po_lock);
                }
        }
}

/* --- Ending a claim. --- */

#define PCI_CAP_PM              0x01
#define PCI_PM_CSR              0x04    /* 16 bits */
#define PCI_PM_STATE_MASK       0x0003
#define PCI_PM_D3HOT            0x0003
#define PCI_PM_NO_SOFT_RESET    0x0008
#define PCIE_DEVCAP_FLR         (1u << 28)
#define PCIE_DEVCTL_FLR         (1u << 15)
#define PCI_BRIDGE_CTL          0x3e    /* 16 bits */
#define PCI_BRIDGE_CTL_SBR      0x0040

/*
 * A secondary bus reset resets everything on pd's bus: allowed only if
 * pd's parent is a bridge and nothing else on that bus has a kernel
 * driver or another live claim.
 */
static const struct pci_dev *
pciu_sbr_bridge(const struct pci_dev *pd)
{
        const struct pci_dev *b;

        if (pd->pd_bus == 0 || (b = pci_bridge_to(pd->pd_bus)) == NULL)
                return NULL;
        for (unsigned int i = 0; i < pci_ndevices(); i++) {
                const struct pci_dev *o = pci_device(i);
                const struct pciown *oo = o->pd_user;

                if (o == pd || o->pd_bus != pd->pd_bus)
                        continue;
                if (o->pd_driver != NULL ||
                    (oo != NULL && oo->po_claimed && !oo->po_revoked))
                        return NULL;
        }
        return b;
}

/* How pd can be reset: PCI_RESET_*, the best it has. */
static int
pciu_reset_method(const struct pci_dev *pd)
{
        int cap;

        if ((cap = pci_find_cap(pd, PCI_CAP_PCIE, 0)) != 0 &&
            (pci_conf_read(pd, cap + 4, 4) & PCIE_DEVCAP_FLR) != 0)
                return PCI_RESET_FLR;
        if ((cap = pci_find_cap(pd, PCI_CAP_PM, 0)) != 0 &&
            (pci_conf_read(pd, cap + PCI_PM_CSR, 2) &
            PCI_PM_NO_SOFT_RESET) == 0)
                return PCI_RESET_PM;
        if (pciu_sbr_bridge(pd) != NULL)
                return PCI_RESET_BUS;
        return PCI_RESET_NONE;
}

/*
 * Reset pd by the best way it has, its header kept: a function-level
 * reset; else a trip to D3hot and back, where that resets it; else a
 * reset of its secondary bus, where it is alone there. The BARs and the
 * interrupt line are put back, the command register left off. Returns
 * the PCI_RESET_* used.
 */
static int
pciu_reset(struct pci_dev *pd)
{
        int method = pciu_reset_method(pd), cap;
        uint32_t saved[16];

        if (method == PCI_RESET_NONE)
                return method;
        for (int i = 0; i < 16; i++)
                saved[i] = pci_conf_read(pd, i * 4, 4);
        switch (method) {
        case PCI_RESET_FLR:
                cap = pci_find_cap(pd, PCI_CAP_PCIE, 0);
                pci_conf_write(pd, cap + 8, 2,
                    pci_conf_read(pd, cap + 8, 2) | PCIE_DEVCTL_FLR);
                delay(HZ / 10);         /* 100 ms, as PCI Express asks */
                break;
        case PCI_RESET_PM: {
                uint32_t csr;

                cap = pci_find_cap(pd, PCI_CAP_PM, 0);
                csr = pci_conf_read(pd, cap + PCI_PM_CSR, 2);
                pci_conf_write(pd, cap + PCI_PM_CSR, 2,
                    (csr & ~(uint32_t)PCI_PM_STATE_MASK) | PCI_PM_D3HOT);
                delay(HZ / 50 + 1);     /* 10 ms each way */
                pci_conf_write(pd, cap + PCI_PM_CSR, 2,
                    csr & ~(uint32_t)PCI_PM_STATE_MASK);
                delay(HZ / 50 + 1);
                break;
        }
        case PCI_RESET_BUS: {
                const struct pci_dev *b = pciu_sbr_bridge(pd);
                uint32_t ctl = pci_conf_read(b, PCI_BRIDGE_CTL, 2);

                pci_conf_write(b, PCI_BRIDGE_CTL, 2,
                    ctl | PCI_BRIDGE_CTL_SBR);
                delay(HZ / 50 + 1);     /* held at least 1 ms */
                pci_conf_write(b, PCI_BRIDGE_CTL, 2,
                    ctl & ~(uint32_t)PCI_BRIDGE_CTL_SBR);
                delay(HZ / 5);          /* 100 ms and more to come back */
                break;
        }
        }
        for (int i = 4; i < 10; i++)    /* the BARs */
                pci_conf_write(pd, i * 4, 4, saved[i]);
        pci_conf_write(pd, 0x3c, 4, saved[15]);
        pci_conf_write(pd, PCI_COMMAND_STATUS_REG, 2,
            saved[1] & ~(uint32_t)(PCI_COMMAND_MEM | PCI_COMMAND_IO |
            PCI_COMMAND_MASTER));
        return method;
}

static void
dmaobj_free(struct pciown *po, struct pci_dmaobj *o)
{
        struct pci_dev *pd = po->po_pd;

        devmap_revoke(o->dmo_dm);
        if (o->dmo_pages != NULL) {
                if (o->dmo_iova != 0)
                        pci_dma_unload(pd, o->dmo_iova, o->dmo_size);
                for (size_t i = 0; i < o->dmo_npages; i++) {
                        if (o->dmo_iova == 0)
                                pci_dma_unload(pd, o->dmo_pas[i], PAGESIZE);
                        page_free(o->dmo_pages[i], 0);
                }
                kmem_free(o->dmo_pages, o->dmo_npages * sizeof(*o->dmo_pages));
                kmem_free(o->dmo_pas, o->dmo_npages * sizeof(*o->dmo_pas));
        } else {
                pci_dma_unload(pd, page_to_pa(o->dmo_page), o->dmo_size);
                page_free(o->dmo_page, o->dmo_order);
        }
        devmap_rele(o->dmo_dm);
        po->po_pinned -= o->dmo_size;
        atomic_add_64(&pciu_pinned, -(int64_t)o->dmo_size);
        kmem_free(o, sizeof(*o));
}

/* po_lock held. */
static int
pciu_dmafree(struct pciown *po, uint32_t id)
{
        for (struct pci_dmaobj **link = &po->po_dma; *link != NULL;
            link = &(*link)->dmo_next) {
                struct pci_dmaobj *o = *link;

                if (o->dmo_id == id) {
                        *link = o->dmo_next;
                        dmaobj_free(po, o);
                        return 0;
                }
        }
        return ENOENT;
}

/*
 * The console's display, lent by one claim (pciu_cons_po, taken by
 * compare-and-swap): its framebuffer, write-combining, and the
 * registers that put it on the screen, uncached, mapped into the
 * kernel. Only the lender changes it, with its po_lock held; a panic
 * reads it as it is.
 */
struct pciu_show {
        volatile uint32_t *ps_reg;
        uint32_t        ps_value, ps_mask;
};

static struct pciown *volatile pciu_cons_po;
static volatile uint32_t *pciu_cons_fb;
static size_t pciu_cons_fblen;
static unsigned int pciu_cons_nshow;
static struct pciu_show pciu_cons_show[PCI_CONS_MAXSHOW];

/* The writes that show the lent display: at a panic, or when asked. */
static void
pciu_cons_on_show(void *arg __unused)
{
        for (unsigned int i = 0; i < pciu_cons_nshow; i++) {
                struct pciu_show *ps = &pciu_cons_show[i];
                uint32_t v = ps->ps_value & ps->ps_mask;

                if (ps->ps_mask != 0xffffffffU)
                        v |= *ps->ps_reg & ~ps->ps_mask;
                *ps->ps_reg = v;
        }
}

static void
pciu_cons_unmap(void)
{
        for (unsigned int i = 0; i < pciu_cons_nshow; i++)
                kva_unmap_phys((void *)(uintptr_t)pciu_cons_show[i].ps_reg,
                    sizeof(uint32_t));
        pciu_cons_nshow = 0;
        if (pciu_cons_fb != NULL)
                kva_unmap_phys((void *)(uintptr_t)pciu_cons_fb,
                    pciu_cons_fblen);
        pciu_cons_fb = NULL;
        pciu_cons_fblen = 0;
}

/* The console's display taken back from the claim, if it lent it. */
static void
pciu_cons_end(struct pciown *po)
{
        if (pciu_cons_po != po)
                return;
        fbcons_reclaim();               /* not drawn on, from here */
        pciu_cons_unmap();
        membar_sync();
        pciu_cons_po = NULL;
}

/* Whether [off, off + len) lies within memory BAR n. */
static int
pciu_bar_holds(const struct pci_dev *pd, uint32_t n, uint64_t off,
    uint64_t len)
{
        const struct pci_bar *pb;

        if (n >= PCI_NBARS)
                return 0;
        pb = &pd->pd_bar[n];
        return pb->pb_addr != 0 && !pb->pb_io && len <= pb->pb_size &&
            off <= pb->pb_size - len;
}

/* PCIIOC_CONSOLE. po_lock held. */
static int
pciu_console(struct pciown *po, const struct pci_iocons *pc)
{
        struct pci_dev *pd = po->po_pd;
        unsigned int shift[3];
        uint64_t len;
        int error;

        if (pc->pc_width == 0) {
                if (pciu_cons_po != po)
                        return EINVAL;
                pciu_cons_end(po);
                return 0;
        }
        len = (uint64_t)pc->pc_pitch * pc->pc_height;
        if (pc->pc_height == 0 || pc->pc_nshow > PCI_CONS_MAXSHOW ||
            (uint64_t)pc->pc_width * 4 > pc->pc_pitch ||
            !pciu_bar_holds(pd, pc->pc_bar, pc->pc_offset, len))
                return EINVAL;
        for (int i = 0; i < 3; i++) {
                if (pc->pc_shift[i] > 24)
                        return EINVAL;
                shift[i] = pc->pc_shift[i];
        }
        for (uint32_t i = 0; i < pc->pc_nshow; i++)
                if (pc->pc_show[i].pr_offset % 4 != 0 ||
                    !pciu_bar_holds(pd, pc->pc_show[i].pr_bar,
                    pc->pc_show[i].pr_offset, 4))
                        return EINVAL;
        /* Drawn on and shown only while it decodes its memory. */
        if ((pci_conf_read(pd, PCI_COMMAND_STATUS_REG, 2) &
            PCI_COMMAND_MEM) == 0)
                return EINVAL;
        if (atomic_cas_ptr(&pciu_cons_po, NULL, po) != NULL)
                return EBUSY;

        pciu_cons_fblen = (size_t)len;
        pciu_cons_fb = kva_map_phys(pd->pd_bar[pc->pc_bar].pb_addr +
            pc->pc_offset, pciu_cons_fblen, HAT_WRITE | HAT_WCOMBINE);
        for (uint32_t i = 0; i < pc->pc_nshow; i++) {
                const struct pci_ioreg *pr = &pc->pc_show[i];

                pciu_cons_show[i].ps_reg = kva_map_phys(
                    pd->pd_bar[pr->pr_bar].pb_addr + pr->pr_offset,
                    sizeof(uint32_t), HAT_WRITE | HAT_NOCACHE);
                pciu_cons_show[i].ps_value = pr->pr_value;
                pciu_cons_show[i].ps_mask = pr->pr_mask;
                pciu_cons_nshow = i + 1;
        }
        error = fbcons_lend(pciu_cons_fb, pc->pc_width, pc->pc_height,
            pc->pc_pitch, shift, pciu_cons_on_show, NULL);
        if (error != 0) {
                pciu_cons_unmap();
                pciu_cons_po = NULL;
                return error;
        }
        printf("pci %u:%02u.%u: lends the console a display, %ux%u\n",
            pd->pd_bus, pd->pd_dev, pd->pd_fn, pc->pc_width, pc->pc_height);
        if ((pc->pc_flags & PCI_CONS_SHOW) != 0)
                pciu_cons_on_show(NULL);
        return 0;
}

/*
 * The claim's end, as the comment at the top says; with keep (the
 * claimant's PCIIOC_KEEP, at a close), the function left running: its
 * DMA not blocked, no reset, decoding and bus mastering as at the open,
 * and the console's boot display taken back if it is in the function.
 * Its DMA memory is taken from the IOMMU, page by page, before it is
 * freed, either way. po_lock held.
 */
static void
pciu_teardown(struct pciown *po, int keep)
{
        struct pci_dev *pd = po->po_pd;
        const uint32_t bits = PCI_COMMAND_MASTER | PCI_COMMAND_MEM |
            PCI_COMMAND_IO;
        int s;

        pciu_cons_end(po);              /* before it stops decoding */

        if (!keep) {
                pciu_cmd(po, 0, bits);
                pci_dma_block(pd, 1);   /* whatever it still has mapped */
        }
        pciu_wd_set(po, 0);
        pciu_irq_free(po);
        if (po->po_dm != NULL) {
                devmap_revoke(po->po_dm);
                devmap_rele(po->po_dm);
                po->po_dm = NULL;
        }
        po->po_lastreset = keep ? PCI_RESET_NONE : pciu_reset(pd);
        while (po->po_dma != NULL) {
                struct pci_dmaobj *o = po->po_dma;

                po->po_dma = o->dmo_next;
                dmaobj_free(po, o);
        }
        if (keep) {
                pciu_cmd(po, po->po_cmd0 & bits, ~po->po_cmd0 & bits);
                printf("pci %u:%02u.%u: left running, as its claimant "
                    "asked\n", pd->pd_bus, pd->pd_dev, pd->pd_fn);
                for (int i = 0; i < PCI_NBARS; i++)
                        if (pd->pd_bar[i].pb_addr != 0 &&
                            !pd->pd_bar[i].pb_io)
                                (void)fbcons_restore(pd->pd_bar[i].pb_addr,
                                    pd->pd_bar[i].pb_size);
        }
        s = spin_lock(&po->po_irqlock);
        po->po_revoked = 1;
        sv_broadcast(&po->po_irqsv);    /* readers: EIO */
        spin_unlock(&po->po_irqlock, s);
        pollwakeup(&po->po_ph);         /* pollers: POLLHUP */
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
        po = pciu_own(pd);
        mutex_lock(&po->po_lock);
        if (po->po_claimed) {
                error = EBUSY;
        } else if (pd->pd_driver != NULL &&
            (error = pci_detach(pd)) != 0) {
                /* The kernel drives it, and cannot let it go now. */
        } else {
                int s;

                /* The console draws on its display: no more. */
                for (int i = 0; i < PCI_NBARS; i++)
                        if (pd->pd_bar[i].pb_addr != 0 &&
                            !pd->pd_bar[i].pb_io &&
                            fbcons_within(pd->pd_bar[i].pb_addr,
                            pd->pd_bar[i].pb_size))
                                fbcons_release();
                /*
                 * Its IOMMU unit, if left off at boot for a display: on,
                 * with the display's memory still reachable. Else the
                 * claim goes on unremapped, and PCIIOC_ENABLE refuses.
                 */
                (void)pci_md_iommu_claim(pd);
                s = spin_lock(&po->po_irqlock);
                po->po_claimed = 1;
                po->po_revoked = 0;
                po->po_faults = 0;
                po->po_storms = 0;
                po->po_doomed = 0;
                spin_unlock(&po->po_irqlock, s);
                po->po_dm = devmap_alloc();
                po->po_pinlimit = 0;
                po->po_cmd0 = pci_conf_read(pd, PCI_COMMAND_STATUS_REG, 2);
                po->po_keep = 0;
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
                pciu_teardown(po, po->po_keep);
        po->po_claimed = 0;
        if (pd->pd_detached != NULL) {
                /* Its kernel driver takes it back, through the IOMMU. */
                pci_dma_block(pd, 0);
                pci_reattach(pd);
        }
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
        if (po != NULL) {
                pi->pi_faults = po->po_faults;
                pi->pi_storms = po->po_storms;
                pi->pi_lastreset = (uint32_t)po->po_lastreset;
                pi->pi_pinned = po->po_pinned;
                pi->pi_pinlimit = pciu_pinlimit(po);
        }
        if (pci_dma_remapped(pd))
                pi->pi_flags |= PCI_INFO_REMAPPED;
        if (pci_intr_remapped(pd))
                pi->pi_flags |= PCI_INFO_INTREMAP;
        if (pci_find_cap(pd, PCI_CAP_MSI, 0) != 0)
                pi->pi_flags |= PCI_INFO_MSI;
        pi->pi_msix = (uint32_t)pci_msix_count(pd);
        pi->pi_reset = (uint32_t)pciu_reset_method(pd);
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

/* --- Configuration space. --- */

static int
pciu_cfg_width_ok(const struct pci_iocfg *pc)
{
        return (pc->pc_width == 1 || pc->pc_width == 2 ||
            pc->pc_width == 4) && pc->pc_reg <= 4096 - pc->pc_width &&
            pc->pc_reg % pc->pc_width == 0;
}

#define PCI_ECAP_ACS    0x000d
#define PCI_ECAP_ATS    0x000f
#define PCI_ECAP_SRIOV  0x0010
#define PCI_ECAP_PRI    0x0013
#define PCI_ECAP_PASID  0x001b

/*
 * Whether [reg, reg + width) touches what the kernel keeps: the header
 * (BARs, command, bus numbers), the capabilities it programs (MSI,
 * MSI-X, PCI Express: messages, resets, link), and the extended ones
 * that would let the function reach past the IOMMU or make more
 * functions (ATS, PRI, PASID, SR-IOV, ACS).
 */
static int
pciu_cfg_kept(const struct pci_dev *pd, uint32_t reg, uint32_t width)
{
        static const struct {
                int     id;
                uint32_t len;
        } caps[] = {
                { PCI_CAP_MSI, 24 }, { PCI_CAP_MSIX, 12 },
                { PCI_CAP_PCIE, 60 },
        };
        uint32_t end = reg + width, off;
        int guard = 0;

        if (reg < 0x40)
                return 1;
        for (size_t i = 0; i < sizeof(caps) / sizeof(caps[0]); i++) {
                int cap = pci_find_cap(pd, caps[i].id, 0);

                if (cap != 0 && end > (uint32_t)cap &&
                    reg < (uint32_t)cap + caps[i].len)
                        return 1;
        }
        if (reg < 0x100)
                return 0;
        /* The extended list: each kept one up to the next's start. */
        for (off = 0x100; off != 0 && off < 4096 && guard++ < 64;) {
                uint32_t h = pci_conf_read(pd, (int)off, 4);
                uint32_t next = (h >> 20) & 0xffc, id = h & 0xffff;
                uint32_t stop = next > off ? next : 4096;

                if (h == 0 || h == 0xffffffff)
                        break;
                if ((id == PCI_ECAP_ACS || id == PCI_ECAP_ATS ||
                    id == PCI_ECAP_SRIOV || id == PCI_ECAP_PRI ||
                    id == PCI_ECAP_PASID) && end > off && reg < stop)
                        return 1;
                off = next;
        }
        return 0;
}

/* --- The claim's calls. --- */

/*
 * A scattered allocation: pages pages, each on its own (below the
 * device's limit, if it has one), each given to the device; mapped by
 * the claimant as one range, the device given each page's address
 * (PCIIOC_DMAPAGES). Within the caps, as any allocation. po_lock held.
 */
static int
pciu_dmaalloc_sg(struct pciown *po, struct pci_iodma *io, size_t pages)
{
        struct pci_dev *pd = po->po_pd;
        struct pci_dmaobj *o;
        size_t size, got = 0;
        int alias = (io->pd_flags & PCI_DMA_IOVA) != 0;
        int error = ENOMEM;

        if (pages > PCI_DMASG_MAXPAGES)
                return EINVAL;
        if (alias && !pci_dma_remapped(pd))
                return ENOTSUP;
        size = pages * PAGESIZE;
        if (po->po_pinned + size > pciu_pinlimit(po))
                return ENOMEM;
        if (atomic_add_64_nv(&pciu_pinned, (int64_t)size) >
            pciu_syslimit()) {
                atomic_add_64(&pciu_pinned, -(int64_t)size);
                return ENOMEM;
        }
        o = kmem_zalloc(sizeof(*o), KM_SLEEP);
        o->dmo_npages = pages;
        o->dmo_pages = kmem_zalloc(pages * sizeof(*o->dmo_pages), KM_SLEEP);
        o->dmo_pas = kmem_zalloc(pages * sizeof(*o->dmo_pas), KM_SLEEP);
        for (; got < pages; got++) {
                struct page *pg = !alias && io->pd_limit != 0 ?
                    page_alloc_below(0, PA_ZERO, (paddr_t)io->pd_limit) :
                    page_alloc(0, PA_ZERO);

                if (pg == NULL)
                        break;
                if (!alias && pci_dma_load(pd, page_to_pa(pg), PAGESIZE) != 0) {
                        page_free(pg, 0);
                        break;
                }
                o->dmo_pages[got] = pg;
                o->dmo_pas[got] = page_to_pa(pg);
        }
        if (got == pages)
                error = alias ? pci_dma_iova(pd, o->dmo_pas, pages,
                    io->pd_limit, &o->dmo_iova) : 0;
        if (error != 0) {
                while (got > 0) {
                        got--;
                        if (!alias)
                                pci_dma_unload(pd, o->dmo_pas[got], PAGESIZE);
                        page_free(o->dmo_pages[got], 0);
                }
                kmem_free(o->dmo_pages, pages * sizeof(*o->dmo_pages));
                kmem_free(o->dmo_pas, pages * sizeof(*o->dmo_pas));
                kmem_free(o, sizeof(*o));
                atomic_add_64(&pciu_pinned, -(int64_t)size);
                return error;
        }
        po->po_pinned += size;
        o->dmo_id = po->po_nextid++;
        o->dmo_size = size;
        o->dmo_base = 0;                /* mappings: offsets into the pages */
        o->dmo_dm = devmap_alloc();
        o->dmo_dm->dm_pages = o->dmo_pas;
        o->dmo_dm->dm_npages = pages;
        o->dmo_next = po->po_dma;
        po->po_dma = o;
        io->pd_dva = alias ? o->dmo_iova : o->dmo_pas[0];
        io->pd_id = o->dmo_id;
        io->pd_size = size;
        return 0;
}

/* The device addresses of an allocation's pages, as many as fit. */
static int
pciu_dmapages(struct pciown *po, struct pci_iopages *pp)
{
        struct pci_dmaobj *o;
        size_t n;

        for (o = po->po_dma; o != NULL && o->dmo_id != pp->pp_id;
            o = o->dmo_next)
                continue;
        if (o == NULL)
                return ENOENT;
        n = o->dmo_size / PAGESIZE;
        if (n > pp->pp_count)
                n = pp->pp_count;
        for (size_t i = 0; i < n; i++) {
                uint64_t a;
                int error;

                if (o->dmo_iova != 0)
                        a = o->dmo_iova + i * PAGESIZE;
                else if (o->dmo_pas != NULL)
                        a = o->dmo_pas[i];
                else
                        a = o->dmo_base + i * PAGESIZE;
                error = copyout(&a, (void *)(uintptr_t)(pp->pp_addrs +
                    i * sizeof(a)), sizeof(a));
                if (error != 0)
                        return error;
        }
        pp->pp_count = (uint32_t)(o->dmo_size / PAGESIZE);
        return 0;
}

static int
pciu_dmaalloc(struct pciown *po, struct pci_iodma *io)
{
        struct pci_dev *pd = po->po_pd;
        size_t pages, maxpages;
        unsigned int order = 0;
        struct pci_dmaobj *o;
        struct page *pg;
        size_t size;

        maxpages = (io->pd_flags & PCI_DMA_SG) != 0 ?
            PCI_DMASG_MAXPAGES : (size_t)1 << PCI_DMAMAX_ORDER;
        if ((io->pd_flags & ~(PCI_DMA_SG | PCI_DMA_IOVA)) != 0 ||
            ((io->pd_flags & (PCI_DMA_SG | PCI_DMA_IOVA)) == PCI_DMA_IOVA) ||
            io->pd_size == 0 || io->pd_size > maxpages * PAGESIZE)
                return EINVAL;
        pages = (size_t)((io->pd_size + PAGESIZE - 1) / PAGESIZE);
        if ((io->pd_flags & PCI_DMA_SG) != 0)
                return pciu_dmaalloc_sg(po, io, pages);
        while (((size_t)1 << order) < pages)
                order++;
        /* Pinned for the device: within the claim's and the system's caps. */
        size = (size_t)PAGESIZE << order;
        if (po->po_pinned + size > pciu_pinlimit(po))
                return ENOMEM;
        if (atomic_add_64_nv(&pciu_pinned, (int64_t)size) >
            pciu_syslimit()) {
                atomic_add_64(&pciu_pinned, -(int64_t)size);
                return ENOMEM;
        }
        pg = io->pd_limit != 0 ? page_alloc_below(order, PA_ZERO,
            (paddr_t)io->pd_limit) : page_alloc(order, PA_ZERO);
        if (pg == NULL) {
                atomic_add_64(&pciu_pinned, -(int64_t)size);
                return ENOMEM;
        }
        if (pci_dma_load(pd, page_to_pa(pg), size) != 0) {
                page_free(pg, order);
                atomic_add_64(&pciu_pinned, -(int64_t)size);
                return ENOMEM;
        }
        po->po_pinned += size;
        o = kmem_zalloc(sizeof(*o), KM_SLEEP);
        o->dmo_id = po->po_nextid++;
        o->dmo_order = order;
        o->dmo_page = pg;
        o->dmo_size = (size_t)PAGESIZE << order;
        o->dmo_base = page_to_pa(pg);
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
        struct pci_ioirq pq;
        struct pci_ioexport pe;
        uint32_t id;
        uint64_t lim;
        struct pci_iopages pp;
        struct pci_iocons pcn;
        int error;

        switch (cmd) {
        case PCIIOC_INFO:
                pciu_info(pd, &pi);
                return copyout(&pi, uarg, sizeof(pi));
        case PCIIOC_CFGREAD:
                if ((error = copyin(uarg, &pc, sizeof(pc))) != 0)
                        return error;
                if (!pciu_cfg_width_ok(&pc))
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
                        pciu_teardown(po, 0);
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
        case PCIIOC_KEEP:
                /* Only where the IOMMU keeps what it may reach in. */
                error = pci_dma_remapped(pd) ? 0 : EPERM;
                if (error == 0)
                        po->po_keep = 1;
                break;
        case PCIIOC_ENABLE:
                /*
                 * Bus mastering only where the IOMMU keeps both its DMA
                 * and its interrupts in: a write to the interrupt range
                 * is an interrupt, which DMA remapping does not stop.
                 */
                error = EPERM;
                if (!pci_dma_remapped(pd) || !pci_intr_remapped(pd))
                        break;
                error = 0;
                pci_dma_block(pd, 0);
                pciu_cmd(po, PCI_COMMAND_MEM | PCI_COMMAND_MASTER, 0);
                break;
        case PCIIOC_DMAALLOC:
                mutex_unlock(&po->po_lock);
                if ((error = copyin(uarg, &io, sizeof(io))) != 0)
                        return error;
                mutex_lock(&po->po_lock);
                if ((error = pciu_live(po, fflag)) == 0 &&
                    (error = pciu_dmaalloc(po, &io)) == 0) {
                        mutex_unlock(&po->po_lock);
                        error = copyout(&io, uarg, sizeof(io));
                        if (error != 0) {
                                mutex_lock(&po->po_lock);
                                (void)pciu_dmafree(po, io.pd_id);
                                mutex_unlock(&po->po_lock);
                        }
                        return error;
                }
                break;
        case PCIIOC_DMAFREE:
                mutex_unlock(&po->po_lock);
                if ((error = copyin(uarg, &id, sizeof(id))) != 0)
                        return error;
                mutex_lock(&po->po_lock);
                if ((error = pciu_live(po, fflag)) != 0)
                        break;
                error = pciu_dmafree(po, id);
                break;
        case PCIIOC_IRQ:
                mutex_unlock(&po->po_lock);
                if ((error = copyin(uarg, &pq, sizeof(pq))) != 0)
                        return error;
                mutex_lock(&po->po_lock);
                if ((error = pciu_live(po, fflag)) == 0 &&
                    (error = pciu_irq(po, &pq)) == 0) {
                        mutex_unlock(&po->po_lock);
                        return copyout(&pq, uarg, sizeof(pq));
                }
                break;
        case PCIIOC_DMAEXPORT:
                mutex_unlock(&po->po_lock);
                if ((error = copyin(uarg, &pe, sizeof(pe))) != 0)
                        return error;
                mutex_lock(&po->po_lock);
                if ((error = pciu_live(po, fflag)) == 0 &&
                    (error = pciu_dmaexport(po, &pe)) == 0) {
                        mutex_unlock(&po->po_lock);
                        return copyout(&pe, uarg, sizeof(pe));
                }
                break;
        case PCIIOC_WATCHDOG:
                mutex_unlock(&po->po_lock);
                if ((error = copyin(uarg, &id, sizeof(id))) != 0)
                        return error;
                mutex_lock(&po->po_lock);
                if ((error = pciu_live(po, fflag)) == 0)
                        pciu_wd_set(po, id);
                break;
        case PCIIOC_DMAPAGES:
                mutex_unlock(&po->po_lock);
                if ((error = copyin(uarg, &pp, sizeof(pp))) != 0)
                        return error;
                mutex_lock(&po->po_lock);
                if ((error = pciu_live(po, fflag)) == 0 &&
                    (error = pciu_dmapages(po, &pp)) == 0) {
                        mutex_unlock(&po->po_lock);
                        return copyout(&pp, uarg, sizeof(pp));
                }
                break;
        case PCIIOC_CONSOLE:
                mutex_unlock(&po->po_lock);
                if ((error = copyin(uarg, &pcn, sizeof(pcn))) != 0)
                        return error;
                mutex_lock(&po->po_lock);
                if ((error = pciu_live(po, fflag)) == 0)
                        error = pciu_console(po, &pcn);
                break;
        case PCIIOC_IRQUNMASK: {
                int s;

                if (po->po_nvec == 0) {
                        error = EINVAL;
                        break;
                }
                /* The line, its cause cleared: it may interrupt again. */
                s = spin_lock(&po->po_irqlock);
                if (po->po_intx && po->po_intx_masked) {
                        po->po_intx_masked = 0;
                        pciu_cmd_locked(po, 0, PCI_COMMAND_INTX_DISABLE);
                }
                spin_unlock(&po->po_irqlock, s);
                break;
        }
        case PCIIOC_PINLIMIT:
                mutex_unlock(&po->po_lock);
                if ((error = copyin(uarg, &lim, sizeof(lim))) != 0)
                        return error;
                mutex_lock(&po->po_lock);
                if ((error = pciu_live(po, fflag)) == 0)
                        po->po_pinlimit = lim;  /* 0: the system's */
                break;
        case PCIIOC_PET: {
                int s = spin_lock(&po->po_irqlock);

                po->po_lastpet = lbolt;
                spin_unlock(&po->po_irqlock, s);
                break;
        }
        case PCIIOC_CFGWRITE:
                mutex_unlock(&po->po_lock);
                if ((error = copyin(uarg, &pc, sizeof(pc))) != 0)
                        return error;
                mutex_lock(&po->po_lock);
                if ((error = pciu_live(po, fflag)) != 0)
                        break;
                if (!pciu_cfg_width_ok(&pc)) {
                        error = EINVAL;
                        break;
                }
                if (pciu_cfg_kept(pd, pc.pc_reg, pc.pc_width)) {
                        error = EPERM;
                        break;
                }
                pci_conf_write(pd, (int)pc.pc_reg, (int)pc.pc_width,
                    pc.pc_value);
                break;
        default:
                error = EINVAL;
                break;
        }
        mutex_unlock(&po->po_lock);
        return error;
}

/* Whether any vector has interrupts unread. po_irqlock held. */
static int
pciu_pending(const struct pciown *po)
{
        for (unsigned int i = 0; i < po->po_nvec; i++)
                if (po->po_vec[i].pv_count != 0)
                        return 1;
        return 0;
}

/*
 * read: each vector's interrupts since the last read, as many vectors
 * as fit, waiting until there are some. A vector masked for a storm is
 * unmasked once read.
 */
int
pciu_read(struct pci_dev *pd, struct uio *uio, int fflag)
{
        struct pciown *po = pd->pd_user;
        uint64_t n[PCI_IRQ_MAXVEC];
        unsigned int nvec;
        int error, s;

        if ((error = pciu_live(po, fflag)) != 0)
                return error;
        if (uio->uio_resid < (ssize_t)sizeof(n[0]))
                return EINVAL;
        mutex_lock(&po->po_lock);
        nvec = po->po_nvec;
        mutex_unlock(&po->po_lock);
        if (nvec == 0)
                return EINVAL;          /* no interrupt to wait for */
        if ((size_t)uio->uio_resid / sizeof(n[0]) < nvec)
                nvec = (unsigned int)((size_t)uio->uio_resid / sizeof(n[0]));
        s = spin_lock(&po->po_irqlock);
        while (!pciu_pending(po) && !po->po_revoked) {
                if (sv_wait_sig(&po->po_irqsv, &po->po_irqlock, s) != 0)
                        return EINTR;
                s = spin_lock(&po->po_irqlock);
        }
        if (po->po_revoked) {
                spin_unlock(&po->po_irqlock, s);
                return EIO;
        }
        for (unsigned int i = 0; i < nvec; i++) {
                struct pciu_vec *pv = &po->po_vec[i];

                n[i] = pv->pv_count;
                pv->pv_count = 0;
                if (pv->pv_masked && i < po->po_nvec) {
                        pv->pv_masked = 0;
                        pciu_vec_mask(po, i, 0);
                }
        }
        spin_unlock(&po->po_irqlock, s);
        return uiomove(n, nvec * sizeof(n[0]), UIO_READ, uio);
}

/*
 * poll: POLLIN while there are interrupts to read, POLLHUP once the
 * claim is revoked. For the function, whichever open asks.
 */
int
pciu_poll(struct pci_dev *pd, short events, short *reventsp,
    struct pollhead **phpp)
{
        struct pciown *po = pciu_own(pd);
        short rev = 0;
        int s = spin_lock(&po->po_irqlock);

        if (po->po_claimed && po->po_revoked)
                rev |= POLLHUP;
        else if (pciu_pending(po))
                rev |= events & (POLLIN | POLLRDNORM);
        spin_unlock(&po->po_irqlock, s);
        *reventsp = rev;
        *phpp = &po->po_ph;
        return 0;
}

/* --- DMA memory shared as a descriptor. --- */

/*
 * An exported DMA allocation: a vnode of its own that maps the
 * allocation (from offset 0) and nothing else, holding the
 * allocation's device map, so that the claim's end takes every mapping
 * made through it too and refuses new ones.
 */
struct pci_dmabuf {
        struct vnode    db_vnode;       /* first: the node is the buffer */
        struct specattr db_attr;
        struct devmap   *db_dm;
        paddr_t         db_pa;
        size_t          db_size;
};

static int
dmab_open(struct vnode **vpp __unused, int flags __unused,
    struct cred *cr __unused)
{
        return 0;
}

static int
dmab_close(struct vnode *vp __unused, int flags __unused,
    struct cred *cr __unused)
{
        return 0;
}

static int
dmab_rw(struct vnode *vp __unused, struct uio *uio __unused,
    int ioflag __unused, struct cred *cr __unused)
{
        return ENXIO;                   /* mapped, not read */
}

static int
dmab_inactive(struct vnode *vp, struct cred *cr __unused)
{
        struct pci_dmabuf *db = (struct pci_dmabuf *)vp;

        vn_destroy(vp);
        devmap_rele(db->db_dm);
        kmem_free(db, sizeof(*db));
        return VN_INACTIVE_NOCACHE;
}

static int
dmab_map(struct vnode *vp, off_t off, size_t len, unsigned int prot,
    int fflag __unused, struct segdev_crargs *a)
{
        struct pci_dmabuf *db = (struct pci_dmabuf *)vp;

        if (db->db_dm->dm_revoked)
                return EIO;             /* the claim has ended */
        if (off < 0 || (uint64_t)off >= db->db_size ||
            len > db->db_size - (size_t)off)
                return EINVAL;
        a->dm = db->db_dm;
        a->pa = db->db_pa + (paddr_t)off;
        a->attr = 0;
        a->prot = prot;
        devmap_hold(a->dm);             /* the caller's, until it maps */
        return 0;
}

static const struct vnodeops pci_dmabufops = {
        dmab_open, dmab_close, dmab_rw, dmab_rw, spec_getattr,
        spec_setattr, spec_access, spec_lookup, spec_create, spec_name1,
        spec_link, spec_rename, spec_mkdir, spec_name1, spec_readdir,
        spec_symlink, spec_readlink, spec_fsync, dmab_inactive,
        spec_putpage, spec_reclaim, spec_getpage, fs_poll, NULL,
        dmab_map, NULL
};

/*
 * Export allocation pe->pe_id as a new descriptor of the calling
 * process, to pass on (by fork, or over a local socket). po_lock held.
 */
static int
pciu_dmaexport(struct pciown *po, struct pci_ioexport *pe)
{
        struct pci_dmaobj *o;
        struct pci_dmabuf *db;
        struct file *fp;
        int fd, error;

        for (o = po->po_dma; o != NULL && o->dmo_id != pe->pe_id;
            o = o->dmo_next)
                continue;
        if (o == NULL)
                return ENOENT;
        db = kmem_zalloc(sizeof(*db), KM_SLEEP);
        db->db_dm = o->dmo_dm;
        devmap_hold(db->db_dm);
        db->db_pa = o->dmo_base;
        db->db_size = o->dmo_size;
        specattr_init(&db->db_attr, 0600, CRED()->cr_uid, CRED()->cr_gid,
            0);
        vn_init(&db->db_vnode, NULL, VCHR, &pci_dmabufops, &db->db_attr);
        VN_HOLD(&db->db_vnode);
        fp = falloc(&db->db_vnode, FREAD | FWRITE);
        if ((error = fd_alloc_flags(curproc, fp, 0, 0, &fd)) != 0) {
                frele(fp);              /* and so the buffer */
                return error;
        }
        pe->pe_fd = fd;
        pe->pe_size = db->db_size;
        return 0;
}

/* mmap: a BAR, or a DMA allocation (<sys/pciio.h>'s offsets). */
int
pciu_map(struct pci_dev *pd, off_t off, size_t len, unsigned int prot,
    int fflag, struct segdev_crargs *a)
{
        struct pciown *po = pd->pd_user;
        uint64_t region = (uint64_t)off >> PCI_MAP_SHIFT;
        uint64_t within = (uint64_t)off & (PCI_MAP_UC - 1);
        int uc = ((uint64_t)off & PCI_MAP_UC) != 0;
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
                        a->attr = b->pb_prefetch && !uc ? HAT_WCOMBINE :
                            HAT_NOCACHE;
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
                                a->pa = o->dmo_base + within;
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
