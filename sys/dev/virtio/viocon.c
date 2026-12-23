/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-23
 * SPDX-License-Identifier: MIT
 */

/*
 * Virtio console: one port, a terminal at /dev/vcon0 (kern/tty_dev.c).
 * Its receive queue takes buffers the device fills with what the host
 * side types; its transmit queue, what the terminal writes. The line
 * discipline writes with the terminal's lock held, so output goes into
 * a ring here, and a kernel thread moves it to the device a buffer at a
 * time; the same thread hands what came in to tty_input and gives the
 * buffers back. With VIRTIO_CONSOLE_F_SIZE the window size is the
 * device's. Multiple ports and emergency writes are not used.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/kmem.h>
#include <sys/kthread.h>
#include <sys/spinlock.h>
#include <sys/synch.h>
#include <sys/systm.h>
#include <sys/tty.h>

#include <machine/param.h>
#include <vm/page.h>

#include "dev/virtio/virtioreg.h"
#include "dev/virtio/virtiovar.h"

#define VIRTIO_CONSOLE_F_SIZE           0
#define VIRTIO_CONSOLE_CFG_COLS         0       /* 16 bits */
#define VIRTIO_CONSOLE_CFG_ROWS         2       /* 16 bits */

#define VIOCON_NRX      8               /* receive buffers */
#define VIOCON_RXLEN    128
#define VIOCON_RING     4096            /* output waiting for the device */
#define VIOCON_TXLEN    1024            /* written to it at once */

struct viocon_softc;

struct viocon_rx {
        uint8_t         *rx_buf;        /* VIOCON_RXLEN, in vc_page */
        struct viocon_softc *rx_sc;
        unsigned int    rx_index;
        uint32_t        rx_len;
};

struct viocon_softc {
        struct virtqueue *vc_rxq, *vc_txq;
        struct tty      vc_tty;
        struct sema     vc_work;        /* input, output, or a write done */
        volatile uint32_t vc_rxdone;    /* receive buffers filled, by bit */
        volatile int    vc_txdone;      /* the transmit buffer came back */
        int             vc_txbusy;      /* with the device; thread's own */
        size_t          vc_txlen;
        struct spinlock vc_lock;        /* the ring */
        char            vc_ring[VIOCON_RING];
        size_t          vc_head, vc_count;
        char            *vc_tx;         /* VIOCON_TXLEN, in vc_page */
        struct page     *vc_page;       /* the buffers: none crosses a page */
        struct viocon_rx vc_rx[VIOCON_NRX];
};

CTASSERT(VIOCON_NRX <= 32);
CTASSERT(VIOCON_NRX * VIOCON_RXLEN + VIOCON_TXLEN <= PAGESIZE);

/* Completions: from the queues' interrupt threads, with vq_lock held. */
static void
viocon_rxdone(void *cookie, uint32_t len)
{
        struct viocon_rx *rx = cookie;

        rx->rx_len = len < VIOCON_RXLEN ? len : VIOCON_RXLEN;
        __atomic_or_fetch(&rx->rx_sc->vc_rxdone, 1u << rx->rx_index,
            __ATOMIC_RELEASE);
        vsema(&rx->rx_sc->vc_work);
}

static void
viocon_txdone(void *cookie, uint32_t len __unused)
{
        struct viocon_softc *vc = cookie;

        __atomic_store_n(&vc->vc_txdone, 1, __ATOMIC_RELEASE);
        vsema(&vc->vc_work);
}

/* The line discipline's output, into the ring. t_lock is held. */
static void
viocon_output(struct tty *tp, const char *buf, size_t n)
{
        struct viocon_softc *vc = tp->t_softc;
        int s = spin_lock(&vc->vc_lock);

        for (size_t i = 0; i < n && vc->vc_count < VIOCON_RING; i++) {
                vc->vc_ring[(vc->vc_head + vc->vc_count) % VIOCON_RING] =
                    buf[i];
                vc->vc_count++;
        }
        spin_unlock(&vc->vc_lock, s);
        vsema(&vc->vc_work);
}

static size_t
viocon_outspace(struct tty *tp)
{
        struct viocon_softc *vc = tp->t_softc;
        int s = spin_lock(&vc->vc_lock);
        size_t room = VIOCON_RING - vc->vc_count;

        spin_unlock(&vc->vc_lock, s);
        return room;
}

static int
viocon_give(struct viocon_softc *vc, unsigned int i)
{
        struct vq_seg seg;

        seg.vs_buf = vc->vc_rx[i].rx_buf;
        seg.vs_len = VIOCON_RXLEN;
        return vq_submit(vc->vc_rxq, &seg, 0, 1, &vc->vc_rx[i]);
}

