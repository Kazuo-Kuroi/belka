/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-25
 * SPDX-License-Identifier: MIT
 */

/*
 * AHCI Serial ATA controllers (dev/pci/ahcireg.h), written from the
 * AHCI and ATA specifications. Each port with an ATA disk is a block
 * device, sdN; ATAPI devices (the CD-ROM QEMU puts on q35's controller)
 * and empty ports are passed over.
 *
 * A port has ap_nslots command slots, each with its own command table
 * (room for AHCI_NPRD PRDs): as many as both the HBA and the disk can
 * queue, if both do native command queueing, else one; with NCQ the
 * last (ap_rslot) is kept for reading the error log. Reads and
 * writes are then READ and WRITE FPDMA QUEUED, the slot being the tag,
 * issued by PxSACT and PxCI, many at once; without NCQ, READ and WRITE
 * DMA EXT one at a time. A flush (FLUSH CACHE EXT) is never queued: it
 * waits for the port to be idle and runs alone. At attach, IDENTIFY
 * DEVICE is polled in slot 0.
 *
 * Reads and writes are transfers (blkdev_strategy, ahci_strategy): a
 * slot taken, its command built and issued, and the caller goes on; the
 * interrupt (MSI, or MSI-X, one for the HBA, in its interrupt thread)
 * clears each port's causes and finishes every slot no longer in PxSACT
 * or PxCI, its lock let go: its pages unloaded, the slot freed,
 * biodone(). A flush, waited for, sleeps on its slot's semaphore, which
 * the interrupt raises instead.
 *
 * An error (a task file error, or the HBA's), or a command not done in
 * blkdev_timeout ticks (a callout), means the port must recover
 * (ap_recover): stopped, so that nothing more is read or written, every
 * command in flight failed, its link reset (COMRESET), and started
 * again. A transfer that went wrong goes to the port's recovery thread,
 * which recovers the port (unless a recovery has come since the command
 * went out) and only then finishes it, so its buffer is no longer the
 * HBA's; a flush recovers the port itself. A flush waiting for the port
 * to drain recovers it too, if a recovery is wanted (ap_recpend), so as
 * not to wait for commands that will not finish.
 *
 * A task file error while only queued transfers are out is recovered
 * without a reset (ap_ncq_recover, in the recovery thread, or by a flush
 * waiting for the port to drain): the port is stopped, the commands no
 * longer in PxSACT or PxCI are done, and the port is started again; the
 * device's NCQ Command Error log names the one that failed, which alone
 * fails (EIO), and the others, which the device dropped, are issued
 * again in their slots as they were built. Without the log (QEMU's disk
 * has none), each command out is tried again alone, polled, and one
 * that fails again fails. Anything else (an error not for a queued
 * command, the device still busy) falls back to ap_recover. While it runs (ap_inrec) the handler leaves the port to it.
 *
 * Locks: ap_qlock (an mrlock) is held shared while a queued command is
 * issued, and exclusive by a command that is not queued (from issue to
 * completion) and by a recovery. A slot is taken (ap_free) before
 * either, so that nothing holding ap_qlock waits for one: slots are
 * given back by recoveries. ap_intrlock (a spin lock) covers the
 * slots' states, the free and active masks, the port's idleness
 * (ap_idlesv), ap_recpend and the recovery thread's list, which the
 * handler, the timeout callouts and a recovery change under it.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/blkdev.h>
#include <sys/buf.h>
#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/kthread.h>
#include <sys/spinlock.h>
#include <sys/synch.h>
#include <sys/systm.h>
#include <sys/time.h>

#include <machine/atomic.h>
#include <machine/param.h>
#include <machine/vmparam.h>

#include <vm/hat.h>
#include <vm/page.h>

#include "dev/pci/ahcireg.h"
#include "dev/pci/pcivar.h"

#define AHCI_SECSIZE    512
#define AHCI_MAXIO      (256 * 1024)
#define AHCI_NPRD       72              /* a page each: AHCI_MAXIO, unaligned */
#define AHCI_MAXSLOTS   32
#define AHCI_CT_SIZE    (AHCI_CT_PRDT + AHCI_NPRD * 16)  /* 0x500, aligned */
#define AHCI_CL_OFF     0x000           /* in the port's first page */
#define AHCI_FB_OFF     0x400
#define AHCI_ID_OFF     0x800           /* IDENTIFY's data, at attach */
#define AHCI_TIMEOUT    5000            /* ms, at attach */

/* A slot's state, under ap_intrlock. */
#define SL_IDLE         0
#define SL_PENDING      1               /* with the HBA */
#define SL_DONE         2
#define SL_TIMEDOUT     3               /* its callout came first */
#define SL_ERROR        4               /* the port reported an error */
#define SL_FAILED       5               /* a recovery took it away */

struct ahci_softc;
struct ahci_port;

struct ahci_slot {
        struct ahci_port *sl_ap;
        unsigned int    sl_tag;
        int             sl_state;
        struct sema     sl_done;        /* a flush's, waited for */
        uint8_t         *sl_ct;         /* its command table */
        paddr_t         sl_ctpa;
        struct buf      *sl_bp;         /* a transfer's, or NULL */
        unsigned int    sl_resets;      /* ap_resets when it went out */
        toid_t          sl_toid;
        struct ahci_slot *sl_next;      /* finishing, or for recovery */
        paddr_t         sl_pages[AHCI_NPRD];    /* loaded for the HBA */
        unsigned int    sl_npages;
};

struct ahci_port {
        struct blkdev   ap_bd;
        struct ahci_softc *ap_sc;
        unsigned int    ap_num;
        uint8_t         *ap_page;       /* command list, FISes, IDENTIFY */
        paddr_t         ap_pagepa;
        unsigned int    ap_nslots;
        int             ap_ncq;
        struct mrlock   ap_qlock;
        unsigned int    ap_resets;      /* recoveries; under ap_qlock */
        struct sema     ap_free;        /* a unit per free slot */
        struct spinlock ap_intrlock;
        uint32_t        ap_freemask;
        uint32_t        ap_active;      /* slots issued, not yet done */
        struct sv       ap_idlesv;      /* ap_active is 0, or ap_recpend */
        int             ap_recpend;     /* why a recovery is wanted, or 0 */
        int             ap_ncqerr;      /* a queued command failed */
        int             ap_inrec;       /* ap_ncq_recover is at work */
        struct ahci_slot *ap_rslot;     /* its slot, for the log */
        struct ahci_slot *ap_rhead;     /* transfers for the recovery thread */
        struct sema     ap_rwork;       /* a unit for each */
        struct ahci_slot ap_slot[AHCI_MAXSLOTS];
};

struct ahci_softc {
        struct pci_dev  *ah_pd;
        volatile uint8_t *ah_regs;
        size_t          ah_maplen;      /* bytes of registers mapped */
        uint32_t        ah_cap;
        uint32_t        ah_pi;
        struct ahci_port *ah_ports[AHCI_NPORTS];
};

