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
 * Queue 0 receives and queue 1 transmits; every frame starts with the
 * 12-byte virtio-net header. Receive buffers are a page each. Receive
 * completions are handed by the queue's interrupt thread to the
 * device's kernel thread, which gives each frame to dlether's receive
 * coalescing (a frame in one buffer; back-to-back TCP segments go up as
 * one) or straight to dlether_inputv (a merged one), and reposts the
 * buffers in bounded batches, once coalescing has let go of them.
 * Transmit uses reusable buffers, and can map a large payload separately
 * from its headers.
 *
 * Offloads (see doc/design/decisions.md, "virtio-net offloads"), as
 * far as the device has them: it finishes TCP and UDP checksums IP left
 * partial and cuts TSO segments (CSUM, HOST_TSO4/6), whose headers go in
 * the transmit buffer and whose data blocks are mapped as they are; and
 * it hands over checked frames and, with merged receive buffers, TCP
 * segments merged up to 64 KB (GUEST_CSUM, GUEST_TSO4/6, MRG_RXBUF),
 * which arrive spread over several buffers and go up as one datagram.
 *
 * Locks: vnet_rxlock (a spin lock) covers the completed receive
 * buffers, and is taken inside the receive queue's vq_lock. vnet_txlock
 * protects the transmit buffer cache and may be taken inside the TX vq_lock.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/dlether.h>
#include <sys/dlpi.h>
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

#include <vm/page.h>

#include "dev/virtio/virtioreg.h"
#include "dev/virtio/virtiovar.h"

#define VIRTIO_NET_F_CSUM       0
#define VIRTIO_NET_F_GUEST_CSUM 1
#define VIRTIO_NET_F_MAC        5
#define VIRTIO_NET_F_GUEST_TSO4 7
#define VIRTIO_NET_F_GUEST_TSO6 8
#define VIRTIO_NET_F_HOST_TSO4  11
#define VIRTIO_NET_F_HOST_TSO6  12
#define VIRTIO_NET_F_MRG_RXBUF  15
#define VIRTIO_NET_F_STATUS     16
#define ETHERTYPE_IP            0x0800

/* struct virtio_net_hdr, version 1: its fields, little-endian. */
#define VN_HDRLEN       12
#define VNH_FLAGS       0
#define VNH_GSO_TYPE    1
#define VNH_HDR_LEN     2
#define VNH_GSO_SIZE    4
#define VNH_CSUM_START  6
#define VNH_CSUM_OFFSET 8
#define VNH_NUM_BUFFERS 10
#define VNH_F_NEEDS_CSUM 0x01
#define VNH_F_DATA_VALID 0x02
#define VNH_GSO_TCPV4   1
#define VNH_GSO_TCPV6   4

#define VN_RXBUFSZ      PAGESIZE
#define VN_MAXRXBUFS    20              /* buffers a merged frame may take */
#define VN_TX_MAXSEGS   32
#define VN_TSO_MAX      65535
#define VN_RX_BATCH     8
#define VN_RX_HOLD      48              /* buffers coalescing may hold */
#define VN_TX_BATCH     8
#define VN_TX_TAIL_MIN  512
#define VN_TX_HEAD_MAX  128
#define VN_QSIZE        128
#define VN_MAXUNITS     8

struct vnet_rxbuf {
        struct vnet_rxbuf *rb_next;
        struct vionet_softc *rb_sc;
        uint32_t        rb_len;         /* what the device wrote */
        uint8_t         *rb_data;       /* VN_RXBUFSZ bytes, a page */
        struct page     *rb_page;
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
        int             vnet_mrg;       /* merged receive buffers */
        /* The thread's: a frame whose buffers are still arriving. */
        struct vnet_rxbuf *vnet_pkt[VN_MAXRXBUFS];
        unsigned int    vnet_npkt;      /* buffers of it seen */
        unsigned int    vnet_want;      /* buffers it takes */
        struct dlether_lro vnet_lro;    /* the thread's coalescing */
};

static uint16_t
vn_get16(const uint8_t *p)
{
        return (uint16_t)(p[0] | p[1] << 8);
}

static void
vn_put16(uint8_t *p, unsigned int v)
{
        p[0] = (uint8_t)v;
        p[1] = (uint8_t)(v >> 8);
}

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

        page_free(rb->rb_page, 0);
        kmem_free(rb, sizeof(*rb));
}

/*
 * A whole frame of n buffers: to the streams, with what the header says
 * about its checksum and segments.
 */
