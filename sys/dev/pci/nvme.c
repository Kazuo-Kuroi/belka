/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-25
 * SPDX-License-Identifier: MIT
 */

/*
 * NVM Express controllers (dev/pci/nvmereg.h), written from the base
 * specification. Each namespace with blocks is a block device, nvdN.
 *
 * At attach the controller is reset and enabled with an admin queue
 * pair, through which (polled) it is identified, asked for I/O queue
 * pairs, and given them. Then the namespaces are identified and
 * registered.
 *
 * There is an I/O queue pair for each processor, as many as the
 * controller grants and its MSI-X vectors allow (NVME_MAXQ at most),
 * each pair's completions on a vector of its own, on its processor
 * (pci_msix_establish_on). A request goes to the queue of the processor
 * it starts on, so that processors do not contend for one queue, and
 * its completion is handled where it was sent. Each queue is NVME_QD
 * entries deep. A request takes one of its command identifiers (at most
 * NVME_QD - 1 are out, so the submission queue never overflows), fills
 * the next submission entry, rings the doorbell and sleeps on its
 * semaphore; the completion queue's handler (in its vector's interrupt
 * thread) records each completion's status and wakes its request. Data is described by PRPs: the first
 * page by PRP1, a second by PRP2, or more by a list in PRP2, each
 * command identifier having room for one. Pages are 4 KB (CC.MPS 0).
 *
 * A request not done in blkdev_timeout ticks is timed out (a callout),
 * and its requester resets the controller: disabled, every request in
 * flight failed, then enabled again with fresh queues (nvme_reset). A
 * controller that does not come back is dead, and fails everything. At
 * shutdown (uadmin) the controller is told, and waited for.
 *
 * Locks: nv_resetlock (an mrlock) is held shared while a request is
 * submitted, and exclusive by a reset, so that nothing is submitted to
 * queues being made again. Each queue's q_sqlock (a spin lock) covers
 * its submission queue's tail and free command identifiers; its
 * q_cqlock (a spin lock) its completion queue's head and phase and its
 * requests' states, which the handler, the timeout callout and a reset
 * change under it. No spin lock is held with another.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/blkdev.h>
#include <sys/intr.h>
#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/kthread.h>
#include <sys/smp.h>
#include <sys/spinlock.h>
#include <sys/synch.h>
#include <sys/systm.h>
#include <sys/time.h>

#include <machine/atomic.h>
#include <machine/param.h>
#include <machine/vmparam.h>

#include <vm/hat.h>
#include <vm/page.h>

#include "dev/pci/nvmereg.h"
#include "dev/pci/pcivar.h"

#define NVME_AQD        16              /* admin queue entries */
#define NVME_QD         64              /* I/O queue entries */
#define NVME_MAXIO      (64 * 1024)
#define NVME_PRPMAX     32              /* list entries per command */
#define NVME_MAXNS      4               /* namespaces taken */
#define NVME_MAXQ       16              /* I/O queue pairs, at most */
#define NVME_REGSIZE    0x2000

/* A request's state, under nv_cqlock. */
#define NR_IDLE         0
#define NR_PENDING      1               /* with the controller */
#define NR_DONE         2               /* its completion came */
#define NR_TIMEDOUT     3               /* its callout came first */
#define NR_FAILED       4               /* a reset took it away */

struct nvme_softc;
struct nvme_queue;

struct nvme_req {
        struct nvme_queue *nr_q;
        struct sema     nr_done;
        int             nr_state;
        uint16_t        nr_status;
        uint64_t        *nr_prpl;       /* NVME_PRPMAX entries */
        paddr_t         nr_prplpa;
};

struct nvme_ns {
        struct blkdev   ns_bd;
        struct nvme_softc *ns_sc;
        uint32_t        ns_id;
};

/* An I/O queue pair: its id (from 1), MSI-X entry and processor. */
struct nvme_queue {
        struct nvme_softc *q_sc;
        unsigned int    q_id;
        unsigned int    q_iv;
        unsigned int    q_cpu;
        struct spinlock q_sqlock;
        volatile struct nvme_sqe *q_sq;
        paddr_t         q_sqpa;
        unsigned int    q_sqt;
        uint16_t        q_free[NVME_QD];
        unsigned int    q_nfree;
        struct sema     q_slots;
        struct spinlock q_cqlock;
        volatile struct nvme_cqe *q_cq;
        paddr_t         q_cqpa;
        unsigned int    q_cqh, q_phase;
        struct nvme_req q_req[NVME_QD];
};

