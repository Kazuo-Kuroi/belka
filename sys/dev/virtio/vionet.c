/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-22
 * SPDX-License-Identifier: MIT
 */

/*
 * Virtio network device driver (see doc/design/decisions.md, "virtio-net
 * and DLPI"). Each device is /dev/vionetN, whose streams are the shared
 * Ethernet DLPI provider's (net/dlether.c).
 *
 * Queue 0 receives and queue 1 transmits; every buffer starts with the
 * 12-byte virtio-net header, all zeros on the way out (no offloads).
 * Receive completions are handed by the queue's interrupt thread to the
 * device's kernel thread, which gives each frame to dlether_input and
 * reposts the buffers in bounded batches. Transmit uses reusable buffers,
 * and can map a large payload separately from its headers.
 *
 * Locks: vnet_rxlock (a spin lock) covers the completed receive
 * buffers, and is taken inside the receive queue's vq_lock. vnet_txlock
 * protects the transmit buffer cache and may be taken inside the TX vq_lock.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/dlether.h>
#include <sys/kmem.h>
#include <sys/kthread.h>
#include <sys/mkdev.h>
#include <sys/spinlock.h>
#include <sys/stream.h>
#include <sys/synch.h>
#include <sys/systm.h>

#include <net/net_profile.h>
#include <netinet/in.h>
#include <netinet/ip.h>

#include <machine/param.h>

#include "dev/virtio/virtioreg.h"
#include "dev/virtio/virtiovar.h"

#define VIRTIO_NET_F_MAC        5
#define VIRTIO_NET_F_STATUS     16
#define ETHERTYPE_IP            0x0800

#define VN_HDRLEN       12              /* struct virtio_net_hdr, version 1 */
#define VN_RXBUFSZ      2048
#define VN_NRX          64
#define VN_RX_BATCH     8
#define VN_TX_BATCH     8
#define VN_TX_TAIL_MIN  512
#define VN_TX_HEAD_MAX  128
#define VN_QSIZE        128
#define VN_MAXUNITS     8

struct vnet_rxbuf {
        struct vnet_rxbuf *rb_next;
        struct vionet_softc *rb_sc;
        uint32_t        rb_len;         /* what the device wrote */
        uint8_t         *rb_data;       /* VN_RXBUFSZ bytes */
};

struct vnet_txbuf {
        struct vnet_txbuf *tb_next;
        struct vionet_softc *tb_sc;
        mblk_t          *tb_payload;    /* held until the TX DMA is done */
        uint8_t         tb_data[VN_HDRLEN + ETHER_MAXFRAME];
};

struct vionet_softc {
        struct dlether  vnet_dl;
        struct virtio_softc *vnet_virtio;
        struct virtqueue *vnet_rxq;
        struct virtqueue *vnet_txq;
        unsigned int    vnet_unit;
        struct spinlock vnet_rxlock;
        struct sv       vnet_rxsv;
        struct vnet_rxbuf *vnet_rxhead;     /* completed, for the thread */
        struct vnet_rxbuf *vnet_rxtail;
        int             vnet_stopping;  /* detaching: the thread is to end */
        struct sema     vnet_exited;    /* and has */
        struct spinlock vnet_txlock;
        struct vnet_txbuf *vnet_txfree;  /* available for another frame */
        unsigned int    vnet_ntxfree;
};

/* The units, by number: a unit's number is free again once it detaches. */
static struct vionet_softc *vionet_units[VN_MAXUNITS];

/* Receive completion: from the interrupt thread, with vq_lock held. */
static void
vnet_rxdone(void *cookie, uint32_t len)
{
        struct vnet_rxbuf *rb = cookie;
        struct vionet_softc *sc = rb->rb_sc;
        int s = spin_lock(&sc->vnet_rxlock);

        NP_INC(rx_completions);
        rb->rb_len = len;
        rb->rb_next = NULL;
        if (sc->vnet_rxtail != NULL)
                sc->vnet_rxtail->rb_next = rb;
        else
                sc->vnet_rxhead = rb;
        sc->vnet_rxtail = rb;
        sv_signal(&sc->vnet_rxsv);
        spin_unlock(&sc->vnet_rxlock, s);
}

static void
vnet_txfree(void *cookie)
{
        struct vnet_txbuf *tb = cookie;

        freemsg(tb->tb_payload);
        kmem_free(tb, sizeof(*tb));
}