static int ahci_read(struct blkdev *, uint64_t, void *, size_t);
static int ahci_write(struct blkdev *, uint64_t, const void *, size_t);
static int ahci_flush(struct blkdev *);
static void ahci_strategy(struct blkdev *, struct buf *);
static void ap_finish(struct ahci_port *, struct ahci_slot *);

static const struct blkdev_ops ahci_ops = {
        ahci_read, ahci_write, ahci_flush, ahci_strategy
};

static uint32_t
ah_read(struct ahci_softc *sc, uint32_t reg)
{
        return *(volatile uint32_t *)(volatile void *)(sc->ah_regs + reg);
}

static void
ah_write(struct ahci_softc *sc, uint32_t reg, uint32_t v)
{
        *(volatile uint32_t *)(volatile void *)(sc->ah_regs + reg) = v;
}

static uint32_t
ap_read(struct ahci_port *ap, uint32_t reg)
{
        return ah_read(ap->ap_sc, AHCI_PORT(ap->ap_num) + reg);
}

static void
ap_write(struct ahci_port *ap, uint32_t reg, uint32_t v)
{
        ah_write(ap->ap_sc, AHCI_PORT(ap->ap_num) + reg, v);
}

/* Spin until (reg & mask) == want, up to ms; 0, or -1. */
static int
ap_wait(struct ahci_port *ap, uint32_t reg, uint32_t mask, uint32_t want,
    uint64_t ms)
{
        uint64_t end = gethrtime() + ms * 1000000;

        while ((ap_read(ap, reg) & mask) != want)
                if (gethrtime() > end)
                        return -1;
        return 0;
}

/* Spin for about ms milliseconds. */
static void
ah_spin(uint64_t ms)
{
        uint64_t end = gethrtime() + ms * 1000000;

        while (gethrtime() < end)
                continue;
}

/*
 * Whether the device has sent its signature and is not busy, waiting
 * up to half a second (FIS receipt on).
 */
static int
ap_signature(struct ahci_port *ap)
{
        uint64_t end = gethrtime() + 500000000ull;

        do {
                if (ap_read(ap, AHCI_PxSIG) != 0xffffffff &&
                    (ap_read(ap, AHCI_PxTFD) & AHCI_TFD_BSY) == 0)
                        return 1;
        } while (gethrtime() < end);
        return 0;
}

/* Stop the port's command engine and FIS receipt; 0, or -1. */
static int
ap_stop(struct ahci_port *ap)
{
        uint32_t cmd = ap_read(ap, AHCI_PxCMD);

        ap_write(ap, AHCI_PxCMD, cmd & ~AHCI_PxCMD_ST);
        if (ap_wait(ap, AHCI_PxCMD, AHCI_PxCMD_CR, 0, 500) != 0)
                return -1;
        cmd = ap_read(ap, AHCI_PxCMD);
        ap_write(ap, AHCI_PxCMD, cmd & ~AHCI_PxCMD_FRE);
        return ap_wait(ap, AHCI_PxCMD, AHCI_PxCMD_FR, 0, 500);
}

/* Start it again, once the device is not busy; 0, or -1. */
static int
ap_start(struct ahci_port *ap)
{
        ap_write(ap, AHCI_PxSERR, 0xffffffff);
        ap_write(ap, AHCI_PxIS, 0xffffffff);
        ap_write(ap, AHCI_PxCMD, ap_read(ap, AHCI_PxCMD) | AHCI_PxCMD_FRE);
        if (ap_wait(ap, AHCI_PxTFD, AHCI_TFD_BSY | AHCI_TFD_DRQ, 0,
            AHCI_TIMEOUT) != 0)
                return -1;
        ap_write(ap, AHCI_PxCMD, ap_read(ap, AHCI_PxCMD) | AHCI_PxCMD_ST);
        return 0;
}

/* Reset the link (COMRESET), and wait for it to come back. */
static void
ap_comreset(struct ahci_port *ap)
{
        ap_write(ap, AHCI_PxSCTL, AHCI_SCTL_DET_INIT);
        ah_spin(2);
        ap_write(ap, AHCI_PxSCTL, 0);
        (void)ap_wait(ap, AHCI_PxSSTS, 0xf, 3, 1000);
        ap_write(ap, AHCI_PxSERR, 0xffffffff);
}

/*
 * Build the command in slot sl: cmd at lba for nsec sectors, with len
 * bytes at buf (none if NULL), toward the device if write; queued (NCQ,
 * the slot its tag) if ncq.
 */
static int
ap_build(struct ahci_port *ap, struct ahci_slot *sl, uint8_t cmd,
    uint64_t lba, uint16_t nsec, const void *buf, size_t len, int write,
    int ncq)
{
        volatile struct ahci_cmdhdr *ch = (volatile struct ahci_cmdhdr *)
            (volatile void *)(ap->ap_page + AHCI_CL_OFF) + sl->sl_tag;
        uint8_t *ct = sl->sl_ct;
        struct ahci_prd *prd = (struct ahci_prd *)(void *)(ct + AHCI_CT_PRDT);
        uint8_t *fis = ct + AHCI_CT_CFIS;
        uintptr_t va = (uintptr_t)buf;
        int n = 0;

        memset(ct, 0, AHCI_CT_SIZE);
        fis[0] = FIS_TYPE_REG_H2D;
        fis[1] = FIS_H2D_C;
        fis[2] = cmd;
        fis[4] = (uint8_t)lba;
        fis[5] = (uint8_t)(lba >> 8);
        fis[6] = (uint8_t)(lba >> 16);
        fis[7] = ATA_DEV_LBA;
        fis[8] = (uint8_t)(lba >> 24);
        fis[9] = (uint8_t)(lba >> 32);
        fis[10] = (uint8_t)(lba >> 40);
        if (ncq) {
                /* The count in the features; the tag in the count. */
                fis[3] = (uint8_t)nsec;
                fis[11] = (uint8_t)(nsec >> 8);
                fis[12] = (uint8_t)(sl->sl_tag << 3);
        } else {
                fis[12] = (uint8_t)nsec;
                fis[13] = (uint8_t)(nsec >> 8);
        }
        while (buf != NULL && len > 0) {
                size_t chunk = PAGESIZE - (va & PAGEOFFSET);
                paddr_t pa;

                if (chunk > len)
                        chunk = len;
                if (n == AHCI_NPRD)
                        return ENOMEM;
                if (hat_kextract(va, &pa) != 0)
                        panic("ahci: buffer %p is not mapped", (void *)va);
                sl->sl_pages[n] = pa;
                prd[n].prd_dba = (uint32_t)pa;
                prd[n].prd_dbau = (uint32_t)(pa >> 32);
                prd[n].prd_dbc = (uint32_t)(chunk - 1);
                n++;
                va += chunk;
                len -= chunk;
        }
        /* The device's until the command is over (ap_unbuild). */
        sl->sl_npages = 0;
        if (pci_dma_load_pages(ap->ap_sc->ah_pd, sl->sl_pages, (size_t)n) != 0)
                return ENOMEM;
        sl->sl_npages = (unsigned int)n;
        ch->ch_flags = AHCI_CH_CFL(FIS_H2D_LEN / 4) |
            (write ? AHCI_CH_W : 0);
        ch->ch_prdtl = (uint16_t)n;
        ch->ch_prdbc = 0;
        ch->ch_ctba = (uint32_t)sl->sl_ctpa;
        ch->ch_ctbau = (uint32_t)(sl->sl_ctpa >> 32);
        membar_producer();
        return 0;
}

