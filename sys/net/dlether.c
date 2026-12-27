/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-24
 * SPDX-License-Identifier: MIT
 */

/*
 * The Ethernet DLPI provider (see <sys/dlether.h>): DLPI version 2,
 * style 1, connectionless, for every Ethernet driver (virtio-net's,
 * Intel's). It was vionet's own, from 2026-11-22 (doc/design/decisions.md,
 * "virtio-net and DLPI"), until a second driver needed it.
 *
 * Each open of /dev/<name> is a stream of its own, bound to an Ethernet
 * type with DL_BIND_REQ, or taking every type with DL_PROMISCON_REQ.
 * dlether_input() copies a frame into a DL_UNITDATA_IND for every
 * stream that wants it; DL_UNITDATA_REQ prepares an Ethernet header
 * and presents the outgoing frame to the driver.
 *
 * Locks: de_lock (a mutex) covers the list of streams and their state;
 * dlether_input holds it while it puts frames to the streams (a put
 * never waits), and the driver's de_promisc is called with it held.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/dlether.h>
#include <sys/dlpi.h>
#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/mkdev.h>
#include <sys/stream.h>
#include <sys/strsubr.h>
#include <sys/synch.h>
#include <sys/systm.h>

#include <net/net_profile.h>

#include <machine/atomic.h>

#define DE_DLADDRLEN    (ETHER_ADDRLEN + 2)     /* address, then type */
#define DE_MAXMULTI     16              /* groups a stream may enable */
#define DE_MAXGROUPS    64              /* told the driver, at most */

/* One open stream. */
struct dlether_stream {
        struct dlether_stream *ds_next;
        struct dlether  *ds_de;
        queue_t         *ds_rq;
        int             ds_state;       /* DL_UNBOUND, DL_IDLE */
        uint16_t        ds_sap;
        int             ds_promisc_phys;
        int             ds_promisc_sap;
        int             ds_promisc_multi;
        int             ds_nmulti;
        uint8_t         ds_multi[DE_MAXMULTI][ETHER_ADDRLEN];
        int             ds_offload;     /* asked DL_OFFLOAD_REQ: takes
                                           merged TCP datagrams */
};

/*
 * Whether received TCP segments may be merged: every stream that could
 * get IP or IPv6 frames has asked for offloads (de_lock held).
 */
static void
de_lro_update(struct dlether *de)
{
        int ok = 1;

        for (struct dlether_stream *ds = de->de_streams; ds != NULL;
            ds = ds->ds_next)
                if (!ds->ds_offload && (ds->ds_promisc_sap ||
                    (ds->ds_state == DL_IDLE && (ds->ds_sap == 0x0800 ||
                    ds->ds_sap == 0x86dd))))
                        ok = 0;
        de->de_lro_ok = ok;
}

static const uint8_t de_broadcast[ETHER_ADDRLEN] = {
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff
};

static int de_open(queue_t *, dev_t *, int, int, struct cred *);
static int de_close(queue_t *, int, struct cred *);
static int de_rput(queue_t *, mblk_t *);
static int de_wput(queue_t *, mblk_t *);
static int de_has_multi(const struct dlether_stream *, const uint8_t *);
static void de_multi_update(struct dlether *);

static struct module_info de_minfo = {
        0x4445, "dlether", 0, INFPSZ, 65536, 4096
};
static struct qinit de_rinit = {
        de_rput, NULL, de_open, de_close, NULL, &de_minfo, NULL
};
static struct qinit de_winit = {
        de_wput, NULL, NULL, NULL, NULL, &de_minfo, NULL
};
static struct streamtab dlether_info = { &de_rinit, &de_winit, NULL, NULL };

int
dlether_register(struct dlether *de, unsigned int major, unsigned int unit)
{
        mutex_init(&de->de_lock, "dlether");
        de->de_gone = 0;
        if ((de->de_strdev = strdev_register(de->de_name, &dlether_info,
            SQLVL_QPAIR, major, unit, 0600, de)) == NULL) {
                printf("%s: no room for its device\n", de->de_name);
                return -1;
        }
        return 0;
}

/*
 * Take /dev/<name> away, for a driver that is detaching: EBUSY while any
 * stream has it open (the IP stack's, plumbed, among them), else 0, and
 * no stream can open it from then on. A later dlether_register may
 * bring it back.
 */
int
dlether_unregister(struct dlether *de)
{
        mutex_lock(&de->de_lock);
        if (de->de_streams != NULL) {
                mutex_unlock(&de->de_lock);
                return EBUSY;
        }
        de->de_gone = 1;
        mutex_unlock(&de->de_lock);
        strdev_unregister(de->de_strdev);
        return 0;
}

/* sap and station address, in DLPI's form (address, then type). */
static void
de_dladdr(uint8_t *to, const uint8_t *station, uint16_t sap)
{
        memcpy(to, station, ETHER_ADDRLEN);
        memcpy(to + ETHER_ADDRLEN, &sap, sizeof(sap));
}

/*
 * A DL_UNITDATA_IND for one stream: the frame's addresses, then its
 * data, which starts ETHER_HDRLEN into the n pieces and runs len bytes.
 */
