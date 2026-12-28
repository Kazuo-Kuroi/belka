/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-28
 * SPDX-License-Identifier: MIT
 */

/*
 * xHCI USB host controllers (dev/usb/xhcireg.h), written from the xHCI
 * specification, revision 1.2, and USB 2.0's chapter 9. For now: the
 * devices on the root ports, offered to the class drivers (a HID boot
 * keyboard, ukbd.c); no hubs.
 *
 * At attach the controller is taken from the firmware (the USB legacy
 * support capability's handoff), reset, and given its device context
 * array, scratchpad buffers, a command ring, and one event ring on
 * interrupter 0, by MSI-X or MSI. Then it runs, and each device
 * connected is brought up, at attach and then by a kernel thread per
 * controller (xhci_explore): the port
 * reset if it is USB 2, a slot enabled, the device addressed, its
 * descriptors read, its first configuration set, and each interface
 * offered to the class drivers. The thread runs again whenever a port
 * changes (a port status change event), and takes a device away when
 * it is disconnected: once no interrupt pipe's callback is running (a
 * device's count of them, ud_calls), the class drivers that asked
 * (usb_on_detach) are told, from that thread, so that they can let go
 * of what they made for it (its /dev/input nodes).
 *
 * Rings are one page of 256 TRBs, the last a link back to the first.
 * One command is out at a time (xh_cmdlock); its completion event wakes
 * it. A device's control transfers go one at a time on endpoint 0 (the
 * device's ud_lock); the status stage's event wakes the requester. An
 * interrupt IN pipe keeps a transfer queued for each of its buffers;
 * each event gives the data to the class driver and queues the
 * transfer again. A full-speed isochronous OUT stream keeps a number
 * of packets queued: as each completes, its class driver's fill
 * callback gives the packet's next data and it is queued again. Events
 * are taken by the interrupt's thread.
 *
 * Locks: xh_cmdlock and each device's ud_lock (mutexes) serialize
 * commands and control transfers; xh_lock (a spin lock) covers the
 * rings' enqueue side, the devices' table, and the waiters' results.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/param.h>
#include <sys/kthread.h>
#include <sys/spinlock.h>
#include <sys/synch.h>
#include <sys/systm.h>
#include <sys/time.h>

#include <machine/atomic.h>
#include <machine/bootinfo.h>
#include <machine/param.h>
#include <machine/vmparam.h>

#include <vm/hat.h>
#include <vm/page.h>

#include "dev/pci/pcivar.h"
#include "dev/usb/usbvar.h"
#include "dev/usb/xhcireg.h"

#define XHCI_RING_TRBS  (PAGESIZE / sizeof(struct xhci_trb))
#define XHCI_MAXSLOTS   32              /* devices taken */
#define XHCI_MAXPORTS   32
#define XHCI_MAXPIPES   4               /* interrupt pipes per device */
#define XHCI_MAXBULK    4               /* bulk endpoints per device */
#define XHCI_BULK_ORDER 4               /* a bulk buffer: 2^4 pages, 64 KB */
#define XHCI_ISO_ORDER  4               /* ring and packets in one 64 KB block */
#define XHCI_PIPEBUFS   4               /* transfers queued per pipe */
#define XHCI_PIPECOPY   64              /* bytes of a report given on */
#define XHCI_CMD_MS     1000
#define XHCI_XFER_MS    2000
#define XHCI_MAXCONFIG  1024            /* bytes of a configuration read */
#define XHCI_HUBPORTS   15              /* ports a hub's route can name */
#define XHCI_MAXDEPTH   5               /* hubs below the root, at most */

struct xhci_softc;

struct xhci_ring {
        volatile struct xhci_trb *r_trb;
        paddr_t         r_pa;
        unsigned int    r_enq;
        uint32_t        r_cycle;
};

struct xhci_pipe {
        struct usb_dev  *p_dev;
        unsigned int    p_dci;
        struct xhci_ring p_ring;
        uint8_t         *p_buf;         /* XHCI_PIPEBUFS of p_mps bytes */
        paddr_t         p_bufpa;
        uint16_t        p_mps;
        void            (*p_fn)(void *, const uint8_t *, size_t);
        void            *p_arg;
};

/*
 * A bulk endpoint: one transfer at a time, through a 64 KB buffer that
 * is one aligned block, so a transfer is one TRB (none crosses 64 KB)
 * and ends in exactly one event.
 */
struct usb_bulk {
        struct usb_dev  *b_dev;
        unsigned int    b_dci;
        unsigned int    b_sid;          /* its stream, or 0: none */
        uint8_t         b_ep;
        struct xhci_ring b_ring;
        uint64_t        *b_streams;     /* the stream context array */
        void            *b_user;        /* the transfer's caller's buffer */
        size_t          b_len;
        uint8_t         *b_buf;
        paddr_t         b_bufpa;
        struct mutex    b_lock;         /* one transfer */
        struct sema     b_done;
        int             b_waiting;
        uint32_t        b_code;
        uint32_t        b_residue;
        paddr_t         b_trbpa;        /* the transfer's TRB */
};

struct usb_iso {
        struct usb_dev *i_dev;
        struct xhci_ring i_ring;
        uint8_t         *i_buf;
        unsigned int    i_dci;
        uint16_t        i_mps;
        void            (*i_fill)(void *, uint8_t *, size_t);
        void            *i_arg;
        size_t          i_len;          /* a packet's bytes */
        int             i_in;           /* an IN endpoint's */
        unsigned int    i_depth;        /* packets queued */
        int             i_running;      /* xh_lock: */
        int             i_stopping;     /* no more fills */
        unsigned int    i_calls;        /* fills running */
        unsigned int    i_errors;       /* packets that failed */
        uint32_t        i_lastcode;
};

struct usb_dev {
        struct xhci_softc *ud_sc;
        unsigned int    ud_slot;
        unsigned int    ud_port;
        unsigned int    ud_speed;
        int             ud_gone;
        char            ud_name[16];
        uint16_t        ud_vendor, ud_product;
        uint8_t         *ud_out;        /* the device context */
        paddr_t         ud_outpa;
        uint8_t         *ud_in;         /* the input context */
        paddr_t         ud_inpa;
        struct xhci_ring ud_ep0;
        uint16_t        ud_mps0;
        struct mutex    ud_lock;        /* one control transfer */
        struct sema     ud_done;
        int             ud_waiting;
        uint32_t        ud_code;        /* the status stage's event */
        uint32_t        ud_residue;     /* the data stage's, if short */
        paddr_t         ud_datapa;      /* its data and status TRBs */
        paddr_t         ud_statuspa;
        uint8_t         *ud_xfer;       /* a page for control data */
        paddr_t         ud_xferpa;
        struct xhci_pipe ud_pipe[XHCI_MAXPIPES];
        unsigned int    ud_npipes;
        struct usb_bulk *ud_bulk[XHCI_MAXBULK];
        unsigned int    ud_nbulk;
        struct usb_iso  *ud_iso[2];     /* OUT, IN */
        struct usb_dev  *ud_parent;     /* its hub, or NULL: a root port */
        unsigned int    ud_rootport;    /* the root port it is under */
        unsigned int    ud_depth;       /* hubs between it and the root */
        uint32_t        ud_route;       /* the route string */
        unsigned int    ud_ttslot;      /* the high-speed hub with its TT */
        unsigned int    ud_ttport;
        unsigned int    ud_nports;      /* if a hub: its ports, else 0 */
        int             ud_usb3hub;
        unsigned int    ud_ttt;         /* its TT think time */
        struct usb_dev  *ud_child[XHCI_HUBPORTS + 1];
        unsigned int    ud_calls;       /* pipe callbacks running, xh_lock */
        struct {
                void    (*fn)(void *);
                void    *arg;
        } ud_ondetach[USB_MAXDETACH];   /* the explore thread's */
        unsigned int    ud_nondetach;
};

struct xhci_softc {
        struct pci_dev  *xh_pd;
        volatile uint8_t *xh_regs;
        volatile uint8_t *xh_op;
        volatile uint8_t *xh_rt;
        volatile uint8_t *xh_db;
        unsigned int    xh_unit;
        unsigned int    xh_maxslots;
        unsigned int    xh_maxports;
        size_t          xh_ctxsize;     /* 32 or 64 */
        unsigned int    xh_maxpsa;      /* HCCPARAMS1's MaxPSASize: 0, none */
        uint64_t        *xh_dcbaa;
        struct spinlock xh_lock;
        struct mutex    xh_cmdlock;
        struct xhci_ring xh_cmd;
        struct sema     xh_cmddone;
        int             xh_cmdwaiting;
        paddr_t         xh_cmdpa;
        uint32_t        xh_cmdcode;
        uint32_t        xh_cmdslot;
        volatile struct xhci_trb *xh_ev;
        paddr_t         xh_evpa;
        unsigned int    xh_evdeq;
        uint32_t        xh_evcycle;
        struct sema     xh_explore;     /* a port changed */
        volatile uint32_t xh_wanted;    /* and the thread is to look */
        struct usb_dev  *xh_dev[XHCI_MAXSLOTS + 1];
        struct usb_dev  *xh_port[XHCI_MAXPORTS + 1];
};

static unsigned int xhci_nunits;

static uint32_t
xr(volatile uint8_t *base, uint32_t reg)
{
        return *(volatile uint32_t *)(volatile void *)(base + reg);
}

static void
xw(volatile uint8_t *base, uint32_t reg, uint32_t v)
{
        *(volatile uint32_t *)(volatile void *)(base + reg) = v;
}

static void
xw64(volatile uint8_t *base, uint32_t reg, uint64_t v)
{
        xw(base, reg, (uint32_t)v);
        xw(base, reg + 4, (uint32_t)(v >> 32));
}

/*
 * A zeroed page below 4 GiB (any controller can reach it), the
 * controller's for good (nothing it was given is taken back).
 */
static void *
xhci_page(struct xhci_softc *sc, paddr_t *pa)
{
        struct page *pg = page_alloc(0, PA_ZERO | PA_DMA32);
        void *va;

        if (pg == NULL)
                panic("xhci: out of memory");
        va = page_to_kva(pg);
        *pa = kva_to_phys(va);
        if (pci_dma_load(sc->xh_pd, *pa, PAGESIZE) != 0)
                panic("xhci: cannot give a page to the controller");
        return va;
}

/* Wait until (reg & mask) == want, up to ms; 0, or -1. */
static int
xhci_wait(volatile uint8_t *base, uint32_t reg, uint32_t mask, uint32_t want,
    uint64_t ms)
{
        uint64_t end = gethrtime() + ms * 1000000;

        while ((xr(base, reg) & mask) != want)
                if (gethrtime() > end)
                        return -1;
        return 0;
}