struct nvme_softc {
        struct pci_dev  *nv_pd;
        volatile uint8_t *nv_regs;
        uint64_t        nv_cap;
        uint32_t        nv_dstrd;
        int             nv_vwc;         /* a volatile write cache */
        uint32_t        nv_rtd3e;       /* shutdown latency, us (0: ?) */
        size_t          nv_maxio;
        uint8_t         *nv_id;         /* a page for identify data */
        paddr_t         nv_idpa;

        /* The admin queue pair, polled (attach, reset). */
        volatile struct nvme_sqe *nv_asq;
        volatile struct nvme_cqe *nv_acq;
        paddr_t         nv_asqpa, nv_acqpa;
        unsigned int    nv_asqt, nv_acqh, nv_aphase;

        /* The I/O queue pairs. */
        struct mrlock   nv_resetlock;
        unsigned int    nv_resets;      /* made so far; under the lock */
        int             nv_dead;
        struct nvme_queue *nv_q[NVME_MAXQ];
        unsigned int    nv_nq;
        uint8_t         nv_cpuq[MAXCPUS];       /* each processor's queue */

        struct nvme_ns  nv_ns[NVME_MAXNS];
};

static int nvme_read(struct blkdev *, uint64_t, void *, size_t);
static int nvme_write(struct blkdev *, uint64_t, const void *, size_t);
static int nvme_flush(struct blkdev *);

static const struct blkdev_ops nvme_ops = {
        nvme_read, nvme_write, nvme_flush
};

static uint32_t
nv_read(struct nvme_softc *sc, uint32_t reg)
{
        return *(volatile uint32_t *)(volatile void *)(sc->nv_regs + reg);
}

static void
nv_write(struct nvme_softc *sc, uint32_t reg, uint32_t v)
{
        *(volatile uint32_t *)(volatile void *)(sc->nv_regs + reg) = v;
}

static void
nv_write64(struct nvme_softc *sc, uint32_t reg, uint64_t v)
{
        nv_write(sc, reg, (uint32_t)v);
        nv_write(sc, reg + 4, (uint32_t)(v >> 32));
}

/* A zeroed page, the device's for good, its physical address in *pa. */
static void *
nv_page(struct nvme_softc *sc, paddr_t *pa)
{
        struct page *pg = page_alloc(0, PA_ZERO);
        void *va;

        if (pg == NULL)
                panic("nvme: out of memory");
        va = page_to_kva(pg);
        *pa = kva_to_phys(va);
        if (pci_dma_load(sc->nv_pd, *pa, PAGESIZE) != 0)
                panic("nvme: cannot give a page to the device");
        return va;
}

/* Wait until CSTS.RDY is rdy, as long as CAP.TO allows; 0, or -1. */
static int
nv_waitrdy(struct nvme_softc *sc, uint32_t rdy)
{
        uint64_t ms = 500 * ((uint64_t)NVME_CAP_TO(sc->nv_cap) + 1);
        uint64_t end = gethrtime() + ms * 1000000;

        while ((nv_read(sc, NVME_CSTS) & NVME_CSTS_RDY) != rdy) {
                if ((nv_read(sc, NVME_CSTS) & NVME_CSTS_CFS) != 0 ||
                    gethrtime() > end)
                        return -1;
        }
        return 0;
}

/* One admin command, polled; its status (0: success), or -1. */
static int
nv_admin(struct nvme_softc *sc, struct nvme_sqe *sqe, uint32_t *dw0)
{
        uint64_t end = gethrtime() + 5000000000ull;
        volatile struct nvme_cqe *cqe;
        uint16_t status;

        sqe->sqe_cid = (uint16_t)sc->nv_asqt;
        memcpy((void *)(uintptr_t)&sc->nv_asq[sc->nv_asqt], sqe, sizeof(*sqe));
        sc->nv_asqt = (sc->nv_asqt + 1) % NVME_AQD;
        membar_producer();
        nv_write(sc, NVME_SQTDBL(0, sc->nv_dstrd), sc->nv_asqt);
        cqe = &sc->nv_acq[sc->nv_acqh];
        while (NVME_CQE_PHASE(cqe->cqe_status) != sc->nv_aphase)
                if (gethrtime() > end)
                        return -1;
        membar_consumer();
        status = cqe->cqe_status;
        if (dw0 != NULL)
                *dw0 = cqe->cqe_dw0;
        if (++sc->nv_acqh == NVME_AQD) {
                sc->nv_acqh = 0;
                sc->nv_aphase ^= 1;
        }
        nv_write(sc, NVME_CQHDBL(0, sc->nv_dstrd), sc->nv_acqh);
        return NVME_CQE_STATUS(status);
}