static mblk_t *
de_unitdata_ind(const uint8_t *frame, uint16_t type,
    const struct dlether_seg *segs, int n, size_t len, unsigned int offload,
    unsigned int mss)
{
        size_t skip = ETHER_HDRLEN;
        dl_unitdata_ind_t ind;
        mblk_t *mp, *dp;

        if ((mp = allocb(sizeof(ind) + 2 * DE_DLADDRLEN, BPRI_MED)) == NULL)
                return NULL;
        NP_INC(dl_rx_allocs);
        if ((dp = allocb(len, BPRI_MED)) == NULL) {
                freeb(mp);
                return NULL;
        }
        NP_INC(dl_rx_allocs);
        memset(&ind, 0, sizeof(ind));
        ind.dl_primitive = DL_UNITDATA_IND;
        ind.dl_dest_addr_length = DE_DLADDRLEN;
        ind.dl_dest_addr_offset = sizeof(ind);
        ind.dl_src_addr_length = DE_DLADDRLEN;
        ind.dl_src_addr_offset = sizeof(ind) + DE_DLADDRLEN;
        ind.dl_group_address = (frame[0] & 1) != 0;
        mp->b_datap->db_type = M_PROTO;
        memcpy(mp->b_wptr, &ind, sizeof(ind));
        de_dladdr(mp->b_wptr + sizeof(ind), frame, type);
        de_dladdr(mp->b_wptr + sizeof(ind) + DE_DLADDRLEN,
            frame + ETHER_ADDRLEN, type);
        mp->b_wptr += sizeof(ind) + 2 * DE_DLADDRLEN;
        for (int i = 0; i < n && (size_t)(dp->b_wptr - dp->b_rptr) < len;
            i++) {
                size_t m = segs[i].dg_len;

                if (skip >= m) {
                        skip -= m;
                        continue;
                }
                m -= skip;
                if (m > len - (size_t)(dp->b_wptr - dp->b_rptr))
                        m = len - (size_t)(dp->b_wptr - dp->b_rptr);
                memcpy(dp->b_wptr, segs[i].dg_buf + skip, m);
                dp->b_wptr += m;
                skip = 0;
        }
        NP_ADD(dl_rx_copy_bytes, len);
        dp->b_offload = (unsigned short)offload;
        dp->b_mss = (unsigned short)mss;
        mp->b_cont = dp;
        return mp;
}

void
dlether_input(struct dlether *de, const uint8_t *frame, size_t len)
{
        struct dlether_seg seg = { frame, len };

        dlether_inputv(de, &seg, 1, len, 0, 0);
}

void
dlether_inputv(struct dlether *de, const struct dlether_seg *segs, int n,
    size_t len, unsigned int offload, unsigned int mss)
{
        const uint8_t *frame = segs[0].dg_buf;
        uint16_t type;
        int group, multi, forus;

        if (len < ETHER_HDRLEN || n < 1 || segs[0].dg_len < ETHER_HDRLEN)
                return;
        type = (uint16_t)(frame[12] << 8 | frame[13]);
        if (type < 0x0600)
                return;                 /* 802.3 length: not yet */
        group = (frame[0] & 1) != 0;
        multi = group && memcmp(frame, de_broadcast, ETHER_ADDRLEN) != 0;
        forus = group || memcmp(frame, de->de_addr, ETHER_ADDRLEN) == 0;
        atomic_inc_64_nv(&de->de_ipackets);

        mutex_lock(&de->de_lock);
        for (struct dlether_stream *ds = de->de_streams; ds != NULL;
            ds = ds->ds_next) {
                mblk_t *mp;

                if (!forus && !ds->ds_promisc_phys)
                        continue;
                if (multi && !ds->ds_promisc_phys && !ds->ds_promisc_multi &&
                    !de_has_multi(ds, frame))
                        continue;
                if (!ds->ds_promisc_sap &&
                    (ds->ds_state != DL_IDLE || ds->ds_sap != type))
                        continue;
                mp = de_unitdata_ind(frame, type, segs, n,
                    len - ETHER_HDRLEN, offload, mss);
                if (mp == NULL) {
                        NP_INC(dl_rx_drops);
                        atomic_inc_64_nv(&de->de_drops);
                        continue;
                }
                (void)put(ds->ds_rq, mp);
        }
        mutex_unlock(&de->de_lock);
}

/* --- Receive coalescing. --- */

#define LRO_ETHERTYPE_IP        0x0800
#define LRO_ETHERTYPE_IPV6      0x86dd
#define LRO_TCP_ACK             0x10
#define LRO_TCP_PSH             0x08

static uint32_t
lro_get32(const uint8_t *p)
{
        return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
            (uint32_t)p[2] << 8 | p[3];
}

/* Whether a TCP segment's checksum is right (iplen: IP header and on). */
static int
lro_tcpsum_ok(const uint8_t *ip, size_t iphl, size_t iplen)
{
        const uint8_t *p = ip + iphl;
        size_t tlen = iplen - iphl;
        uint64_t sum = 6 + tlen;

        /* The pseudo-header: the addresses, protocol and length. */
        if (iphl == 20)
                for (int i = 12; i < 20; i += 2)
                        sum += (uint32_t)(ip[i] << 8 | ip[i + 1]);
        else
                for (int i = 8; i < 40; i += 2)
                        sum += (uint32_t)(ip[i] << 8 | ip[i + 1]);
        for (size_t i = 0; i + 1 < tlen; i += 2)
                sum += (uint32_t)(p[i] << 8 | p[i + 1]);
        if ((tlen & 1) != 0)
                sum += (uint32_t)p[tlen - 1] << 8;
        while (sum > 0xffff)
                sum = (sum & 0xffff) + (sum >> 16);
        return sum == 0xffff;
}