/* The command's buffer taken back from the device, which is done with it. */
static void
ap_unbuild(struct ahci_port *ap, struct ahci_slot *sl)
{
        volatile struct ahci_cmdhdr *ch = (volatile struct ahci_cmdhdr *)
            (volatile void *)(ap->ap_page + AHCI_CL_OFF) + sl->sl_tag;

        pci_dma_unload_pages(ap->ap_sc->ah_pd, sl->sl_pages, sl->sl_npages);
        sl->sl_npages = 0;
        ch->ch_prdtl = 0;
}

/*
 * A transfer gone wrong, for the recovery thread; under ap_intrlock. The
 * port's waiters learn a recovery is wanted.
 */
static void
ap_torecover(struct ahci_port *ap, struct ahci_slot *sl, int why)
{
        sl->sl_next = ap->ap_rhead;
        ap->ap_rhead = sl;
        if (why != 0)
                ap->ap_recpend = why;
        sv_broadcast(&ap->ap_idlesv);
        vsema(&ap->ap_rwork);
}

/* A slot gone wrong (why), under ap_intrlock: its waiter told. */
static void
ap_fail(struct ahci_port *ap, struct ahci_slot *sl, int why)
{
        sl->sl_state = why;
        if (sl->sl_bp == NULL)
                vsema(&sl->sl_done);
        else
                ap_torecover(ap, sl, why == SL_FAILED ? 0 : why);
}

/* Run slot 0's command, polling (at attach); 0 or an errno value. */
static int
ap_poll(struct ahci_port *ap)
{
        uint64_t end = gethrtime() + AHCI_TIMEOUT * 1000000ull;
        uint32_t is;

        ap_write(ap, AHCI_PxIS, 0xffffffff);
        ap_write(ap, AHCI_PxCI, 1);
        for (;;) {
                is = ap_read(ap, AHCI_PxIS);
                if ((is & AHCI_PxI_ERRORS) != 0 ||
                    (ap_read(ap, AHCI_PxCI) & 1) == 0)
                        break;
                if (gethrtime() > end)
                        return ETIMEDOUT;
        }
        ap_write(ap, AHCI_PxIS, is);
        if ((is & AHCI_PxI_ERRORS) != 0 ||
            (ap_read(ap, AHCI_PxTFD) & AHCI_TFD_ERR) != 0)
                return EIO;
        return 0;
}

/*
 * Recover the port, unless another recovery has come since resets (the
 * caller's count when its command went out): stopped, every command in
 * flight failed, the link reset, started again. ap_qlock is held
 * exclusive if held, else taken.
 */
static void
ap_recover(struct ahci_port *ap, unsigned int resets, int held, int why)
{
        int s;

        if (!held)
                mrupdate(&ap->ap_qlock);
        if (ap->ap_resets == resets) {
                printf("%s: %s; resetting the port\n", ap->ap_bd.bd_name,
                    why == SL_TIMEDOUT ? "a command timed out" :
                    "a command failed");
                (void)ap_stop(ap);
                s = spin_lock(&ap->ap_intrlock);
                for (unsigned int i = 0; i < ap->ap_nslots; i++) {
                        struct ahci_slot *sl = &ap->ap_slot[i];

                        if (sl->sl_state == SL_PENDING)
                                ap_fail(ap, sl, SL_FAILED);
                }
                ap->ap_active = 0;
                ap->ap_recpend = 0;
                ap->ap_ncqerr = 0;
                sv_broadcast(&ap->ap_idlesv);
                spin_unlock(&ap->ap_intrlock, s);
                ap_comreset(ap);
                ap->ap_bd.bd_resets++;
                if (ap_start(ap) != 0)
                        printf("%s: the port stays busy\n",
                            ap->ap_bd.bd_name);
                ap->ap_resets++;
        }
        if (!held)
                mrunlock(&ap->ap_qlock);
}

/* The bits set in m. */
static unsigned int
nset(uint32_t m)
{
        unsigned int n = 0;

        for (; m != 0; m &= m - 1)
                n++;
        return n;
}

/* Whether every command out is a queued transfer; under ap_intrlock. */
static int
ap_queuedonly(struct ahci_port *ap)
{
        if (!ap->ap_ncq || ap->ap_active == 0)
                return 0;
        for (unsigned int i = 0; i < ap->ap_nslots; i++)
                if ((ap->ap_active & (1u << i)) != 0 &&
                    ap->ap_slot[i].sl_bp == NULL)
                        return 0;
        return 1;
}

/*
 * Run the command built in tag, not queued, polling: the handler leaves
 * the port alone (ap_inrec). 0, EIO, or ETIMEDOUT.
 */
static int
ap_poll_tag(struct ahci_port *ap, unsigned int tag)
{
        uint64_t end = gethrtime() + 1000000000ull;
        uint32_t bit = 1u << tag;

        ap_write(ap, AHCI_PxIS, 0xffffffff);
        ap_write(ap, AHCI_PxCI, bit);
        for (;;) {
                if ((ap_read(ap, AHCI_PxIS) & AHCI_PxI_ERRORS) != 0)
                        return EIO;
                if ((ap_read(ap, AHCI_PxCI) & bit) == 0)
                        return (ap_read(ap, AHCI_PxTFD) & AHCI_TFD_ERR) != 0 ?
                            EIO : 0;
                if (gethrtime() > end)
                        return ETIMEDOUT;
        }
}

/*
 * Run the queued command already built in tag, alone, polling (ap_inrec):
 * 0 once the device has finished it, EIO, or ETIMEDOUT.
 */
static int
ap_poll_queued(struct ahci_port *ap, unsigned int tag)
{
        uint64_t end = gethrtime() + AHCI_TIMEOUT * 1000000ull;
        uint32_t bit = 1u << tag;

        ap_write(ap, AHCI_PxIS, 0xffffffff);
        ap_write(ap, AHCI_PxSACT, bit);
        ap_write(ap, AHCI_PxCI, bit);
        for (;;) {
                if ((ap_read(ap, AHCI_PxIS) & AHCI_PxI_ERRORS) != 0)
                        return EIO;
                if (((ap_read(ap, AHCI_PxSACT) | ap_read(ap, AHCI_PxCI)) &
                    bit) == 0)
                        return 0;
                if (gethrtime() > end)
                        return ETIMEDOUT;
        }
}

