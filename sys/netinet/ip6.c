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
#include <sys/param.h>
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
#define ND6_SOLICIT     135
#define ND6_ADVERTISE   136
#define ND6_HLEN        24
#define ND6_OPT_SOURCE  1
#define ND6_OPT_TARGET  2
#define ND6_SOLICITED   0x40    /* High byte of the advertisement flags. */
#define ND6_OVERRIDE    0x20
#define ETHER_ADDRLEN   6
#define ETHER_DLSAPLEN  (ETHER_ADDRLEN + sizeof(uint16_t))

enum ip6_state {
        IP6_IDLE, IP6_BINDING, IP6_JOIN_ALLNODES, IP6_JOIN_SOLICITED,
        IP6_TENTATIVE, IP6_READY, IP6_FAILED
};

/* All upper and lower queues share the same module syncq. */
struct ip6_link {
        struct ip6_link *il_next;
        queue_t         *il_wq;
        int              il_muxid;
        enum ip6_state   il_state;
        uint8_t          il_addr[16];
        uint8_t          il_solicited[16];
        uint8_t          il_mac[ETHER_ADDRLEN];
        int64_t          il_dad_timer;
        queue_t         *il_iocq;
        mblk_t          *il_ioc;
};

static struct ip6_link *ip6_links;
static const uint8_t ip6_unspecified[16];
static const uint8_t ip6_allnodes[16] = { 0xff, 0x02, [15] = 1 };

static void ip6_attach_done(struct ip6_link *, enum ip6_state, int);