/* Disable the controller, then enable it with empty admin queues. */
static int
nv_enable(struct nvme_softc *sc)
{
        nv_write(sc, NVME_CC, 0);
        if (nv_waitrdy(sc, 0) != 0) {
                printf("nvme: does not stop\n");
                return -1;
        }
        memset((void *)(uintptr_t)sc->nv_asq, 0, PAGESIZE);
        memset((void *)(uintptr_t)sc->nv_acq, 0, PAGESIZE);
        sc->nv_asqt = sc->nv_acqh = 0;
        sc->nv_aphase = 1;
        nv_write(sc, NVME_AQA, (NVME_AQD - 1) << 16 | (NVME_AQD - 1));
        nv_write64(sc, NVME_ASQ, sc->nv_asqpa);
        nv_write64(sc, NVME_ACQ, sc->nv_acqpa);
        nv_write(sc, NVME_INTMS, 0xffffffff);
        nv_write(sc, NVME_CC, NVME_CC_EN | NVME_CC_CSS_NVM | NVME_CC_MPS(0) |
            NVME_CC_IOSQES(6) | NVME_CC_IOCQES(4));
        if (nv_waitrdy(sc, NVME_CSTS_RDY) != 0) {
                printf("nvme: does not become ready\n");
                return -1;
        }
        return 0;
}

/*
 * How many I/O queue pairs the controller gives, asked for nv_nq of
 * each: nv_nq lowered to that. 0, or -1.
 */
static int
nv_nqueues(struct nvme_softc *sc)
{
        struct nvme_sqe sqe;
        uint32_t dw0 = 0, nsq, ncq;

        memset(&sqe, 0, sizeof(sqe));
        sqe.sqe_opc = NVME_ADM_SET_FEATURES;
        sqe.sqe_cdw10 = NVME_FEAT_NQUEUES;
        sqe.sqe_cdw11 = (sc->nv_nq - 1) << 16 | (sc->nv_nq - 1);
        if (nv_admin(sc, &sqe, &dw0) != 0)
                return -1;
        nsq = (dw0 & 0xffff) + 1;
        ncq = (dw0 >> 16) + 1;
        if (nsq < sc->nv_nq)
                sc->nv_nq = nsq;
        if (ncq < sc->nv_nq)
                sc->nv_nq = ncq;
        return 0;
}

/* The I/O queue pairs, empty, each on its vector; 0, or -1. */
static int
nv_mkqueues(struct nvme_softc *sc)
{
        struct nvme_sqe sqe;
        unsigned int want = sc->nv_nq;

        if (nv_nqueues(sc) != 0 || sc->nv_nq != want)
                return -1;              /* fewer now than at attach */
        for (unsigned int i = 0; i < sc->nv_nq; i++) {
                struct nvme_queue *q = sc->nv_q[i];

                memset((void *)(uintptr_t)q->q_sq, 0, PAGESIZE);
                memset((void *)(uintptr_t)q->q_cq, 0, PAGESIZE);
                q->q_sqt = q->q_cqh = 0;
                q->q_phase = 1;
                memset(&sqe, 0, sizeof(sqe));
                sqe.sqe_opc = NVME_ADM_CREATE_CQ;
                sqe.sqe_prp1 = q->q_cqpa;
                sqe.sqe_cdw10 = (uint32_t)(NVME_QD - 1) << 16 | q->q_id;
                sqe.sqe_cdw11 = q->q_iv << 16 | NVME_CQ_IEN | NVME_QUEUE_PC;
                if (nv_admin(sc, &sqe, NULL) != 0)
                        return -1;
                memset(&sqe, 0, sizeof(sqe));
                sqe.sqe_opc = NVME_ADM_CREATE_SQ;
                sqe.sqe_prp1 = q->q_sqpa;
                sqe.sqe_cdw10 = (uint32_t)(NVME_QD - 1) << 16 | q->q_id;
                /* Its completions: the queue of the same number. */
                sqe.sqe_cdw11 = q->q_id << 16 | NVME_QUEUE_PC;
                if (nv_admin(sc, &sqe, NULL) != 0)
                        return -1;
        }
        nv_write(sc, NVME_INTMC, 0xffffffff);
        return 0;
}