/* A transfer or command ring: empty, its link back to the start. */
static void
xhci_ring_link(struct xhci_ring *r)
{
        r->r_enq = 0;
        r->r_cycle = 1;
        r->r_trb[XHCI_RING_TRBS - 1].trb_param = r->r_pa;
        r->r_trb[XHCI_RING_TRBS - 1].trb_control =
            XHCI_TRB_TYPE(XHCI_TRB_LINK) | XHCI_TRB_TC;
}

static void
xhci_ring_init(struct xhci_softc *sc, struct xhci_ring *r)
{
        r->r_trb = xhci_page(sc, &r->r_pa);
        xhci_ring_link(r);
}

/* Put a TRB on r (its cycle bit added last); its physical address. */
static paddr_t
xhci_ring_put(struct xhci_ring *r, uint64_t param, uint32_t status,
    uint32_t control)
{
        volatile struct xhci_trb *t = &r->r_trb[r->r_enq];
        paddr_t pa = r->r_pa + r->r_enq * sizeof(struct xhci_trb);

        t->trb_param = param;
        t->trb_status = status;
        membar_producer();
        t->trb_control = control | r->r_cycle;
        if (++r->r_enq == XHCI_RING_TRBS - 1) {
                volatile struct xhci_trb *l = &r->r_trb[r->r_enq];

                /* The link takes the producer's cycle, then it toggles. */
                l->trb_control = (l->trb_control & ~XHCI_TRB_CYCLE) |
                    r->r_cycle;
                r->r_enq = 0;
                r->r_cycle ^= 1;
        }
        return pa;
}

static void
xhci_doorbell(struct xhci_softc *sc, unsigned int slot, unsigned int target)
{
        membar_sync();
        xw(sc->xh_db, 4 * slot, target);
}

/*
 * A wait for sm, for ms milliseconds at most: 1 if it was given, 0 if
 * the time ran out. The timer's own wakeup never outlives the call, so
 * a 0 leaves at most the event's, if it came just too late, which the
 * caller takes back once it sees the event came.
 */
struct xhci_timer {
        struct sema     *t_sema;
        volatile int    t_fired;
};

static void
xhci_timer_fire(void *arg)
{
        struct xhci_timer *t = arg;

        t->t_fired = 1;
        vsema(t->t_sema);
}

static int
xhci_psema(struct sema *sm, uint64_t ms)
{
        struct xhci_timer t = { sm, 0 };
        toid_t id;

        if (cpsema(sm))
                return 1;
        id = timeout(xhci_timer_fire, &t, (long)(ms * HZ / 1000) + 1);
        psema(sm);
        if (untimeout(id) || !t.t_fired)
                return 1;               /* the event woke us */
        /* The timer ran: one wakeup was its; another, if any, the event's. */
        return cpsema(sm);
}

/*
 * One command, its status dword as given, waited for; its completion
 * code (0: no answer).
 */
static uint32_t
xhci_command_st(struct xhci_softc *sc, uint64_t param, uint32_t status,
    uint32_t control, uint32_t *slot)
{
        uint32_t code = 0;
        int s, got;

        mutex_lock(&sc->xh_cmdlock);
        s = spin_lock(&sc->xh_lock);
        sc->xh_cmdwaiting = 1;
        sc->xh_cmdcode = 0;
        sc->xh_cmdpa = xhci_ring_put(&sc->xh_cmd, param, status, control);
        spin_unlock(&sc->xh_lock, s);
        xhci_doorbell(sc, 0, 0);
        got = xhci_psema(&sc->xh_cmddone, XHCI_CMD_MS);
        s = spin_lock(&sc->xh_lock);
        code = sc->xh_cmdcode;
        if (slot != NULL)
                *slot = sc->xh_cmdslot;
        sc->xh_cmdwaiting = 0;
        spin_unlock(&sc->xh_lock, s);
        if (!got && code != 0)
                (void)cpsema(&sc->xh_cmddone);  /* it came just too late */
        mutex_unlock(&sc->xh_cmdlock);
        return code;
}

static uint32_t
xhci_command(struct xhci_softc *sc, uint64_t param, uint32_t control,
    uint32_t *slot)
{
        return xhci_command_st(sc, param, 0, control, slot);
}

/* A pipe's transfer i, queued (its buffer, an interrupt on completion). */
static void
xhci_pipe_queue(struct xhci_pipe *p, unsigned int i)
{
        (void)xhci_ring_put(&p->p_ring, p->p_bufpa + (size_t)i * p->p_mps,
            p->p_mps, XHCI_TRB_TYPE(XHCI_TRB_NORMAL) | XHCI_TRB_IOC |
            XHCI_TRB_ISP);
}

/*
 * The thread asked to look at the ports: once, however many changes come
 * before it does. A change during a scan brings one more.
 */
static void
xhci_kick(struct xhci_softc *sc)
{
        if (atomic_swap_32(&sc->xh_wanted, 1) == 0)
                vsema(&sc->xh_explore);
}

/* A transfer event: a control transfer's stage, or a pipe's data. */
static void
xhci_transfer_event(struct xhci_softc *sc, volatile struct xhci_trb *ev)
{
        unsigned int slot = XHCI_TRB_GETSLOT(ev->trb_control);
        unsigned int dci = XHCI_TRB_GETEP(ev->trb_control);
        uint32_t code = XHCI_TRB_GETCODE(ev->trb_status);
        uint32_t residue = XHCI_TRB_GETLEN(ev->trb_status);
        paddr_t trb = (paddr_t)ev->trb_param;
        struct usb_dev *ud;
        int s;

        s = spin_lock(&sc->xh_lock);
        ud = slot <= XHCI_MAXSLOTS ? sc->xh_dev[slot] : NULL;
        if (ud == NULL || ud->ud_gone) {
                spin_unlock(&sc->xh_lock, s);
                return;
        }
        if (dci == 1) {
                if (trb == ud->ud_datapa) {
                        ud->ud_residue = residue;
                        /* A stall or error ends it here: no status event. */
                        if (code != XHCI_CC_SUCCESS &&
                            code != XHCI_CC_SHORT_PACKET && ud->ud_waiting) {
                                ud->ud_code = code;
                                ud->ud_waiting = 0;
                                vsema(&ud->ud_done);
                        }
                } else if (trb == ud->ud_statuspa && ud->ud_waiting) {
                        ud->ud_code = code;
                        ud->ud_waiting = 0;
                        vsema(&ud->ud_done);
                } else if (code != XHCI_CC_SUCCESS && ud->ud_waiting) {
                        ud->ud_code = code;     /* the setup stage failed */
                        ud->ud_waiting = 0;
                        vsema(&ud->ud_done);
                }
                spin_unlock(&sc->xh_lock, s);
                return;
        }
        for (unsigned int dir = 0; dir < 2; dir++) {
                struct usb_iso *iso = ud->ud_iso[dir];
                paddr_t base, bufpa;
                size_t idx, at, got;

                if (iso == NULL || iso->i_dci != dci)
                        continue;
                base = iso->i_ring.r_pa;
                bufpa = base + PAGESIZE;
                idx = (size_t)(trb - base) / sizeof(struct xhci_trb);

                /* Which packet: the completed TRB says where it pointed. */
                if (!iso->i_running || iso->i_stopping || trb < base ||
                    idx >= XHCI_RING_TRBS - 1) {
                        spin_unlock(&sc->xh_lock, s);
                        return;
                }
                at = (size_t)(iso->i_ring.r_trb[idx].trb_param - bufpa) /
                    iso->i_len;
                if (at >= iso->i_depth) {
                        spin_unlock(&sc->xh_lock, s);
                        return;
                }
                /* IN: what came, short of the packet (residue) or none. */
                got = iso->i_len;
                if (code != XHCI_CC_SUCCESS &&
                    !(iso->i_in && code == XHCI_CC_SHORT_PACKET)) {
                        iso->i_errors++;
                        iso->i_lastcode = code;
                        got = 0;
                } else if (iso->i_in)
                        got = residue < iso->i_len ? iso->i_len - residue : 0;
                iso->i_calls++;
                spin_unlock(&sc->xh_lock, s);
                iso->i_fill(iso->i_arg, iso->i_buf + at * iso->i_len,
                    iso->i_in ? got : iso->i_len);
                s = spin_lock(&sc->xh_lock);
                if (!iso->i_stopping && !ud->ud_gone)
                        (void)xhci_ring_put(&iso->i_ring,
                            bufpa + at * iso->i_len, (uint32_t)iso->i_len,
                            XHCI_TRB_TYPE(XHCI_TRB_ISOCH) | XHCI_TRB_SIA |
                            XHCI_TRB_IOC);
                iso->i_calls--;
                spin_unlock(&sc->xh_lock, s);
                xhci_doorbell(sc, ud->ud_slot, dci);
                return;
        }
        for (unsigned int i = 0; i < ud->ud_nbulk; i++) {
                struct usb_bulk *b = ud->ud_bulk[i];

                if (b->b_dci != dci)
                        continue;
                if (trb == b->b_trbpa && b->b_waiting) {
                        b->b_code = code;
                        b->b_residue = residue;
                        b->b_waiting = 0;
                        vsema(&b->b_done);
                }
                spin_unlock(&sc->xh_lock, s);
                return;
        }
        for (unsigned int i = 0; i < ud->ud_npipes; i++) {
                struct xhci_pipe *p = &ud->ud_pipe[i];
                uint8_t data[XHCI_PIPECOPY];
                size_t idx, buf, len;
                int gone;

                if (p->p_dci != dci)
                        continue;
                /* Which buffer: the completed TRB says where it pointed. */
                idx = (size_t)(trb - p->p_ring.r_pa) / sizeof(struct xhci_trb);
                if (trb < p->p_ring.r_pa || idx >= XHCI_RING_TRBS - 1)
                        break;
                buf = (size_t)(p->p_ring.r_trb[idx].trb_param - p->p_bufpa) /
                    p->p_mps;
                if (buf >= XHCI_PIPEBUFS)
                        break;
                len = residue <= p->p_mps ? p->p_mps - residue : 0;
                if (len > sizeof(data))
                        len = sizeof(data);
                memcpy(data, p->p_buf + buf * p->p_mps, len);
                /* Copied out, the buffer can be queued again at once. */
                xhci_pipe_queue(p, (unsigned int)buf);
                gone = ud->ud_gone;
                if (!gone)
                        ud->ud_calls++; /* xhci_detach waits for it */
                spin_unlock(&sc->xh_lock, s);
                xhci_doorbell(sc, slot, dci);
                if (gone)
                        return;
                if (code == XHCI_CC_SUCCESS || code == XHCI_CC_SHORT_PACKET)
                        p->p_fn(p->p_arg, data, len);
                s = spin_lock(&sc->xh_lock);
                ud->ud_calls--;
                spin_unlock(&sc->xh_lock, s);
                return;
        }
        spin_unlock(&sc->xh_lock, s);
}