static struct vnet_txbuf *
vnet_txget(struct vionet_softc *sc)
{
        struct vnet_txbuf *tb;
        int s = spin_lock(&sc->vnet_txlock);

        tb = sc->vnet_txfree;
        if (tb != NULL) {
                sc->vnet_txfree = tb->tb_next;
                sc->vnet_ntxfree--;
        }
        spin_unlock(&sc->vnet_txlock, s);
        if (tb == NULL && (tb = kmem_alloc(sizeof(*tb), KM_NOSLEEP)) != NULL) {
                tb->tb_sc = sc;
                tb->tb_payload = NULL;
                memset(tb->tb_data, 0, VN_HDRLEN);
                NP_INC(tx_buffer_allocs);
        }
        return tb;
}

static void
vnet_txput(struct vnet_txbuf *tb)
{
        struct vionet_softc *sc = tb->tb_sc;
        int s;

        freemsg(tb->tb_payload);
        tb->tb_payload = NULL;
        s = spin_lock(&sc->vnet_txlock);
        if (sc->vnet_ntxfree < sc->vnet_txq->vq_size) {
                tb->tb_next = sc->vnet_txfree;
                sc->vnet_txfree = tb;
                sc->vnet_ntxfree++;
        } else {
                spin_unlock(&sc->vnet_txlock, s);
                vnet_txfree(tb);
                return;
        }
        spin_unlock(&sc->vnet_txlock, s);
}

/* Transmit completion: the frame's buffer is done with. */
static void
vnet_txdone(void *cookie, uint32_t len __unused)
{
        NP_INC(tx_completions);
        vnet_txput(cookie);
}

static void
vnet_post(struct vionet_softc *sc, struct vnet_rxbuf *rb)
{
        struct vq_seg seg = { rb->rb_data, VN_RXBUFSZ };
        uint64_t start = NP_START(rx_refill);

        if (vq_submit(sc->vnet_rxq, &seg, 0, 1, rb) != 0)
                panic("vionet%u: cannot post a receive buffer", sc->vnet_unit);
        NP_END(rx_refill, start);
}

static void
vnet_rxfree(void *cookie)
{
        struct vnet_rxbuf *rb = cookie;

        kmem_free(rb->rb_data, VN_RXBUFSZ);
        kmem_free(rb, sizeof(*rb));
}

/* The device's kernel thread: frames received, to the streams. */
static void
vnet_thread(void *arg)
{
        struct vionet_softc *sc = arg;
        struct vq_rxbuf refill[VN_RX_BATCH];

        for (;;) {
                struct vnet_rxbuf *rb, *next;
                unsigned int nrefill = 0;
                int s = spin_lock(&sc->vnet_rxlock);

                while (sc->vnet_rxhead == NULL && !sc->vnet_stopping) {
                        sv_wait(&sc->vnet_rxsv, &sc->vnet_rxlock, s);
                        s = spin_lock(&sc->vnet_rxlock);
                }
                rb = sc->vnet_rxhead;
                sc->vnet_rxhead = sc->vnet_rxtail = NULL;
                if (sc->vnet_stopping) {
                        /* Detaching: what came in goes nowhere. */
                        spin_unlock(&sc->vnet_rxlock, s);
                        for (; rb != NULL; rb = next) {
                                next = rb->rb_next;
                                vnet_rxfree(rb);
                        }
                        vsema(&sc->vnet_exited);
                        kthread_exit();
                }
                spin_unlock(&sc->vnet_rxlock, s);

                NP_INC(rx_worker_batches);
                for (; rb != NULL; rb = next) {
                        next = rb->rb_next;
                        if (rb->rb_len > VN_HDRLEN) {
                                uint64_t start = NP_START(rx_dispatch);

                                dlether_input(&sc->vnet_dl,
                                    rb->rb_data + VN_HDRLEN,
                                    rb->rb_len - VN_HDRLEN);
                                NP_END(rx_dispatch, start);
                        }
                        refill[nrefill++] = (struct vq_rxbuf){
                            { rb->rb_data, VN_RXBUFSZ }, rb };
                        /* Do not wait for more traffic to fill a batch. */
                        if (nrefill == VN_RX_BATCH || next == NULL) {
                                uint64_t start = NP_START(rx_refill);

                                if (vq_submit_rx_batch(sc->vnet_rxq, refill,
                                    nrefill) != nrefill)
                                        panic("vionet%u: cannot refill RX",
                                            sc->vnet_unit);
                                NP_END(rx_refill, start);
                                nrefill = 0;
                        }
                }
        }
}