/* An I/O completion queue's interrupt. */
static int
nvme_intr(void *arg)
{
        struct nvme_queue *q = arg;
        struct nvme_softc *sc = q->q_sc;
        int s = spin_lock(&q->q_cqlock), n = 0;

        for (;;) {
                volatile struct nvme_cqe *cqe = &q->q_cq[q->q_cqh];
                uint16_t status = cqe->cqe_status;
                struct nvme_req *r;
                uint16_t cid;

                if (NVME_CQE_PHASE(status) != q->q_phase)
                        break;
                membar_consumer();
                cid = cqe->cqe_cid;
                if (++q->q_cqh == NVME_QD) {
                        q->q_cqh = 0;
                        q->q_phase ^= 1;
                }
                n++;
                if (cid >= NVME_QD)
                        continue;
                r = &q->q_req[cid];
                if (r->nr_state != NR_PENDING || blkdev_lose_one())
                        continue;
                r->nr_status = NVME_CQE_STATUS(status);
                r->nr_state = NR_DONE;
                vsema(&r->nr_done);
        }
        if (n > 0)
                nv_write(sc, NVME_CQHDBL(q->q_id, sc->nv_dstrd), q->q_cqh);
        spin_unlock(&q->q_cqlock, s);
        return n > 0;
}

/* A request's callout: blkdev_timeout ticks and no completion. */
static void
nvme_timeout(void *arg)
{
        struct nvme_req *r = arg;
        struct nvme_queue *q = r->nr_q;
        int s = spin_lock(&q->q_cqlock);

        if (r->nr_state == NR_PENDING) {
                r->nr_state = NR_TIMEDOUT;
                vsema(&r->nr_done);
        }
        spin_unlock(&q->q_cqlock, s);
}

/*
 * Reset the controller, unless another reset has come since resets (a
 * request's own count when it was sent): every request in flight
 * fails, and the queues are made again. A controller that does not
 * come back is dead.
 */
static void
nvme_reset(struct nvme_softc *sc, unsigned int resets)
{
        int s;

        mrupdate(&sc->nv_resetlock);
        if (sc->nv_resets != resets || sc->nv_dead) {
                mrunlock(&sc->nv_resetlock);
                return;
        }
        printf("nvme %u:%02u.%u: a command timed out; resetting\n",
            sc->nv_pd->pd_bus, sc->nv_pd->pd_dev, sc->nv_pd->pd_fn);
        nv_write(sc, NVME_CC, 0);
        (void)nv_waitrdy(sc, 0);
        /* Nothing more comes from it now: fail what it had. */
        for (unsigned int k = 0; k < sc->nv_nq; k++) {
                struct nvme_queue *q = sc->nv_q[k];

                s = spin_lock(&q->q_cqlock);
                for (int i = 0; i < NVME_QD; i++) {
                        struct nvme_req *r = &q->q_req[i];

                        if (r->nr_state == NR_PENDING) {
                                r->nr_state = NR_FAILED;
                                vsema(&r->nr_done);
                        }
                }
                spin_unlock(&q->q_cqlock, s);
        }
        if (nv_enable(sc) != 0 || nv_mkqueues(sc) != 0) {
                printf("nvme %u:%02u.%u: does not come back; given up\n",
                    sc->nv_pd->pd_bus, sc->nv_pd->pd_dev, sc->nv_pd->pd_fn);
                sc->nv_dead = 1;
        }
        sc->nv_resets++;
        mrunlock(&sc->nv_resetlock);
}

/*
 * The pages of len bytes at buf, in turn: fn(sc, pa, bytes) for each,
 * stopping at the first that fails (its error, or 0).
 */
static int
nvme_pages(struct nvme_softc *sc, const void *buf, size_t len,
    int (*fn)(struct nvme_softc *, paddr_t, size_t, void *), void *arg)
{
        uintptr_t va = (uintptr_t)buf;

        while (len > 0) {
                size_t chunk = PAGESIZE - (va & PAGEOFFSET);
                paddr_t pa;
                int error;

                if (chunk > len)
                        chunk = len;
                if (hat_kextract(va, &pa) != 0)
                        panic("nvme: buffer %p is not mapped", (void *)va);
                if ((error = fn(sc, pa, chunk, arg)) != 0)
                        return error;
                va += chunk;
                len -= chunk;
        }
        return 0;
}

struct nvme_prpstate {
        struct nvme_req *ps_r;
        uint64_t        *ps_prp1, *ps_prp2;
        size_t          ps_n;           /* pages so far */
        size_t          ps_total;       /* pages in all */
};

