/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-01
 * SPDX-License-Identifier: MIT
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/cred.h>
#include <sys/dlpi.h>
#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/stream.h>
#include <sys/stropts.h>
#include <sys/systm.h>

#include <netinet/ip_var.h>
#include <netinet/ip6_var.h>

#define ETHERTYPE_IPV6  0x86dd
#define IP6_HLEN        40
#define IP6_ETHERMTU    1500
#define IP6_NH_ICMP     58
#define IP6_ECHO_REQ    128
#define IP6_ECHO_REPLY  129
#define IP6_ECHO_HLEN   8
#define ETHER_ADDRLEN   6
#define ETHER_DLSAPLEN  (ETHER_ADDRLEN + sizeof(uint16_t))

enum ip6_state { IP6_IDLE, IP6_BINDING, IP6_READY };

/* All upper and lower queues share the same module syncq. */
struct ip6_link {
        struct ip6_link *il_next;
        queue_t         *il_wq;
        int              il_muxid;
        enum ip6_state   il_state;
        uint8_t          il_addr[16];
        queue_t         *il_iocq;
        mblk_t          *il_ioc;
};

static struct ip6_link *ip6_links;

static int
ip6_unicast(const uint8_t *addr)
{
        static const uint8_t unspecified[16];
        static const uint8_t loopback[16] = { [15] = 1 };
        static const uint8_t mapped[12] = { [10] = 0xff, [11] = 0xff };

        return addr[0] != 0xff &&
            memcmp(addr, unspecified, sizeof(unspecified)) != 0 &&
            memcmp(addr, loopback, sizeof(loopback)) != 0 &&
            memcmp(addr, mapped, sizeof(mapped)) != 0;
}

static uint16_t
ip6_icmp_cksum(const mblk_t *mp, size_t len)
{
        /* Address pair at offsets 8–39, then length and next header. */
        uint32_t sum = in_sum(mp, 8, 32, (uint32_t)len + IP6_NH_ICMP);

        return in_fold(in_sum(mp, IP6_HLEN, len, sum));
}

/* A static address answers unicast echo on its ingress Ethernet link. */
static void
ip6_echo(struct ip6_link *il, mblk_t *mp)
{
        const dl_unitdata_ind_t *ind = (const void *)mp->b_rptr;
        static const uint8_t zero_mac[ETHER_ADDRLEN];
        const uint8_t *src, *ip;
        mblk_t *dp = mp->b_cont, *rp, *cp;
        dl_unitdata_req_t req = {
                .dl_primitive = DL_UNITDATA_REQ,
                .dl_dest_addr_length = ETHER_DLSAPLEN,
                .dl_dest_addr_offset = sizeof(req)
        };
        uint16_t sap, sum;
        size_t len;
        uint8_t *reply;

        if (MBLKL(mp) < sizeof(*ind) || ind->dl_group_address != 0 ||
            ind->dl_src_addr_length != ETHER_DLSAPLEN ||
            ind->dl_src_addr_offset < sizeof(*ind) ||
            ind->dl_src_addr_offset > MBLKL(mp) ||
            ETHER_DLSAPLEN > MBLKL(mp) - ind->dl_src_addr_offset)
                return;
        src = mp->b_rptr + ind->dl_src_addr_offset;
        memcpy(&sap, src + ETHER_ADDRLEN, sizeof(sap));
        if (sap != ETHERTYPE_IPV6 || (src[0] & 1) != 0 ||
            memcmp(src, zero_mac, sizeof(zero_mac)) == 0)
                return;

        if (dp == NULL || DB_TYPE(dp) != M_DATA ||
            !pullupmsg(dp, IP6_HLEN + IP6_ECHO_HLEN))
                return;
        ip = dp->b_rptr;
        len = (size_t)ip[4] << 8 | ip[5];
        if ((ip[0] >> 4) != 6 || ip[6] != IP6_NH_ICMP || ip[7] == 0 ||
            len < IP6_ECHO_HLEN || len > IP6_ETHERMTU - IP6_HLEN ||
            !ip6_unicast(ip + 8) || memcmp(ip + 24, il->il_addr, 16) != 0 ||
            ip[IP6_HLEN] != IP6_ECHO_REQ || ip[IP6_HLEN + 1] != 0 ||
            !canputnext(il->il_wq))
                return;

        if (!pullupmsg(dp, IP6_HLEN + len) || ip6_icmp_cksum(dp, len) != 0)
                return;
        ip = dp->b_rptr;
        rp = allocb(IP6_HLEN + len, BPRI_MED);
        if (rp == NULL)
                return;
        cp = allocb(sizeof(req) + ETHER_DLSAPLEN, BPRI_MED);
        if (cp == NULL) {
                freemsg(rp);
                return;
        }
        reply = rp->b_wptr;
        memset(reply, 0, IP6_HLEN);
        reply[0] = 0x60;
        reply[4] = ip[4];
        reply[5] = ip[5];
        reply[6] = IP6_NH_ICMP;
        reply[7] = 64;
        memcpy(reply + 8, il->il_addr, 16);
        memcpy(reply + 24, ip + 8, 16);
        memcpy(reply + IP6_HLEN, ip + IP6_HLEN, len);
        reply[IP6_HLEN] = IP6_ECHO_REPLY;
        reply[IP6_HLEN + 2] = reply[IP6_HLEN + 3] = 0;
        rp->b_wptr += IP6_HLEN + len;
        sum = ip6_icmp_cksum(rp, len);
        reply[IP6_HLEN + 2] = sum >> 8;
        reply[IP6_HLEN + 3] = sum & 0xff;

        DB_TYPE(cp) = M_PROTO;
        memcpy(cp->b_wptr, &req, sizeof(req));
        memcpy(cp->b_wptr + sizeof(req), src, ETHER_DLSAPLEN);
        cp->b_wptr += sizeof(req) + ETHER_DLSAPLEN;
        cp->b_cont = rp;
        (void)putnext(il->il_wq, cp);
}