/* The interrupter's handler: every event the ring holds. */
static int
xhci_intr(void *arg)
{
        struct xhci_softc *sc = arg;
        int n = 0;

        xw(sc->xh_op, XHCI_USBSTS, XHCI_STS_EINT);
        xw(sc->xh_rt, XHCI_IMAN, XHCI_IMAN_IP | XHCI_IMAN_IE);
        for (;;) {
                volatile struct xhci_trb *ev = &sc->xh_ev[sc->xh_evdeq];
                uint32_t control = ev->trb_control;
                int s;

                if ((control & XHCI_TRB_CYCLE) != sc->xh_evcycle)
                        break;
                membar_consumer();
                switch (XHCI_TRB_GETTYPE(control)) {
                case XHCI_TRB_COMMAND_EV:
                        s = spin_lock(&sc->xh_lock);
                        if (sc->xh_cmdwaiting && ev->trb_param == sc->xh_cmdpa) {
                                sc->xh_cmdcode =
                                    XHCI_TRB_GETCODE(ev->trb_status);
                                sc->xh_cmdslot = XHCI_TRB_GETSLOT(control);
                                sc->xh_cmdwaiting = 0;
                                vsema(&sc->xh_cmddone);
                        }
                        spin_unlock(&sc->xh_lock, s);
                        break;
                case XHCI_TRB_TRANSFER_EV:
                        xhci_transfer_event(sc, ev);
                        break;
                case XHCI_TRB_PORT_EV:
                        xhci_kick(sc);
                        break;
                default:
                        break;
                }
                n++;
                if (++sc->xh_evdeq == XHCI_RING_TRBS) {
                        sc->xh_evdeq = 0;
                        sc->xh_evcycle ^= 1;
                }
        }
        xw64(sc->xh_rt, XHCI_ERDP, (sc->xh_evpa + sc->xh_evdeq *
            sizeof(struct xhci_trb)) | XHCI_ERDP_EHB);
        return n > 0;
}

/* --- The USB device interface (usbvar.h). --- */

int
usb_control(struct usb_dev *ud, uint8_t type, uint8_t request,
    uint16_t value, uint16_t index, void *buf, uint16_t len)
{
        struct xhci_softc *sc = ud->ud_sc;
        int in = (type & UT_READ) != 0, s, got;
        uint64_t setup;
        int waited, was;
        uint32_t trt = len == 0 ? 0 : in ? XHCI_TRB_TRT_IN : XHCI_TRB_TRT_OUT;
        uint32_t code;

        if (len > PAGESIZE)
                return -1;
        mutex_lock(&ud->ud_lock);
        if (!in && len > 0)
                memcpy(ud->ud_xfer, buf, len);
        setup = (uint64_t)type | (uint64_t)request << 8 |
            (uint64_t)value << 16 | (uint64_t)index << 32 |
            (uint64_t)len << 48;
        s = spin_lock(&sc->xh_lock);
        ud->ud_waiting = 1;
        ud->ud_code = 0;
        ud->ud_residue = 0;
        (void)xhci_ring_put(&ud->ud_ep0, setup, 8,
            XHCI_TRB_TYPE(XHCI_TRB_SETUP) | XHCI_TRB_IDT | trt);
        ud->ud_datapa = len == 0 ? 0 : xhci_ring_put(&ud->ud_ep0,
            ud->ud_xferpa, len, XHCI_TRB_TYPE(XHCI_TRB_DATA) | XHCI_TRB_ISP |
            (in ? XHCI_TRB_DIR_IN : 0));
        /* The status stage goes the other way (IN when there is no data). */
        ud->ud_statuspa = xhci_ring_put(&ud->ud_ep0, 0, 0,
            XHCI_TRB_TYPE(XHCI_TRB_STATUS) | XHCI_TRB_IOC |
            (in && len > 0 ? 0 : XHCI_TRB_DIR_IN));
        spin_unlock(&sc->xh_lock, s);
        xhci_doorbell(sc, ud->ud_slot, 1);

        waited = xhci_psema(&ud->ud_done, XHCI_XFER_MS);
        s = spin_lock(&sc->xh_lock);
        code = ud->ud_code;
        got = (int)(len - (ud->ud_residue <= len ? ud->ud_residue : len));
        was = ud->ud_waiting;
        ud->ud_waiting = 0;
        spin_unlock(&sc->xh_lock, s);
        if (!waited && !was)
                (void)cpsema(&ud->ud_done);    /* it came just too late */
        if (code == XHCI_CC_SUCCESS || code == XHCI_CC_SHORT_PACKET) {
                if (in && got > 0)
                        memcpy(buf, ud->ud_xfer, (size_t)got);
        } else {
                got = -1;
        }
        mutex_unlock(&ud->ud_lock);
        return got;
}

const char *
usb_name(const struct usb_dev *ud)
{
        return ud->ud_name;
}

/* The endpoint context at DCI dci of an input context. */
static volatile uint32_t *
xhci_inctx(struct usb_dev *ud, unsigned int dci)
{
        return (volatile uint32_t *)(volatile void *)(ud->ud_in +
            (dci + 1) * ud->ud_sc->xh_ctxsize);
}

/* The interval, as the endpoint context has it (2^n of 125 us). */
static uint32_t
xhci_interval(unsigned int speed, uint8_t binterval)
{
        uint32_t n = 3;

        if (speed == XHCI_SPEED_LOW || speed == XHCI_SPEED_FULL) {
                /* bInterval in ms: the power of two at or below, 2^(n-3). */
                uint32_t ms = binterval == 0 ? 1 : binterval;

                while (n < 10 && (2u << (n - 3)) <= ms)
                        n++;
        } else if (binterval >= 1 && binterval <= 16) {
                n = binterval - 1u;
        }
        return n;
}

static int xhci_config_ep(struct usb_dev *, uint8_t, uint32_t, uint16_t,
    uint8_t, uint32_t, paddr_t, unsigned int);

int
usb_intr_open(struct usb_dev *ud, uint8_t ep, uint16_t maxpacket,
    uint8_t interval, void (*fn)(void *, const uint8_t *, size_t), void *arg)
{
        struct xhci_softc *sc = ud->ud_sc;
        unsigned int dci = (ep & 0x0f) * 2u + ((ep & UE_DIR_IN) != 0);
        struct xhci_pipe *p;
        int s;

        if (ud->ud_npipes == XHCI_MAXPIPES || (ep & UE_DIR_IN) == 0 ||
            maxpacket == 0 || (size_t)maxpacket * XHCI_PIPEBUFS > PAGESIZE)
                return -1;
        p = &ud->ud_pipe[ud->ud_npipes];
        p->p_dev = ud;
        p->p_dci = dci;
        p->p_mps = maxpacket;
        p->p_fn = fn;
        p->p_arg = arg;
        xhci_ring_init(sc, &p->p_ring);
        p->p_buf = xhci_page(sc, &p->p_bufpa);
        if (xhci_config_ep(ud, ep, XHCI_EP_INTR_IN, maxpacket, 0,
            xhci_interval(ud->ud_speed, interval), p->p_ring.r_pa, 0) != 0)
                return -1;
        s = spin_lock(&sc->xh_lock);
        for (unsigned int i = 0; i < XHCI_PIPEBUFS; i++)
                xhci_pipe_queue(p, i);
        ud->ud_npipes++;
        spin_unlock(&sc->xh_lock, s);
        xhci_doorbell(sc, ud->ud_slot, dci);
        return 0;
}

/*
 * Configure Endpoint for endpoint ep (its address): its type, packet
 * size, burst, interval (the context's form) and ring; or, with
 * maxpstreams (the context's MaxPStreams), ring is its linear stream
 * context array. 0, or -1.
 */
static int
xhci_config_ep(struct usb_dev *ud, uint8_t ep, uint32_t type,
    uint16_t maxpacket, uint8_t maxburst, uint32_t interval, paddr_t ring,
    unsigned int maxpstreams)
{
        struct xhci_softc *sc = ud->ud_sc;
        unsigned int dci = (ep & 0x0f) * 2u + ((ep & UE_DIR_IN) != 0);
        volatile uint32_t *icc, *slotctx, *epctx;
        uint32_t code;

        /* Configure Endpoint: the slot context, and this endpoint added. */
        memset(ud->ud_in, 0, PAGESIZE);
        icc = (volatile uint32_t *)(volatile void *)ud->ud_in;
        icc[1] = 1u << 0 | 1u << dci;
        slotctx = (volatile uint32_t *)(volatile void *)(ud->ud_in +
            sc->xh_ctxsize);
        memcpy((void *)(uintptr_t)slotctx, ud->ud_out, sc->xh_ctxsize);
        /* Context Entries: the largest endpoint in use. */
        if (((slotctx[XHCI_SLOT_ROUTE_SPEED] >> 27) & 0x1f) < dci)
                slotctx[XHCI_SLOT_ROUTE_SPEED] =
                    (slotctx[XHCI_SLOT_ROUTE_SPEED] & ~(0x1fu << 27)) |
                    dci << 27;
        /* A hub says so, with its ports and its TT's think time. */
        if (ud->ud_nports != 0) {
                slotctx[XHCI_SLOT_ROUTE_SPEED] |= XHCI_SLOT_HUB;
                slotctx[XHCI_SLOT_PORT] = (slotctx[XHCI_SLOT_PORT] &
                    0x00ffffffu) | ud->ud_nports << 24;
                slotctx[XHCI_SLOT_TT] = (slotctx[XHCI_SLOT_TT] &
                    ~(3u << 16)) | ud->ud_ttt << 16;
        }
        slotctx[3] = 0;                         /* state: the controller's */
        epctx = xhci_inctx(ud, dci);
        epctx[XHCI_EP_STATE_INTERVAL] = interval << 16;
        if (maxpstreams != 0)
                epctx[XHCI_EP_STATE_INTERVAL] |=
                    XHCI_EP_MAXPSTREAMS(maxpstreams) | XHCI_EP_LSA;
        epctx[XHCI_EP_TYPE_MPS] = (type == XHCI_EP_ISOCH_OUT ||
            type == XHCI_EP_ISOCH_IN ? 0 : 3u << 1) |
            type << 3 | (uint32_t)maxburst << 8 | (uint32_t)maxpacket << 16;
        /* A stream array's pointer has no cycle bit: its contexts do. */
        epctx[XHCI_EP_DEQ_LO] = (uint32_t)ring | (maxpstreams != 0 ? 0 : 1);
        epctx[XHCI_EP_DEQ_HI] = (uint32_t)(ring >> 32);
        /* Periodic endpoints have one packet of payload per interval. */
        epctx[XHCI_EP_AVG_LEN] =
            type == XHCI_EP_INTR_IN || type == XHCI_EP_ISOCH_OUT ||
            type == XHCI_EP_ISOCH_IN ?
            (uint32_t)maxpacket | (uint32_t)maxpacket << 16 : 3072;
        code = xhci_command(sc, ud->ud_inpa, XHCI_TRB_TYPE(XHCI_TRB_CONFIG_EP) |
            XHCI_TRB_SLOT(ud->ud_slot), NULL);
        if (code != XHCI_CC_SUCCESS) {
                printf("%s: cannot configure endpoint %#x (code %u)\n",
                    ud->ud_name, ep, code);
                return code == 0 ? USB_ERR_TIMEOUT : USB_ERR_IO;
        }
        return 0;
}