/*
 * Start the port again after an error, without a reset, and run IDENTIFY
 * DEVICE (in ap_rslot, polled) so that the device's status no longer
 * holds the error; 0, or -1.
 */
static int
ap_restart(struct ahci_port *ap)
{
        struct ahci_slot *rs = ap->ap_rslot;
        int error;

        (void)ap_stop(ap);
        ap_write(ap, AHCI_PxSERR, 0xffffffff);
        ap_write(ap, AHCI_PxIS, 0xffffffff);
        if ((ap_read(ap, AHCI_PxTFD) & (AHCI_TFD_BSY | AHCI_TFD_DRQ)) != 0 ||
            ap_start(ap) != 0)
                return -1;
        if (ap_build(ap, rs, ATA_IDENTIFY, 0, 0, ap->ap_page + AHCI_ID_OFF,
            AHCI_SECSIZE, 0, 0) != 0) {
                ap_unbuild(ap, rs);
                return -1;
        }
        rs->sl_ct[AHCI_CT_CFIS + 7] = 0;
        error = ap_poll_tag(ap, rs->sl_tag);
        ap_unbuild(ap, rs);
        return error != 0 ? -1 : 0;
}

/*
 * Recover from a queued command's error (ap_ncqerr) without a reset, if
 * it is still wanted: the commands done finished, the port started
 * again, the error log read, the failed command failed and the others
 * issued again (see the top of this file). ap_qlock is held exclusive if
 * held, else taken.
 */
static void
ap_ncq_recover(struct ahci_port *ap, int held)
{
        struct ahci_slot *fin = NULL, *rs = ap->ap_rslot;
        uint8_t *log = ap->ap_page + AHCI_ID_OFF;
        uint32_t active, out, again = 0;
        unsigned int tag;
        const char *why;
        uint64_t lba;
        int s, error;

        if (!held)
                mrupdate(&ap->ap_qlock);
        s = spin_lock(&ap->ap_intrlock);
        if (!ap->ap_ncqerr) {
                spin_unlock(&ap->ap_intrlock, s);
                goto out;
        }
        ap->ap_ncqerr = 0;
        ap->ap_inrec = 1;
        active = ap->ap_active;
        out = (ap_read(ap, AHCI_PxSACT) | ap_read(ap, AHCI_PxCI)) & active;
        /* Those done before the error, finished; the rest set aside. */
        for (unsigned int i = 0; i < ap->ap_nslots; i++) {
                struct ahci_slot *sl = &ap->ap_slot[i];

                if (((active & ~out) & (1u << i)) == 0 ||
                    sl->sl_state != SL_PENDING)
                        continue;
                sl->sl_state = SL_DONE;
                if (sl->sl_bp == NULL) {
                        vsema(&sl->sl_done);
                } else {
                        sl->sl_next = fin;
                        fin = sl;
                }
        }
        ap->ap_active = 0;
        spin_unlock(&ap->ap_intrlock, s);

        why = "the port would not stop";
        if (ap_stop(ap) != 0)
                goto fallback;
        ap_write(ap, AHCI_PxSERR, 0xffffffff);
        ap_write(ap, AHCI_PxIS, 0xffffffff);
        why = "the device stays busy";
        if ((ap_read(ap, AHCI_PxTFD) & (AHCI_TFD_BSY | AHCI_TFD_DRQ)) != 0 ||
            ap_start(ap) != 0)
                goto fallback;
        why = "no memory for the log";
        /* Reading the log also lets the device take commands again. */
        if (ap_build(ap, rs, ATA_READ_LOG_EXT, ATA_LOG_NCQ_ERR, 1, log,
            AHCI_SECSIZE, 0, 0) != 0) {
                ap_unbuild(ap, rs);
                goto fallback;
        }
        rs->sl_ct[AHCI_CT_CFIS + 7] = 0;
        error = ap_poll_tag(ap, rs->sl_tag);
        ap_unbuild(ap, rs);
        if (error != 0) {
                unsigned int tried = 0, failed = 0;

                /*
                 * No log (QEMU's disk has none): each command out tried
                 * again alone, polled; one that fails again is the one
                 * that failed. The port, stopped by the log's own error,
                 * is started again first, and after each failure.
                 */
                why = "the port would not start again";
                if (ap_restart(ap) != 0)
                        goto fallback;
                for (unsigned int i = 0; i < ap->ap_nslots; i++) {
                        struct ahci_slot *sl = &ap->ap_slot[i];
                        volatile struct ahci_cmdhdr *ch;

                        if ((out & (1u << i)) == 0)
                                continue;
                        s = spin_lock(&ap->ap_intrlock);
                        if (sl->sl_state != SL_PENDING) {
                                spin_unlock(&ap->ap_intrlock, s);
                                continue;
                        }
                        spin_unlock(&ap->ap_intrlock, s);
                        ch = (volatile struct ahci_cmdhdr *)(volatile void *)
                            (ap->ap_page + AHCI_CL_OFF) + i;
                        ch->ch_prdbc = 0;
                        membar_producer();
                        error = ap_poll_queued(ap, i);
                        tried++;
                        s = spin_lock(&ap->ap_intrlock);
                        if (sl->sl_state == SL_PENDING) {
                                if (error == 0) {
                                        sl->sl_state = SL_DONE;
                                        if (sl->sl_bp == NULL) {
                                                vsema(&sl->sl_done);
                                        } else {
                                                sl->sl_next = fin;
                                                fin = sl;
                                        }
                                } else {
                                        ap_fail(ap, sl, SL_FAILED);
                                }
                        }
                        out &= ~(1u << i);
                        spin_unlock(&ap->ap_intrlock, s);
                        if (error != 0) {
                                failed++;
                                if (ap_restart(ap) != 0)
                                        goto fallback;
                        }
                }
                printf("%s: a queued command failed; with no error log, "
                    "%u tried again alone, %u failed\n", ap->ap_bd.bd_name,
                    tried, failed);
                ap->ap_resets++;
                ap_write(ap, AHCI_PxIS, 0xffffffff);
                s = spin_lock(&ap->ap_intrlock);
                ap->ap_inrec = 0;
                if (ap->ap_active == 0)
                        sv_broadcast(&ap->ap_idlesv);
                spin_unlock(&ap->ap_intrlock, s);
                goto out;
        }
        {
                tag = ATA_NCQLOG_TAG(log[0]);
                why = error != 0 ? "the error log could not be read" :
                    (log[0] & ATA_NCQLOG_NQ) != 0 ?
                    "the log names no queued command" :
                    (out & (1u << tag)) == 0 ?
                    "the log names a command not out" : NULL;
                if (why != NULL)
                        goto fallback;
                lba = (uint64_t)log[4] | (uint64_t)log[5] << 8 |
                    (uint64_t)log[6] << 16 | (uint64_t)log[8] << 24 |
                    (uint64_t)log[9] << 32 | (uint64_t)log[10] << 40;
                printf("%s: a queued command failed at sector %ju (status "
                    "%#x, error %#x); %u others sent again\n",
                    ap->ap_bd.bd_name, (uintmax_t)lba,
                    log[ATA_NCQLOG_STATUS], log[ATA_NCQLOG_ERROR],
                    nset(out) - 1);
        }
        ap->ap_resets++;
        ap_write(ap, AHCI_PxIS, 0xffffffff);
        s = spin_lock(&ap->ap_intrlock);
        ap->ap_inrec = 0;
        for (unsigned int i = 0; i < ap->ap_nslots; i++) {
                struct ahci_slot *sl = &ap->ap_slot[i];
                volatile struct ahci_cmdhdr *ch;

                /* One timed out meanwhile has gone to the thread. */
                if ((out & (1u << i)) == 0 || sl->sl_state != SL_PENDING)
                        continue;
                if (i == tag) {
                        ap_fail(ap, sl, SL_FAILED);
                        continue;
                }
                ch = (volatile struct ahci_cmdhdr *)(volatile void *)
                    (ap->ap_page + AHCI_CL_OFF) + i;
                ch->ch_prdbc = 0;
                sl->sl_resets = ap->ap_resets;
                again |= 1u << i;
        }
        ap->ap_active |= again;
        if (again != 0) {
                membar_producer();
                ap_write(ap, AHCI_PxSACT, again);
                ap_write(ap, AHCI_PxCI, again);
        }
        if (ap->ap_active == 0)
                sv_broadcast(&ap->ap_idlesv);
        spin_unlock(&ap->ap_intrlock, s);
        goto out;
fallback:
        printf("%s: a queued command failed and %s\n", ap->ap_bd.bd_name,
            why);
        s = spin_lock(&ap->ap_intrlock);
        ap->ap_inrec = 0;
        spin_unlock(&ap->ap_intrlock, s);
        /* Every command still pending is failed (ap_recover). */
        ap_recover(ap, ap->ap_resets, 1, SL_ERROR);
out:
        if (!held)
                mrunlock(&ap->ap_qlock);
        while (fin != NULL) {
                struct ahci_slot *sl = fin;

                fin = sl->sl_next;
                ap_finish(ap, sl);
        }
}