static int
ip6_unicast(const uint8_t *addr)
{
        static const uint8_t loopback[16] = { [15] = 1 };
        static const uint8_t mapped[12] = { [10] = 0xff, [11] = 0xff };

        return addr[0] != 0xff &&
            memcmp(addr, ip6_unspecified, 16) != 0 &&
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

static void
ip6_multicast_mac(uint8_t *mac, const uint8_t *addr)
{
        mac[0] = mac[1] = 0x33;
        memcpy(mac + 2, addr + 12, 4);
}

static int
ip6_mac_unicast(const uint8_t *mac)
{
        static const uint8_t zero[ETHER_ADDRLEN];

        return (mac[0] & 1) == 0 && memcmp(mac, zero, sizeof(zero)) != 0;
}

static const uint8_t *
ip6_dlsap(const mblk_t *mp, size_t off, size_t len, size_t minoff)
{
        uint16_t sap;

        if (len != ETHER_DLSAPLEN || off < minoff || off > MBLKL(mp) ||
            len > MBLKL(mp) - off)
                return NULL;
        memcpy(&sap, mp->b_rptr + off + ETHER_ADDRLEN, sizeof(sap));
        return sap == ETHERTYPE_IPV6 ? mp->b_rptr + off : NULL;
}

/* Send one ICMPv6 message on an Ethernet link. */
static int
ip6_send_icmp(struct ip6_link *il, const uint8_t *mac, const uint8_t *src,
    const uint8_t *dst, unsigned int hops, const uint8_t *icmp, size_t len)
{
        uint16_t sap = ETHERTYPE_IPV6, sum;
        mblk_t *dp, *cp;
        uint8_t *ip;
        dl_unitdata_req_t req = {
                .dl_primitive = DL_UNITDATA_REQ,
                .dl_dest_addr_length = ETHER_DLSAPLEN,
                .dl_dest_addr_offset = sizeof(req)
        };

        if (!canputnext(il->il_wq))
                return ENOBUFS;
        dp = allocb(IP6_HLEN + len, BPRI_MED);
        if (dp == NULL)
                return ENOMEM;
        cp = allocb(sizeof(req) + ETHER_DLSAPLEN, BPRI_MED);
        if (cp == NULL) {
                freemsg(dp);
                return ENOMEM;
        }
        ip = dp->b_wptr;
        memset(ip, 0, IP6_HLEN);
        ip[0] = 0x60;
        ip[4] = len >> 8;
        ip[5] = len & 0xff;
        ip[6] = IP6_NH_ICMP;
        ip[7] = hops;
        memcpy(ip + 8, src, 16);
        memcpy(ip + 24, dst, 16);
        memcpy(ip + IP6_HLEN, icmp, len);
        ip[IP6_HLEN + 2] = ip[IP6_HLEN + 3] = 0;
        dp->b_wptr += IP6_HLEN + len;
        sum = ip6_icmp_cksum(dp, len);
        ip[IP6_HLEN + 2] = sum >> 8;
        ip[IP6_HLEN + 3] = sum & 0xff;

        DB_TYPE(cp) = M_PROTO;
        memcpy(cp->b_wptr, &req, sizeof(req));
        memcpy(cp->b_wptr + sizeof(req), mac, ETHER_ADDRLEN);
        memcpy(cp->b_wptr + sizeof(req) + ETHER_ADDRLEN, &sap, sizeof(sap));
        cp->b_wptr += sizeof(req) + ETHER_DLSAPLEN;
        cp->b_cont = dp;
        (void)putnext(il->il_wq, cp);
        return 0;
}

/* Address resolution and DAD use only the link on which the packet arrived. */
static void
ip6_neighbor(struct ip6_link *il, const uint8_t *ip, size_t len,
    const uint8_t *mac)
{
        const uint8_t *src = ip + 8, *dst = ip + 24;
        const uint8_t *icmp = ip + IP6_HLEN, *lladdr = NULL;
        int solicit = icmp[0] == ND6_SOLICIT;
        int dad = memcmp(src, ip6_unspecified, 16) == 0;
        int to_solicited = memcmp(dst, il->il_solicited, 16) == 0;
        int to_allnodes = memcmp(dst, ip6_allnodes, 16) == 0;
        uint8_t reply[ND6_HLEN + 8] = { ND6_ADVERTISE };
        uint8_t group_mac[ETHER_ADDRLEN];

        if (ip[7] != 255 || len < ND6_HLEN ||
            memcmp(icmp + 8, il->il_addr, 16) != 0 ||
            memcmp(mac, il->il_mac, ETHER_ADDRLEN) == 0)
                return;
        for (size_t off = ND6_HLEN; off < len; ) {
                size_t n;
                unsigned int opt = icmp[off];

                if (len - off < 2)
                        return;
                n = (size_t)icmp[off + 1] * 8;
                if (n == 0 || n > len - off)
                        return;
                if (opt == (solicit ? ND6_OPT_SOURCE : ND6_OPT_TARGET)) {
                        if (n != 8 || lladdr != NULL ||
                            !ip6_mac_unicast(icmp + off + 2))
                                return;
                        lladdr = icmp + off + 2;
                }
                off += n;
        }
        if (solicit) {
                if (dad) {
                        if (!to_solicited || lladdr != NULL)
                                return;
                } else if (!ip6_unicast(src) ||
                    (to_solicited && lladdr == NULL) || to_allnodes) {
                        return;
                }
        } else if (!ip6_unicast(src) || to_solicited ||
            (to_allnodes && (icmp[4] & ND6_SOLICITED) != 0)) {
                return;
        }
        if (il->il_state != IP6_READY) {
                if (!solicit || dad)
                        ip6_attach_done(il, IP6_FAILED, EADDRINUSE);
                return;
        }
        if (!solicit)
                return;

        memcpy(reply + 8, il->il_addr, 16);
        reply[4] = ND6_OVERRIDE;
        reply[24] = ND6_OPT_TARGET;
        reply[25] = 1;
        memcpy(reply + 26, il->il_mac, ETHER_ADDRLEN);
        if (dad) {
                src = ip6_allnodes;
                ip6_multicast_mac(group_mac, src);
                mac = group_mac;
        } else {
                reply[4] |= ND6_SOLICITED;
                if (lladdr != NULL)
                        mac = lladdr;
        }
        (void)ip6_send_icmp(il, mac, il->il_addr, src, 255, reply,
            sizeof(reply));
}

static void
ip6_input(struct ip6_link *il, mblk_t *mp)
{
        const dl_unitdata_ind_t *ind = (const void *)mp->b_rptr;
        const uint8_t *mac, *dest, *ip, *dst;
        mblk_t *dp = mp->b_cont;
        size_t len;
        int local;

        if (MBLKL(mp) < sizeof(*ind))
                return;
        mac = ip6_dlsap(mp, ind->dl_src_addr_offset, ind->dl_src_addr_length,
            sizeof(*ind));
        dest = ip6_dlsap(mp, ind->dl_dest_addr_offset, ind->dl_dest_addr_length,
            sizeof(*ind));
        if (mac == NULL || dest == NULL || !ip6_mac_unicast(mac) ||
            dp == NULL || DB_TYPE(dp) != M_DATA ||
            !pullupmsg(dp, IP6_HLEN + IP6_ECHO_HLEN))
                return;
        ip = dp->b_rptr;
        dst = ip + 24;
        local = memcmp(dst, il->il_addr, 16) == 0;
        if (local) {
                if (memcmp(dest, il->il_mac, ETHER_ADDRLEN) != 0)
                        return;
        } else {
                uint8_t group_mac[ETHER_ADDRLEN];

                if (memcmp(dst, il->il_solicited, 16) != 0 &&
                    memcmp(dst, ip6_allnodes, 16) != 0)
                        return;
                ip6_multicast_mac(group_mac, dst);
                if (memcmp(dest, group_mac, sizeof(group_mac)) != 0)
                        return;
        }
        len = (size_t)ip[4] << 8 | ip[5];
        if ((ip[0] >> 4) != 6 || ip[6] != IP6_NH_ICMP || ip[7] == 0 ||
            len < IP6_ECHO_HLEN || len > IP6_ETHERMTU - IP6_HLEN ||
            ip[IP6_HLEN + 1] != 0 || !pullupmsg(dp, IP6_HLEN + len) ||
            ip6_icmp_cksum(dp, len) != 0)
                return;
        ip = dp->b_rptr;
        switch (ip[IP6_HLEN]) {
        case ND6_SOLICIT:
        case ND6_ADVERTISE:
                ip6_neighbor(il, ip, len, mac);
                break;
        case IP6_ECHO_REQ:
                if (local && il->il_state == IP6_READY && ip6_unicast(ip + 8)) {
                        /* pullupmsg made this data block private. */
                        dp->b_rptr[IP6_HLEN] = IP6_ECHO_REPLY;
                        (void)ip6_send_icmp(il, mac, il->il_addr, ip + 8, 64,
                            ip + IP6_HLEN, len);
                }
                break;
        default:
                break;
        }
}

static void
ip6_attach_done(struct ip6_link *il, enum ip6_state state, int error)
{
        mblk_t *mp = il->il_ioc;
        queue_t *q = il->il_iocq;

        if (il->il_dad_timer != 0) {
                quntimeout(RD(il->il_wq), il->il_dad_timer);
                il->il_dad_timer = 0;
        }
        il->il_ioc = NULL;
        il->il_iocq = NULL;
        il->il_state = state;
        if (mp != NULL) {
                if (error == 0)
                        miocack(q, mp, 0, 0);
                else
                        miocnak(q, mp, 0, error);
        }
}

static void
ip6_join(struct ip6_link *il, enum ip6_state state, const uint8_t *addr)
{
        dl_enabmulti_req_t req = {
                .dl_primitive = DL_ENABMULTI_REQ,
                .dl_addr_length = ETHER_ADDRLEN,
                .dl_addr_offset = sizeof(req)
        };
        mblk_t *mp = allocb(sizeof(req) + ETHER_ADDRLEN, BPRI_MED);

        if (mp == NULL) {
                ip6_attach_done(il, IP6_FAILED, ENOMEM);
                return;
        }
        il->il_state = state;
        DB_TYPE(mp) = M_PROTO;
        memcpy(mp->b_wptr, &req, sizeof(req));
        ip6_multicast_mac(mp->b_wptr + sizeof(req), addr);
        mp->b_wptr += sizeof(req) + ETHER_ADDRLEN;
        (void)putnext(il->il_wq, mp);
}

static void
ip6_dad_done(void *arg)
{
        struct ip6_link *il = arg;

        il->il_dad_timer = 0;
        ip6_attach_done(il, IP6_READY, 0);
}

static void
ip6_dad_start(struct ip6_link *il)
{
        uint8_t ns[ND6_HLEN] = { ND6_SOLICIT };
        uint8_t mac[ETHER_ADDRLEN];
        int error;

        il->il_dad_timer = qtimeout(RD(il->il_wq), ip6_dad_done, il, HZ);
        if (il->il_dad_timer == 0) {
                ip6_attach_done(il, IP6_FAILED, ENOMEM);
                return;
        }
        il->il_state = IP6_TENTATIVE;
        memcpy(ns + 8, il->il_addr, 16);
        ip6_multicast_mac(mac, il->il_solicited);
        error = ip6_send_icmp(il, mac, ip6_unspecified, il->il_solicited, 255,
            ns, sizeof(ns));
        if (error != 0)
                ip6_attach_done(il, IP6_FAILED, error);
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
        il->il_solicited[0] = 0xff;
        il->il_solicited[1] = 0x02;
        il->il_solicited[11] = 1;
        il->il_solicited[12] = 0xff;
        memcpy(il->il_solicited + 13, il->il_addr + 13, 3);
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
                        ip6_attach_done(il, IP6_FAILED, ENXIO);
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
                                        return 0; /* Wait for address validation. */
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
        if (prim == DL_UNITDATA_IND && (il->il_state == IP6_READY ||
            il->il_state == IP6_TENTATIVE)) {
                ip6_input(il, mp);
        } else if (il->il_state == IP6_BINDING && prim == DL_BIND_ACK) {
                const dl_bind_ack_t *ack = (const void *)mp->b_rptr;
                const uint8_t *mac = NULL;

                if (MBLKL(mp) >= sizeof(*ack) && ack->dl_sap == ETHERTYPE_IPV6)
                        mac = ip6_dlsap(mp, ack->dl_addr_offset,
                            ack->dl_addr_length, sizeof(*ack));
                if (mac == NULL || !ip6_mac_unicast(mac)) {
                        ip6_attach_done(il, IP6_FAILED, EPROTO);
                } else {
                        memcpy(il->il_mac, mac, ETHER_ADDRLEN);
                        ip6_join(il, IP6_JOIN_ALLNODES, ip6_allnodes);
                }
        } else if (prim == DL_OK_ACK && MBLKL(mp) >= sizeof(dl_ok_ack_t)) {
                const dl_ok_ack_t *ack = (const void *)mp->b_rptr;

                if (ack->dl_correct_primitive == DL_ENABMULTI_REQ) {
                        if (il->il_state == IP6_JOIN_ALLNODES)
                                ip6_join(il, IP6_JOIN_SOLICITED,
                                    il->il_solicited);
                        else if (il->il_state == IP6_JOIN_SOLICITED)
                                ip6_dad_start(il);
                }
        } else if (prim == DL_ERROR_ACK &&
            MBLKL(mp) >= sizeof(dl_error_ack_t)) {
                const dl_error_ack_t *ack = (const void *)mp->b_rptr;

                if (il->il_state == IP6_BINDING &&
                    ack->dl_error_primitive == DL_BIND_REQ)
                        ip6_attach_done(il, IP6_IDLE, EIO);
                else if ((il->il_state == IP6_JOIN_ALLNODES ||
                    il->il_state == IP6_JOIN_SOLICITED) &&
                    ack->dl_error_primitive == DL_ENABMULTI_REQ)
                        ip6_attach_done(il, IP6_FAILED, EIO);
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