/*
 * A bulk endpoint, with streams or without: with them, the endpoint has
 * the smallest stream array (MaxPStreams 1: four contexts, of which
 * streams 1 to 3 can be used) and this one transfers on stream 1.
 */
static struct usb_bulk *
xhci_bulk_open(struct usb_dev *ud, uint8_t ep, uint16_t maxpacket,
    uint8_t maxburst, int streams)
{
        struct xhci_softc *sc = ud->ud_sc;
        struct usb_bulk *b;
        struct page *pg;
        paddr_t ring, arraypa = 0;
        int s;

        if (ud->ud_nbulk == XHCI_MAXBULK || maxpacket == 0)
                return NULL;
        if (streams && sc->xh_maxpsa == 0) {
                printf("%s: the controller has no streams\n", ud->ud_name);
                return NULL;
        }
        if ((pg = page_alloc(XHCI_BULK_ORDER, PA_ZERO | PA_DMA32)) == NULL)
                return NULL;
        b = kmem_zalloc(sizeof(*b), KM_SLEEP);
        b->b_dev = ud;
        b->b_ep = ep;
        b->b_dci = (ep & 0x0f) * 2u + ((ep & UE_DIR_IN) != 0);
        b->b_buf = page_to_kva(pg);
        b->b_bufpa = kva_to_phys(b->b_buf);
        if (pci_dma_load(sc->xh_pd, b->b_bufpa,
            (size_t)PAGESIZE << XHCI_BULK_ORDER) != 0) {
                page_free(pg, XHCI_BULK_ORDER);
                kmem_free(b, sizeof(*b));
                return NULL;
        }
        if ((b->b_bufpa & (USB_BULK_MAX - 1)) != 0)
                panic("xhci: a bulk buffer is not aligned");
        mutex_init(&b->b_lock, "usbbulk");
        sema_init(&b->b_done, 0, "usbbulk");
        xhci_ring_init(sc, &b->b_ring);
        ring = b->b_ring.r_pa;
        if (streams) {
                /* Context 1: the ring, its cycle, a primary ring's type. */
                b->b_streams = xhci_page(sc, &arraypa);
                b->b_streams[2] = b->b_ring.r_pa | XHCI_SCT_PRIMARY | 1;
                b->b_sid = 1;
                ring = arraypa;
        }
        if (xhci_config_ep(ud, ep, (ep & UE_DIR_IN) != 0 ? XHCI_EP_BULK_IN :
            XHCI_EP_BULK_OUT, maxpacket, maxburst, 0, ring,
            streams ? 1 : 0) != 0) {
                /* The ring and buffer are kept: the controller saw no more. */
                return NULL;
        }
        s = spin_lock(&ud->ud_sc->xh_lock);
        ud->ud_bulk[ud->ud_nbulk++] = b;
        spin_unlock(&ud->ud_sc->xh_lock, s);
        return b;
}

struct usb_bulk *
usb_bulk_open(struct usb_dev *ud, uint8_t ep, uint16_t maxpacket,
    uint8_t maxburst)
{
        return xhci_bulk_open(ud, ep, maxpacket, maxburst, 0);
}

struct usb_bulk *
usb_bulk_open_stream(struct usb_dev *ud, uint8_t ep, uint16_t maxpacket,
    uint8_t maxburst)
{
        return xhci_bulk_open(ud, ep, maxpacket, maxburst, 1);
}

int
usb_superspeed(const struct usb_dev *ud)
{
        return ud->ud_speed >= XHCI_SPEED_SUPER;
}

/* The doorbell's target for a bulk endpoint: its DCI, and its stream. */
static uint32_t
xhci_bulk_target(const struct usb_bulk *b)
{
        return b->b_dci | (uint32_t)b->b_sid << 16;
}

/*
 * The endpoint's ring made to start again where the next TRB goes, so
 * whatever was queued is passed over. It is stopped or halted.
 */
static uint32_t
xhci_bulk_skip(struct usb_bulk *b)
{
        struct usb_dev *ud = b->b_dev;
        paddr_t deq;
        int s;

        s = spin_lock(&ud->ud_sc->xh_lock);
        deq = b->b_ring.r_pa + b->b_ring.r_enq * sizeof(struct xhci_trb);
        deq |= b->b_ring.r_cycle;
        spin_unlock(&ud->ud_sc->xh_lock, s);
        if (b->b_sid != 0)
                deq |= XHCI_SCT_PRIMARY;
        return xhci_command_st(ud->ud_sc, deq, XHCI_TRB_STREAM(b->b_sid),
            XHCI_TRB_TYPE(XHCI_TRB_SET_TR_DEQ) | XHCI_TRB_SLOT(ud->ud_slot) |
            XHCI_TRB_EP(b->b_dci), NULL);
}

int
usb_bulk_start(struct usb_bulk *b, void *buf, size_t len)
{
        struct usb_dev *ud = b->b_dev;
        struct xhci_softc *sc = ud->ud_sc;
        int in = (b->b_ep & UE_DIR_IN) != 0, s;

        if (len > USB_BULK_MAX)
                return USB_ERR_IO;
        mutex_lock(&b->b_lock);
        if (ud->ud_gone) {
                mutex_unlock(&b->b_lock);
                return USB_ERR_GONE;
        }
        b->b_user = buf;
        b->b_len = len;
        if (!in && len > 0)
                memcpy(b->b_buf, buf, len);
        s = spin_lock(&sc->xh_lock);
        b->b_waiting = 1;
        b->b_code = 0;
        b->b_residue = 0;
        b->b_trbpa = xhci_ring_put(&b->b_ring, b->b_bufpa, (uint32_t)len,
            XHCI_TRB_TYPE(XHCI_TRB_NORMAL) | XHCI_TRB_IOC |
            (in ? XHCI_TRB_ISP : 0));
        spin_unlock(&sc->xh_lock, s);
        xhci_doorbell(sc, ud->ud_slot, xhci_bulk_target(b));
        return 0;
}

int
usb_bulk_done(struct usb_bulk *b)
{
        if (!cpsema(&b->b_done))
                return 0;
        vsema(&b->b_done);              /* for usb_bulk_finish */
        return 1;
}

int
usb_bulk_finish(struct usb_bulk *b, size_t *done, unsigned int ms)
{
        struct usb_dev *ud = b->b_dev;
        struct xhci_softc *sc = ud->ud_sc;
        int in = (b->b_ep & UE_DIR_IN) != 0, s, r;
        size_t len = b->b_len;
        int got;
        uint32_t code, residue;
        int waiting;

        *done = 0;
        got = xhci_psema(&b->b_done, ms);
        s = spin_lock(&sc->xh_lock);
        waiting = b->b_waiting;
        b->b_waiting = 0;
        code = b->b_code;
        residue = b->b_residue;
        spin_unlock(&sc->xh_lock, s);
        if (!got && !waiting)
                (void)cpsema(&b->b_done);      /* it came just too late */
        if (ud->ud_gone) {
                r = USB_ERR_GONE;
        } else if (waiting) {
                /* No answer: stop the endpoint, and pass the TRB over. */
                (void)xhci_command(sc, 0, XHCI_TRB_TYPE(XHCI_TRB_STOP_EP) |
                    XHCI_TRB_SLOT(ud->ud_slot) | XHCI_TRB_EP(b->b_dci), NULL);
                (void)xhci_bulk_skip(b);
                (void)cpsema(&b->b_done);       /* an event that came late */
                r = USB_ERR_TIMEOUT;
        } else if (code == XHCI_CC_SUCCESS || code == XHCI_CC_SHORT_PACKET) {
                *done = len - (residue <= len ? residue : len);
                if (in && *done > 0)
                        memcpy(b->b_user, b->b_buf, *done);
                r = 0;
        } else if (code == XHCI_CC_STALL) {
                r = USB_ERR_STALL;
        } else {
                r = USB_ERR_IO;
        }
        b->b_user = NULL;
        mutex_unlock(&b->b_lock);
        return r;
}

int
usb_bulk_xfer(struct usb_bulk *b, void *buf, size_t len, size_t *done,
    unsigned int ms)
{
        int r;

        *done = 0;
        if ((r = usb_bulk_start(b, buf, len)) != 0)
                return r;
        return usb_bulk_finish(b, done, ms);
}

int
usb_bulk_clear(struct usb_bulk *b)
{
        struct usb_dev *ud = b->b_dev;
        uint32_t code;

        if (ud->ud_gone)
                return USB_ERR_GONE;
        mutex_lock(&b->b_lock);
        /* Halted: reset, then start the ring past what was queued. */
        code = xhci_command(ud->ud_sc, 0, XHCI_TRB_TYPE(XHCI_TRB_RESET_EP) |
            XHCI_TRB_SLOT(ud->ud_slot) | XHCI_TRB_EP(b->b_dci), NULL);
        if (code == XHCI_CC_SUCCESS)
                (void)xhci_bulk_skip(b);
        mutex_unlock(&b->b_lock);
        /* And the device's side: its data toggle back to the start. */
        return usb_control(ud, UT_WRITE | UT_ENDPOINT, UR_CLEAR_FEATURE,
            UF_ENDPOINT_HALT, b->b_ep, NULL, 0) < 0 ? USB_ERR_IO : 0;
}

/*
 * String descriptor index as ASCII, into buf (size bytes, with its NUL):
 * the first language the device has, UTF-16 units past 0x7f as '?'.
 * Its length, or -1.
 */
int
usb_string(struct usb_dev *ud, uint8_t index, char *buf, size_t size)
{
        uint8_t d[255];
        uint16_t lang;
        int got;
        size_t n = 0;

        if (size == 0 || index == 0)
                return -1;
        if ((got = usb_control(ud, UT_READ | UT_DEVICE, UR_GET_DESCRIPTOR,
            UDESC_STRING << 8, 0, d, sizeof(d))) < 4 || d[1] != UDESC_STRING)
                return -1;
        lang = (uint16_t)(d[2] | d[3] << 8);
        if ((got = usb_control(ud, UT_READ | UT_DEVICE, UR_GET_DESCRIPTOR,
            (uint16_t)(UDESC_STRING << 8 | index), lang, d,
            sizeof(d))) < 2 || d[1] != UDESC_STRING)
                return -1;
        if (got > d[0])
                got = d[0];
        for (int i = 2; i + 1 < got && n + 1 < size; i += 2) {
                uint16_t c = (uint16_t)(d[i] | d[i + 1] << 8);

                buf[n++] = c < 0x80 ? (char)c : '?';
        }
        buf[n] = '\0';
        return (int)n;
}