/* A slot's callout: blkdev_timeout ticks and no completion. */
static void
ahci_timeout(void *arg)
{
        struct ahci_slot *sl = arg;
        struct ahci_port *ap = sl->sl_ap;
        int s = spin_lock(&ap->ap_intrlock);

        if (sl->sl_state == SL_PENDING)
                ap_fail(ap, sl, SL_TIMEDOUT);
        spin_unlock(&ap->ap_intrlock, s);
}

/*
 * A transfer done, failed or timed out, in thread context with no lock
 * held (the port stopped first if it went wrong): its pages unloaded,
 * its slot freed, and it ended.
 */
static void
ap_finish(struct ahci_port *ap, struct ahci_slot *sl)
{
        struct buf *bp = sl->sl_bp;
        uint32_t bit = 1u << sl->sl_tag;
        int s, state;

        (void)untimeout(sl->sl_toid);
        s = spin_lock(&ap->ap_intrlock);
        state = sl->sl_state;
        spin_unlock(&ap->ap_intrlock, s);
        ap_unbuild(ap, sl);
        sl->sl_bp = NULL;
        s = spin_lock(&ap->ap_intrlock);
        sl->sl_state = SL_IDLE;
        ap->ap_active &= ~bit;
        ap->ap_freemask |= bit;
        if (ap->ap_active == 0)
                sv_broadcast(&ap->ap_idlesv);
        spin_unlock(&ap->ap_intrlock, s);
        vsema(&ap->ap_free);
        bp->b_error = state == SL_DONE ? 0 : state == SL_TIMEDOUT ?
            ETIMEDOUT : EIO;
        biodone(bp);
}

/*
 * The port's recovery thread: each transfer that went wrong recovers the
 * port (unless a recovery has come since it went out), then is finished.
 */
static void
ahci_recover(void *arg)
{
        struct ahci_port *ap = arg;

        for (;;) {
                struct ahci_slot *sl;
                int s, state;

                psema(&ap->ap_rwork);
                s = spin_lock(&ap->ap_intrlock);
                sl = ap->ap_rhead;
                if (sl != NULL) {
                        ap->ap_rhead = sl->sl_next;
                        state = sl->sl_state;
                }
                spin_unlock(&ap->ap_intrlock, s);
                if (sl == NULL) {
                        /* A queued command's error (ap_ncqerr). */
                        ap_ncq_recover(ap, 0);
                        continue;
                }
                if (state == SL_TIMEDOUT || state == SL_ERROR)
                        ap_recover(ap, sl->sl_resets, 0, state);
                ap_finish(ap, sl);
        }
}

/* The HBA's interrupt: each port's causes, its finished slots woken. */
static int
ahci_intr(void *arg)
{
        struct ahci_softc *sc = arg;
        uint32_t is = ah_read(sc, AHCI_IS);

        if (is == 0)
                return 0;
        for (unsigned int p = 0; p < AHCI_NPORTS; p++) {
                struct ahci_port *ap = sc->ah_ports[p];
                struct ahci_slot *fin = NULL;
                uint32_t pis, busy, done;
                int s;

                if ((is & (1u << p)) == 0)
                        continue;
                pis = ah_read(sc, AHCI_PORT(p) + AHCI_PxIS);
                if (ap == NULL) {
                        ah_write(sc, AHCI_PORT(p) + AHCI_PxIS, pis);
                        continue;
                }
                s = spin_lock(&ap->ap_intrlock);
                if (ap->ap_inrec) {
                        /* ap_ncq_recover's: it polls the causes. */
                        spin_unlock(&ap->ap_intrlock, s);
                        continue;
                }
                ah_write(sc, AHCI_PORT(p) + AHCI_PxIS, pis);
                if ((pis & AHCI_PxI_ERRORS) == AHCI_PxI_TFES &&
                    ap_queuedonly(ap)) {
                        /* A queued command failed: ap_ncq_recover. */
                        ap->ap_ncqerr = 1;
                        sv_broadcast(&ap->ap_idlesv);
                        vsema(&ap->ap_rwork);
                        spin_unlock(&ap->ap_intrlock, s);
                        continue;
                }
                if ((pis & AHCI_PxI_ERRORS) != 0) {
                        /* Every command in flight: the port must recover. */
                        for (unsigned int i = 0; i < ap->ap_nslots; i++) {
                                struct ahci_slot *sl = &ap->ap_slot[i];

                                if (sl->sl_state == SL_PENDING)
                                        ap_fail(ap, sl, SL_ERROR);
                        }
                        ap->ap_recpend = SL_ERROR;
                        sv_broadcast(&ap->ap_idlesv);
                        spin_unlock(&ap->ap_intrlock, s);
                        continue;
                }
                busy = ap_read(ap, AHCI_PxSACT) | ap_read(ap, AHCI_PxCI);
                done = ap->ap_active & ~busy;
                for (unsigned int i = 0; done != 0; i++, done >>= 1) {
                        struct ahci_slot *sl = &ap->ap_slot[i];

                        if ((done & 1) == 0)
                                continue;
                        ap->ap_active &= ~(1u << i);
                        if (sl->sl_state != SL_PENDING || blkdev_lose_one())
                                continue;
                        sl->sl_state = SL_DONE;
                        if (sl->sl_bp == NULL) {
                                vsema(&sl->sl_done);
                        } else {
                                sl->sl_next = fin;
                                fin = sl;
                        }
                }
                if (ap->ap_active == 0)
                        sv_broadcast(&ap->ap_idlesv);
                spin_unlock(&ap->ap_intrlock, s);
                /* The transfers done, with no lock held. */
                while (fin != NULL) {
                        struct ahci_slot *sl = fin;

                        fin = sl->sl_next;
                        ap_finish(ap, sl);
                }
        }
        ah_write(sc, AHCI_IS, is);
        return 1;
}