static void
vnet_dispatch(struct vionet_softc *sc, struct vnet_rxbuf **pkt, unsigned int n)
{
        struct dlether_seg segs[VN_MAXRXBUFS];
        const uint8_t *h = pkt[0]->rb_data;
        unsigned int offload = 0, mss = 0, gso;
        size_t total = 0;
        uint64_t start;

        if (pkt[0]->rb_len <= VN_HDRLEN)
                return;
        for (unsigned int i = 0; i < n; i++) {
                size_t skip = i == 0 ? VN_HDRLEN : 0;

                segs[i] = (struct dlether_seg){ pkt[i]->rb_data + skip,
                    pkt[i]->rb_len - skip };
                total += segs[i].dg_len;
        }
        if ((h[VNH_FLAGS] & VNH_F_DATA_VALID) != 0)
                offload |= MSGO_CKVALID;
        if ((h[VNH_FLAGS] & VNH_F_NEEDS_CSUM) != 0)
                offload |= MSGO_CKPART;
        gso = h[VNH_GSO_TYPE] & 0x7f;
        if ((gso == VNH_GSO_TCPV4 || gso == VNH_GSO_TCPV6) &&
            (mss = vn_get16(h + VNH_GSO_SIZE)) != 0)
                offload |= MSGO_TSO;
        start = NP_START(rx_dispatch);
        if (n == 1 && (offload & MSGO_TSO) == 0) {
                dlether_lro_input(&sc->vnet_dl, &sc->vnet_lro,
                    pkt[0]->rb_data + VN_HDRLEN, segs[0].dg_len, offload);
        } else {
                /* In order: what coalescing holds goes up first. */
                dlether_lro_flush(&sc->vnet_dl, &sc->vnet_lro);
                dlether_inputv(&sc->vnet_dl, segs, (int)n, total, offload,
                    mss);
        }
        NP_END(rx_dispatch, start);
}

/*
 * A completed buffer, in order. A frame takes the number of buffers its
 * first one says (one without merged buffers); when it has them all it
 * goes up, and its buffers join refill. One that would take more than
 * VN_MAXRXBUFS is dropped, its buffers still reposted.
 */
static void
vnet_rxbuf_in(struct vionet_softc *sc, struct vnet_rxbuf *rb,
    struct vq_rxbuf *refill, unsigned int *nrefill)
{
        if (sc->vnet_npkt == 0) {
                unsigned int n = 1;

                if (sc->vnet_mrg && rb->rb_len >= VN_HDRLEN &&
                    (n = vn_get16(rb->rb_data + VNH_NUM_BUFFERS)) == 0)
                        n = 1;
                sc->vnet_want = n;
        }
        if (sc->vnet_npkt < VN_MAXRXBUFS)
                sc->vnet_pkt[sc->vnet_npkt] = rb;
        else
                refill[(*nrefill)++] = (struct vq_rxbuf){
                    { rb->rb_data, VN_RXBUFSZ }, rb };
        if (++sc->vnet_npkt < sc->vnet_want)
                return;
        if (sc->vnet_want <= VN_MAXRXBUFS)
                vnet_dispatch(sc, sc->vnet_pkt, sc->vnet_want);
        for (unsigned int i = 0; i < sc->vnet_npkt && i < VN_MAXRXBUFS; i++)
                refill[(*nrefill)++] = (struct vq_rxbuf){
                    { sc->vnet_pkt[i]->rb_data, VN_RXBUFSZ }, sc->vnet_pkt[i] };
        sc->vnet_npkt = sc->vnet_want = 0;
}