/*
 * Where a frame's TCP header starts (*iphl the IP header's size) and
 * how many data bytes it carries, if it may be merged: a TCP segment
 * over IPv4 with no options and no fragment, or over IPv6 with no
 * extension headers, carrying data, its flags ACK and perhaps PSH, its
 * checksum checked (here, if the device did not: *offload says so) or
 * left partial by the device; 0 otherwise.
 */
static size_t
lro_parse(const uint8_t *f, size_t len, unsigned int *offload, size_t *iphl,
    size_t *hlen)
{
        uint16_t type;
        size_t iplen, thl;
        const uint8_t *ip = f + ETHER_HDRLEN, *th;

        if ((*offload & ~(MSGO_CKVALID | MSGO_CKPART)) != 0 ||
            len < ETHER_HDRLEN + 40 + 20)
                return 0;
        type = (uint16_t)(f[12] << 8 | f[13]);
        if (type == LRO_ETHERTYPE_IP) {
                if (ip[0] != 0x45 || ip[9] != 6 ||
                    ((ip[6] & 0x3f) | ip[7]) != 0)
                        return 0;       /* options, not TCP, or a fragment */
                *iphl = 20;
                iplen = (size_t)(ip[2] << 8 | ip[3]);
        } else if (type == LRO_ETHERTYPE_IPV6) {
                if ((ip[0] >> 4) != 6 || ip[6] != 6)
                        return 0;
                *iphl = 40;
                iplen = 40 + (size_t)(ip[4] << 8 | ip[5]);
        } else
                return 0;
        if (iplen > len - ETHER_HDRLEN || iplen < *iphl + 20)
                return 0;
        th = ip + *iphl;
        thl = (size_t)(th[12] >> 4) * 4;
        if (thl < 20 || *iphl + thl >= iplen ||
            (th[13] & ~LRO_TCP_PSH) != LRO_TCP_ACK)
                return 0;
        if ((*offload & (MSGO_CKVALID | MSGO_CKPART)) == 0) {
                if (!lro_tcpsum_ok(ip, *iphl, iplen))
                        return 0;
                *offload |= MSGO_CKVALID;
        }
        *hlen = ETHER_HDRLEN + *iphl + thl;
        return iplen - *iphl - thl;
}

/*
 * Whether frame f (headers hlen, data dlen) continues lr's flow: the
 * same Ethernet and IP header but for the length (and IPv4's ID and
 * checksum), the same ports, options and acknowledgment, the next
 * sequence number, and room left.
 */
static int
lro_continues(const struct dlether_lro *lr, const uint8_t *f, size_t iphl,
    size_t hlen, size_t dlen)
{
        const uint8_t *a = lr->lr_frame, *ip = f + ETHER_HDRLEN,
            *aip = a + ETHER_HDRLEN, *th = ip + iphl, *ath = aip + iphl;

        if (hlen != lr->lr_hlen || iphl != lr->lr_iphl ||
            lr->lr_n == DLETHER_LRO_SEGS || dlen > lr->lr_mss ||
            lr->lr_len - ETHER_HDRLEN + dlen > 65535)
                return 0;
        if (memcmp(f, a, ETHER_HDRLEN) != 0)
                return 0;
        if (iphl == 20) {
                /* Version, TOS; flags; TTL, protocol; the addresses. */
                if (ip[0] != aip[0] || ip[1] != aip[1] || ip[6] != aip[6] ||
                    ip[8] != aip[8] || memcmp(ip + 12, aip + 12, 8) != 0)
                        return 0;
        } else {
                /* Version, class, flow; next header, hop limit; addresses. */
                if (memcmp(ip, aip, 4) != 0 || ip[7] != aip[7] ||
                    memcmp(ip + 8, aip + 8, 32) != 0)
                        return 0;
        }
        /* Ports; the sequence number; the acknowledgment; options. */
        return memcmp(th, ath, 4) == 0 &&
            lro_get32(th + 4) == lr->lr_next &&
            memcmp(th + 8, lr->lr_last + ETHER_HDRLEN + iphl + 8, 4) == 0 &&
            memcmp(th + 20, ath + 20, hlen - ETHER_HDRLEN - iphl - 20) == 0;
}

static void
lro_deliver(struct dlether *de, const struct dlether_lro *lr,
    const struct dlether_seg *segs, int n, size_t len, unsigned int offload,
    unsigned int mss)
{
        if (lr->lr_deliver != NULL)
                lr->lr_deliver(de, segs, n, len, offload, mss);
        else
                dlether_inputv(de, segs, n, len, offload, mss);
}