/*
 * One command on ap, waited for: queued if ncq (many may be out), else
 * alone on an idle port. 0 or an errno value.
 */
static int
ap_cmd(struct ahci_port *ap, uint8_t cmd, uint64_t lba, uint16_t nsec,
    const void *buf, size_t len, int write, int ncq)
{
        struct ahci_slot *sl;
        unsigned int tag, resets;
        uint32_t bit;
        toid_t toid;
        int s, state;

        /* A slot before the lock: recoveries give slots back. */
        psema(&ap->ap_free);
        if (ncq) {
                mraccess(&ap->ap_qlock);
        } else {
                mrupdate(&ap->ap_qlock);
                s = spin_lock(&ap->ap_intrlock);
                while (ap->ap_active != 0) {
                        int why = ap->ap_recpend;

                        if (ap->ap_ncqerr) {
                                /* A queued command's error, first. */
                                spin_unlock(&ap->ap_intrlock, s);
                                ap_ncq_recover(ap, 1);
                                s = spin_lock(&ap->ap_intrlock);
                                continue;
                        }
                        if (why != 0) {
                                /* Commands that will not finish. */
                                spin_unlock(&ap->ap_intrlock, s);
                                ap_recover(ap, ap->ap_resets, 1, why);
                                s = spin_lock(&ap->ap_intrlock);
                                continue;
                        }
                        sv_wait(&ap->ap_idlesv, &ap->ap_intrlock, s);
                        s = spin_lock(&ap->ap_intrlock);
                }
                spin_unlock(&ap->ap_intrlock, s);
        }
        resets = ap->ap_resets;
        s = spin_lock(&ap->ap_intrlock);
        for (tag = 0; (ap->ap_freemask & (1u << tag)) == 0; tag++)
                continue;
        bit = 1u << tag;
        ap->ap_freemask &= ~bit;
        sl = &ap->ap_slot[tag];
        spin_unlock(&ap->ap_intrlock, s);

        if (ap_build(ap, sl, cmd, lba, nsec, buf, len, write, ncq) != 0) {
                mrunlock(&ap->ap_qlock);        /* shared or not */
                s = spin_lock(&ap->ap_intrlock);
                ap->ap_freemask |= bit;
                spin_unlock(&ap->ap_intrlock, s);
                vsema(&ap->ap_free);
                return ENOMEM;
        }
        toid = timeout(ahci_timeout, sl, blkdev_timeout);
        /*
         * Issued under ap_intrlock, which the handler takes: it must not
         * see the slot active before PxSACT and PxCI say it is busy.
         */
        s = spin_lock(&ap->ap_intrlock);
        sl->sl_state = SL_PENDING;
        ap->ap_active |= bit;
        if (ncq)
                ap_write(ap, AHCI_PxSACT, bit);
        ap_write(ap, AHCI_PxCI, bit);
        spin_unlock(&ap->ap_intrlock, s);
        if (ncq)
                mrunlock(&ap->ap_qlock);

        psema(&sl->sl_done);
        (void)untimeout(toid);
        s = spin_lock(&ap->ap_intrlock);
        state = sl->sl_state;
        spin_unlock(&ap->ap_intrlock, s);
        /* Gone wrong: the port stopped before the buffer is given back. */
        if (state == SL_TIMEDOUT || state == SL_ERROR)
                ap_recover(ap, resets, !ncq, state);
        ap_unbuild(ap, sl);
        if (!ncq)
                mrunlock(&ap->ap_qlock);
        s = spin_lock(&ap->ap_intrlock);
        sl->sl_state = SL_IDLE;
        ap->ap_active &= ~bit;
        ap->ap_freemask |= bit;
        if (ap->ap_active == 0)
                sv_broadcast(&ap->ap_idlesv);
        spin_unlock(&ap->ap_intrlock, s);
        vsema(&ap->ap_free);
        return state == SL_DONE ? 0 : state == SL_TIMEDOUT ? ETIMEDOUT : EIO;
}

/*
 * Start bp on its disk: a slot taken (waiting for one if need be), its
 * command built and issued, queued if the disk queues. It ends with
 * biodone(bp), from the interrupt or the recovery thread.
 */
static void
ahci_strategy(struct blkdev *bd, struct buf *bp)
{
        struct ahci_port *ap = bd->bd_softc;
        int write = (bp->b_ioflags & BIO_READ) == 0;
        uint8_t cmd = ap->ap_ncq ?
            (write ? ATA_WRITE_FPDMA_QUEUED : ATA_READ_FPDMA_QUEUED) :
            (write ? ATA_WRITE_DMA_EXT : ATA_READ_DMA_EXT);
        size_t nsec = bp->b_bcount / bd->bd_secsize;
        struct ahci_slot *sl;
        uint64_t lba;
        unsigned int tag;
        uint32_t bit;
        int s;

        psema(&ap->ap_free);
        s = spin_lock(&ap->ap_intrlock);
        for (tag = 0; (ap->ap_freemask & (1u << tag)) == 0; tag++)
                continue;
        bit = 1u << tag;
        ap->ap_freemask &= ~bit;
        sl = &ap->ap_slot[tag];
        spin_unlock(&ap->ap_intrlock, s);
        lba = (uint64_t)bp->b_blkno;
        if (ap->ap_ncq && blkdev_badlba_one())
                lba = bd->bd_nsectors + 64;     /* the self-test's */
        if (ap_build(ap, sl, cmd, lba, (uint16_t)nsec,
            bp->b_data, bp->b_bcount, write, ap->ap_ncq) != 0) {
                ap_unbuild(ap, sl);
                s = spin_lock(&ap->ap_intrlock);
                ap->ap_freemask |= bit;
                spin_unlock(&ap->ap_intrlock, s);
                vsema(&ap->ap_free);
                bp->b_error = ENOMEM;
                biodone(bp);
                return;
        }
        sl->sl_bp = bp;
        /* Shared: queued commands go out together, recoveries apart. */
        mraccess(&ap->ap_qlock);
        sl->sl_resets = ap->ap_resets;
        /* Armed before the command goes out, so nothing comes first. */
        sl->sl_toid = timeout(ahci_timeout, sl, blkdev_timeout);
        s = spin_lock(&ap->ap_intrlock);
        sl->sl_state = SL_PENDING;
        ap->ap_active |= bit;
        if (ap->ap_ncq)
                ap_write(ap, AHCI_PxSACT, bit);
        ap_write(ap, AHCI_PxCI, bit);
        spin_unlock(&ap->ap_intrlock, s);
        mrunlock(&ap->ap_qlock);
}