/* DMA may be freed only after the controller removed the endpoint or slot. */
static void
xhci_iso_free(struct usb_dev *ud, unsigned int dir)
{
        struct xhci_softc *sc = ud->ud_sc;
        struct usb_iso *iso;
        int s;

        /* Gone or stopping: no fill starts; those running end first. */
        for (;;) {
                s = spin_lock(&sc->xh_lock);
                iso = ud->ud_iso[dir];
                if (iso == NULL || iso->i_calls == 0)
                        break;
                spin_unlock(&sc->xh_lock, s);
                delay(1);
        }
        ud->ud_iso[dir] = NULL;
        spin_unlock(&sc->xh_lock, s);
        if (iso == NULL)
                return;                 /* a close and an unplug raced */
        pci_dma_unload(sc->xh_pd, iso->i_ring.r_pa,
            (size_t)PAGESIZE << XHCI_ISO_ORDER);
        page_free(pa_to_page(iso->i_ring.r_pa), XHCI_ISO_ORDER);
        kmem_free(iso, sizeof(*iso));
}

int
usb_fullspeed(const struct usb_dev *ud)
{
        return ud->ud_speed == XHCI_SPEED_FULL;
}

struct usb_iso *
usb_iso_open(struct usb_dev *ud, uint8_t ep, uint16_t maxpacket)
{
        struct xhci_softc *sc = ud->ud_sc;
        unsigned int in = (ep & UE_DIR_IN) != 0;
        unsigned int dci = (ep & 0x0f) * 2u + in;
        struct usb_iso *iso;
        struct page *pg;
        int s, error;

        if (!usb_fullspeed(ud) || (ep & 0x0f) == 0 || (ep & 0x70) != 0 ||
            maxpacket == 0 || maxpacket > 1023 || ud->ud_iso[in] != NULL ||
            (*(volatile uint32_t *)(volatile void *)(ud->ud_out +
            dci * sc->xh_ctxsize) & 7) != 0)
                return NULL;
        pg = page_alloc(XHCI_ISO_ORDER, PA_ZERO | PA_DMA32);
        if (pg == NULL)
                return NULL;
        if (pci_dma_load(sc->xh_pd, page_to_pa(pg),
            (size_t)PAGESIZE << XHCI_ISO_ORDER) != 0) {
                page_free(pg, XHCI_ISO_ORDER);
                return NULL;
        }
        iso = kmem_zalloc(sizeof(*iso), KM_SLEEP);
        iso->i_dev = ud;
        iso->i_dci = dci;
        iso->i_in = (int)in;
        iso->i_mps = maxpacket;
        iso->i_ring.r_trb = page_to_kva(pg);
        iso->i_ring.r_pa = page_to_pa(pg);
        iso->i_buf = (uint8_t *)page_to_kva(pg) + PAGESIZE;
        xhci_ring_link(&iso->i_ring);
        s = spin_lock(&sc->xh_lock);
        ud->ud_iso[in] = iso;
        spin_unlock(&sc->xh_lock, s);
        error = xhci_config_ep(ud, ep, in ? XHCI_EP_ISOCH_IN :
            XHCI_EP_ISOCH_OUT, maxpacket, 0, 3, iso->i_ring.r_pa, 0);
        if (error == 0)                 /* 2^3 microframes per USB frame */
                return iso;
        if (error != USB_ERR_TIMEOUT)
                xhci_iso_free(ud, in);
        return NULL;
}

int
usb_iso_start(struct usb_iso *iso, size_t len, unsigned int depth,
    void (*fill)(void *, uint8_t *, size_t), void *arg)
{
        struct usb_dev *ud = iso->i_dev;
        struct xhci_softc *sc = ud->ud_sc;
        const size_t capacity = ((size_t)PAGESIZE << XHCI_ISO_ORDER) - PAGESIZE;
        paddr_t bufpa = iso->i_ring.r_pa + PAGESIZE;
        int s;

        if (iso->i_running || depth == 0 || depth >= XHCI_RING_TRBS - 1 ||
            len == 0 || len > iso->i_mps || len * depth > capacity)
                return USB_ERR_IO;
        iso->i_fill = fill;
        iso->i_arg = arg;
        iso->i_len = len;
        iso->i_depth = depth;
        for (unsigned int i = 0; i < depth && !iso->i_in; i++)
                fill(arg, iso->i_buf + i * len, len);
        s = spin_lock(&sc->xh_lock);
        if (ud->ud_gone) {
                spin_unlock(&sc->xh_lock, s);
                return USB_ERR_GONE;
        }
        iso->i_running = 1;
        for (unsigned int i = 0; i < depth; i++)
                (void)xhci_ring_put(&iso->i_ring, bufpa + i * len,
                    (uint32_t)len, XHCI_TRB_TYPE(XHCI_TRB_ISOCH) |
                    XHCI_TRB_SIA | XHCI_TRB_IOC);
        spin_unlock(&sc->xh_lock, s);
        xhci_doorbell(sc, ud->ud_slot, iso->i_dci);
        return 0;
}

unsigned int
usb_iso_errors(struct usb_iso *iso, uint32_t *lastcode)
{
        struct xhci_softc *sc = iso->i_dev->ud_sc;
        unsigned int n;
        int s = spin_lock(&sc->xh_lock);

        n = iso->i_errors;
        *lastcode = iso->i_lastcode;
        spin_unlock(&sc->xh_lock, s);
        return n;
}

int
usb_iso_close(struct usb_iso *iso)
{
        struct usb_dev *ud = iso->i_dev;
        struct xhci_softc *sc = ud->ud_sc;
        unsigned int dci = iso->i_dci, last = 1, calls;
        volatile uint32_t *icc, *slotctx;
        uint32_t code;
        int s, running;

        /* No more fills, and those running done; unplugged, detach frees. */
        for (;;) {
                s = spin_lock(&sc->xh_lock);
                iso->i_stopping = 1;
                calls = iso->i_calls;
                running = iso->i_running;
                spin_unlock(&sc->xh_lock, s);
                if (ud->ud_gone)
                        return USB_ERR_GONE;
                if (calls == 0)
                        break;
                delay(1);
        }
        if (running && xhci_command(sc, 0,
            XHCI_TRB_TYPE(XHCI_TRB_STOP_EP) | XHCI_TRB_SLOT(ud->ud_slot) |
            XHCI_TRB_EP(dci), NULL) != XHCI_CC_SUCCESS)
                return USB_ERR_IO;

        memset(ud->ud_in, 0, PAGESIZE);
        icc = (volatile uint32_t *)(volatile void *)ud->ud_in;
        icc[0] = 1u << dci;
        icc[1] = 1;
        slotctx = (volatile uint32_t *)(volatile void *)(ud->ud_in +
            sc->xh_ctxsize);
        memcpy((void *)(uintptr_t)slotctx, ud->ud_out, sc->xh_ctxsize);
        for (unsigned int i = 2; i < 32; i++) {
                volatile uint32_t *epctx = (volatile uint32_t *)(volatile void *)
                    (ud->ud_out + i * sc->xh_ctxsize);

                if (i != dci && (epctx[0] & 7) != 0)
                        last = i;
        }
        slotctx[XHCI_SLOT_ROUTE_SPEED] =
            (slotctx[XHCI_SLOT_ROUTE_SPEED] & ~(0x1fu << 27)) | last << 27;
        slotctx[3] = 0;
        code = xhci_command(sc, ud->ud_inpa, XHCI_TRB_TYPE(XHCI_TRB_CONFIG_EP) |
            XHCI_TRB_SLOT(ud->ud_slot), NULL);
        if (code != XHCI_CC_SUCCESS)
                return USB_ERR_IO;
        xhci_iso_free(ud, (unsigned int)iso->i_in);
        return 0;
}

int
usb_gone(const struct usb_dev *ud)
{
        return ud->ud_gone;
}

int
usb_enter(struct usb_dev *ud)
{
        struct xhci_softc *sc = ud->ud_sc;
        int s = spin_lock(&sc->xh_lock), gone = ud->ud_gone;

        if (!gone)
                ud->ud_calls++;         /* xhci_detach waits for it */
        spin_unlock(&sc->xh_lock, s);
        return gone ? USB_ERR_GONE : 0;
}

void
usb_leave(struct usb_dev *ud)
{
        struct xhci_softc *sc = ud->ud_sc;
        int s = spin_lock(&sc->xh_lock);

        ud->ud_calls--;
        spin_unlock(&sc->xh_lock, s);
}

uint16_t
usb_vendor(const struct usb_dev *ud)
{
        return ud->ud_vendor;
}

uint16_t
usb_product(const struct usb_dev *ud)
{
        return ud->ud_product;
}

/* --- Bringing up devices, on the root ports and on hubs. --- */

static const char *
xhci_speedname(unsigned int speed)
{
        switch (speed) {
        case XHCI_SPEED_LOW:
                return "low speed";
        case XHCI_SPEED_FULL:
                return "full speed";
        case XHCI_SPEED_HIGH:
                return "high speed";
        case XHCI_SPEED_SUPER:
                return "SuperSpeed";
        default:
                return "SuperSpeed+";
        }
}

/* Reset root port n (USB 2; a USB 3 one is enabled already). 0, or -1. */
static int
xhci_port_reset(struct xhci_softc *sc, unsigned int n)
{
        uint32_t v = xr(sc->xh_op, XHCI_PORTSC(n));

        if ((v & XHCI_PS_PED) != 0)
                return 0;
        xw(sc->xh_op, XHCI_PORTSC(n), (v & XHCI_PS_PRESERVE) | XHCI_PS_PR);
        if (xhci_wait(sc->xh_op, XHCI_PORTSC(n), XHCI_PS_PRC, XHCI_PS_PRC,
            500) != 0)
                return -1;
        v = xr(sc->xh_op, XHCI_PORTSC(n));
        xw(sc->xh_op, XHCI_PORTSC(n), (v & XHCI_PS_PRESERVE) | XHCI_PS_PRC);
        delay(2);                               /* recovery: 10 ms in USB 2 */
        return (xr(sc->xh_op, XHCI_PORTSC(n)) & XHCI_PS_PED) != 0 ? 0 : -1;
}

static void xhci_detach(struct xhci_softc *, struct usb_dev *);
static int uhub_probe(struct usb_dev *, const uint8_t *, size_t);

/*
 * Whether a configuration (got bytes) has a RNDIS interface: the
 * communications class's ACM with Microsoft's vendor protocol, or the
 * wireless controller class's. No driver here takes RNDIS; a device with
 * it often has a standard configuration (CDC-ECM) after.
 */