void
dlether_lro_flush(struct dlether *de, struct dlether_lro *lr)
{
        uint8_t *ip, *th;
        const uint8_t *lth;
        size_t iplen;

        if (lr->lr_n == 0)
                return;
        if (lr->lr_n == 1) {
                lro_deliver(de, lr, lr->lr_seg, 1, lr->lr_len, lr->lr_off,
                    0);
                lr->lr_n = 0;
                return;
        }
        /*
         * The first frame's headers for the whole: its length; the last
         * one's window and PSH. The TCP checksum is known good (or was
         * left partial) for each piece and is not checked again; IP
         * forwarding the whole cuts it up and sums each piece afresh.
         */
        ip = lr->lr_frame + ETHER_HDRLEN;
        th = ip + lr->lr_iphl;
        lth = lr->lr_last + ETHER_HDRLEN + lr->lr_iphl;
        iplen = lr->lr_len - ETHER_HDRLEN;
        if (lr->lr_iphl == 20) {
                uint32_t sum = 0;

                ip[2] = (uint8_t)(iplen >> 8);
                ip[3] = (uint8_t)iplen;
                ip[10] = ip[11] = 0;
                for (int i = 0; i < 20; i += 2)
                        sum += (uint32_t)(ip[i] << 8 | ip[i + 1]);
                while (sum > 0xffff)
                        sum = (sum & 0xffff) + (sum >> 16);
                sum = ~sum & 0xffff;
                ip[10] = (uint8_t)(sum >> 8);
                ip[11] = (uint8_t)sum;
        } else {
                ip[4] = (uint8_t)((iplen - 40) >> 8);
                ip[5] = (uint8_t)(iplen - 40);
        }
        th[13] |= lth[13] & LRO_TCP_PSH;
        th[14] = lth[14];
        th[15] = lth[15];
        lro_deliver(de, lr, lr->lr_seg, lr->lr_n, lr->lr_len,
            MSGO_CKVALID | MSGO_TSO, lr->lr_mss);
        lr->lr_n = 0;
}

void
dlether_lro_input(struct dlether *de, struct dlether_lro *lr, uint8_t *f,
    size_t len, unsigned int offload)
{
        size_t iphl = 0, hlen = 0, dlen = 0;
        const uint8_t *th;

        /* A raw stream may want the frames as they came. */
        if (de == NULL || de->de_lro_ok)
                dlen = lro_parse(f, len, &offload, &iphl, &hlen);
        th = f + ETHER_HDRLEN + iphl;
        if (dlen == 0) {
                struct dlether_seg seg = { f, len };

                dlether_lro_flush(de, lr);
                lro_deliver(de, lr, &seg, 1, len, offload, 0);
                return;
        }
        if (lr->lr_n != 0 && lro_continues(lr, f, iphl, hlen, dlen)) {
                lr->lr_seg[lr->lr_n++] = (struct dlether_seg){ f + hlen,
                    dlen };
                lr->lr_len += dlen;
        } else {
                dlether_lro_flush(de, lr);
                lr->lr_seg[0] = (struct dlether_seg){ f, hlen + dlen };
                lr->lr_n = 1;
                lr->lr_len = hlen + dlen;
                lr->lr_frame = f;
                lr->lr_hlen = hlen;
                lr->lr_iphl = iphl;
                lr->lr_mss = (unsigned int)dlen;
                lr->lr_off = offload;
        }
        lr->lr_next = lro_get32(th + 4) + (uint32_t)dlen;
        lr->lr_last = f;
        /* A short segment or PSH ends a run, as it would a sender's. */
        if (dlen < lr->lr_mss || (th[13] & LRO_TCP_PSH) != 0)
                dlether_lro_flush(de, lr);
}

/* --- The streams. --- */

static int
de_open(queue_t *q, dev_t *devp, int flag __unused, int sflag,
    struct cred *cr __unused)
{
        struct dlether *de = strdev_priv(*devp);
        struct dlether_stream *ds;

        if (sflag != CLONEOPEN || de == NULL)
                return ENXIO;
        ds = kmem_zalloc(sizeof(*ds), KM_SLEEP);
        ds->ds_de = de;
        ds->ds_rq = q;
        ds->ds_state = DL_UNBOUND;
        q->q_ptr = WR(q)->q_ptr = ds;
        mutex_lock(&de->de_lock);
        if (de->de_gone) {
                /* Unregistered since the open found it. */
                mutex_unlock(&de->de_lock);
                q->q_ptr = WR(q)->q_ptr = NULL;
                kmem_free(ds, sizeof(*ds));
                return ENXIO;
        }
        ds->ds_next = de->de_streams;
        de->de_streams = ds;
        mutex_unlock(&de->de_lock);
        return 0;
}

static int
de_close(queue_t *q, int flag __unused, struct cred *cr __unused)
{
        struct dlether_stream *ds = q->q_ptr, **link;
        struct dlether *de = ds->ds_de;
        int last = 0;

        mutex_lock(&de->de_lock);
        for (link = &de->de_streams; *link != NULL; link = &(*link)->ds_next)
                if (*link == ds) {
                        *link = ds->ds_next;
                        break;
                }
        de_lro_update(de);
        if (ds->ds_promisc_phys)
                last = --de->de_nphys == 0;
        if (last && de->de_promisc != NULL)
                de->de_promisc(de, 0);
        if (ds->ds_nmulti != 0 || ds->ds_promisc_multi) {
                ds->ds_nmulti = 0;
                ds->ds_promisc_multi = 0;
                de_multi_update(de);
        }
        mutex_unlock(&de->de_lock);
        q->q_ptr = WR(q)->q_ptr = NULL;
        kmem_free(ds, sizeof(*ds));
        return 0;
}