/* One page of a transfer: the device's, and in PRP1, PRP2 or the list. */
static int
nvme_prp1(struct nvme_softc *sc, paddr_t pa, size_t chunk, void *arg)
{
        struct nvme_prpstate *ps = arg;

        if (pci_dma_load(sc->nv_pd, pa, chunk) != 0)
                return ENOMEM;
        if (ps->ps_n == 0)
                *ps->ps_prp1 = pa;
        else if (ps->ps_total == 2)
                *ps->ps_prp2 = pa;
        else
                ps->ps_r->nr_prpl[ps->ps_n - 1] = pa;
        ps->ps_n++;
        return 0;
}

static int
nvme_unload1(struct nvme_softc *sc, paddr_t pa, size_t chunk, void *arg)
{
        size_t *left = arg;

        if (*left == 0)
                return 1;               /* stop: no more were loaded */
        pci_dma_unload(sc->nv_pd, pa, chunk);
        (*left)--;
        return 0;
}

/* The pages of a transfer taken back: the first n of them. */
static void
nvme_unprp(struct nvme_softc *sc, const void *buf, size_t len, size_t n)
{
        (void)nvme_pages(sc, buf, len, nvme_unload1, &n);
}

/*
 * PRP1 and PRP2 for len bytes at buf, with r's list if need be, each
 * page loaded for the device: 0, or ENOMEM with none left loaded.
 */
static int
nvme_prp(struct nvme_softc *sc, struct nvme_req *r, const void *buf,
    size_t len, uint64_t *prp1, uint64_t *prp2)
{
        uintptr_t va = (uintptr_t)buf;
        size_t first = PAGESIZE - (va & PAGEOFFSET);
        struct nvme_prpstate ps = { r, prp1, prp2, 0, 1 };

        if (len > first)
                ps.ps_total += (len - first + PAGESIZE - 1) / PAGESIZE;
        *prp1 = *prp2 = 0;
        if (nvme_pages(sc, buf, len, nvme_prp1, &ps) != 0) {
                nvme_unprp(sc, buf, len, ps.ps_n);
                return ENOMEM;
        }
        if (ps.ps_total > 2)
                *prp2 = r->nr_prplpa;
        return 0;
}

/* One I/O command on namespace ns, waited for; 0 or an errno value. */
static int
nvme_io(struct nvme_ns *ns, uint8_t opc, uint64_t lba, const void *buf,
    size_t nblk)
{
        struct nvme_softc *sc = ns->ns_sc;
        /* This processor's queue (it may move on; the queue serves). */
        struct nvme_queue *q = sc->nv_q[sc->nv_cpuq[cpu_number()]];
        struct nvme_sqe sqe;
        struct nvme_req *r;
        unsigned int resets;
        uint16_t cid, status;
        int s, state, error;
        toid_t toid;

        memset(&sqe, 0, sizeof(sqe));
        sqe.sqe_opc = opc;
        sqe.sqe_nsid = ns->ns_id;
        psema(&q->q_slots);
        s = spin_lock(&q->q_sqlock);
        cid = q->q_free[--q->q_nfree];
        spin_unlock(&q->q_sqlock, s);
        r = &q->q_req[cid];
        if (buf != NULL) {
                if (nvme_prp(sc, r, buf, nblk * ns->ns_bd.bd_secsize,
                    &sqe.sqe_prp1, &sqe.sqe_prp2) != 0) {
                        error = ENOMEM;
                        buf = NULL;     /* nothing to take back */
                        goto out;
                }
                sqe.sqe_cdw10 = (uint32_t)lba;
                sqe.sqe_cdw11 = (uint32_t)(lba >> 32);
                sqe.sqe_cdw12 = (uint32_t)(nblk - 1);
        }
        sqe.sqe_cid = cid;

        mraccess(&sc->nv_resetlock);
        resets = sc->nv_resets;
        if (sc->nv_dead) {
                mrunlock(&sc->nv_resetlock);
                error = EIO;
                goto out;
        }
        s = spin_lock(&q->q_cqlock);
        r->nr_state = NR_PENDING;
        r->nr_status = 0xffff;
        spin_unlock(&q->q_cqlock, s);
        toid = timeout(nvme_timeout, r, blkdev_timeout);
        s = spin_lock(&q->q_sqlock);
        memcpy((void *)(uintptr_t)&q->q_sq[q->q_sqt], &sqe, sizeof(sqe));
        q->q_sqt = (q->q_sqt + 1) % NVME_QD;
        membar_producer();
        nv_write(sc, NVME_SQTDBL(q->q_id, sc->nv_dstrd), q->q_sqt);
        spin_unlock(&q->q_sqlock, s);
        mrunlock(&sc->nv_resetlock);

        psema(&r->nr_done);
        (void)untimeout(toid);
        s = spin_lock(&q->q_cqlock);
        state = r->nr_state;
        status = r->nr_status;
        r->nr_state = NR_IDLE;
        spin_unlock(&q->q_cqlock, s);
        if (state == NR_TIMEDOUT)
                nvme_reset(sc, resets);
        /* The controller is done with it, or was reset. */
        if (buf != NULL)
                nvme_unprp(sc, buf, nblk * ns->ns_bd.bd_secsize, SIZE_MAX);
        error = state == NR_DONE && status == 0 ? 0 :
            state == NR_TIMEDOUT ? ETIMEDOUT : EIO;
out:
        s = spin_lock(&q->q_sqlock);
        q->q_free[q->q_nfree++] = cid;
        spin_unlock(&q->q_sqlock, s);
        vsema(&q->q_slots);
        return error;
}