static int
xhci_has_rndis(const uint8_t *cfg, size_t got)
{
        for (size_t off = 0; off + 9 <= got && cfg[off] >= 2;
            off += cfg[off]) {
                const uint8_t *d = cfg + off;

                if (d[1] != UDESC_INTERFACE || d[0] < 9)
                        continue;
                if ((d[UID_CLASS] == UICLASS_CDC &&
                    d[UID_SUBCLASS] == UISUBCLASS_ACM &&
                    d[UID_PROTOCOL] == 0xff) || (d[UID_CLASS] == 0xe0 &&
                    d[UID_SUBCLASS] == 0x01 && d[UID_PROTOCOL] == 0x03))
                        return 1;
        }
        return 0;
}

/* Configuration index, whole (XHCI_MAXCONFIG at most), into cfg: bytes. */
static int
xhci_read_config(struct usb_dev *ud, unsigned int index, uint8_t *cfg)
{
        unsigned int total;

        if (usb_control(ud, UT_READ | UT_DEVICE, UR_GET_DESCRIPTOR,
            (uint16_t)(UDESC_CONFIG << 8 | index), 0, cfg, UCD_SIZE) <
            UCD_SIZE)
                return -1;
        total = cfg[UCD_TOTALLEN] | (unsigned int)cfg[UCD_TOTALLEN + 1] << 8;
        if (total > XHCI_MAXCONFIG)
                total = XHCI_MAXCONFIG;
        return usb_control(ud, UT_READ | UT_DEVICE, UR_GET_DESCRIPTOR,
            (uint16_t)(UDESC_CONFIG << 8 | index), 0, cfg, (uint16_t)total);
}

/*
 * A device just reset on port port of hub (or of the root hub, if hub is
 * NULL), at speed: addressed, configured, offered to the class drivers.
 */
static void
xhci_new_device(struct xhci_softc *sc, struct usb_dev *hub, unsigned int port,
    unsigned int speed)
{
        struct usb_dev *ud;
        volatile uint32_t *icc, *slotctx, *ep0;
        uint8_t dd[UDD_SIZE], *cfg = NULL;
        uint32_t slot = 0, code;
        int s, got;

        code = xhci_command(sc, 0, XHCI_TRB_TYPE(XHCI_TRB_ENABLE_SLOT), &slot);
        if (code != XHCI_CC_SUCCESS || slot == 0 || slot > XHCI_MAXSLOTS ||
            slot > sc->xh_maxslots) {
                printf("usb%u: no slot for a device (code %u)\n", sc->xh_unit,
                    code);
                return;
        }
        ud = kmem_zalloc(sizeof(*ud), KM_SLEEP);
        ud->ud_sc = sc;
        ud->ud_slot = slot;
        ud->ud_port = port;
        ud->ud_speed = speed;
        ud->ud_parent = hub;
        if (hub == NULL) {
                ud->ud_rootport = port;
        } else {
                ud->ud_rootport = hub->ud_rootport;
                ud->ud_depth = hub->ud_depth + 1;
                ud->ud_route = hub->ud_route |
                    (port > 15 ? 15u : port) << (4 * hub->ud_depth);
                /* Low and full speed behind a high-speed hub: its TT. */
                if (speed == XHCI_SPEED_LOW || speed == XHCI_SPEED_FULL) {
                        if (hub->ud_speed == XHCI_SPEED_HIGH) {
                                ud->ud_ttslot = hub->ud_slot;
                                ud->ud_ttport = port;
                        } else {
                                ud->ud_ttslot = hub->ud_ttslot;
                                ud->ud_ttport = hub->ud_ttport;
                        }
                }
        }
        snprintf(ud->ud_name, sizeof(ud->ud_name), "usb%u.%u", sc->xh_unit,
            slot);
        mutex_init(&ud->ud_lock, "usbdev");
        sema_init(&ud->ud_done, 0, "usbxfer");
        ud->ud_out = xhci_page(sc, &ud->ud_outpa);
        ud->ud_in = xhci_page(sc, &ud->ud_inpa);
        ud->ud_xfer = xhci_page(sc, &ud->ud_xferpa);
        xhci_ring_init(sc, &ud->ud_ep0);
        ud->ud_mps0 = speed == XHCI_SPEED_LOW ? 8 : speed == XHCI_SPEED_FULL ?
            8 : speed == XHCI_SPEED_HIGH ? 64 : 512;
        sc->xh_dcbaa[slot] = ud->ud_outpa;
        s = spin_lock(&sc->xh_lock);
        sc->xh_dev[slot] = ud;
        if (hub == NULL)
                sc->xh_port[port] = ud;
        else
                hub->ud_child[port] = ud;
        spin_unlock(&sc->xh_lock, s);

        /* Address Device: the slot context and endpoint 0. */
        icc = (volatile uint32_t *)(volatile void *)ud->ud_in;
        icc[1] = 1u << 0 | 1u << 1;
        slotctx = (volatile uint32_t *)(volatile void *)(ud->ud_in +
            sc->xh_ctxsize);
        slotctx[XHCI_SLOT_ROUTE_SPEED] = ud->ud_route | speed << 20 | 1u << 27;
        slotctx[XHCI_SLOT_PORT] = ud->ud_rootport << 16;
        slotctx[XHCI_SLOT_TT] = ud->ud_ttslot | ud->ud_ttport << 8;
        ep0 = xhci_inctx(ud, 1);
        ep0[XHCI_EP_TYPE_MPS] = 3u << 1 | XHCI_EP_CONTROL << 3 |
            (uint32_t)ud->ud_mps0 << 16;
        ep0[XHCI_EP_DEQ_LO] = (uint32_t)ud->ud_ep0.r_pa | 1;
        ep0[XHCI_EP_DEQ_HI] = (uint32_t)(ud->ud_ep0.r_pa >> 32);
        ep0[XHCI_EP_AVG_LEN] = 8;
        code = xhci_command(sc, ud->ud_inpa,
            XHCI_TRB_TYPE(XHCI_TRB_ADDRESS_DEV) | XHCI_TRB_SLOT(slot), NULL);
        if (code != XHCI_CC_SUCCESS) {
                printf("%s: cannot be addressed (code %u)\n", ud->ud_name,
                    code);
                goto gone;
        }

        /* The first 8 bytes say endpoint 0's packet size (full speed). */
        if (usb_control(ud, UT_READ | UT_DEVICE, UR_GET_DESCRIPTOR,
            UDESC_DEVICE << 8, 0, dd, 8) < 8) {
                printf("%s: no device descriptor\n", ud->ud_name);
                goto gone;
        }
        if (speed == XHCI_SPEED_FULL && dd[UDD_MAXPACKET0] != ud->ud_mps0 &&
            dd[UDD_MAXPACKET0] >= 8) {
                ud->ud_mps0 = dd[UDD_MAXPACKET0];
                memset(ud->ud_in, 0, PAGESIZE);
                icc[1] = 1u << 1;
                ep0[XHCI_EP_TYPE_MPS] = 3u << 1 | XHCI_EP_CONTROL << 3 |
                    (uint32_t)ud->ud_mps0 << 16;
                (void)xhci_command(sc, ud->ud_inpa,
                    XHCI_TRB_TYPE(XHCI_TRB_EVAL_CTX) | XHCI_TRB_SLOT(slot),
                    NULL);
        }
        if (usb_control(ud, UT_READ | UT_DEVICE, UR_GET_DESCRIPTOR,
            UDESC_DEVICE << 8, 0, dd, UDD_SIZE) < UDD_SIZE ||
            dd[UDD_NCONFIGS] == 0) {
                printf("%s: no device descriptor\n", ud->ud_name);
                goto gone;
        }
        ud->ud_vendor = (uint16_t)(dd[UDD_VENDOR] | dd[UDD_VENDOR + 1] << 8);
        ud->ud_product = (uint16_t)(dd[UDD_PRODUCT] |
            dd[UDD_PRODUCT + 1] << 8);
        if (hub == NULL)
                printf("%s: port %u, %s, %04x:%04x\n", ud->ud_name, port,
                    xhci_speedname(speed),
                    dd[UDD_VENDOR] | dd[UDD_VENDOR + 1] << 8,
                    dd[UDD_PRODUCT] | dd[UDD_PRODUCT + 1] << 8);
        else
                printf("%s: %s port %u, %s, %04x:%04x\n", ud->ud_name,
                    hub->ud_name, port, xhci_speedname(speed),
                    dd[UDD_VENDOR] | dd[UDD_VENDOR + 1] << 8,
                    dd[UDD_PRODUCT] | dd[UDD_PRODUCT + 1] << 8);

        /*
         * The first configuration, whole, set, or the first after it
         * without RNDIS if it has that; its interfaces offered.
         */
        cfg = kmem_alloc(XHCI_MAXCONFIG, KM_SLEEP);
        got = xhci_read_config(ud, 0, cfg);
        if (got >= UCD_SIZE && xhci_has_rndis(cfg, (size_t)got)) {
                for (unsigned int i = 1; i < dd[UDD_NCONFIGS]; i++) {
                        int g = xhci_read_config(ud, i, cfg);

                        if (g >= UCD_SIZE && !xhci_has_rndis(cfg, (size_t)g)) {
                                got = g;
                                break;
                        }
                        if (i + 1 == dd[UDD_NCONFIGS])
                                got = xhci_read_config(ud, 0, cfg);
                }
        }
        if (got < UCD_SIZE ||
            usb_control(ud, UT_WRITE | UT_DEVICE, UR_SET_CONFIGURATION,
            cfg[UCD_VALUE], 0, NULL, 0) < 0) {
                printf("%s: cannot be configured\n", ud->ud_name);
                goto gone;
        }
        for (size_t off = 0; off + 2 <= (size_t)got && cfg[off] >= 2;
            off += cfg[off]) {
                if (cfg[off + 1] != UDESC_INTERFACE || cfg[off] < 9 ||
                    off + 9 > (size_t)got)
                        continue;
                if (uhub_probe(ud, cfg + off, (size_t)got - off) == 0 ||
                    umass_probe(ud, cfg + off, (size_t)got - off) == 0 ||
                    uaudio_probe(ud, cfg, (size_t)got, off) == 0 ||
                    ucom_probe(ud, cfg + off, (size_t)got - off) == 0 ||
                    uecm_probe(ud, cfg + off, (size_t)got - off) == 0)
                        continue;
                /*
                 * Keyboards to the console's driver; mice, and the rest, by
                 * their report descriptors (some mice do not leave the
                 * report protocol when asked); a boot mouse whose
                 * descriptor is no use, in the boot protocol.
                 */
                if (ukbd_probe(ud, cfg + off, (size_t)got - off) == 0)
                        continue;
                if (uhid_probe(ud, cfg + off, (size_t)got - off) == 0)
                        continue;
                (void)ums_probe(ud, cfg + off, (size_t)got - off);
        }
        kmem_free(cfg, XHCI_MAXCONFIG);
        return;
gone:
        if (cfg != NULL)
                kmem_free(cfg, XHCI_MAXCONFIG);
        s = spin_lock(&sc->xh_lock);
        ud->ud_gone = 1;
        spin_unlock(&sc->xh_lock, s);
}