/* Start a write of what the ring holds, if none is in flight. */
static void
viocon_start(struct viocon_softc *vc)
{
        struct vq_seg seg;
        size_t n;
        int s;

        if (vc->vc_txbusy)
                return;
        s = spin_lock(&vc->vc_lock);
        n = vc->vc_count < VIOCON_TXLEN ? vc->vc_count : VIOCON_TXLEN;
        for (size_t i = 0; i < n; i++)
                vc->vc_tx[i] = vc->vc_ring[(vc->vc_head + i) % VIOCON_RING];
        spin_unlock(&vc->vc_lock, s);
        if (n == 0)
                return;
        seg.vs_buf = vc->vc_tx;
        seg.vs_len = n;
        if (vq_submit(vc->vc_txq, &seg, 1, 0, vc) != 0)
                return;
        vc->vc_txlen = n;
        vc->vc_txbusy = 1;
}

static void
viocon_thread(void *arg)
{
        struct viocon_softc *vc = arg;

        for (;;) {
                uint32_t done;

                psema(&vc->vc_work);
                done = __atomic_exchange_n(&vc->vc_rxdone, 0,
                    __ATOMIC_ACQUIRE);
                for (unsigned int i = 0; i < VIOCON_NRX; i++) {
                        if ((done & (1u << i)) == 0)
                                continue;
                        for (uint32_t k = 0; k < vc->vc_rx[i].rx_len; k++)
                                tty_input(&vc->vc_tty, vc->vc_rx[i].rx_buf[k]);
                        (void)viocon_give(vc, i);
                }
                if (vc->vc_txbusy &&
                    __atomic_exchange_n(&vc->vc_txdone, 0, __ATOMIC_ACQUIRE)) {
                        int s = spin_lock(&vc->vc_lock);

                        vc->vc_head = (vc->vc_head + vc->vc_txlen) %
                            VIOCON_RING;
                        vc->vc_count -= vc->vc_txlen;
                        spin_unlock(&vc->vc_lock, s);
                        vc->vc_txbusy = 0;
                        mutex_lock(&vc->vc_tty.t_lock);
                        sv_broadcast(&vc->vc_tty.t_outsv);
                        mutex_unlock(&vc->vc_tty.t_lock);
                }
                viocon_start(vc);
        }
}

int
viocon_attach(struct virtio_softc *sc)
{
        struct viocon_softc *vc;
        uint64_t features;

        features = virtio_negotiate(sc,
            (uint64_t)1 << VIRTIO_CONSOLE_F_SIZE);
        if (features == 0) {
                printf("viocon: feature negotiation failed\n");
                return -1;
        }
        vc = kmem_zalloc(sizeof(*vc), KM_SLEEP);
        if ((vc->vc_page = page_alloc(0, 0)) == NULL) {
                kmem_free(vc, sizeof(*vc));
                return -1;
        }
        vc->vc_tx = (char *)page_to_kva(vc->vc_page);
        for (unsigned int i = 0; i < VIOCON_NRX; i++)
                vc->vc_rx[i].rx_buf = (uint8_t *)vc->vc_tx + VIOCON_TXLEN +
                    i * VIOCON_RXLEN;
        sema_init(&vc->vc_work, 0, "viocon");
        spinlock_init(&vc->vc_lock, "viocon");
        vc->vc_rxq = virtio_alloc_vq(sc, 0, VIOCON_NRX, viocon_rxdone,
            "viocon rx");
        vc->vc_txq = virtio_alloc_vq(sc, 1, 4, viocon_txdone, "viocon tx");
        if (vc->vc_rxq == NULL || vc->vc_txq == NULL) {
                page_free(vc->vc_page, 0);
                kmem_free(vc, sizeof(*vc));
                return -1;
        }
        tty_init(&vc->vc_tty);
        vc->vc_tty.t_output = viocon_output;
        vc->vc_tty.t_outspace = viocon_outspace;
        vc->vc_tty.t_softc = vc;
        if (virtio_has_feature(sc, VIRTIO_CONSOLE_F_SIZE)) {
                vc->vc_tty.t_winsize.ws_col = (unsigned short)
                    virtio_cfg_read(sc, VIRTIO_CONSOLE_CFG_COLS, 2);
                vc->vc_tty.t_winsize.ws_row = (unsigned short)
                    virtio_cfg_read(sc, VIRTIO_CONSOLE_CFG_ROWS, 2);
        }
        sc->vs_child = vc;
        virtio_ready(sc);
        for (unsigned int i = 0; i < VIOCON_NRX && i < vc->vc_rxq->vq_size;
            i++) {
                vc->vc_rx[i].rx_sc = vc;
                vc->vc_rx[i].rx_index = i;
                if (viocon_give(vc, i) != 0)
                        break;
        }
        if (kthread_create(viocon_thread, vc, PRI_KERNEL + 5,
            "viocon") == NULL) {
                printf("viocon: no thread\n");
                return -1;
        }
        if (ttydev_register(&vc->vc_tty, "vcon0") < 0) {
                printf("viocon: no terminal unit\n");
                return -1;
        }
        printf("viocon: virtio console, /dev/vcon0\n");
        return 0;
}