static void
ip6_attach_done(struct ip6_link *il, int error)
{
        mblk_t *mp = il->il_ioc;
        queue_t *q = il->il_iocq;

        il->il_ioc = NULL;
        il->il_iocq = NULL;
        il->il_state = error == 0 ? IP6_READY : IP6_IDLE;
        if (mp != NULL) {
                if (error == 0)
                        miocack(q, mp, 0, 0);
                else
                        miocnak(q, mp, 0, error);
        }
}

static int
ip6_attach(queue_t *q, mblk_t *mp, const struct ip6_ifattach *ia)
{
        struct ip6_link *il;
        dl_bind_req_t bind = {
                .dl_primitive = DL_BIND_REQ,
                .dl_sap = ETHERTYPE_IPV6,
                .dl_service_mode = DL_CLDLS
        };
        mblk_t *bp;

        if (!ip6_unicast(ia->ia_addr))
                return EINVAL;
        for (il = ip6_links; il != NULL; il = il->il_next)
                if (il->il_muxid == ia->ia_muxid)
                        break;
        if (il == NULL)
                return EINVAL;
        if (il->il_state != IP6_IDLE)
                return EBUSY;
        bp = allocb(sizeof(bind), BPRI_MED);
        if (bp == NULL)
                return ENOMEM;
        il->il_state = IP6_BINDING;
        il->il_iocq = q;
        il->il_ioc = mp;
        memcpy(il->il_addr, ia->ia_addr, sizeof(il->il_addr));
        DB_TYPE(bp) = M_PROTO;
        memcpy(bp->b_wptr, &bind, sizeof(bind));
        bp->b_wptr += sizeof(bind);
        (void)putnext(il->il_wq, bp);
        return 0;
}

static int
ip6_link_ioctl(int cmd, const struct linkblk *lb)
{
        struct ip6_link **prev, *il;

        if (cmd == I_LINK || cmd == I_PLINK) {
                il = kmem_zalloc(sizeof(*il), KM_NOSLEEP);
                if (il == NULL)
                        return ENOMEM;
                il->il_wq = lb->l_qbot;
                il->il_muxid = lb->l_index;
                il->il_next = ip6_links;
                ip6_links = il;
                return 0;
        }
        for (prev = &ip6_links; (il = *prev) != NULL; prev = &il->il_next)
                if (il->il_muxid == lb->l_index) {
                        *prev = il->il_next;
                        ip6_attach_done(il, ENXIO);
                        kmem_free(il, sizeof(*il));
                        return 0;
                }
        return EINVAL;
}

static int
ip6_open(queue_t *q __unused, dev_t *devp __unused, int flag __unused,
    int sflag, struct cred *cr __unused)
{
        return sflag == CLONEOPEN ? 0 : ENXIO;
}

static int
ip6_close(queue_t *q, int flag __unused, struct cred *cr __unused)
{
        for (struct ip6_link *il = ip6_links; il != NULL; il = il->il_next)
                if (il->il_iocq == WR(q)) {
                        freemsg(il->il_ioc);
                        il->il_ioc = NULL;
                        il->il_iocq = NULL;
                }
        return 0;
}