int
usb_on_detach(struct usb_dev *ud, void (*fn)(void *), void *arg)
{
        if (ud->ud_nondetach >= USB_MAXDETACH)
                return -1;
        ud->ud_ondetach[ud->ud_nondetach].fn = fn;
        ud->ud_ondetach[ud->ud_nondetach].arg = arg;
        ud->ud_nondetach++;
        return 0;
}

/*
 * ud gone, and what was behind it if it is a hub: slots disabled, events
 * ignored, and, once no pipe callback runs, its class drivers told. The
 * memory is kept: a class driver may still hold a device.
 */
static void
xhci_detach(struct xhci_softc *sc, struct usb_dev *ud)
{
        unsigned int calls;
        int disabled;
        int s;

        for (unsigned int p = 1; p <= ud->ud_nports && p <= XHCI_HUBPORTS; p++)
                if (ud->ud_child[p] != NULL)
                        xhci_detach(sc, ud->ud_child[p]);
        printf("%s: disconnected\n", ud->ud_name);
        s = spin_lock(&sc->xh_lock);
        ud->ud_gone = 1;
        /* Whoever waits on it learns at once, not when its time is up. */
        if (ud->ud_waiting) {
                ud->ud_waiting = 0;
                vsema(&ud->ud_done);
        }
        for (unsigned int i = 0; i < ud->ud_nbulk; i++) {
                if (ud->ud_bulk[i]->b_waiting) {
                        ud->ud_bulk[i]->b_waiting = 0;
                        vsema(&ud->ud_bulk[i]->b_done);
                }
        }
        if (ud->ud_parent == NULL)
                sc->xh_port[ud->ud_port] = NULL;
        else
                ud->ud_parent->ud_child[ud->ud_port] = NULL;
        spin_unlock(&sc->xh_lock, s);
        disabled = xhci_command(sc, 0, XHCI_TRB_TYPE(XHCI_TRB_DISABLE_SLOT) |
            XHCI_TRB_SLOT(ud->ud_slot), NULL) == XHCI_CC_SUCCESS;
        s = spin_lock(&sc->xh_lock);
        sc->xh_dev[ud->ud_slot] = NULL;
        spin_unlock(&sc->xh_lock, s);
        sc->xh_dcbaa[ud->ud_slot] = 0;
        /*
         * No callback starts once ud_gone is set, nor a class driver's
         * usb_enter; let those running end. Then the isochronous stream
         * can go: none of them is using it.
         */
        for (;;) {
                s = spin_lock(&sc->xh_lock);
                calls = ud->ud_calls;
                spin_unlock(&sc->xh_lock, s);
                if (calls == 0)
                        break;
                delay(1);
        }
        if (disabled) {
                xhci_iso_free(ud, 0);
                xhci_iso_free(ud, 1);
        }
        for (unsigned int i = 0; i < ud->ud_nondetach; i++)
                ud->ud_ondetach[i].fn(ud->ud_ondetach[i].arg);
        ud->ud_nondetach = 0;
}

/* --- Hubs (USB 2.0 chapter 11; USB 3 hubs, as far as they differ). --- */

/* A hub's port feature set or cleared. */
static int
uhub_feature(struct usb_dev *hub, int set, uint16_t feature, unsigned int port)
{
        return usb_control(hub, UT_WRITE | UT_CLASS | UT_OTHER,
            set ? UR_SET_FEATURE : UR_CLEAR_FEATURE, feature,
            (uint16_t)port, NULL, 0) < 0 ? -1 : 0;
}

/* A hub's port status, and its change bits. 0, or -1. */
static int
uhub_status(struct usb_dev *hub, unsigned int port, uint16_t *status,
    uint16_t *change)
{
        uint8_t st[4];

        if (usb_control(hub, UT_READ | UT_CLASS | UT_OTHER, UR_GET_STATUS, 0,
            (uint16_t)port, st, 4) < 4)
                return -1;
        *status = (uint16_t)(st[0] | st[1] << 8);
        *change = (uint16_t)(st[2] | st[3] << 8);
        return 0;
}

/* The status change pipe: a port changed, so the thread looks again. */
static void
uhub_intr(void *arg, const uint8_t *data, size_t len)
{
        struct usb_dev *hub = arg;

        (void)data;
        (void)len;
        xhci_kick(hub->ud_sc);
}

/* A hub's port reset; the device's speed, or 0. */
static unsigned int
uhub_reset(struct usb_dev *hub, unsigned int port)
{
        uint16_t status = 0, change = 0;

        if (uhub_feature(hub, 1, UHF_PORT_RESET, port) != 0)
                return 0;
        for (int i = 0; i < 50; i++) {
                delay(1);
                if (uhub_status(hub, port, &status, &change) != 0)
                        return 0;
                if ((change & UPS_C_RESET) != 0 ||
                    (!hub->ud_usb3hub && (status & UPS_RESET) == 0 &&
                    (status & UPS_ENABLE) != 0))
                        break;
        }
        (void)uhub_feature(hub, 0, UHF_C_PORT_RESET, port);
        delay(2);                               /* recovery: 10 ms */
        if (uhub_status(hub, port, &status, &change) != 0 ||
            (status & UPS_ENABLE) == 0 || (status & UPS_CONNECT) == 0)
                return 0;
        if (hub->ud_usb3hub)
                return XHCI_SPEED_SUPER;
        if ((status & UPS_LOW_SPEED) != 0)
                return XHCI_SPEED_LOW;
        if ((status & UPS_HIGH_SPEED) != 0)
                return XHCI_SPEED_HIGH;
        return XHCI_SPEED_FULL;
}

/*
 * A hub's ports looked at, if it is one: changes cleared, devices gone and
 * new; then the hubs on it.
 */
static void
uhub_scan(struct xhci_softc *sc, struct usb_dev *hub)
{
        static const struct {
                uint16_t        bit;
                uint16_t        feature;
        } changes[] = {
                { UPS_C_CONNECT, UHF_C_PORT_CONNECTION },
                { UPS_C_ENABLE, UHF_C_PORT_ENABLE },
                { UPS_C_SUSPEND, UHF_C_PORT_SUSPEND },
                { UPS_C_OVERCURRENT, UHF_C_PORT_OVER_CURRENT },
                { UPS_C_RESET, UHF_C_PORT_RESET },
                { UPS_C_BH_RESET, UHF_C_BH_PORT_RESET },
                { UPS_C_LINK_STATE, UHF_C_PORT_LINK_STATE },
                { UPS_C_CONFIG_ERROR, UHF_C_PORT_CONFIG_ERROR },
        };

        if (hub->ud_gone || hub->ud_nports == 0)
                return;
        for (unsigned int p = 1; p <= hub->ud_nports && !hub->ud_gone; p++) {
                uint16_t status, change;
                unsigned int speed;

                if (uhub_status(hub, p, &status, &change) != 0)
                        continue;
                for (size_t i = 0; i < sizeof(changes) / sizeof(changes[0]);
                    i++) {
                        /* USB 2 hubs have no BH reset, link or config bits. */
                        if (!hub->ud_usb3hub && changes[i].bit > UPS_C_RESET)
                                continue;
                        if ((change & changes[i].bit) != 0)
                                (void)uhub_feature(hub, 0, changes[i].feature,
                                    p);
                }
                if (hub->ud_child[p] != NULL &&
                    ((change & UPS_C_CONNECT) != 0 ||
                    (status & UPS_CONNECT) == 0))
                        xhci_detach(sc, hub->ud_child[p]);
                if ((status & UPS_CONNECT) != 0 && hub->ud_child[p] == NULL) {
                        if ((speed = uhub_reset(hub, p)) == 0) {
                                printf("%s: port %u: does not reset\n",
                                    hub->ud_name, p);
                                continue;
                        }
                        xhci_new_device(sc, hub, p, speed);
                }
        }
        /* Then the hubs on it. */
        for (unsigned int p = 1; p <= hub->ud_nports && !hub->ud_gone; p++)
                if (hub->ud_child[p] != NULL)
                        uhub_scan(sc, hub->ud_child[p]);
}

/*
 * A hub interface: its descriptor read, its slot made a hub, its status
 * change pipe opened, its ports powered. Its devices come with the next
 * scan, which the attaching thread makes at once. 0 if taken.
 */
static int
uhub_probe(struct usb_dev *ud, const uint8_t *id, size_t len)
{
        uint8_t hd[12];
        unsigned int nports;
        size_t off;
        int usb3 = ud->ud_speed >= XHCI_SPEED_SUPER;

        if (id[UID_CLASS] != UICLASS_HUB)
                return -1;
        if (ud->ud_depth >= XHCI_MAXDEPTH) {
                printf("%s: a hub too deep: passed over\n", ud->ud_name);
                return 0;
        }
        if (usb3 && usb_control(ud, UT_WRITE | UT_CLASS | UT_DEVICE,
            UR_SET_HUB_DEPTH, (uint16_t)ud->ud_depth, 0, NULL, 0) < 0) {
                printf("%s: cannot set the hub's depth\n", ud->ud_name);
                return 0;
        }
        if (usb_control(ud, UT_READ | UT_CLASS | UT_DEVICE, UR_GET_DESCRIPTOR,
            (usb3 ? UDESC_SS_HUB : UDESC_HUB) << 8, 0, hd, sizeof(hd)) < 7) {
                printf("%s: no hub descriptor\n", ud->ud_name);
                return 0;
        }
        nports = hd[UHD_NPORTS];
        if (nports > XHCI_HUBPORTS)
                nports = XHCI_HUBPORTS;
        ud->ud_usb3hub = usb3;
        ud->ud_nports = nports;
        ud->ud_ttt = usb3 ? 0 : (hd[UHD_CHARACTERISTICS] >> 5) & 3;
        /* Its interrupt IN endpoint, before the next interface. */
        for (off = id[0]; off + 7 <= len && id[off] >= 2; off += id[off]) {
                if (id[off + 1] == UDESC_INTERFACE)
                        break;
                if (id[off + 1] == UDESC_ENDPOINT &&
                    (id[off + UED_ADDRESS] & UE_DIR_IN) != 0 &&
                    (id[off + UED_ATTRIBUTES] & 3) == UE_INTERRUPT)
                        break;
        }
        if (off + 7 > len || id[off + 1] != UDESC_ENDPOINT ||
            usb_intr_open(ud, id[off + UED_ADDRESS],
            (uint16_t)(id[off + UED_MAXPACKET] |
            (id[off + UED_MAXPACKET + 1] & 0x07) << 8),
            id[off + UED_INTERVAL], uhub_intr, ud) != 0) {
                printf("%s: no status change pipe\n", ud->ud_name);
                ud->ud_nports = 0;
                return 0;
        }
        for (unsigned int p = 1; p <= nports; p++)
                (void)uhub_feature(ud, 1, UHF_PORT_POWER, p);
        /* Power on to power good (2 ms units), and at least 100 ms. */
        delay((long)(hd[UHD_PWRON2GOOD] * 2 * HZ / 1000) + HZ / 10);
        printf("%s: hub, %u ports\n", ud->ud_name, nports);
        return 0;
}