/* One transfer waited for; 0 or an errno value. */
static int
ahci_io(struct blkdev *bd, uint64_t lba, const void *buf, size_t nsec,
    int write)
{
        struct buf b;

        bioinit(&b);
        b.b_dev = bd;
        b.b_blkno = (daddr_t)lba;
        b.b_data = (void *)(uintptr_t)buf;
        b.b_bcount = nsec * bd->bd_secsize;
        b.b_ioflags = write ? 0 : BIO_READ;
        ahci_strategy(bd, &b);
        return biowait(&b);
}

static int
ahci_read(struct blkdev *bd, uint64_t lba, void *buf, size_t nsec)
{
        return ahci_io(bd, lba, buf, nsec, 0);
}

static int
ahci_write(struct blkdev *bd, uint64_t lba, const void *buf, size_t nsec)
{
        return ahci_io(bd, lba, buf, nsec, 1);
}

static int
ahci_flush(struct blkdev *bd)
{
        return ap_cmd(bd->bd_softc, ATA_FLUSH_CACHE_EXT, 0, 0, NULL, 0, 0, 0);
}

/* The port's slots and their command tables, from slot 0. */
static int
ap_slots(struct ahci_port *ap, unsigned int nslots)
{
        uint8_t *va = NULL;
        size_t off = PAGESIZE;

        for (unsigned int i = 0; i < nslots; i++) {
                struct ahci_slot *sl = &ap->ap_slot[i];

                if (off + AHCI_CT_SIZE > PAGESIZE) {
                        struct page *pg = page_alloc(0, PA_ZERO);

                        if (pg == NULL)
                                return -1;
                        va = page_to_kva(pg);
                        off = 0;
                        if (pci_dma_load(ap->ap_sc->ah_pd,
                            page_to_pa(pg), PAGESIZE) != 0) {
                                page_free(pg, 0);
                                return -1;
                        }
                }
                sl->sl_ap = ap;
                sl->sl_tag = i;
                sl->sl_ct = va + off;
                sl->sl_ctpa = kva_to_phys(va + off);
                sema_init(&sl->sl_done, 0, "ahci");
                off += AHCI_CT_SIZE;
        }
        ap->ap_nslots = nslots;
        ap->ap_freemask = nslots == 32 ? 0xffffffffu : (1u << nslots) - 1;
        return 0;
}

/* Bring up port p; a disk on it is identified and registered. */
static void
ahci_port_attach(struct ahci_softc *sc, unsigned int p)
{
        struct ahci_port *ap = kmem_zalloc(sizeof(*ap), KM_SLEEP);
        struct page *pg = NULL;
        uint16_t *id;
        uint32_t sig;
        uint64_t nsec;
        unsigned int secsize = AHCI_SECSIZE, nslots = 1;
        char model[41];
        int i;

        ap->ap_sc = sc;
        ap->ap_num = p;
        if (ap_stop(ap) != 0) {
                printf("ahci: port %u does not stop\n", p);
                goto fail;
        }
        if (AHCI_SSTS_DET(ap_read(ap, AHCI_PxSSTS)) != 3)
                goto fail;                      /* nothing there */

        /*
         * The device's signature comes in its first register FIS, which
         * needs somewhere to land: the port's memory, and FIS receipt on.
         */
        if ((pg = page_alloc(0, PA_ZERO)) == NULL)
                goto fail;
        ap->ap_page = page_to_kva(pg);
        ap->ap_pagepa = kva_to_phys(ap->ap_page);
        if (pci_dma_load(sc->ah_pd, ap->ap_pagepa, PAGESIZE) != 0)
                goto freepage;
        ap_write(ap, AHCI_PxCLB, (uint32_t)(ap->ap_pagepa + AHCI_CL_OFF));
        ap_write(ap, AHCI_PxCLBU, (uint32_t)((ap->ap_pagepa + AHCI_CL_OFF) >>
            32));
        ap_write(ap, AHCI_PxFB, (uint32_t)(ap->ap_pagepa + AHCI_FB_OFF));
        ap_write(ap, AHCI_PxFBU, (uint32_t)((ap->ap_pagepa + AHCI_FB_OFF) >>
            32));
        ap_write(ap, AHCI_PxSERR, 0xffffffff);
        ap_write(ap, AHCI_PxCMD, ap_read(ap, AHCI_PxCMD) | AHCI_PxCMD_FRE);
        if (!ap_signature(ap)) {
                /* None yet: reset the link (COMRESET) and wait again. */
                ap_comreset(ap);
                if (!ap_signature(ap)) {
                        printf("ahci: port %u: no signature from its "
                            "device\n", p);
                        goto stop;
                }
        }
        sig = ap_read(ap, AHCI_PxSIG);
        if (sig != AHCI_SIG_ATA) {
                if (sig == AHCI_SIG_ATAPI)
                        printf("ahci: port %u: ATAPI, passed over\n", p);
                else
                        printf("ahci: port %u: signature %#x, passed over\n",
                            p, sig);
                goto stop;
        }
        if (ap_slots(ap, 1) != 0 || ap_start(ap) != 0) {
                printf("ahci: port %u stays busy\n", p);
                goto stop;
        }

        /* IDENTIFY DEVICE, polled in slot 0. */
        id = (uint16_t *)(void *)(ap->ap_page + AHCI_ID_OFF);
        if (ap_build(ap, &ap->ap_slot[0], ATA_IDENTIFY, 0, 0, id, 512, 0,
            0) != 0) {
                printf("ahci: port %u: no memory for the device\n", p);
                goto stop;
        }
        ap->ap_slot[0].sl_ct[AHCI_CT_CFIS + 7] = 0;     /* no LBA */
        i = ap_poll(ap);
        ap_unbuild(ap, &ap->ap_slot[0]);
        if (i != 0) {
                printf("ahci: port %u: cannot identify its disk\n", p);
                goto stop;
        }
        if ((id[ATA_ID_CMDSET2] & ATA_CMDSET2_LBA48) == 0) {
                printf("ahci: port %u: no 48-bit LBAs\n", p);
                goto stop;
        }
        nsec = 0;
        for (i = 3; i >= 0; i--)
                nsec = nsec << 16 | id[ATA_ID_LBA48 + i];
        if (ATA_SECSIZE_VALID(id[ATA_ID_SECSIZE]) &&
            (id[ATA_ID_SECSIZE] & ATA_SECSIZE_LARGE) != 0)
                secsize = 2 * (id[ATA_ID_LSECSIZE] |
                    (uint32_t)id[ATA_ID_LSECSIZE + 1] << 16);
        for (i = 0; i < 20; i++) {
                model[2 * i] = (char)(id[ATA_ID_MODEL + i] >> 8);
                model[2 * i + 1] = (char)id[ATA_ID_MODEL + i];
        }
        for (i = 40; i > 0 && (model[i - 1] == ' ' || model[i - 1] == 0); i--)
                continue;
        model[i] = '\0';

        /* Queued, if both the HBA and the disk can: as deep as both. */
        if ((sc->ah_cap & AHCI_CAP_SNCQ) != 0 &&
            (id[ATA_ID_SATACAP] & ATA_SATACAP_NCQ) != 0) {
                nslots = (id[ATA_ID_QDEPTH] & 0x1f) + 1u;
                if (nslots > AHCI_CAP_NCS(sc->ah_cap))
                        nslots = AHCI_CAP_NCS(sc->ah_cap);
                ap->ap_ncq = nslots > 1;
        }
        if (ap->ap_ncq && ap_slots(ap, nslots) != 0) {
                ap->ap_ncq = 0;
                nslots = 1;
        }
        if (ap->ap_ncq) {
                /* The last slot for the error log, never queued. */
                ap->ap_rslot = &ap->ap_slot[nslots - 1];
                ap->ap_freemask &= ~(1u << (nslots - 1));
        }
        mrinit(&ap->ap_qlock, "ahciq");
        sema_init(&ap->ap_free, (int)ap->ap_nslots - (ap->ap_ncq ? 1 : 0),
            "ahcislot");
        spinlock_init(&ap->ap_intrlock, "ahciintr");
        sv_init(&ap->ap_idlesv, "ahciidle");
        sema_init(&ap->ap_rwork, 0, "ahcirecover");
        (void)kthread_create(ahci_recover, ap, PRI_KERNEL, "ahcirecover");
        ap->ap_bd.bd_secsize = secsize;
        ap->ap_bd.bd_nsectors = nsec;
        ap->ap_bd.bd_maxio = AHCI_MAXIO;
        ap->ap_bd.bd_ops = &ahci_ops;
        ap->ap_bd.bd_softc = ap;
        ap_write(ap, AHCI_PxIE, AHCI_PxI_DHRS | AHCI_PxI_PSS | AHCI_PxI_DSS |
            AHCI_PxI_SDBS | AHCI_PxI_ERRORS);
        sc->ah_ports[p] = ap;
        if (blkdev_register(&ap->ap_bd, "sd") != 0) {
                sc->ah_ports[p] = NULL;
                return;
        }
        if (ap->ap_ncq)
                printf("%s: %s, on port %u, NCQ %u deep\n",
                    ap->ap_bd.bd_name, model, p, ap->ap_nslots - 1);
        else
                printf("%s: %s, on port %u\n", ap->ap_bd.bd_name, model, p);
        return;
stop:
        (void)ap_stop(ap);
        pci_dma_unload(sc->ah_pd, ap->ap_pagepa, PAGESIZE);
freepage:
        page_free(pg, 0);
fail:
        kmem_free(ap, sizeof(*ap));
}