static int
vnet_txsubmit(struct vnet_txbuf *tb, const struct vq_seg *segs, int nout)
{
        uint64_t start = NP_START(tx_submit);
        int error = vq_trysubmit_batch_notify(tb->tb_sc->vnet_txq, segs,
            nout, tb, VN_TX_BATCH);

        NP_END(tx_submit, start);
        return error;
}

/*
 * Map a large data block without copying it. The private transmit buffer
 * holds the headers. Only internal STREAMS blocks can be freed under the
 * completion lock. A short or page-spanning tail uses the copy path.
 */
static int
vnet_txsplit(struct vnet_txbuf *tb, const uint8_t *header, mblk_t *payload,
    size_t len)
{
        mblk_t *tail = payload->b_cont;
        size_t prefix = MBLKL(payload), bytes;
        uint8_t *frame = tb->tb_data + VN_HDRLEN;
        struct vq_seg segs[2];

        if ((((unsigned int)header[12] << 8) | header[13]) != ETHERTYPE_IP ||
            tail == NULL || tail->b_cont != NULL ||
            prefix < IP_MINHLEN || prefix > VN_TX_HEAD_MAX ||
            DB_TYPE(payload) != M_DATA || DB_TYPE(tail) != M_DATA ||
            ((payload->b_datap->db_flags | tail->b_datap->db_flags) &
            DBF_EXT) != 0 ||
            payload->b_rptr[offsetof(struct ip, ip_p)] != IPPROTO_TCP)
                return -1;
        bytes = MBLKL(tail);
        if (bytes < VN_TX_TAIL_MIN || ETHER_HDRLEN + prefix + bytes != len ||
            ((uintptr_t)tail->b_rptr & PAGEOFFSET) + bytes > PAGESIZE ||
            ((uintptr_t)tb->tb_data & PAGEOFFSET) + VN_HDRLEN +
            ETHER_HDRLEN + prefix > PAGESIZE)
                return -1;

        memcpy(frame, header, ETHER_HDRLEN);
        memcpy(frame + ETHER_HDRLEN, payload->b_rptr, prefix);
        NP_ADD(tx_copy_bytes, ETHER_HDRLEN + prefix);
        segs[0] = (struct vq_seg){ tb->tb_data, VN_HDRLEN + ETHER_HDRLEN +
            prefix };
        segs[1] = (struct vq_seg){ tail->b_rptr, bytes };
        tb->tb_payload = payload;
        if (vnet_txsubmit(tb, segs, 2) != 0) {
                tb->tb_payload = NULL;
                return -1;
        }
        NP_INC(tx_direct_frames);
        NP_ADD(tx_direct_bytes, bytes);
        return 0;
}

/* A frame out. Takes ownership of the chain only for payload DMA. */
static int
vnet_output_msg(struct dlether *de, const uint8_t *header,
    mblk_t **payload, size_t len)
{
        struct vionet_softc *sc = de->de_softc;
        struct vnet_txbuf *tb;
        struct vq_seg seg;
        int error;

        if (len > ETHER_MAXFRAME || (tb = vnet_txget(sc)) == NULL) {
                NP_INC(tx_errors);
                return -1;
        }
        if (sc->vnet_txq->vq_indirect != NULL &&
            len >= ETHER_HDRLEN + VN_TX_TAIL_MIN &&
            vnet_txsplit(tb, header, *payload, len) == 0) {
                *payload = NULL;
                return 0;
        }

        dlether_copy_frame(tb->tb_data + VN_HDRLEN, header, *payload, len);
        NP_ADD(tx_copy_bytes, len);
        seg.vs_buf = tb->tb_data;
        seg.vs_len = VN_HDRLEN + len;
        error = vnet_txsubmit(tb, &seg, 1);
        if (error != 0) {
                if (error == 1)
                        NP_INC(tx_ring_full);
                else
                        NP_INC(tx_errors);
                vnet_txput(tb);
                return -1;
        }
        return 0;
}