/* Every port looked at: the root ports', then each hub's. */
static void
xhci_scan(struct xhci_softc *sc)
{
        for (unsigned int n = 1; n <= sc->xh_maxports && n <= XHCI_MAXPORTS;
            n++) {
                uint32_t v = xr(sc->xh_op, XHCI_PORTSC(n));
                int connected = (v & XHCI_PS_CCS) != 0;
                if ((v & XHCI_PS_CHANGES) != 0)
                if ((v & XHCI_PS_CHANGES) != 0)
                        xw(sc->xh_op, XHCI_PORTSC(n),
                            (v & XHCI_PS_PRESERVE) | (v & XHCI_PS_CHANGES));
                if (((v & XHCI_PS_CSC) != 0 || !connected) &&
                    sc->xh_port[n] != NULL)
                        xhci_detach(sc, sc->xh_port[n]);
                if (connected && sc->xh_port[n] == NULL) {
                        if (xhci_port_reset(sc, n) != 0) {
                                printf("usb%u: port %u: does not reset\n",
                                    sc->xh_unit, n);
                                continue;
                        }
                        xhci_new_device(sc, NULL, n,
                            XHCI_PS_SPEED(xr(sc->xh_op, XHCI_PORTSC(n))));
                }
        }
        /* The hubs on them, down the tree, those just found among them. */
        for (unsigned int n = 1; n <= sc->xh_maxports && n <= XHCI_MAXPORTS;
            n++)
                if (sc->xh_port[n] != NULL)
                        uhub_scan(sc, sc->xh_port[n]);
}

/* The controller's thread: the ports again, at each change. */
static void
xhci_explore(void *arg)
{
        struct xhci_softc *sc = arg;

        for (;;) {
                psema(&sc->xh_explore);
                atomic_store_32(&sc->xh_wanted, 0);
                xhci_scan(sc);
        }
}

/* --- Attach. --- */

/* Take the controller from the firmware (USB legacy support). */
static void
xhci_handoff(struct xhci_softc *sc, uint32_t hcc)
{
        uint32_t off = XHCI_HCC_XECP(hcc) * 4;

        while (off != 0) {
                uint32_t v = xr(sc->xh_regs, off);

                if (XHCI_XCAP_ID(v) == XHCI_XCAP_LEGACY) {
                        xw(sc->xh_regs, off, v | XHCI_LEGACY_OS);
                        if (xhci_wait(sc->xh_regs, off, XHCI_LEGACY_BIOS, 0,
                            1000) != 0)
                                printf("usb%u: the firmware keeps the "
                                    "controller; taking it\n", sc->xh_unit);
                        xw(sc->xh_regs, off, (xr(sc->xh_regs, off) &
                            ~XHCI_LEGACY_BIOS) | XHCI_LEGACY_OS);
                        /* No more SMIs: clear the enables, ack the events. */
                        xw(sc->xh_regs, off + XHCI_LEGACY_CTLSTS,
                            0xe0000000u);
                        return;
                }
                if (XHCI_XCAP_NEXT(v) == 0)
                        return;
                off += XHCI_XCAP_NEXT(v) * 4;
        }
}

static int
xhci_match(const struct pci_dev *pd)
{
        return pd->pd_class == XHCI_PCI_CLASS &&
            pd->pd_subclass == XHCI_PCI_SUBCLASS &&
            pd->pd_progif == XHCI_PCI_PROGIF;
}

static int
xhci_attach(struct pci_dev *pd)
{
        struct xhci_softc *sc;
        struct xhci_erst *erst;
        uint32_t hcs1, hcs2, hcc, nspb;
        paddr_t pa, erstpa;
        size_t len;
        void *ih;

        if (pd->pd_bar[0].pb_addr == 0 || pd->pd_bar[0].pb_io)
                return -1;
        sc = kmem_zalloc(sizeof(*sc), KM_SLEEP);
        sc->xh_pd = pd;
        sc->xh_unit = xhci_nunits;
        len = pd->pd_bar[0].pb_size < 0x10000 ? (size_t)pd->pd_bar[0].pb_size :
            0x10000;
        if ((sc->xh_regs = pci_map_bar(pd, 0, 0, len)) == NULL)
                goto fail;
        pci_enable(pd, 0);
        hcs1 = xr(sc->xh_regs, XHCI_HCSPARAMS1);
        hcs2 = xr(sc->xh_regs, XHCI_HCSPARAMS2);
        hcc = xr(sc->xh_regs, XHCI_HCCPARAMS1);
        sc->xh_op = sc->xh_regs + (xr(sc->xh_regs, XHCI_CAPLENGTH) & 0xff);
        sc->xh_rt = sc->xh_regs + (xr(sc->xh_regs, XHCI_RTSOFF) & ~0x1fu);
        sc->xh_db = sc->xh_regs + (xr(sc->xh_regs, XHCI_DBOFF) & ~0x3u);
        sc->xh_maxslots = XHCI_HCS1_MAXSLOTS(hcs1);
        sc->xh_maxports = XHCI_HCS1_MAXPORTS(hcs1);
        sc->xh_ctxsize = (hcc & XHCI_HCC_CSZ) != 0 ? 64 : 32;
        sc->xh_maxpsa = XHCI_HCC_MAXPSA(hcc);
        if ((xr(sc->xh_op, XHCI_PAGESIZE) & 1) == 0 ||
            (size_t)(sc->xh_rt - sc->xh_regs) + 0x40 > len ||
            (size_t)(sc->xh_db - sc->xh_regs) + 4 * (XHCI_MAXSLOTS + 1) > len) {
                printf("usb: unsupported controller\n");
                goto fail;
        }

        /* From the firmware; halted; reset. */
        xhci_handoff(sc, hcc);
        xw(sc->xh_op, XHCI_USBCMD, xr(sc->xh_op, XHCI_USBCMD) & ~XHCI_CMD_RS);
        if (xhci_wait(sc->xh_op, XHCI_USBSTS, XHCI_STS_HCH, XHCI_STS_HCH,
            100) != 0)
                goto timeout;
        xw(sc->xh_op, XHCI_USBCMD, XHCI_CMD_HCRST);
        if (xhci_wait(sc->xh_op, XHCI_USBCMD, XHCI_CMD_HCRST, 0, 1000) != 0 ||
            xhci_wait(sc->xh_op, XHCI_USBSTS, XHCI_STS_CNR, 0, 1000) != 0)
                goto timeout;

        spinlock_init(&sc->xh_lock, "xhci");
        mutex_init(&sc->xh_cmdlock, "xhcicmd");
        sema_init(&sc->xh_cmddone, 0, "xhcicmd");
        sema_init(&sc->xh_explore, 0, "xhciport");

        /* The device context array, with the scratchpad array in slot 0. */
        sc->xh_dcbaa = xhci_page(sc, &pa);
        if ((nspb = XHCI_HCS2_SPB(hcs2)) != 0) {
                uint64_t *spa;
                paddr_t spapa;

                if (nspb > PAGESIZE / sizeof(uint64_t))
                        goto fail;
                spa = xhci_page(sc, &spapa);
                for (uint32_t i = 0; i < nspb; i++) {
                        paddr_t bpa;

                        (void)xhci_page(sc, &bpa);
                        spa[i] = bpa;
                }
                sc->xh_dcbaa[0] = spapa;
        }
        xw(sc->xh_op, XHCI_CONFIG, sc->xh_maxslots < XHCI_MAXSLOTS ?
            sc->xh_maxslots : XHCI_MAXSLOTS);
        if (sc->xh_maxslots > XHCI_MAXSLOTS)
                sc->xh_maxslots = XHCI_MAXSLOTS;
        xw64(sc->xh_op, XHCI_DCBAAP, pa);

        /* The command ring, and the event ring of one segment. */
        xhci_ring_init(sc, &sc->xh_cmd);
        xw64(sc->xh_op, XHCI_CRCR, sc->xh_cmd.r_pa | XHCI_CRCR_RCS);
        sc->xh_ev = xhci_page(sc, &sc->xh_evpa);
        sc->xh_evcycle = 1;
        erst = xhci_page(sc, &erstpa);
        erst->erst_base = sc->xh_evpa;
        erst->erst_size = XHCI_RING_TRBS;
        xw(sc->xh_rt, XHCI_ERSTSZ, 1);
        xw64(sc->xh_rt, XHCI_ERDP, sc->xh_evpa);
        xw64(sc->xh_rt, XHCI_ERSTBA, erstpa);
        xw(sc->xh_rt, XHCI_IMOD, 4000);         /* 1 ms between interrupts */

        if (pci_msix_count(pd) > 0)
                ih = pci_msix_establish(pd, 0, 0, xhci_intr, sc, "xhci");
        else
                ih = pci_msi_establish(pd, 0, xhci_intr, sc, "xhci");
        if (ih == NULL)
                ih = pci_intx_establish(pd, 0, xhci_intr, sc, "xhci");
        if (ih == NULL) {
                printf("usb: no interrupt\n");
                goto fail;
        }
        xw(sc->xh_rt, XHCI_IMAN, XHCI_IMAN_IP | XHCI_IMAN_IE);
        xw(sc->xh_op, XHCI_USBCMD, XHCI_CMD_RS | XHCI_CMD_INTE);
        if (xhci_wait(sc->xh_op, XHCI_USBSTS, XHCI_STS_HCH, 0, 100) != 0)
                goto timeout;
        printf("usb%u: xHCI %u.%u, %u ports, %u slots%s\n", sc->xh_unit,
            xr(sc->xh_regs, 0) >> 24, (xr(sc->xh_regs, 0) >> 16) & 0xff,
            sc->xh_maxports, sc->xh_maxslots,
            sc->xh_ctxsize == 64 ? ", 64-byte contexts" : "");
        /* Power to the ports, where the controller switches it. */
        for (unsigned int n = 1; n <= sc->xh_maxports; n++) {
                uint32_t v = xr(sc->xh_op, XHCI_PORTSC(n));

                if ((v & XHCI_PS_PP) == 0)
                        xw(sc->xh_op, XHCI_PORTSC(n),
                            (v & XHCI_PS_PRESERVE) | XHCI_PS_PP);
        }
        xhci_nunits++;
        pd->pd_softc = sc;
        /* The devices there at boot, now (attach may sleep); then later. */
        xhci_scan(sc);
        (void)kthread_create(xhci_explore, sc, PRI_KERNEL, "xhci");
        return 0;
timeout:
        printf("usb%u: the controller does not answer\n", sc->xh_unit);
fail:
        kmem_free(sc, sizeof(*sc));
        return -1;
}

const struct pci_driver xhci_pci_driver = {
        "xhci", xhci_match, xhci_attach, NULL
};