static int
ip6_uwput(queue_t *q, mblk_t *mp)
{
        const struct iocblk *ioc = (const void *)mp->b_rptr;
        int error = EINVAL;

        if (DB_TYPE(mp) == M_FLUSH && MBLKL(mp) >= 1 &&
            (*mp->b_rptr & FLUSHR) != 0) {
                *mp->b_rptr &= ~FLUSHW;
                qreply(q, mp);
                return 0;
        }
        if (DB_TYPE(mp) != M_IOCTL || MBLKL(mp) < sizeof(*ioc)) {
                freemsg(mp);
                return 0;
        }
        if (ioc->ioc_count != TRANSPARENT && mp->b_cont != NULL) {
                const void *data = mp->b_cont->b_rptr;
                size_t len = MBLKL(mp->b_cont);

                switch (ioc->ioc_cmd) {
                case I_LINK:
                case I_PLINK:
                case I_UNLINK:
                case I_PUNLINK:
                        if (len >= sizeof(struct linkblk))
                                error = ip6_link_ioctl(ioc->ioc_cmd, data);
                        break;
                case IP6_IFATTACH:
                        if (ioc->ioc_cr == NULL || !CRED_ISROOT(ioc->ioc_cr))
                                error = EPERM;
                        else if (len >= sizeof(struct ip6_ifattach)) {
                                error = ip6_attach(q, mp, data);
                                if (error == 0)
                                        return 0; /* Wait for the DLPI bind. */
                        }
                        break;
                default:
                        break;
                }
        }
        if (error == 0)
                miocack(q, mp, 0, 0);
        else
                miocnak(q, mp, 0, error);
        return 0;
}

static int
ip6_lrput(queue_t *q, mblk_t *mp)
{
        struct ip6_link *il;
        t_uscalar_t prim;

        if (DB_TYPE(mp) == M_FLUSH && MBLKL(mp) >= 1 &&
            (*mp->b_rptr & FLUSHW) != 0) {
                *mp->b_rptr &= ~FLUSHR;
                qreply(q, mp);
                return 0;
        }
        if ((DB_TYPE(mp) != M_PROTO && DB_TYPE(mp) != M_PCPROTO) ||
            MBLKL(mp) < sizeof(prim))
                goto out;
        for (il = ip6_links; il != NULL; il = il->il_next)
                if (il->il_wq == WR(q))
                        break;
        if (il == NULL)
                goto out;

        memcpy(&prim, mp->b_rptr, sizeof(prim));
        if (prim == DL_UNITDATA_IND && il->il_state == IP6_READY)
                ip6_echo(il, mp);
        if (il->il_state == IP6_BINDING && prim == DL_BIND_ACK) {
                const dl_bind_ack_t *ack = (const void *)mp->b_rptr;

                ip6_attach_done(il, MBLKL(mp) >= sizeof(*ack) &&
                    ack->dl_sap == ETHERTYPE_IPV6 ? 0 : EPROTO);
        } else if (il->il_state == IP6_BINDING && prim == DL_ERROR_ACK &&
            MBLKL(mp) >= sizeof(dl_error_ack_t)) {
                const dl_error_ack_t *ack = (const void *)mp->b_rptr;

                if (ack->dl_error_primitive == DL_BIND_REQ)
                        ip6_attach_done(il, EIO);
        }
out:
        freemsg(mp);
        return 0;
}

static int
ip6_lwput(queue_t *q, mblk_t *mp)
{
        (void)putnext(q, mp);
        return 0;
}

static struct module_info ip6_minfo = {
        0x4956, "ip6", 0, INFPSZ, 65536, 8192
};
static struct qinit ip6_urinit = {
        NULL, NULL, ip6_open, ip6_close, NULL, &ip6_minfo, NULL
};
static struct qinit ip6_uwinit = {
        ip6_uwput, NULL, NULL, NULL, NULL, &ip6_minfo, NULL
};
static struct qinit ip6_lrinit = {
        ip6_lrput, NULL, NULL, NULL, NULL, &ip6_minfo, NULL
};
static struct qinit ip6_lwinit = {
        ip6_lwput, NULL, NULL, NULL, NULL, &ip6_minfo, NULL
};
struct streamtab ip6info = {
        &ip6_urinit, &ip6_uwinit, &ip6_lrinit, &ip6_lwinit
};