static int
ahci_match(const struct pci_dev *pd)
{
        return pd->pd_class == AHCI_PCI_CLASS &&
            pd->pd_subclass == AHCI_PCI_SUBCLASS &&
            pd->pd_progif == AHCI_PCI_PROGIF;
}

static int
ahci_attach(struct pci_dev *pd)
{
        struct ahci_softc *sc;
        const struct pci_bar *bar = &pd->pd_bar[AHCI_BAR];
        uint64_t end;
        void *ih;

        if (bar->pb_addr == 0 || bar->pb_io) {
                printf("ahci %u:%02u.%u: no registers\n", pd->pd_bus,
                    pd->pd_dev, pd->pd_fn);
                return -1;
        }
        sc = kmem_zalloc(sizeof(*sc), KM_SLEEP);
        sc->ah_pd = pd;
        /* Up to 32 ports' registers; some HBAs (ICH9) map fewer. */
        sc->ah_maplen = bar->pb_size < AHCI_PORT(AHCI_NPORTS) ?
            (size_t)bar->pb_size : AHCI_PORT(AHCI_NPORTS);
        sc->ah_regs = pci_map_bar(pd, AHCI_BAR, 0, sc->ah_maplen);
        if (sc->ah_regs == NULL) {
                printf("ahci: cannot map its registers\n");
                goto fail;
        }
        pci_enable(pd, 0);

        /* Reset the HBA, then enable AHCI with interrupts off. */
        ah_write(sc, AHCI_GHC, AHCI_GHC_AE);
        ah_write(sc, AHCI_GHC, AHCI_GHC_AE | AHCI_GHC_HR);
        end = gethrtime() + 1000000000ull;
        while ((ah_read(sc, AHCI_GHC) & AHCI_GHC_HR) != 0)
                if (gethrtime() > end) {
                        printf("ahci: does not come out of reset\n");
                        goto fail;
                }
        ah_write(sc, AHCI_GHC, AHCI_GHC_AE);
        sc->ah_cap = ah_read(sc, AHCI_CAP);
        sc->ah_pi = ah_read(sc, AHCI_PI);

        if (pci_msix_count(pd) > 0)
                ih = pci_msix_establish(pd, 0, 0, ahci_intr, sc, "ahci");
        else
                ih = pci_msi_establish(pd, 0, ahci_intr, sc, "ahci");
        if (ih == NULL) {
                printf("ahci %u:%02u.%u: no MSI\n", pd->pd_bus, pd->pd_dev,
                    pd->pd_fn);
                goto fail;
        }
        printf("ahci %u:%02u.%u: AHCI %u.%u, %u ports, %u slots%s\n",
            pd->pd_bus, pd->pd_dev, pd->pd_fn, ah_read(sc, AHCI_VS) >> 16,
            (ah_read(sc, AHCI_VS) >> 8) & 0xff, AHCI_CAP_NP(sc->ah_cap),
            AHCI_CAP_NCS(sc->ah_cap),
            (sc->ah_cap & AHCI_CAP_SNCQ) != 0 ? ", NCQ" : "");
        for (unsigned int p = 0; p < AHCI_NPORTS; p++)
                if ((sc->ah_pi & (1u << p)) != 0 &&
                    AHCI_PORT(p + 1) <= sc->ah_maplen)
                        ahci_port_attach(sc, p);
        ah_write(sc, AHCI_IS, 0xffffffff);
        ah_write(sc, AHCI_GHC, AHCI_GHC_AE | AHCI_GHC_IE);
        pd->pd_softc = sc;
        return 0;
fail:
        kmem_free(sc, sizeof(*sc));
        return -1;
}

const struct pci_driver ahci_pci_driver = {
        "ahci", ahci_match, ahci_attach, NULL
};