/* Up to the head, unless it is full: then the frame is dropped. */
static int
de_rput(queue_t *q, mblk_t *mp)
{
        struct dlether_stream *ds = q->q_ptr;

        if (DB_TYPE(mp) >= QPCTL || canputnext(q)) {
                (void)putnext(q, mp);
        } else {
                NP_INC(dl_rx_drops);
                atomic_inc_64_nv(&ds->ds_de->de_drops);
                freemsg(mp);
        }
        return 0;
}

/* A primitive's reply, of type and size, its first word prim. */
static mblk_t *
de_reply(unsigned char type, size_t size, t_uscalar_t prim)
{
        mblk_t *mp = allocb(size, BPRI_HI);

        if (mp == NULL)
                return NULL;
        mp->b_datap->db_type = type;
        memset(mp->b_wptr, 0, size);
        memcpy(mp->b_wptr, &prim, sizeof(prim));
        mp->b_wptr += size;
        return mp;
}

static void
de_error_ack(queue_t *q, mblk_t *mp, t_uscalar_t prim, t_uscalar_t err,
    int uerr)
{
        dl_error_ack_t ack = { DL_ERROR_ACK, prim, err, (t_uscalar_t)uerr };
        mblk_t *rp = de_reply(M_PCPROTO, sizeof(ack), DL_ERROR_ACK);

        freemsg(mp);
        if (rp == NULL)
                return;
        memcpy(rp->b_rptr, &ack, sizeof(ack));
        qreply(q, rp);
}

static void
de_ok_ack(queue_t *q, mblk_t *mp, t_uscalar_t prim)
{
        dl_ok_ack_t ack = { DL_OK_ACK, prim };
        mblk_t *rp = de_reply(M_PCPROTO, sizeof(ack), DL_OK_ACK);

        freemsg(mp);
        if (rp == NULL)
                return;
        memcpy(rp->b_rptr, &ack, sizeof(ack));
        qreply(q, rp);
}

static void
de_uderror(queue_t *q, mblk_t *mp, t_uscalar_t err)
{
        dl_uderror_ind_t ind;
        mblk_t *rp = de_reply(M_PROTO, sizeof(ind), DL_UDERROR_IND);

        freemsg(mp);
        if (rp == NULL)
                return;
        memset(&ind, 0, sizeof(ind));
        ind.dl_primitive = DL_UDERROR_IND;
        ind.dl_errno = err;
        memcpy(rp->b_rptr, &ind, sizeof(ind));
        qreply(q, rp);
}

static void
de_info(queue_t *q, mblk_t *mp)
{
        struct dlether_stream *ds = q->q_ptr;
        dl_info_ack_t ack;
        size_t size = sizeof(ack) + DE_DLADDRLEN + ETHER_ADDRLEN;
        mblk_t *rp = de_reply(M_PCPROTO, size, DL_INFO_ACK);

        freemsg(mp);
        if (rp == NULL)
                return;
        memset(&ack, 0, sizeof(ack));
        ack.dl_primitive = DL_INFO_ACK;
        ack.dl_max_sdu = ETHER_MTU;
        ack.dl_min_sdu = 1;
        ack.dl_addr_length = DE_DLADDRLEN;
        ack.dl_mac_type = DL_ETHER;
        ack.dl_current_state = (t_uscalar_t)ds->ds_state;
        ack.dl_sap_length = -2;
        ack.dl_service_mode = DL_CLDLS;
        ack.dl_provider_style = DL_STYLE1;
        ack.dl_addr_offset = sizeof(ack);
        ack.dl_version = DL_VERSION_2;
        ack.dl_brdcst_addr_length = ETHER_ADDRLEN;
        ack.dl_brdcst_addr_offset = sizeof(ack) + DE_DLADDRLEN;
        memcpy(rp->b_rptr, &ack, sizeof(ack));
        de_dladdr(rp->b_rptr + sizeof(ack), ds->ds_de->de_addr, ds->ds_sap);
        memcpy(rp->b_rptr + sizeof(ack) + DE_DLADDRLEN, de_broadcast,
            ETHER_ADDRLEN);
        qreply(q, rp);
}

static void
de_bind(queue_t *q, mblk_t *mp)
{
        struct dlether_stream *ds = q->q_ptr;
        struct dlether *de = ds->ds_de;
        dl_bind_req_t req;
        dl_bind_ack_t ack;
        mblk_t *rp;

        memcpy(&req, mp->b_rptr, sizeof(req));
        if (ds->ds_state != DL_UNBOUND) {
                de_error_ack(q, mp, DL_BIND_REQ, DL_OUTSTATE, 0);
                return;
        }
        if (req.dl_service_mode != DL_CLDLS) {
                de_error_ack(q, mp, DL_BIND_REQ, DL_UNSUPPORTED, 0);
                return;
        }
        if (req.dl_sap < 0x0600 || req.dl_sap > 0xffff) {
                de_error_ack(q, mp, DL_BIND_REQ, DL_BADSAP, 0);
                return;
        }
        rp = de_reply(M_PCPROTO, sizeof(ack) + DE_DLADDRLEN, DL_BIND_ACK);
        if (rp == NULL) {
                de_error_ack(q, mp, DL_BIND_REQ, DL_SYSERR, ENOSR);
                return;
        }
        mutex_lock(&de->de_lock);
        ds->ds_sap = (uint16_t)req.dl_sap;
        ds->ds_state = DL_IDLE;
        de_lro_update(de);
        mutex_unlock(&de->de_lock);
        memset(&ack, 0, sizeof(ack));
        ack.dl_primitive = DL_BIND_ACK;
        ack.dl_sap = req.dl_sap;
        ack.dl_addr_length = DE_DLADDRLEN;
        ack.dl_addr_offset = sizeof(ack);
        memcpy(rp->b_rptr, &ack, sizeof(ack));
        de_dladdr(rp->b_rptr + sizeof(ack), de->de_addr, ds->ds_sap);
        freemsg(mp);
        qreply(q, rp);
}