static int
nvme_read(struct blkdev *bd, uint64_t lba, void *buf, size_t nblk)
{
        return nvme_io(bd->bd_softc, NVME_CMD_READ, lba, buf, nblk);
}

static int
nvme_write(struct blkdev *bd, uint64_t lba, const void *buf, size_t nblk)
{
        return nvme_io(bd->bd_softc, NVME_CMD_WRITE, lba, buf, nblk);
}

static int
nvme_flush(struct blkdev *bd)
{
        struct nvme_ns *ns = bd->bd_softc;

        if (!ns->ns_sc->nv_vwc)
                return 0;
        return nvme_io(ns, NVME_CMD_FLUSH, 0, NULL, 0);
}

/*
 * At shutdown (uadmin, after the file systems are written back): a
 * normal shutdown, waited for as long as the controller says it takes
 * (RTD3E), at least a second and at most ten.
 */
static void
nvme_shutdown(void *arg)
{
        struct nvme_softc *sc = arg;
        uint64_t us = sc->nv_rtd3e, end;

        if (sc->nv_dead)
                return;
        if (us < 1000000)
                us = 1000000;
        if (us > 10000000)
                us = 10000000;
        mrupdate(&sc->nv_resetlock);
        nv_write(sc, NVME_CC, (nv_read(sc, NVME_CC) & ~NVME_CC_SHN_MASK) |
            NVME_CC_SHN_NORMAL);
        end = gethrtime() + us * 1000;
        while ((nv_read(sc, NVME_CSTS) & NVME_CSTS_SHST_MASK) !=
            NVME_CSTS_SHST_DONE) {
                if (gethrtime() > end) {
                        printf("nvme %u:%02u.%u: shutdown not complete\n",
                            sc->nv_pd->pd_bus, sc->nv_pd->pd_dev,
                            sc->nv_pd->pd_fn);
                        break;
                }
        }
        if ((nv_read(sc, NVME_CSTS) & NVME_CSTS_SHST_MASK) ==
            NVME_CSTS_SHST_DONE)
                printf("nvme %u:%02u.%u: shut down\n", sc->nv_pd->pd_bus,
                    sc->nv_pd->pd_dev, sc->nv_pd->pd_fn);
        sc->nv_dead = 1;                /* no more commands */
        mrunlock(&sc->nv_resetlock);
}

/* Identify (cns, nsid) into the identify page; it, or NULL. */
static uint8_t *
nv_identify(struct nvme_softc *sc, uint32_t cns, uint32_t nsid)
{
        struct nvme_sqe sqe;

        memset(&sqe, 0, sizeof(sqe));
        sqe.sqe_opc = NVME_ADM_IDENTIFY;
        sqe.sqe_nsid = nsid;
        sqe.sqe_prp1 = sc->nv_idpa;
        sqe.sqe_cdw10 = cns;
        if (nv_admin(sc, &sqe, NULL) != 0)
                return NULL;
        return sc->nv_id;
}

/* Trailing blanks off an identify string of len bytes, into out. */
static void
nv_string(char *out, const uint8_t *in, size_t len)
{
        while (len > 0 && (in[len - 1] == ' ' || in[len - 1] == '\0'))
                len--;
        memcpy(out, in, len);
        out[len] = '\0';
}

/*
 * I/O queue pair i (id i + 1): its memory, requests and PRP lists, and
 * its completions on MSI-X entry iv, on processor i if it can be.
 * NULL if the vector cannot be had.
 */