/* The device's kernel thread: frames received, to the streams. */
static void
vnet_thread(void *arg)
{
        struct vionet_softc *sc = arg;
        struct vq_rxbuf refill[VN_RX_HOLD + VN_MAXRXBUFS];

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
                        for (unsigned int i = 0; i < sc->vnet_npkt &&
                            i < VN_MAXRXBUFS; i++)
                                vnet_rxfree(sc->vnet_pkt[i]);
                        sc->vnet_npkt = 0;
                        vsema(&sc->vnet_exited);
                        kthread_exit();
                }
                spin_unlock(&sc->vnet_rxlock, s);

                NP_INC(rx_worker_batches);
                for (; rb != NULL; rb = next) {
                        next = rb->rb_next;
                        vnet_rxbuf_in(sc, rb, refill, &nrefill);
                        /*
                         * Do not wait for more traffic to fill a batch;
                         * while coalescing holds buffers, let the batch
                         * grow to VN_RX_HOLD. They are let go of first.
                         */
                        if (nrefill != 0 && (next == NULL ||
                            nrefill >= VN_RX_HOLD ||
                            (nrefill >= VN_RX_BATCH &&
                            sc->vnet_lro.lr_n == 0))) {
                                uint64_t start;

                                dlether_lro_flush(&sc->vnet_dl,
                                    &sc->vnet_lro);
                                start = NP_START(rx_refill);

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

/*
 * The virtio-net header for a datagram (its first block holding the IP
 * and transport headers): what IP left for the device, a checksum to
 * finish and segments to cut. 0, or -1 if it cannot be described.
 */
static int
vnet_txhdr(const mblk_t *mp, uint8_t *h)
{
        const uint8_t *ip = mp->b_rptr;
        size_t have = MBLKL(mp), hl, thl;
        uint8_t proto;
        int v6;

        memset(h, 0, VN_HDRLEN);
        if ((mp->b_offload & (MSGO_CKPART | MSGO_TSO)) == 0)
                return 0;
        if (have < 20)
                return -1;
        v6 = (ip[0] >> 4) == 6;
        hl = v6 ? 40 : (size_t)(ip[0] & 0x0f) * 4;
        proto = v6 ? ip[6] : ip[9];
        if (hl < 20 || have < hl + 8 ||
            (proto != IPPROTO_TCP && proto != IPPROTO_UDP))
                return -1;
        if ((mp->b_offload & MSGO_CKPART) != 0) {
                h[VNH_FLAGS] = VNH_F_NEEDS_CSUM;
                vn_put16(h + VNH_CSUM_START, ETHER_HDRLEN + hl);
                vn_put16(h + VNH_CSUM_OFFSET, proto == IPPROTO_TCP ? 16 : 6);
        }
        if ((mp->b_offload & MSGO_TSO) != 0) {
                if (proto != IPPROTO_TCP || have < hl + 20 ||
                    (mp->b_offload & MSGO_CKPART) == 0 || mp->b_mss == 0)
                        return -1;
                thl = (size_t)(ip[hl + 12] >> 4) * 4;
                if (thl < 20 || have < hl + thl)
                        return -1;
                h[VNH_GSO_TYPE] = v6 ? VNH_GSO_TCPV6 : VNH_GSO_TCPV4;
                vn_put16(h + VNH_HDR_LEN, ETHER_HDRLEN + hl + thl);
                vn_put16(h + VNH_GSO_SIZE, mp->b_mss);
        }
        return 0;
}

/*
 * A large frame (TSO): the headers in the transmit buffer, each data
 * block mapped as it is. A chain with external or too many blocks is
 * copied into one block first. Takes the chain on success.
 */
static int
vnet_txgather(struct vnet_txbuf *tb, const uint8_t *header, mblk_t **payload)
{
        struct vq_seg segs[VN_TX_MAXSEGS];
        mblk_t *own = *payload;
        int n = 0, error;

        for (mblk_t *bp = own; bp != NULL; bp = bp->b_cont)
                if (++n >= VN_TX_MAXSEGS || DB_TYPE(bp) != M_DATA ||
                    (bp->b_datap->db_flags & DBF_EXT) != 0) {
                        if ((own = msgpullup(*payload, -1)) == NULL)
                                return -1;
                        break;
                }
        memcpy(tb->tb_data + VN_HDRLEN, header, ETHER_HDRLEN);
        segs[0] = (struct vq_seg){ tb->tb_data, VN_HDRLEN + ETHER_HDRLEN };
        n = 1;
        for (mblk_t *bp = own; bp != NULL; bp = bp->b_cont)
                if (MBLKL(bp) != 0)
                        segs[n++] = (struct vq_seg){ bp->b_rptr, MBLKL(bp) };
        tb->tb_payload = own;
        if ((error = vq_trysubmit_chain(tb->tb_sc->vnet_txq, segs, n, tb,
            VN_TX_BATCH)) != 0) {
                tb->tb_payload = NULL;
                if (own != *payload)
                        freemsg(own);
                return error;
        }
        if (own != *payload)
                freemsg(*payload);
        *payload = NULL;
        NP_INC(tx_direct_frames);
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
        uint8_t h[VN_HDRLEN];
        size_t want;
        int error, tso = ((*payload)->b_offload & MSGO_TSO) != 0;

        /* The headers the device reads, in the first block. */
        want = msgdsize(*payload);
        if (want > 128)
                want = 128;
        if (((*payload)->b_offload & (MSGO_CKPART | MSGO_TSO)) != 0 &&
            MBLKL(*payload) < want && !pullupmsg(*payload, (ssize_t)want)) {
                NP_INC(tx_errors);
                return -1;
        }
        if ((len > ETHER_MAXFRAME && !tso) || len > ETHER_HDRLEN + VN_TSO_MAX ||
            vnet_txhdr(*payload, h) != 0 || (tb = vnet_txget(sc)) == NULL) {
                NP_INC(tx_errors);
                return -1;
        }
        memcpy(tb->tb_data, h, VN_HDRLEN);
        if (tso || len > ETHER_MAXFRAME) {
                if ((error = vnet_txgather(tb, header, payload)) != 0) {
                        if (error == 1)
                                NP_INC(tx_ring_full);
                        else
                                NP_INC(tx_errors);
                        vnet_txput(tb);
                        return -1;
                }
                return 0;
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
        features = ((uint64_t)1 << VIRTIO_NET_F_MAC) |
            ((uint64_t)1 << VIRTIO_NET_F_STATUS) |
            ((uint64_t)1 << VIRTIO_F_INDIRECT_DESC) |
            ((uint64_t)1 << VIRTIO_NET_F_CSUM) |
            ((uint64_t)1 << VIRTIO_NET_F_HOST_TSO4) |
            ((uint64_t)1 << VIRTIO_NET_F_HOST_TSO6) |
            ((uint64_t)1 << VIRTIO_NET_F_GUEST_CSUM);
        /* Merged segments come only into merged receive buffers. */
        if ((virtio_offered(vsc) &
            ((uint64_t)1 << VIRTIO_NET_F_MRG_RXBUF)) != 0)
                features |= ((uint64_t)1 << VIRTIO_NET_F_MRG_RXBUF) |
                    ((uint64_t)1 << VIRTIO_NET_F_GUEST_TSO4) |
                    ((uint64_t)1 << VIRTIO_NET_F_GUEST_TSO6);
        features = virtio_negotiate(vsc, features);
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
        sc->vnet_mrg = virtio_has_feature(vsc, VIRTIO_NET_F_MRG_RXBUF);
        if (virtio_has_feature(vsc, VIRTIO_NET_F_CSUM)) {
                sc->vnet_dl.de_offload = DL_OFFLOAD_CSUM4 | DL_OFFLOAD_CSUM6;
                if (virtio_has_feature(vsc, VIRTIO_NET_F_HOST_TSO4))
                        sc->vnet_dl.de_offload |= DL_OFFLOAD_TSO4;
                if (virtio_has_feature(vsc, VIRTIO_NET_F_HOST_TSO6))
                        sc->vnet_dl.de_offload |= DL_OFFLOAD_TSO6;
                sc->vnet_dl.de_tso_max = VN_TSO_MAX;
        }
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
        for (int i = 0; i < sc->vnet_rxq->vq_size; i++) {
                struct vnet_rxbuf *rb = kmem_zalloc(sizeof(*rb), KM_SLEEP);

                rb->rb_sc = sc;
                if ((rb->rb_page = page_alloc(0, 0)) == NULL) {
                        /* Fewer buffers, if memory is that short. */
                        kmem_free(rb, sizeof(*rb));
                        break;
                }
                rb->rb_data = page_to_kva(rb->rb_page);
                vnet_post(sc, rb);
        }
        if (dlether_register(&sc->vnet_dl, DEV_VIONET_MAJOR,
            sc->vnet_unit) != 0)
                return -1;
        vionet_units[unit] = sc;
        (void)kthread_create(vnet_thread, sc, PRI_KERNEL + 5, name);
        printf("%s: address %02x:%02x:%02x:%02x:%02x:%02x%s%s%s\n", name,
            sc->vnet_dl.de_addr[0], sc->vnet_dl.de_addr[1],
            sc->vnet_dl.de_addr[2], sc->vnet_dl.de_addr[3],
            sc->vnet_dl.de_addr[4], sc->vnet_dl.de_addr[5],
            sc->vnet_dl.de_offload != 0 ? ", checksums" : "",
            (sc->vnet_dl.de_offload & DL_OFFLOAD_TSO4) != 0 ? ", TSO" : "",
            virtio_has_feature(vsc, VIRTIO_NET_F_GUEST_TSO4) ?
            ", large receive" : "");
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