static void
de_unbind(queue_t *q, mblk_t *mp)
{
        struct dlether_stream *ds = q->q_ptr;

        if (ds->ds_state != DL_IDLE) {
                de_error_ack(q, mp, DL_UNBIND_REQ, DL_OUTSTATE, 0);
                return;
        }
        mutex_lock(&ds->ds_de->de_lock);
        ds->ds_state = DL_UNBOUND;
        ds->ds_sap = 0;
        de_lro_update(ds->ds_de);
        mutex_unlock(&ds->ds_de->de_lock);
        de_ok_ack(q, mp, DL_UNBIND_REQ);
}

static void
de_promisc(queue_t *q, mblk_t *mp, t_uscalar_t prim)
{
        struct dlether_stream *ds = q->q_ptr;
        struct dlether *de = ds->ds_de;
        dl_promiscon_req_t req;
        int on = prim == DL_PROMISCON_REQ, change = 0, *flag;

        memcpy(&req, mp->b_rptr, sizeof(req));
        switch (req.dl_level) {
        case DL_PROMISC_PHYS:
                flag = &ds->ds_promisc_phys;
                break;
        case DL_PROMISC_SAP:
                flag = &ds->ds_promisc_sap;
                break;
        case DL_PROMISC_MULTI:
                flag = &ds->ds_promisc_multi;  /* every group frame comes */
                break;
        default:
                de_error_ack(q, mp, prim, DL_NOTSUPPORTED, 0);
                return;
        }
        if (!on && !*flag) {
                de_error_ack(q, mp, prim, DL_NOTENAB, 0);
                return;
        }
        mutex_lock(&de->de_lock);
        if (flag == &ds->ds_promisc_phys && *flag != on) {
                de->de_nphys += on ? 1 : -1;
                change = de->de_nphys == (on ? 1 : 0);
        }
        *flag = on;
        if (change && de->de_promisc != NULL)
                de->de_promisc(de, on);
        if (flag == &ds->ds_promisc_multi)
                de_multi_update(de);
        de_lro_update(de);
        mutex_unlock(&de->de_lock);
        de_ok_ack(q, mp, prim);
}

/* Whether ds has enabled the group addr. */
static int
de_has_multi(const struct dlether_stream *ds, const uint8_t *addr)
{
        for (int i = 0; i < ds->ds_nmulti; i++)
                if (memcmp(ds->ds_multi[i], addr, ETHER_ADDRLEN) == 0)
                        return 1;
        return 0;
}

/*
 * The groups the device is to take: every stream's, once each, and all
 * of them if a stream is promiscuous for groups or there are more than
 * DE_MAXGROUPS. Given to the driver's de_multi; de_lock held.
 */
static void
de_multi_update(struct dlether *de)
{
        uint8_t list[DE_MAXGROUPS][ETHER_ADDRLEN];
        int n = 0, all = 0;

        if (de->de_multi == NULL)
                return;
        for (struct dlether_stream *ds = de->de_streams; ds != NULL;
            ds = ds->ds_next) {
                if (ds->ds_promisc_multi)
                        all = 1;
                for (int i = 0; i < ds->ds_nmulti && !all; i++) {
                        int k;

                        for (k = 0; k < n; k++)
                                if (memcmp(list[k], ds->ds_multi[i],
                                    ETHER_ADDRLEN) == 0)
                                        break;
                        if (k < n)
                                continue;
                        if (n == DE_MAXGROUPS) {
                                all = 1;
                                break;
                        }
                        memcpy(list[n++], ds->ds_multi[i], ETHER_ADDRLEN);
                }
        }
        de->de_multi(de, (const uint8_t (*)[ETHER_ADDRLEN])list,
            all ? 0 : n, all);
}

/*
 * DL_ENABMULTI_REQ, DL_DISABMULTI_REQ: a group address (not the
 * broadcast one) this stream takes frames for, or no longer.
 */