static struct nvme_queue *
nv_queue(struct nvme_softc *sc, unsigned int i, unsigned int iv)
{
        struct nvme_queue *q = kmem_zalloc(sizeof(*q), KM_SLEEP);
        uint8_t *lists = NULL;
        paddr_t lpa = 0;
        void *ih;

        q->q_sc = sc;
        q->q_id = i + 1;
        q->q_iv = iv;
        q->q_sq = nv_page(sc, &q->q_sqpa);
        q->q_cq = nv_page(sc, &q->q_cqpa);
        spinlock_init(&q->q_sqlock, "nvmesq");
        spinlock_init(&q->q_cqlock, "nvmecq");
        sema_init(&q->q_slots, NVME_QD - 1, "nvme");
        for (int k = 0; k < NVME_QD; k++) {
                struct nvme_req *r = &q->q_req[k];
                size_t off = (size_t)k * NVME_PRPMAX * sizeof(uint64_t) %
                    PAGESIZE;

                if (off == 0)
                        lists = nv_page(sc, &lpa);
                r->nr_q = q;
                r->nr_prpl = (uint64_t *)(void *)(lists + off);
                r->nr_prplpa = lpa + off;
                sema_init(&r->nr_done, 0, "nvmeio");
                if (k < NVME_QD - 1)
                        q->q_free[q->q_nfree++] = (uint16_t)k;
        }
        /* Set up first: a queue may only be given a vector enabled. */
        if ((ih = pci_msix_establish_on(sc->nv_pd, (int)iv, 0,
            (int)(i % ncpus), nvme_intr, q, "nvme")) == NULL)
                return NULL;            /* its memory kept; rare */
        q->q_cpu = intr_cpu(ih);
        return q;
}

static int
nvme_match(const struct pci_dev *pd)
{
        return pd->pd_class == NVME_PCI_CLASS &&
            pd->pd_subclass == NVME_PCI_SUBCLASS &&
            pd->pd_progif == NVME_PCI_PROGIF;
}