int
vionet_attach(struct virtio_softc *vsc)
{
        struct vionet_softc *sc;
        uint64_t features;
        const char *name;

        unsigned int unit;

        for (unit = 0; unit < VN_MAXUNITS && vionet_units[unit] != NULL;
            unit++)
                continue;
        if (unit == VN_MAXUNITS) {
                printf("vionet: too many devices\n");
                return -1;
        }
        features = virtio_negotiate(vsc,
            ((uint64_t)1 << VIRTIO_NET_F_MAC) |
            ((uint64_t)1 << VIRTIO_NET_F_STATUS) |
            ((uint64_t)1 << VIRTIO_F_INDIRECT_DESC));
        if (features == 0 || !virtio_has_feature(vsc, VIRTIO_NET_F_MAC)) {
                printf("vionet: feature negotiation failed\n");
                return -1;
        }
        sc = kmem_zalloc(sizeof(*sc), KM_SLEEP);
        sc->vnet_virtio = vsc;
        sc->vnet_unit = unit;
        spinlock_init(&sc->vnet_rxlock, "vionetrx");
        spinlock_init(&sc->vnet_txlock, "vionettx");
        sv_init(&sc->vnet_rxsv, "vionetrx");
        sema_init(&sc->vnet_exited, 0, "vionetexit");
        snprintf(sc->vnet_dl.de_name, sizeof(sc->vnet_dl.de_name),
            "vionet%u", sc->vnet_unit);
        name = sc->vnet_dl.de_name;
        for (int i = 0; i < ETHER_ADDRLEN; i++)
                sc->vnet_dl.de_addr[i] = (uint8_t)virtio_cfg_read(vsc, i, 1);
        sc->vnet_dl.de_output_msg = vnet_output_msg;
        sc->vnet_dl.de_softc = sc;
        sc->vnet_rxq = virtio_alloc_vq(vsc, 0, VN_QSIZE, vnet_rxdone, name);
        sc->vnet_txq = virtio_alloc_vq(vsc, 1, VN_QSIZE, vnet_txdone, name);
        if (sc->vnet_rxq == NULL || sc->vnet_txq == NULL) {
                printf("%s: cannot set up its queues\n", name);
                kmem_free(sc, sizeof(*sc));
                return -1;
        }
        vq_alloc_indirect(sc->vnet_txq);
        vsc->vs_child = sc;
        virtio_ready(vsc);
        for (int i = 0; i < VN_NRX; i++) {
                struct vnet_rxbuf *rb = kmem_zalloc(sizeof(*rb), KM_SLEEP);

                rb->rb_sc = sc;
                rb->rb_data = kmem_alloc(VN_RXBUFSZ, KM_SLEEP);
                vnet_post(sc, rb);
        }
        if (dlether_register(&sc->vnet_dl, DEV_VIONET_MAJOR,
            sc->vnet_unit) != 0)
                return -1;
        vionet_units[unit] = sc;
        (void)kthread_create(vnet_thread, sc, PRI_KERNEL + 5, name);
        printf("%s: address %02x:%02x:%02x:%02x:%02x:%02x\n", name,
            sc->vnet_dl.de_addr[0], sc->vnet_dl.de_addr[1],
            sc->vnet_dl.de_addr[2], sc->vnet_dl.de_addr[3],
            sc->vnet_dl.de_addr[4], sc->vnet_dl.de_addr[5]);
        return 0;
}

/*
 * Let the device go (virtio_pci_detach, for a user claim): EBUSY while
 * a stream has its interface open (a plumbed IP among them). Otherwise
 * its interface is taken away, the device reset (no more DMA), the
 * queues' interrupts let go, the thread stopped, and the queues taken
 * apart with every buffer; its unit number is free again.
 */
int
vionet_detach(struct virtio_softc *vsc)
{
        struct vionet_softc *sc = vsc->vs_child;
        int error, s;

        if ((error = dlether_unregister(&sc->vnet_dl)) != 0)
                return error;
        vq_cancel_notify(sc->vnet_txq);
        virtio_reset(vsc);
        vq_release_intr(sc->vnet_rxq);
        vq_release_intr(sc->vnet_txq);
        s = spin_lock(&sc->vnet_rxlock);
        sc->vnet_stopping = 1;
        sv_signal(&sc->vnet_rxsv);
        spin_unlock(&sc->vnet_rxlock, s);
        psema(&sc->vnet_exited);
        vq_teardown(sc->vnet_rxq, vnet_rxfree);
        vq_teardown(sc->vnet_txq, vnet_txfree);
        while (sc->vnet_txfree != NULL) {
                struct vnet_txbuf *tb = sc->vnet_txfree;

                sc->vnet_txfree = tb->tb_next;
                vnet_txfree(tb);
        }
        vionet_units[sc->vnet_unit] = NULL;
        vsc->vs_child = NULL;
        kmem_free(sc, sizeof(*sc));
        return 0;
}