static void
de_multi(queue_t *q, mblk_t *mp, t_uscalar_t prim)
{
        struct dlether_stream *ds = q->q_ptr;
        struct dlether *de = ds->ds_de;
        dl_enabmulti_req_t req;
        uint8_t addr[ETHER_ADDRLEN];
        int i;

        memcpy(&req, mp->b_rptr, sizeof(req));
        if (req.dl_addr_length != ETHER_ADDRLEN ||
            req.dl_addr_offset < sizeof(req) ||
            req.dl_addr_offset + ETHER_ADDRLEN > MBLKL(mp)) {
                de_error_ack(q, mp, prim, DL_BADADDR, 0);
                return;
        }
        memcpy(addr, mp->b_rptr + req.dl_addr_offset, ETHER_ADDRLEN);
        if ((addr[0] & 1) == 0 ||
            memcmp(addr, de_broadcast, ETHER_ADDRLEN) == 0) {
                de_error_ack(q, mp, prim, DL_BADADDR, 0);
                return;
        }
        mutex_lock(&de->de_lock);
        for (i = 0; i < ds->ds_nmulti; i++)
                if (memcmp(ds->ds_multi[i], addr, ETHER_ADDRLEN) == 0)
                        break;
        if (prim == DL_ENABMULTI_REQ) {
                if (i == ds->ds_nmulti) {
                        if (ds->ds_nmulti == DE_MAXMULTI) {
                                mutex_unlock(&de->de_lock);
                                de_error_ack(q, mp, prim, DL_TOOMANY, 0);
                                return;
                        }
                        memcpy(ds->ds_multi[ds->ds_nmulti++], addr,
                            ETHER_ADDRLEN);
                        de_multi_update(de);
                }
        } else {
                if (i == ds->ds_nmulti) {
                        mutex_unlock(&de->de_lock);
                        de_error_ack(q, mp, prim, DL_NOTENAB, 0);
                        return;
                }
                memmove(ds->ds_multi[i], ds->ds_multi[i + 1],
                    (size_t)(ds->ds_nmulti - i - 1) * ETHER_ADDRLEN);
                ds->ds_nmulti--;
                de_multi_update(de);
        }
        mutex_unlock(&de->de_lock);
        de_ok_ack(q, mp, prim);
}

static void
de_phys_addr(queue_t *q, mblk_t *mp)
{
        struct dlether_stream *ds = q->q_ptr;
        dl_phys_addr_req_t req;
        dl_phys_addr_ack_t ack = { DL_PHYS_ADDR_ACK, ETHER_ADDRLEN, 0 };
        mblk_t *rp;

        memcpy(&req, mp->b_rptr, sizeof(req));
        if (req.dl_addr_type != DL_FACT_PHYS_ADDR &&
            req.dl_addr_type != DL_CURR_PHYS_ADDR) {
                de_error_ack(q, mp, DL_PHYS_ADDR_REQ, DL_UNSUPPORTED, 0);
                return;
        }
        rp = de_reply(M_PCPROTO, sizeof(ack) + ETHER_ADDRLEN,
            DL_PHYS_ADDR_ACK);
        if (rp == NULL) {
                de_error_ack(q, mp, DL_PHYS_ADDR_REQ, DL_SYSERR, ENOSR);
                return;
        }
        ack.dl_addr_offset = sizeof(ack);
        memcpy(rp->b_rptr, &ack, sizeof(ack));
        memcpy(rp->b_rptr + sizeof(ack), ds->ds_de->de_addr, ETHER_ADDRLEN);
        freemsg(mp);
        qreply(q, rp);
}

void
dlether_copy_frame(uint8_t *buf, const uint8_t *header, const mblk_t *payload,
    size_t frame)
{
        uint8_t *p = buf + ETHER_HDRLEN;

        memcpy(buf, header, ETHER_HDRLEN);
        for (const mblk_t *bp = payload; bp != NULL; bp = bp->b_cont) {
                if (DB_TYPE(bp) != M_DATA)
                        continue;
                memcpy(p, bp->b_rptr, MBLKL(bp));
                p += MBLKL(bp);
        }
        if (p < buf + frame)
                memset(p, 0, (size_t)(buf + frame - p));
}

/* DL_OFFLOAD_REQ: what the driver does for a datagram. */
static void
de_offload(queue_t *q, mblk_t *mp)
{
        struct dlether_stream *ds = q->q_ptr;
        struct dlether *de = ds->ds_de;
        dl_offload_ack_t ack;
        mblk_t *rp = de_reply(M_PCPROTO, sizeof(ack), DL_OFFLOAD_ACK);

        if (rp == NULL) {
                freemsg(mp);
                return;
        }
        mutex_lock(&de->de_lock);
        ds->ds_offload = 1;
        de_lro_update(de);
        mutex_unlock(&de->de_lock);
        memset(&ack, 0, sizeof(ack));
        ack.dl_primitive = DL_OFFLOAD_ACK;
        if (de->de_output_msg != NULL) {
                ack.dl_flags = de->de_offload;
                ack.dl_tso_max = (ack.dl_flags &
                    (DL_OFFLOAD_TSO4 | DL_OFFLOAD_TSO6)) != 0 ?
                    de->de_tso_max : 0;
        }
        memcpy(rp->b_rptr, &ack, sizeof(ack));
        freemsg(mp);
        qreply(q, rp);
}