static int
nvme_attach(struct pci_dev *pd)
{
        struct nvme_softc *sc;
        uint32_t nn;
        uint8_t *idc;
        char model[41], serial[21];
        int nns = 0;

        if (pd->pd_bar[0].pb_addr == 0 || pd->pd_bar[0].pb_io ||
            pci_msix_count(pd) == 0) {
                printf("nvme %u:%02u.%u: no registers or no MSI-X\n",
                    pd->pd_bus, pd->pd_dev, pd->pd_fn);
                return -1;
        }
        sc = kmem_zalloc(sizeof(*sc), KM_SLEEP);
        sc->nv_pd = pd;
        sc->nv_regs = pci_map_bar(pd, 0, 0, NVME_REGSIZE);
        if (sc->nv_regs == NULL)
                goto fail;
        pci_enable(pd, 0);
        sc->nv_cap = nv_read(sc, NVME_CAP) |
            (uint64_t)nv_read(sc, NVME_CAP + 4) << 32;
        sc->nv_dstrd = NVME_CAP_DSTRD(sc->nv_cap);
        if (NVME_CAP_MPSMIN(sc->nv_cap) != 0 ||
            NVME_CAP_MQES(sc->nv_cap) < NVME_QD ||
            NVME_DOORBELL + 4 * (4u << sc->nv_dstrd) > NVME_REGSIZE) {
                printf("nvme: unsupported controller (CAP %#jx)\n",
                    (uintmax_t)sc->nv_cap);
                goto fail;
        }

        /* The admin queues' memory, kept across resets. */
        sc->nv_asq = nv_page(sc, &sc->nv_asqpa);
        sc->nv_acq = nv_page(sc, &sc->nv_acqpa);
        sc->nv_id = nv_page(sc, &sc->nv_idpa);
        mrinit(&sc->nv_resetlock, "nvmereset");

        if (nv_enable(sc) != 0)
                goto fail;
        if ((idc = nv_identify(sc, NVME_CNS_CONTROLLER, 0)) == NULL) {
                printf("nvme: cannot identify the controller\n");
                goto fail;
        }
        nv_string(model, idc + NVME_IDC_MN, 40);
        nv_string(serial, idc + NVME_IDC_SN, 20);
        memcpy(&nn, idc + NVME_IDC_NN, sizeof(nn));
        memcpy(&sc->nv_rtd3e, idc + NVME_IDC_RTD3E, sizeof(sc->nv_rtd3e));
        sc->nv_vwc = (idc[NVME_IDC_VWC] & 1) != 0;
        sc->nv_maxio = NVME_MAXIO;
        if (idc[NVME_IDC_MDTS] != 0 && idc[NVME_IDC_MDTS] < 16 &&
            ((size_t)PAGESIZE << idc[NVME_IDC_MDTS]) < sc->nv_maxio)
                sc->nv_maxio = (size_t)PAGESIZE << idc[NVME_IDC_MDTS];

        /*
         * A queue pair for each processor, as far as there are vectors:
         * entry 0 is the admin queue's (polled), the rest one a queue;
         * with one vector in all, one queue shares it. The controller
         * may grant fewer; each processor then uses the queue on it, or
         * one by turns.
         */
        {
                int nvec = pci_msix_count(pd);
                unsigned int avail = nvec > 1 ? (unsigned int)nvec - 1 : 1;

                sc->nv_nq = ncpus < avail ? ncpus : avail;
                if (sc->nv_nq > NVME_MAXQ)
                        sc->nv_nq = NVME_MAXQ;
                if (nv_nqueues(sc) != 0) {
                        printf("nvme: cannot ask for I/O queues\n");
                        goto fail;
                }
                for (unsigned int i = 0; i < sc->nv_nq; i++) {
                        if ((sc->nv_q[i] = nv_queue(sc, i, nvec > 1 ?
                            i + 1 : 0)) == NULL) {
                                sc->nv_nq = i;
                                break;
                        }
                }
                if (sc->nv_nq == 0 || nv_mkqueues(sc) != 0) {
                        printf("nvme: cannot make its I/O queues\n");
                        goto fail;
                }
                for (unsigned int c = 0; c < ncpus && c < MAXCPUS; c++) {
                        sc->nv_cpuq[c] = (uint8_t)(c % sc->nv_nq);
                        for (unsigned int i = 0; i < sc->nv_nq; i++)
                                if (sc->nv_q[i]->q_cpu == c)
                                        sc->nv_cpuq[c] = (uint8_t)i;
                }
        }
        printf("nvme %u:%02u.%u: %s, serial %s, %u namespace%s, %u I/O "
            "queue%s%s\n", pd->pd_bus, pd->pd_dev, pd->pd_fn, model, serial,
            nn, nn == 1 ? "" : "s", sc->nv_nq, sc->nv_nq == 1 ? "" : "s",
            sc->nv_vwc ? ", write cache" : "");

        for (uint32_t id = 1; id <= nn && nns < NVME_MAXNS; id++) {
                struct nvme_ns *ns = &sc->nv_ns[nns];
                uint8_t *idn = nv_identify(sc, NVME_CNS_NAMESPACE, id);
                uint64_t nsze;
                uint32_t lbaf;

                if (idn == NULL)
                        continue;
                memcpy(&nsze, idn + NVME_IDN_NSZE, sizeof(nsze));
                memcpy(&lbaf, idn + NVME_IDN_LBAF +
                    4 * (idn[NVME_IDN_FLBAS] & 0xf), sizeof(lbaf));
                if (nsze == 0 || NVME_LBAF_LBADS(lbaf) < 9 ||
                    NVME_LBAF_LBADS(lbaf) > 12)
                        continue;
                ns->ns_sc = sc;
                ns->ns_id = id;
                ns->ns_bd.bd_secsize = 1u << NVME_LBAF_LBADS(lbaf);
                ns->ns_bd.bd_nsectors = nsze;
                ns->ns_bd.bd_maxio = sc->nv_maxio;
                ns->ns_bd.bd_ops = &nvme_ops;
                ns->ns_bd.bd_softc = ns;
                if (blkdev_register(&ns->ns_bd, "nvd") == 0)
                        nns++;
        }
        (void)shutdown_hook_establish(nvme_shutdown, sc);
        pd->pd_softc = sc;
        return 0;
fail:
        kmem_free(sc, sizeof(*sc));
        return -1;
}

const struct pci_driver nvme_pci_driver = {
        "nvme", nvme_match, nvme_attach, NULL
};

/*
 * For the IOMMU's self-test: IDENTIFY CONTROLLER into pa, which the
 * test may or may not have loaded for the device. The command's status
 * (0 if the controller could write it), or -1 if it did not answer.
 */
int nvme_selftest_identify(struct pci_dev *, paddr_t);

int
nvme_selftest_identify(struct pci_dev *pd, paddr_t pa)
{
        struct nvme_softc *sc = pd->pd_softc;
        struct nvme_sqe sqe;

        if (sc == NULL)
                return -1;
        memset(&sqe, 0, sizeof(sqe));
        sqe.sqe_opc = NVME_ADM_IDENTIFY;
        sqe.sqe_prp1 = pa;
        sqe.sqe_cdw10 = 1;                      /* the controller */
        return nv_admin(sc, &sqe, NULL);
}