/* DL_UNITDATA_REQ: one frame out, to the address given. */
static void
de_unitdata(queue_t *q, mblk_t *mp)
{
        struct dlether_stream *ds = q->q_ptr;
        struct dlether *de = ds->ds_de;
        dl_unitdata_req_t req;
        const uint8_t *dest;
        size_t len = msgdsize(mp->b_cont), frame;
        uint8_t header[ETHER_HDRLEN];
        uint16_t sap;
        int error = -1;

        if (ds->ds_state != DL_IDLE) {
                de_error_ack(q, mp, DL_UNITDATA_REQ, DL_OUTSTATE, 0);
                return;
        }
        memcpy(&req, mp->b_rptr, sizeof(req));
        if ((req.dl_dest_addr_length != DE_DLADDRLEN &&
            req.dl_dest_addr_length != ETHER_ADDRLEN) ||
            req.dl_dest_addr_offset < sizeof(req) ||
            req.dl_dest_addr_offset + req.dl_dest_addr_length > MBLKL(mp)) {
                de_uderror(q, mp, DL_BADADDR);
                return;
        }
        dest = mp->b_rptr + req.dl_dest_addr_offset;
        sap = ds->ds_sap;
        if (req.dl_dest_addr_length == DE_DLADDRLEN)
                memcpy(&sap, dest + ETHER_ADDRLEN, sizeof(sap));
        /* Larger than the link takes: only a TSO segment the driver cuts. */
        if (len == 0 || (len > ETHER_MTU && (de->de_output_msg == NULL ||
            (mp->b_cont->b_offload & MSGO_TSO) == 0 ||
            len > de->de_tso_max ||
            (de->de_offload & (sap == 0x86dd ? DL_OFFLOAD_TSO6 :
            DL_OFFLOAD_TSO4)) == 0))) {
                de_uderror(q, mp, DL_BADDATA);
                return;
        }
        frame = ETHER_HDRLEN + len;
        if (frame < ETHER_MINFRAME)
                frame = ETHER_MINFRAME;
        memcpy(header, dest, ETHER_ADDRLEN);
        memcpy(header + ETHER_ADDRLEN, de->de_addr, ETHER_ADDRLEN);
        header[12] = (uint8_t)(sap >> 8);
        header[13] = (uint8_t)sap;
        if (de->de_output_msg != NULL) {
                error = de->de_output_msg(de, header, &mp->b_cont, frame);
                freemsg(mp);
        } else {
                uint8_t *buf = kmem_alloc(frame, KM_NOSLEEP);

                if (buf != NULL) {
                        NP_INC(dl_tx_allocs);
                        dlether_copy_frame(buf, header, mp->b_cont, frame);
                        NP_ADD(dl_tx_copy_bytes, len);
                }
                freemsg(mp);
                if (buf != NULL) {
                        error = de->de_output(de, buf, frame);
                        kmem_free(buf, frame);
                }
        }
        if (error == 0) {
                atomic_inc_64_nv(&de->de_opackets);
        } else {
                NP_INC(dl_tx_drops);
                atomic_inc_64_nv(&de->de_drops);
        }
}

static void
de_proto(queue_t *q, mblk_t *mp)
{
        t_uscalar_t prim;
        size_t need;

        if (MBLKL(mp) < sizeof(prim)) {
                de_error_ack(q, mp, 0, DL_BADPRIM, 0);
                return;
        }
        memcpy(&prim, mp->b_rptr, sizeof(prim));
        switch (prim) {
        case DL_INFO_REQ:
                need = sizeof(dl_info_req_t);
                break;
        case DL_BIND_REQ:
                need = sizeof(dl_bind_req_t);
                break;
        case DL_UNBIND_REQ:
                need = sizeof(dl_unbind_req_t);
                break;
        case DL_UNITDATA_REQ:
                need = sizeof(dl_unitdata_req_t);
                break;
        case DL_PHYS_ADDR_REQ:
                need = sizeof(dl_phys_addr_req_t);
                break;
        case DL_PROMISCON_REQ:
        case DL_PROMISCOFF_REQ:
                need = sizeof(dl_promiscon_req_t);
                break;
        case DL_ATTACH_REQ:
        case DL_DETACH_REQ:
                de_error_ack(q, mp, prim, DL_OUTSTATE, 0);        /* style 1 */
                return;
        case DL_ENABMULTI_REQ:
        case DL_DISABMULTI_REQ:
                need = sizeof(dl_enabmulti_req_t);
                break;
        case DL_OFFLOAD_REQ:
                need = sizeof(dl_offload_req_t);
                break;
        case DL_SET_PHYS_ADDR_REQ:
        case DL_GET_STATISTICS_REQ:
        case DL_UDQOS_REQ:
        case DL_SUBS_BIND_REQ:
        case DL_SUBS_UNBIND_REQ:
                de_error_ack(q, mp, prim, DL_NOTSUPPORTED, 0);
                return;
        default:
                de_error_ack(q, mp, prim, DL_BADPRIM, 0);
                return;
        }
        if (MBLKL(mp) < need) {
                de_error_ack(q, mp, prim, DL_BADPRIM, 0);
                return;
        }
        switch (prim) {
        case DL_INFO_REQ:
                de_info(q, mp);
                break;
        case DL_BIND_REQ:
                de_bind(q, mp);
                break;
        case DL_UNBIND_REQ:
                de_unbind(q, mp);
                break;
        case DL_UNITDATA_REQ:
                de_unitdata(q, mp);
                break;
        case DL_PHYS_ADDR_REQ:
                de_phys_addr(q, mp);
                break;
        case DL_OFFLOAD_REQ:
                de_offload(q, mp);
                break;
        default:
                if (prim == DL_ENABMULTI_REQ || prim == DL_DISABMULTI_REQ) {
                        de_multi(q, mp, prim);
                        break;
                }
                de_promisc(q, mp, prim);
                break;
        }
}

static int
de_wput(queue_t *q, mblk_t *mp)
{
        switch (DB_TYPE(mp)) {
        case M_PROTO:
        case M_PCPROTO:
                de_proto(q, mp);
                return 0;
        case M_FLUSH:
                flushq_reply(q, mp);
                return 0;
        case M_IOCTL:
                miocnak(q, mp, 0, EINVAL);
                return 0;
        default:
                freemsg(mp);            /* no raw mode */
                return 0;
        }
}
